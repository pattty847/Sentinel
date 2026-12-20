"""One-shot USD snapshot. Only the embedded stdin entry point emits position data."""
import importlib
import json
import logging
import math
import os
from pathlib import Path
import re
import sys
import types


def readonly(event, args):
    # Guard against SDK drift in this trusted, single-purpose interpreter.
    if event == "open" and not isinstance(args[0], int) and args[2] & (os.O_WRONLY | os.O_RDWR | os.O_CREAT | os.O_TRUNC):
        raise PermissionError
    if event == "os.mkdir" and not Path(args[0]).is_dir():
        raise PermissionError
    if event in ("os.remove", "os.rename", "os.rmdir", "subprocess.Popen", "os.system"):
        raise PermissionError


def modules(root):
    # Skip CopeNet's application initializer (gateway, orchestration, env loaders).
    package = types.ModuleType("_portfolio")
    package.__path__ = [str(root / "src/copenet/core/market/webull")]
    sys.modules[package.__name__] = package
    client, config, sync = (importlib.import_module("_portfolio." + name)
                            for name in ("client", "config", "sync"))
    keys = ("WEBULL_KEY", "WEBULL_SECRET", "WEBULL_ENV")
    for key in keys:
        os.environ.pop(key, None)
    for line in (root / ".env").read_text(encoding="utf-8").splitlines():
        key, sep, value = line.strip().removeprefix("export ").partition("=")
        if sep and key.strip() in keys:
            value = value.strip()
            if len(value) >= 2 and value[0] == value[-1] and value[0] in "'\"":
                value = value[1:-1]
            os.environ[key.strip()] = value
    if os.getenv("WEBULL_ENV", "production").lower() != "production":
        raise ValueError
    cfg = config.load_webull_config()
    for key in keys:
        os.environ.pop(key, None)
    if not cfg:
        raise ValueError
    # SDK 3 installs a file logger and rewrites its token after every initialization.
    # Keep normal SDK authentication and verification, suppress only persistence.
    from webull.core.client import ApiClient
    from webull.core.http.initializer.token.token_manager import TokenManager
    ApiClient.set_file_logger = lambda self, **kw: self.set_stream_logger(stream=sys.stderr)
    TokenManager.save_token_to_local = lambda self, token: None
    return client, cfg, sync


def finite(value):
    if value is None:
        return None
    if not math.isfinite(value) or abs(value) > 1e13:
        raise ValueError
    return value


def normalize(sync, balance, positions):
    if not isinstance(balance, dict) or "total_net_liquidation_value" not in balance:
        raise ValueError
    totals = sync.normalize_balance(balance)
    assets = balance.get("account_currency_assets") or []
    if totals["currency"] != "USD" or any(a.get("currency", "USD") != "USD" for a in assets):
        return {"status": "currency"}
    # normalize_balance's truthiness fallback can substitute settled cash for a real zero.
    cash = totals["cash"]
    for key in ("total_cash_balance", "cash_balance", "cashBalance", "cash"):
        if balance.get(key) is not None:
            if balance[key] == 0:
                cash = 0
            break
    else:
        if assets and assets[0].get("cash_balance") == 0:
            cash = 0
    result = {"status": "ok", "cash": finite(cash), "equity": finite(totals["total_equity"]),
              "partial": False, "rows": []}
    seen = set()
    for row in positions:
        if not isinstance(row, dict):
            raise ValueError
        normalized, warnings = sync.normalize_positions([row])
        if warnings or len(normalized) != 1:
            result["partial"] = True
            continue
        p = normalized[0]
        instrument = row.get("instrument") or {}
        kind = (p.asset_type or instrument.get("instrument_type") or "").upper()
        if (kind not in {"EQUITY", "STOCK", "ETF"} or row.get("currency", "USD") != "USD"
                or instrument.get("currency", "USD") != "USD"
                or not re.fullmatch(r"[A-Z][A-Z0-9]{0,9}(?:[.-][A-Z])?", p.symbol)):
            result["partial"] = True
            continue
        if p.symbol in seen:
            raise ValueError
        seen.add(p.symbol)
        result["rows"].append(dict(symbol=p.symbol, shares=finite(p.quantity), last=finite(p.last_price),
                                   basis=finite(p.avg_cost), value=finite(p.market_value),
                                   gain=finite(p.unrealized_pl)))
    return result


def fetch(client, cfg, sync, expected):
    def selected():
        value = (client.selected_account() or {}).get("accountId")
        if not isinstance(value, str) or not value.strip():
            raise ValueError
        return value

    account = selected()
    identity = client.account_fingerprint(account)
    if not re.fullmatch("[0-9a-f]{64}", identity) or (expected and identity != expected):
        return {"status": "account"}
    try:
        api = client.trade_client(cfg).account_v2
        balance = api.get_account_balance(account).json()
        positions = api.get_account_position(account).json()
        if not isinstance(positions, list) or len(positions) > 250:
            raise ValueError
        for row in [balance, *positions]:
            for field in ("account_id", "accountId"):
                if field in row and str(row[field]) != account:
                    return {"status": "account"}
        data = normalize(sync, balance, positions)
    except Exception:
        data = {"status": "failed"}
    if account != selected():
        return {"status": "account"}
    data["identity"] = identity
    return data


def run(expected=""):
    output = os.dup(1)
    with open(os.devnull, "w") as sink:
        os.dup2(sink.fileno(), 1)
        os.dup2(sink.fileno(), 2)
    logging.disable(logging.CRITICAL)
    sys.addaudithook(readonly)
    os.environ.pop("COPNET_HOME", None)
    try:
        root = Path(sys.prefix)
        if root.name != ".venv":
            raise ValueError
        data = fetch(*modules(root.parent), expected)
    except Exception:
        data = {"status": "account"}
    if sys.argv[0] != "-":
        # Direct invocation is aggregate-only, even when output is redirected.
        rows = data.get("rows", [])
        complete = (data["status"] == "ok" and not data["partial"] and data["cash"] is not None
                    and data["equity"] is not None and all(None not in r.values() for r in rows))
        reconciled = complete and abs(data["cash"] + sum(r["value"] for r in rows) - data["equity"]) <= .01
        data = dict(status=data["status"], complete=complete, reconciled=reconciled)
    payload = json.dumps(data, allow_nan=False).encode()
    with os.fdopen(output, "wb") as pipe:
        pipe.write(payload if len(payload) <= 131072 else b'{"status":"account"}')


if __name__ == "__main__" and sys.argv[1:] == ["--smoke"]:
    run()
