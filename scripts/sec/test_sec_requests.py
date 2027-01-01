"""Exercise the installed Edgar client and all four CLIs with entirely local HTTP."""
import asyncio
from contextlib import chdir, redirect_stderr, redirect_stdout
from datetime import datetime, timedelta, timezone
import io
import json
import logging
import os
from pathlib import Path
import runpy
import signal
import sqlite3
import subprocess
import sys
import tempfile
import time
import unittest
from unittest.mock import AsyncMock, patch

import aiohttp
from copetech_sec.http_client import SecHttpClient
import sec_request

HERE = Path(__file__).resolve().parent
CONTACT = "Fixture operator edgar@fixture.test"
KINDS = ("filings", "financials", "transactions", "signals")
RND = "ResearchAndDevelopmentExpense"
RND_NARROWER = "ResearchAndDevelopmentExpenseExcludingAcquiredInProcessCost"


class Response:
    def __init__(self, status, body):
        self.status = status
        self.headers = {}
        self.content = self
        self.body = json.dumps(body).encode()

    async def __aenter__(self):
        return self

    async def __aexit__(self, *exc):
        pass

    def raise_for_status(self):
        if self.status >= 400:
            raise aiohttp.ClientResponseError(
                None, (), status=self.status, message="Denied for " + os.environ.get("SEC_API_USER_AGENT", "")
            )

    async def read(self, size):
        chunk, self.body = self.body[:size], self.body[size:]
        return chunk


class OfflineSession:
    def __init__(self, owner):
        self.owner = owner
        self.closed = False

    async def close(self):
        self.closed = True

    def get(self, url, *, headers, **kwargs):
        self.owner.requests.append((url, headers["User-Agent"]))
        if url.endswith("/company_tickers.json"):
            return Response(self.owner.status, {"0": {"ticker": "AAPL", "cik_str": 320193}})
        if url.endswith("/submissions/CIK0000320193.json"):
            return Response(200, {"filings": {"recent": self.owner.records}})
        if "/companyfacts/" in url:
            return Response(200, self.owner.facts)
        raise AssertionError(f"Unexpected fixture request {url}")


