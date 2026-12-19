import tempfile
import unittest
from pathlib import Path
from datetime import datetime
from zoneinfo import ZoneInfo

import market.history as feed

ET = ZoneInfo("America/New_York")


def stamp(day, clock):
    return int(datetime.fromisoformat(day + "T" + clock).replace(tzinfo=ET).timestamp())


def fixture(day="2026-11-27", close="13:00"):
    def t(clock):
        return stamp(day, clock)
    periods = {kind: [[{"start": t(start), "end": t(end)}]] for kind, start, end in
               [("pre", "04:00", "09:30"), ("regular", "09:30", close), ("post", close, "20:00")]}
    times = [t("09:00"), t("09:15"), *range(t("09:30"), t(close), 900), t(close)]
    fields = {k: [v] * len(times) for k, v in dict(open=10, high=12, low=9, close=11, volume=2).items()}
    return {"meta": {"tradingPeriods": periods, "exchangeTimezoneName": "America/New_York"},
            "timestamp": times, "indicators": {"quote": [fields]}}


class History(unittest.TestCase):
    def test_early_close_and_separate_sessions(self):
        page = feed.parse(fixture(), True)
        bars = feed.roll(page, feed.FOUR)
        self.assertEqual(len(bars), 3)
        self.assertEqual(bars[1][-1], 28)
        self.assertEqual(bars[1][1], stamp("2026-11-27", "13:00") * 1000)
        self.assertEqual(bars[2][0], bars[1][1])
        self.assertTrue(page["holes"])
        self.assertEqual(page["rows"][0][1] - page["rows"][0][0], 900)

    def test_dst_and_regular_stub(self):
        for day, utc in [("2026-03-06", 14), ("2026-03-09", 13)]:
            page = feed.parse(fixture(day, "16:00"), True)
            bars = feed.roll(page, feed.FOUR)
            self.assertEqual(bars[1][0] // 3600000 % 24, utc)
            self.assertEqual(bars[2][:2], [stamp(day, c) * 1000 for c in ("13:30", "16:00")])
            self.assertEqual(bars[2][-1], 20)

    def test_unknown_schedule_and_gap(self):
        data = fixture()
        data["meta"].pop("tradingPeriods")
        self.assertFalse(feed.parse(data, True)["rows"])
        data = fixture()
        data["indicators"]["quote"][0]["open"][1] = None
        self.assertEqual(feed.parse(data, True)["rows"][0][1], stamp("2026-11-27", "09:15"))

    def test_calendar(self):
        page = feed.parse(fixture("2026-03-09"), False)
        for ms, start, end in [(feed.DAY, "2026-03-09", "2026-03-10"),
                               (7 * feed.DAY, "2026-03-09", "2026-03-16"),
                               (30 * feed.DAY, "2026-03-01", "2026-04-01")]:
            self.assertEqual(feed.roll(page, ms)[0][:2], [stamp(d, "00:00") * 1000 for d in (start, end)])

    def test_cache_split_and_request_grain(self):
        with tempfile.TemporaryDirectory() as tmp:
            calls = []
            data = fixture()

            def fetch(symbol, grain, period):
                calls.append((grain, period))
                return data

            root = Path(tmp)
            page = feed.refresh(root, "SPY", True, fetch)
            self.assertEqual(calls, [("15m", "60d")])
            self.assertEqual(feed.cached(root, "SPY", True), page)
            data["events"] = {"splits": {"1": {"date": data["timestamp"][0], "splitRatio": "2:1"}}}
            feed.refresh(root, "SPY", False, fetch)
            self.assertFalse(feed.cached(root, "SPY", True))



class Replay(unittest.IsolatedAsyncioTestCase):
    def test_provisional(self):
        from market.provisional import QuoteSummary
        p = feed.parse(fixture(), True)
        q = QuoteSummary()
        bar = feed.roll(p, feed.FOUR)[1]
        stamp = bar[0] // 1000
        for i, price in enumerate([13, 8, 11]):
            self.assertTrue(q.add(p, feed.FOUR, {"price": price, "quoteTime": stamp + i, "dayVolume": 400 - i}))
        self.assertFalse(q.add(p, feed.FOUR, {"price": 1, "quoteTime": stamp + 1}))
        self.assertIsNone(q.join(None, stamp, stamp + 3))
        self.assertEqual(q.join(bar, stamp, stamp + 3)[2:], [10, 13, 8, 11, 28])
        self.assertIsNone(q.join(bar, stamp + 2, stamp + 3))
        self.assertIsNone(q.join(bar, stamp, bar[1] // 1000))
        self.assertFalse(q.add(p, feed.DAY, {"price": 45, "quoteTime": bar[1] // 1000, "marketHours": "regular"}))

    async def test_retune_during_request(self):
        import asyncio
        from unittest.mock import patch
        import equity_feed
        entered = asyncio.Event()
        import threading
        gate = threading.Event()
        loop = asyncio.get_running_loop()
        delivered = asyncio.Event()
        output = []

        def refresh(root, symbol, intra):
            if intra:
                loop.call_soon_threadsafe(entered.set)
                gate.wait(5)
            return feed.parse(fixture(), intra)

        def publish(gen, **payload):
            output.append((gen, payload))
            if "bars" in payload:
                delivered.set()

        with tempfile.TemporaryDirectory() as tmp, patch.object(equity_feed, "refresh", refresh):
            chart = equity_feed.Chart(Path(tmp), "AAPL", publish)
            task = asyncio.create_task(chart.history_loop())
            try:
                chart.select(1, feed.FOUR)
                await asyncio.wait_for(entered.wait(), 5)
                chart.select(2, feed.DAY)
                gate.set()
                await asyncio.wait_for(delivered.wait(), 5)
                self.assertEqual([g for g, msg in output if "bars" in msg], [2])
                await chart.event({"status": "reconnecting", "quote": None})
                await chart.event({"status": "waiting", "quote": None})
                self.assertTrue(chart.changed.is_set())
                await chart.event({"quote": {"price": 42, "quoteTime": 99}})
                await chart.event({"quote": {"price": 43, "quoteTime": 98}})
                self.assertIn("Last 42", chart.quote)
                self.assertEqual(len(chart.requests), 2)
            finally:
                gate.set()
                task.cancel()
                with self.assertRaises(asyncio.CancelledError):
                    await task

    async def test_child_reuses_pipe_and_exits_on_eof(self):
        import asyncio
        import json
        import sys
        program = """
import equity_feed as app
from test_equity_feed import fixture
from market.history import parse
class Offline:
    def __init__(self, emit):
        pass
    async def subscribe(self, symbol, channel):
        pass
    async def close(self):
        pass
app.LiveQuoteSubscription = Offline
app.refresh = lambda root, symbol, intra: parse(fixture(), intra)
app.asyncio.run(app.run("SPY", app.Path(app.sys.argv[1])))
"""
        with tempfile.TemporaryDirectory() as tmp:
            proc = await asyncio.create_subprocess_exec(
                sys.executable, "-B", "-c", program, tmp, stdin=asyncio.subprocess.PIPE,
                stdout=asyncio.subprocess.PIPE, cwd=Path(__file__).parent)
            try:
                for generation, ms in enumerate((feed.DAY, feed.FOUR, 30 * feed.DAY), 1):
                    proc.stdin.write(f"{generation} {ms}\n".encode())
                    await proc.stdin.drain()
                    line = await asyncio.wait_for(proc.stdout.readline(), 10)
                    message = json.loads(line)
                    self.assertEqual(message["generation"], generation)
                    self.assertTrue(message["bars"])
                    self.assertEqual(len(message["bars"][0]), 7)
                    status = json.loads(await asyncio.wait_for(proc.stdout.readline(), 5))
                    self.assertIn("Waiting for first quote", status["status"])
                proc.stdin.close()
                self.assertEqual(await asyncio.wait_for(proc.wait(), 5), 0)
            finally:
                if proc.returncode is None:
                    proc.kill()
                    await proc.wait()

    async def test_failed_refresh_keeps_cached_asof_and_backs_off(self):
        import asyncio
        import equity_feed
        from unittest.mock import patch
        failures = asyncio.Event()
        output = []

        def publish(generation, **payload):
            output.append(payload)
            if "refresh failed" in payload.get("status", ""):
                failures.set()

        with tempfile.TemporaryDirectory() as tmp, patch.object(equity_feed, "refresh", side_effect=TimeoutError):
            root = Path(tmp)
            feed.refresh(root, "AAPL", False, lambda *args: fixture())
            chart = equity_feed.Chart(root, "AAPL", publish)
            chart.select(1, feed.DAY)
            task = asyncio.create_task(chart.history_loop())
            try:
                await asyncio.wait_for(failures.wait(), 5)
                self.assertTrue(output[0]["bars"])
                self.assertIn("Cached", output[-1]["status"])
                self.assertIn("source", output[-1]["status"])
                self.assertEqual(chart.failures, 1)
                self.assertEqual(len(chart.requests), 1)
            finally:
                task.cancel()
                with self.assertRaises(asyncio.CancelledError):
                    await task

    def test_tail_correction_and_split_quarantine(self):
        calls = []
        data = fixture()

        def fetch(symbol, grain, period):
            calls.append(period)
            if len(calls) == 4:
                raise TimeoutError()
            return data

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            feed.refresh(root, "AAPL", False, fetch)
            data["indicators"]["quote"][0]["close"][-1] = 10
            page = feed.refresh(root, "AAPL", False, fetch)
            self.assertEqual(feed.roll(page, 30 * feed.DAY)[-1][5], 10)
            data["events"] = {"splits": {"1": {"date": data["timestamp"][0], "splitRatio": "2:1"}}}
            with self.assertRaises(TimeoutError):
                feed.refresh(root, "AAPL", False, fetch)
            self.assertIsNone(feed.cached(root, "AAPL", False))
            self.assertEqual(calls, ["10y", "1mo", "1mo", "10y"])

    def test_moving_tail_is_not_a_missing_slot(self):
        from unittest.mock import patch
        import equity_feed
        data = fixture()
        times = data["timestamp"]
        periods = data["meta"]["tradingPeriods"]
        periods["pre"][0][0]["start"] = times[0]
        periods["post"][0][0]["end"] = times[-1] + 900
        now = times[-1] + 900
        times.append(now - 45)
        fields = data["indicators"]["quote"][0]
        for series in fields.values():
            series.append(None)
        with patch.object(feed.time, "time", return_value=now):
            page = feed.parse(data, True)
            self.assertFalse(page["holes"])
            self.assertEqual(page["source"], times[-2])
            fields["low"][3] = None
            chart = equity_feed.Chart(None, "SPY", lambda *args, **kwargs: None)
            chart.select(1, feed.FOUR)
            for i in range(4):
                times[-1] += 5
                page = feed.parse(data, True)
                self.assertTrue(page["holes"])
                chart.schedule_correction(page, now)
                self.assertEqual(chart.due, now + 15 if i == 0 else float("inf"))
            chart.display(page, "Cached")
            self.assertIn("volume", chart.history)
            self.assertIn("daily", chart.history)

    def test_sparse_backoff_resets_after_success(self):
        import equity_feed
        chart = equity_feed.Chart(None, "SPY")
        chart.select(1, feed.FOUR)
        now = stamp("2026-11-27", "21:00")
        for delay in (5, 30, 300, 900, 3600):
            chart.schedule_failure(now)
            self.assertEqual(chart.due, now + delay)
            now = chart.due
        chart.schedule_failure(now)
        self.assertEqual(chart.due, float("inf"))
        self.assertGreaterEqual(chart.source_end, now + 3600)
        page = feed.parse(fixture(), True)
        chart.schedule_correction(page, now)
        self.assertEqual(chart.failures, 0)
        chart.schedule_failure(now)
        self.assertEqual(chart.due, now + 5)

    def test_bounded_correction(self):
        import equity_feed
        page = feed.parse(fixture(), True)
        chart = equity_feed.Chart(None, "AAPL")
        chart.select(1, feed.FOUR)
        now = page["rows"][-1][1] + 1
        chart.schedule_correction(page, now)
        self.assertEqual(chart.due, now + 15)
        chart.due = float("inf")
        chart.schedule_correction(page, now + 15)
        self.assertEqual(chart.due, float("inf"))
        chart.select(2, feed.DAY)
        page["holes"] = False
        chart.schedule_correction(page, stamp("2026-11-27", "12:59"))
        self.assertEqual(chart.due, stamp("2026-11-27", "13:00") + 3)

    async def test_socket_renewal_and_teardown(self):
        import asyncio
        from market.live_quote import LiveQuoteSubscription
        opened = asyncio.Event()
        closed = asyncio.Event()
        sends = []

        class Socket:
            async def __aenter__(self):
                return self

            async def __aexit__(self, *args):
                closed.set()

            async def send(self, message):
                sends.append(message)
                opened.set()

            async def recv(self):
                await asyncio.Future()

        async def emit(event):
            pass

        live = LiveQuoteSubscription(emit, connector=lambda *args, **kwargs: Socket())
        await live.subscribe("AAPL", "chart")
        await asyncio.wait_for(opened.wait(), 5)
        await live.subscribe("AAPL", "chart")
        await live.close()
        self.assertTrue(closed.is_set())
        self.assertEqual(len(sends), 1)


if __name__ == "__main__":
    unittest.main()
