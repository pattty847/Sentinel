"""Exercise both adapter entry points with an isolated fake CopeNet and SDK."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

SCRIPT = Path(__file__).resolve().parents[2] / "libs/gui/widgets/webull_snapshot.py"


class Adapter(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.modules = self.root / "src/copenet/core/market/webull"
        self.modules.mkdir(parents=True)
        (self.root / ".env").write_text("WEBULL_KEY='sample'\nWEBULL_SECRET=synthetic\nOTHER=$(exit 1)\n")
        (self.modules / "config.py").write_text("""
import os
def load_webull_config():
    assert os.environ["WEBULL_KEY"] == "sample" and "OTHER" not in os.environ
    return True
""")
        (self.modules / "client.py").write_text("""
import sys, types
from types import SimpleNamespace as Obj
import time
future = (int(time.time()) + 3600) * 1000
valid = local = Obj(token='PRIVATE', expires=future, status='NORMAL')
def _token_dir():
    return "synthetic"
def auth_status():
    return dict(authenticated=True, status="NORMAL", expires=future)
class TokenManager:
    def __init__(self, directory):
        assert directory == "synthetic"
    def load_token_from_local(self):
        return local
    def init_token(self):
        item = self.load_token_from_local()
        self.fetch_token_from_server(None, item.token if item else None)
    def fetch_token_from_server(self, api, token):
        if token != "PRIVATE":
            raise SystemExit(21)
for name in ("webull.core.client", "webull.core.http.initializer.token.token_manager"):
    sys.modules[name] = Obj(ApiClient=type("ApiClient",(),{}), TokenManager=TokenManager)
def account_fingerprint(value):
    return "a"*64
def selected_account():
    return {"accountId":"PRIVATE"}
def trade_client(cfg):
    TokenManager(_token_dir()).init_token()
    print("PRIVATE")
    return Obj(account_v2=Obj(
        get_account_balance=lambda account: Obj(json=lambda:dict(total_net_liquidation_value=1, total_cash_balance=0)),
        get_account_position=lambda account: Obj(json=lambda:[dict(symbol="TEST"),dict(symbol="OPTION")])))
""")
        (self.modules / "sync.py").write_text("""
from types import SimpleNamespace as Obj
def normalize_balance(row):
    return dict(currency="USD",cash=99,total_equity=1)
def normalize_positions(rows):
    s=rows[0]["symbol"]
    return [Obj(symbol=s,quantity=.123456789,last_price=8,avg_cost=7.123456,
                market_value=1,unrealized_pl=.13,asset_type="STOCK" if s=="TEST" else "OPTION")],[]
""")

    def invoke(self, suffix="", smoke=False):
        before = sorted(self.root.rglob("*"))
        prefix = f"import sys; sys.prefix={str(self.root / '.venv')!r}\n"
        if smoke:
            prefix += "sys.argv=['script','--smoke']\n"
        code = prefix + SCRIPT.read_text() + "\n" + suffix
        result = subprocess.run([sys.executable, "-I", "-B", "-"], input=code, text=True,
                                capture_output=True, timeout=10, env={})
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stderr, "")
        self.assertNotIn("PRIVATE", result.stdout)
        self.assertEqual(before, sorted(self.root.rglob("*")))
        return json.loads(result.stdout)

    def test_pipe_and_smoke(self):
        data = self.invoke("run()")
        self.assertEqual(data["status"], "ok")
        self.assertTrue(data["partial"])
        self.assertEqual(data["cash"], 0)
        self.assertEqual(len(data["rows"]), 1)
        self.assertEqual(data["rows"][0]["shares"], .123456789)
        self.assertEqual(data["rows"][0]["basis"], 7.123456)
        self.assertEqual(self.invoke(smoke=True), dict(status="ok", complete=False, reconciled=False))

    def test_authorization_before_trade_client(self):
        with (self.modules / "client.py").open("a") as client:
            client.write("\ndef trade_client(cfg): raise SystemExit(19)\n")
        for invalid in ("None", "Obj(token='', expires=future, status='NORMAL')",
                        "Obj(token='   ', expires=future, status='NORMAL')",
                        "Obj(token='PRIVATE', expires=1_600_000_000, status='NORMAL')",
                        "Obj(token='PRIVATE', expires=1_600_000_000_000, status='NORMAL')",
                        "Obj(token='PRIVATE', expires='bad', status='NORMAL')",
                        "Obj(token='PRIVATE', expires=future, status='PENDING')"):
            with self.subTest(invalid=invalid):
                with (self.modules / "client.py").open("a") as client:
                    client.write(f"local = {invalid}\n")
                self.assertEqual(self.invoke("run()"), dict(status="reauthorize", identity="a"*64))
        with (self.modules / "client.py").open("a") as client:
            client.write("local = valid\ndef auth_status(): return dict(authenticated=False)\n")
        self.assertEqual(self.invoke("run()")["status"], "reauthorize")

    def test_seconds_and_expired_status(self):
        with (self.modules / "client.py").open("a") as client:
            client.write("\nfuture //= 1000\nlocal.expires = future\n")
        self.assertEqual(self.invoke("run()")["status"], "ok")
        with (self.modules / "client.py").open("a") as client:
            client.write("future = 1_600_000_000\ndef trade_client(cfg): raise SystemExit(19)\n")
        self.assertEqual(self.invoke("run()")["status"], "reauthorize")

    def test_sdk_rereads_changed_token(self):
        with (self.modules / "client.py").open("a") as client:
            client.write("""
def trade_client(cfg):
    global local
    local = Obj(token="PRIVATE", expires=0, status="NORMAL")
    TokenManager(_token_dir()).init_token()
    raise SystemExit(20)
""")
        self.assertEqual(self.invoke("run()")["status"], "reauthorize")

    def test_write_guard(self):
        with (self.modules / "client.py").open("a") as client:
            client.write(f"\ndef trade_client(cfg): open({str(self.root / 'unexpected')!r}, 'w')\n")
        self.assertEqual(self.invoke("run()"), dict(status="failed", identity="a"*64))

    def test_identity_and_errors(self):
        self.assertEqual(self.invoke("run('b'*64)"), dict(status="account"))
        with (self.modules / "client.py").open("a") as client:
            client.write("\ndef trade_client(cfg): raise ValueError('PRIVATE')\n")
        self.assertEqual(self.invoke("run()")["status"], "failed")
        with (self.modules / "client.py").open("a") as client:
            client.write("\nids=iter(['one','two'])\ndef selected_account(): return dict(accountId=next(ids))\n")
        self.assertEqual(self.invoke("run()"), dict(status="account"))


if __name__ == "__main__":
    unittest.main()