class SecRequests(unittest.TestCase):
    def setUp(self):
        directory = self.enterContext(tempfile.TemporaryDirectory())
        self.enterContext(chdir(directory))
        self.enterContext(patch.dict(os.environ, HOME=directory, USERPROFILE=directory,
                                     XDG_CACHE_HOME=directory, LOCALAPPDATA=directory))
        self.sessions = []
        self.requests = []
        self.status = 200
        self.facts = {}
        today = datetime.now(timezone.utc).date()
        self.records = {
            "form": ["10-K", "10-Q", "8-K", "4", "4/A"],
            "filingDate": [(today - timedelta(days=days)).isoformat() for days in (320, 130, 60, 40, 20)],
            "accessionNumber": [f"0000320193-26-{i:06d}" for i in range(1, 6)],
            "reportDate": [""] * 5,
            "primaryDocument": ["annual.htm", "quarter.htm", "", "4.xml", "4A.xml"],
            "primaryDocDescription": ["Annual report", "Quarterly report", "", "", ""],
        }

        def new_session():
            session = OfflineSession(self)
            self.sessions.append(session)
            return session

        self.enterContext(patch.object(aiohttp, "ClientSession", new_session))
        self.enterContext(patch.object(asyncio, "sleep", AsyncMock()))

    def invoke(self, kind, *args, contact=CONTACT, error=False):
        path = str(HERE / f"sec_fetch_{kind}.py")
        stdout = io.StringIO()
        stderr = io.StringIO()
        root = logging.getLogger()
        code = 0
        with (patch.object(sys, "argv", [path, *args]),
              patch.dict(os.environ, SEC_API_USER_AGENT=contact),
              patch.object(root, "handlers", []), patch.object(root, "level", logging.INFO),
              redirect_stdout(stdout), redirect_stderr(stderr)):
            try:
                runpy.run_path(path, run_name="__main__")
            except SystemExit as exc:
                code = exc.code or 0
        prefix, _, body = stdout.getvalue().strip().partition(":")
        self.assertEqual(prefix, "ERROR_DATA" if error else
                         "INSIDER_SIGNALS_DATA" if kind == "signals" else kind.upper() + "_DATA")
        self.assertEqual(code != 0, error)
        for private in ("Fixture operator", "edgar@fixture.test"):
            self.assertNotIn(private, stdout.getvalue() + stderr.getvalue())
        self.assertTrue(all(s.closed for s in self.sessions))
        return json.loads(body)

    def test_contact_required_before_all_network_or_cache_access(self):
        for kind in KINDS:
            for invalid in ("", " ", "name", "edgar@fixture.test", "Name edgar@",
                            "Name edgar@no-dot", "Name edgar@fixture.test\r\nHeader: x"):
                with self.subTest(kind=kind, invalid=repr(invalid)):
                    err = self.invoke(kind, "AAPL", contact=invalid, error=True)
                    self.assertIn("SEC_API_USER_AGENT", err["error"])
        self.assertFalse(self.sessions)
        self.assertFalse(Path("data").exists())

    def test_errors_have_the_same_prefix_for_every_entry_point(self):
        for kind in KINDS:
            with self.subTest(kind=kind):
                err = self.invoke(kind, error=True)
                self.assertIn("ticker", err["error"].lower())
        self.assertIn("days", self.invoke("signals", "AAPL", "abc", error=True)["error"])
        self.assertFalse(self.sessions)

    def test_real_provider_annual_report_and_normalized_header(self):
        page = self.invoke("filings", "AAPL", "10-K")
        self.assertEqual(page["symbol"], "AAPL")
        self.assertEqual(page["metadata"]["daysBack"], 730)
        self.assertEqual(page["metadata"]["warnings"], [])
        self.assertEqual(page["items"][0]["filing_date"], self.records["filingDate"][0])
        self.assertEqual(page["items"][0]["primary_document_description"], "Annual report")
        self.assertEqual(len(self.requests), 2)
        for _, header in self.requests:
            self.assertEqual(header, "Fixture operator/1.0 (edgar@fixture.test)")

    def test_all_listed_and_form_four_include_the_expected_codes(self):
        for args, expected in [((), self.records["form"]), (("Form 4",), ["4", "4/A"]),
                               (("10-Q",), ["10-Q"])]:
            with self.subTest(form=args):
                page = self.invoke("filings", "AAPL", *args)
                self.assertCountEqual([row["form"] for row in page["items"]], expected)

    def test_non_retryable_denial_is_actionable_and_always_closes(self):
        self.status = 403
        for kind in KINDS:
            with self.subTest(kind=kind):
                self.requests.clear()
                err = self.invoke(kind, "AAPL", error=True)
                self.assertIn("403", err["error"])
                self.assertIn("contact", err["error"].lower())
                self.assertIn("company_tickers.json", err["details"])
                self.assertEqual(len(self.requests), 1)

    def test_throttle_honors_providers_bounded_retry_budget(self):
        for status in (429, 503):
            with self.subTest(status=status):
                self.status = status
                self.requests.clear()
                err = self.invoke("filings", "AAPL", "10-K", error=True)
                self.assertIn(str(status), err["error"])
                self.assertIn("wait", err["error"].lower())
                self.assertEqual(len(self.requests), 3)

    def test_bad_request_and_not_found_stop_after_one_attempt(self):
        for status in (400, 404):
            with self.subTest(status=status):
                self.status = status
                self.requests.clear()
                err = self.invoke("filings", "AAPL", "10-K", error=True)
                self.assertIn(str(status), err["error"])
                self.assertEqual(len(self.requests), 1)

    def test_no_match_is_distinct_from_missing_ticker_and_empty_financials(self):
        page = self.invoke("filings", "AAPL", "13F")
        self.assertEqual(page["items"], [])
        self.assertIn("ticker", self.invoke("filings", "MISSING", "10-K", error=True)["error"].lower())
        self.assertIn("financial", self.invoke("financials", "AAPL", error=True)["error"].lower())

    def financial_fixture(self):
        def row(year, value, quarter=None):
            end = ("03-31", "06-30", "09-30")[quarter - 1] if quarter else "12-31"
            return {"start": f"{year}-0{3 * (quarter or 1) - 2}-01", "end": f"{year}-{end}",
                    "form": "10-Q" if quarter else "10-K", "filed": f"{year + 1}-02-01",
                    "val": value, "fy": year, "fp": f"Q{quarter}" if quarter else "FY",
                    "accn": f"0000320193-{year % 100:02}-00000{quarter or 4}"}

        def concept(values, unit="USD"):
            return {"units": {unit: values}}

        revenue = [row(y, 100) for y in range(2015, 2025)]
        revenue.extend(row(2024, n, q) for q, n in enumerate((20, 15, 35), 1))
        self.facts = {"entityName": "Fixture Industries", "cik": 320193, "facts": {"us-gaap": {
            "Revenues": concept(revenue),
            "NetIncomeLoss": concept([row(2021, 0), row(2022, -12), row(2024, 20)]),
            "EarningsPerShareDiluted": concept([row(2024, 2.34)], "USD/shares"),
            "WeightedAverageNumberOfDilutedSharesOutstanding": concept([row(2024, 9)], "shares"),
            "Assets": concept([row(2024, 320)]), "Liabilities": concept([row(2024, 64)]),
            "NetCashProvidedByUsedInInvestingActivities": concept([row(2024, -50)]),
            "NetCashProvidedByUsedInOperatingActivities": concept([row(2024, 81)]),
            "PaymentsToAcquirePropertyPlantAndEquipment": concept([row(2024, 11)]),
        }}}
        return row, concept

    def research_report(self, total=(), narrower=(), unit="USD"):
        """Fetch the usual report with R&D facts given as (year, value[, quarter])."""
        row, concept = self.financial_fixture()
        facts = self.facts["facts"]["us-gaap"]
        facts["GrossProfit"] = concept([row(2024, 60)])
        for name, values in ((RND, total), (RND_NARROWER, narrower)):
            if values:
                facts[name] = concept([row(*value) for value in values], unit)
        report = self.invoke("financials", "AAPL")
        self.assertEqual(len(self.requests), 2)  # ticker map and one Company Facts snapshot
        self.assertNotIn("rnd_expense", report)  # a comparison row only, never a latest value
        return report, next((x for x in report["statements"] if x["metric"] == "rnd_expense"), None)

    def test_research_expense_uses_the_usual_concept_after_gross_profit(self):
        report, line = self.research_report(
            total=[(2022, 0), (2024, 40), (2024, 8, 1), (2024, 9, 2), (2024, 11, 3)])
        income = [x["metric"] for x in report["statements"] if x["group"] == "income"]
        self.assertEqual(income[:3], ["revenue", "gross_profit", "rnd_expense"])
        self.assertEqual((line["label"], line["unit"]), ("R&D expense", "USD"))
        self.assertEqual({p["periodEnd"]: p["value"] for p in line["annual"]},
                         {"2022-12-31": 0, "2024-12-31": 40})  # 2023 is missing, not zero
        self.assertEqual([p["value"] for p in line["quarterly"]], [8, 9, 11, 12])
        self.assertEqual([p["derived"] for p in line["quarterly"]], [False, False, False, True])
        for point in line["annual"] + line["quarterly"]:
            self.assertEqual(point["selectedSource"]["concept"], RND)
            self.assertEqual({s["concept"] for s in point["sources"]}, {RND})
            self.assertIn("/Archives/edgar/data/320193/", point["selectedSource"]["sourceUrl"])

    def test_research_expense_falls_back_to_the_narrower_concept(self):
        _, line = self.research_report(
            narrower=[(2024, 30), (2024, 5, 1), (2024, 6, 2), (2024, 7, 3)])
        self.assertEqual([p["value"] for p in line["annual"]], [30])
        self.assertEqual([p["value"] for p in line["quarterly"]], [5, 6, 7, 12])
        self.assertTrue(line["quarterly"][-1]["derived"])
        for point in line["annual"] + line["quarterly"]:
            self.assertEqual(point["selectedSource"]["concept"], RND_NARROWER)
            self.assertEqual({s["concept"] for s in point["sources"]}, {RND_NARROWER})

    def test_research_expense_prefers_the_usual_concept_for_each_period(self):
        _, line = self.research_report(
            total=[(2024, 40)], narrower=[(2023, 25), (2024, 30), (2024, 5, 1), (2024, 6, 2), (2024, 7, 3)])
        self.assertEqual([(p["periodEnd"], p["value"], p["selectedSource"]["concept"]) for p in line["annual"]],
                         [("2023-12-31", 25, RND_NARROWER), ("2024-12-31", 40, RND)])
        self.assertEqual([s["concept"] for s in line["annual"][-1]["sources"]], [RND])
        # The usual annual amount less three narrower quarters. Every input's concept has to stay visible.
        fourth = line["quarterly"][-1]
        self.assertTrue(fourth["derived"])
        self.assertEqual(fourth["value"], 22)
        self.assertEqual([s["concept"] for s in fourth["sources"]], [RND] + [RND_NARROWER] * 3)

    def test_research_expense_can_be_annual_only(self):
        _, line = self.research_report(total=[(2023, 35), (2024, 40)])
        self.assertEqual([p["value"] for p in line["annual"]], [35, 40])
        self.assertEqual(line["quarterly"], [])

    def test_research_expense_can_be_quarterly_only(self):
        _, line = self.research_report(total=[(2024, 8, 1), (2024, 9, 2), (2024, 11, 3)])
        self.assertEqual(line["annual"], [])
        self.assertEqual([p["value"] for p in line["quarterly"]], [8, 9, 11])
        self.assertFalse(any(p["derived"] for p in line["quarterly"]))

    def test_research_expense_is_absent_when_not_reported(self):
        report, line = self.research_report()
        self.assertIsNone(line)
        self.assertIn("gross_profit", [x["metric"] for x in report["statements"]])

    def test_research_expense_in_a_foreign_unit_is_absent(self):
        report, line = self.research_report(total=[(2024, 40)], narrower=[(2024, 30)], unit="EUR")
        self.assertIsNone(line)
        self.assertIn("gross_profit", [x["metric"] for x in report["statements"]])

    def test_research_expense_shares_the_snapshot_when_the_cache_write_fails(self):
        with patch("copetech_sec.cache_manager.SecCacheManager.save_data", new_callable=AsyncMock):
            _, line = self.research_report(total=[(2024, 40)])
        self.assertEqual(line["annual"][0]["value"], 40)

    def test_statements_use_one_download_for_all_periods_and_reuse_daily_cache(self):
        self.financial_fixture()
        report = self.invoke("financials", "AAPL")
        self.assertEqual(len(self.requests), 2)  # ticker map and Company Facts
        lines = {line["metric"]: line for line in report["statements"]}
        annual = lines["revenue"]["annual"]
        self.assertEqual(len(annual), 6)
        self.assertEqual(annual[-1]["periodEnd"], "2024-12-31")
        self.assertEqual(annual[-1]["availableAt"], "2025-02-01")
        self.assertTrue(annual[-1]["reported"])
        self.assertEqual(annual[-1]["sources"][0]["concept"], "Revenues")
        q4 = lines["revenue"]["quarterly"][-1]
        self.assertTrue(q4["derived"])
        self.assertEqual(q4["value"], 30)
        self.assertEqual(len(q4["sources"]), 4)
        self.assertEqual(lines["diluted_eps"]["unit"], "USD/shares")
        self.assertEqual(lines["diluted_shares"]["unit"], "shares")
        self.assertFalse(lines["diluted_eps"]["quarterly"])
        income = {r["periodEnd"]: r["value"] for r in lines["net_income"]["annual"]}
        self.assertEqual(income, {"2021-12-31": 0, "2022-12-31": -12, "2024-12-31": 20})
        self.assertEqual(lines["total_liabilities"]["annual"][-1]["value"], 64)
        self.assertEqual(lines["fcf"]["annual"][-1]["value"], 70)
        self.assertTrue(lines["fcf"]["annual"][-1]["derived"])
        self.assertEqual(report["investing_cash_flow"]["annual"][0]["value"], -50)
        self.assertNotIn("investing_cash_flow", lines)
        self.invoke("financials", "AAPL")
        self.assertEqual(len(self.requests), 2)

    def test_statement_snapshot_does_not_depend_on_successful_disk_cache_write(self):
        self.financial_fixture()
        with patch("copetech_sec.cache_manager.SecCacheManager.save_data", new_callable=AsyncMock):
            report = self.invoke("financials", "AAPL")
        self.assertTrue(report["statements"])
        self.assertEqual(len(self.requests), 2)

    def test_different_windows_with_the_same_end_are_not_combined(self):
        self.financial_fixture()
        revenue = self.facts["facts"]["us-gaap"]["Revenues"]["units"]["USD"]
        revenue.append(dict(revenue[9], start="2024-01-02", val=85))
        report = self.invoke("financials", "AAPL")
        line = next(line for line in report["statements"] if line["metric"] == "revenue")
        self.assertNotIn("2024-12-31", [point["periodEnd"] for point in line["annual"]])
        self.assertIn("2024-12-31", line["annualWarnings"][0])

    def test_financial_series_cancellation_releases_the_snapshot_client(self):
        self.financial_fixture()
        with patch("copetech_sec.resources.financials.FinancialsResource.series",
                   side_effect=asyncio.CancelledError):
            err = self.invoke("financials", "AAPL", error=True)
        self.assertIn("cancelled", err["error"])
        self.assertEqual(len(self.requests), 2)
        self.assertTrue(all(session.closed for session in self.sessions))

    def test_summary_only_observation_stays_available_but_unplotted(self):
        self.financial_fixture()
        concepts = self.facts["facts"]["us-gaap"]
        key = "NetCashProvidedByUsedInInvestingActivities"
        self.facts["facts"]["us-gaap"] = {key: concepts[key]}
        report = self.invoke("financials", "AAPL")
        self.assertEqual(report["statements"], [])
        self.assertEqual(report["investing_cash_flow"]["annual"][0]["date"], "2024-12-31")
        self.assertNotIn("unit", report["investing_cash_flow"]["annual"][0])

    def test_bad_response_preserves_diagnostics_and_closes(self):
        detail = "unexpected payload " + ("x" * 900) + " end-of-message " + CONTACT
        with patch.object(SecHttpClient, "_read_bounded_text", side_effect=ValueError(detail)):
            err = self.invoke("filings", "AAPL", "10-K", error=True)
        self.assertIn("end-of-message", err["details"])
        self.assertNotIn("unexpected payload", err["error"])

    def test_oversized_error_is_bounded_and_marked(self):
        with patch.object(SecHttpClient, "_read_bounded_text", side_effect=ValueError("x" * 300_000)):
            err = self.invoke("filings", "AAPL", "10-K", error=True)
        self.assertLess(len(err["details"]), 256 * 1024)
        self.assertIn("limit", err["details"])

    def test_short_organization_does_not_corrupt_the_diagnostic(self):
        self.status = 403
        err = self.invoke("filings", "AAPL", "10-K", contact="S edgar@fixture.test", error=True)
        self.assertIn("SecAccessDeniedError", err["details"])

    def test_local_cache_permission_error_is_distinct_from_http_403(self):
        with patch.object(Path, "mkdir", side_effect=PermissionError("cache unavailable")):
            err = self.invoke("filings", "AAPL", "10-K", error=True)
        self.assertIn("permissions", err["error"])
        self.assertNotIn("403", err["error"])
        self.assertIn("PermissionError", err["details"])
        self.assertFalse(self.sessions)

    def test_normalized_environment_header_is_preserved(self):
        agent = "Fixture operator/1.0 (edgar@fixture.test)"
        self.invoke("filings", "AAPL", "10-K", contact=agent)
        self.assertTrue(self.requests)
        self.assertTrue(all(header == agent for _, header in self.requests))

    def test_overlapping_windows_share_report_and_overlay_budgets(self):
        async def exercise():
            # A second process would use a separate connection to the same file.
            async with sec_request.request_slot("filings"), sec_request.request_slot("signals"):
                def conflict(delay):
                    self.assertGreaterEqual(delay, .2)
                    raise asyncio.CancelledError

                with patch.object(asyncio, "sleep", side_effect=conflict):
                    for kind in KINDS:
                        with self.assertRaises(asyncio.CancelledError) as waiting:
                            async with sec_request.request_slot(kind):
                                self.fail("the third client received a slot")
                        self.assertIsInstance(waiting.exception.__context__, sqlite3.OperationalError)
                        self.assertEqual(waiting.exception.__context__.sqlite_errorcode, sqlite3.SQLITE_BUSY)
            async with sec_request.request_slot("transactions"):
                pass

        asyncio.run(exercise())
        self.assertGreaterEqual(sec_request._INTERVAL, .2)

    def test_both_sessions_close_after_archive_failure(self):
        # A real archive attempt lazily creates a second client session.
        with patch.object(OfflineSession, "get", autospec=True, side_effect=self.archive_failure):
            err = self.invoke("transactions", "AAPL", error=True)
        self.assertIn("403", err["error"])
        self.assertEqual(len(self.sessions), 2)
        self.assertEqual(len(self.requests), 3)

    def archive_failure(self, session, url, *, headers, **_):
        self.requests.append((url, headers["User-Agent"]))
        if url.endswith("company_tickers.json"):
            return Response(200, {"0": {"ticker": "AAPL", "cik_str": 320193}})
        if url.endswith("/submissions/CIK0000320193.json"):
            return Response(200, {"filings": {"recent": self.records}})
        return Response(403, {})

    def test_insider_helpers_close_with_empty_results(self):
        self.records["form"] = ["8-K"] * 5
        self.assertEqual(self.invoke("transactions", "AAPL"), [])
        signals = self.invoke("signals", "AAPL", "365")
        self.assertEqual(signals["window"]["days_back"], 365)
        self.assertEqual(signals["daily_aggregates"], [])

    def test_cancellation_closes_an_active_http_session(self):
        # The real package and asyncio runner, with an in-memory transport that never connects.
        code = """
import asyncio, aiohttp, runpy, sys
from pathlib import Path
class BlockedSession:
    closed = False
    def get(self, *args, **kwargs):
        return self
    async def __aenter__(self):
        Path('started').touch()
        await asyncio.Event().wait()
    async def __aexit__(self, *exc):
        pass
    async def close(self):
        self.closed = True
        Path('closed').touch()
aiohttp.ClientSession = BlockedSession
sys.argv.pop(0)
runpy.run_path(sys.argv[0], run_name='__main__')
"""
        for stop in (["stdin", "SIGINT", "SIGTERM"] if os.name == "posix" else ["stdin"]):
            with self.subTest(stop=stop):
                for name in ("started", "closed"):
                    Path(name).unlink(missing_ok=True)
                with subprocess.Popen(
                    [sys.executable, "-B", "-c", code, str(HERE / "sec_fetch_filings.py"),
                     "AAPL", "10-K", *(["--watch-stdin"] if stop == "stdin" else [])],
                    env=dict(os.environ, SEC_API_USER_AGENT=CONTACT, PYTHONPATH=str(HERE)),
                    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True
                ) as child:
                    try:
                        deadline = time.monotonic() + 20
                        while not Path("started").exists() and child.poll() is None and time.monotonic() < deadline:
                            time.sleep(0.01)
                        self.assertTrue(Path("started").exists())
                        if stop != "stdin":
                            # Test a standalone CLI signal, independently of stdin EOF.
                            child.send_signal(getattr(signal, stop))
                            child.wait(timeout=10)
                        stdout, stderr = child.communicate(timeout=10)
                    finally:
                        if child.poll() is None:
                            child.kill()
                    self.assertEqual(child.returncode, 130)
                    self.assertTrue(Path("closed").exists())
                    self.assertIn("ERROR_DATA:", stdout)
                    self.assertNotIn("Unclosed", stderr)
                    self.assertNotIn("Traceback", stderr)


if __name__ == "__main__":
    unittest.main()
