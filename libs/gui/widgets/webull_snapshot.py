"""One-shot USD snapshot. Only the embedded stdin entry point emits position data."""
import importlib
import json
import logging
import math
import os
from pathlib import Path
import re
import sys
import time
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


class Reauthorize(Exception):
    pass


def unexpired(expires):
    # Accept Unix timestamps in seconds or milliseconds, never a duration.
    if type(expires) is not int:
        return False
    if 10**12 <= expires < 10**13:
        expires /= 1000
    return time.time() < expires < 10**10


def authorized_client(client, cfg):
    from webull.core.http.initializer.token.token_manager import TokenManager

    def checked_token(manager):
        record = manager.load_token_from_local()
        if (not record or record.status != "NORMAL" or not unexpired(record.expires)
                or not isinstance(record.token, str) or not record.token
                or not record.token.isascii() or not record.token.isprintable()
                or any(c.isspace() for c in record.token)):
            raise Reauthorize
        return record.token

    # CopeNet's status probe can find a different file. Verify the exact
    # record SDK 3 uses, then recheck at the network boundary in case it
    # disappeared or changed during initialization. Keep SDK validation intact.
    try:
        status = client.auth_status()
        if (status.get("authenticated") is not True or status.get("status") != "NORMAL"
                or not unexpired(status.get("expires"))):
            raise Reauthorize
        verified = checked_token(TokenManager(str(client._token_dir())))
        fetch_token = TokenManager.fetch_token_from_server
    except Exception:
        raise Reauthorize from None

    def guarded_fetch(manager, api_client, local_token):
        try:
            if local_token != verified or checked_token(manager) != local_token:
                raise Reauthorize
        except Exception:
            raise Reauthorize from None
        return fetch_token(manager, api_client, local_token)

    TokenManager.fetch_token_from_server = guarded_fetch
    return client.trade_client(cfg)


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
        basis = finite(p.avg_cost)
        result["rows"].append(dict(symbol=p.symbol, shares=finite(p.quantity), last=finite(p.last_price),
                                   basis=basis if basis and basis > 0 else None,
                                   value=finite(p.market_value), gain=finite(p.unrealized_pl)))
    return result


def fetch(client, cfg, sync, expected):
    def selected():
        value = (client.selected_account() or {}).get("accountId")
        if not isinstance(value, str) or not value.strip():
            raise ValueError
        return value

    try:
        account = selected()
    except Exception:
        return {"status": "account"}
    identity = client.account_fingerprint(account)
    if not re.fullmatch("[0-9a-f]{64}", identity) or (expected and identity != expected):
        return {"status": "account"}
    try:
        api = authorized_client(client, cfg).account_v2
        balance = api.get_account_balance(account).json()
        positions = api.get_account_position(account).json()
        if not isinstance(positions, list) or len(positions) > 250:
            raise ValueError
        for row in [balance, *positions]:
            for field in ("account_id", "accountId"):
                if field in row and str(row[field]) != account:
                    return {"status": "account"}
        data = normalize(sync, balance, positions)
    except Reauthorize:
        data = {"status": "reauthorize"}
    except Exception:
        data = {"status": "failed"}
    try:
        current = selected()
    except Exception:
        return {"status": "account"}
    if account != current:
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
        data = {"status": "setup"}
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
