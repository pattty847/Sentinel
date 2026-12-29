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


FULL = [("pre", "04:00", "09:30"), ("regular", "09:30", "16:00"), ("post", "16:00", "20:00")]
EARLY = [("pre", "04:00", "09:30"), ("regular", "09:30", "13:00"), ("post", "13:00", "17:00")]


def four_hour(sessions, rows, day="2026-12-21"):
    """Parse and roll synthetic (clock, open, high, low, close, volume) rows. Bar times are ET clocks."""
    periods = {kind: [[{"start": stamp(day, start), "end": stamp(day, end)}]] for kind, start, end in sessions}
    clocks, *fields = zip(*rows)
    quote = dict(zip(("open", "high", "low", "close", "volume"), fields))
    page = feed.parse({"meta": {"tradingPeriods": periods, "exchangeTimezoneName": ET.key},
                       "timestamp": [stamp(day, clock) for clock in clocks],
                       "indicators": {"quote": [quote]}}, True)
    return [tuple(datetime.fromtimestamp(t // 1000, ET).strftime("%H:%M") for t in bar[:2]) + tuple(bar[2:])
            for bar in feed.roll(page, feed.FOUR)]


class FourHour(unittest.TestCase):
    # Each volume is a different power of two, so a total names the rows in a bar.
    def test_full_day_groups_through_open_noon_and_close(self):
        self.assertEqual(four_hour(FULL, [
            ("04:00", 100, 101, 99, 100, 1), ("07:45", 101, 103, 98, 102, 2),
            ("08:00", 102, 104, 101, 103, 4), ("09:15", 103, 110, 102, 109, 8),
            ("09:30", 109, 111, 95, 96, 16), ("11:45", 96, 99, 94, 97, 32),
            ("12:00", 98, 120, 96, 119, 64), ("15:45", 119, 121, 90, 91, 128),
            ("16:00", 92, 93, 88, 89, 256), ("19:45", 89, 94, 87, 93, 512),
        ]), [("04:00", "08:00", 100, 103, 98, 102, 3), ("08:00", "12:00", 102, 111, 94, 97, 60),
             ("12:00", "16:00", 98, 121, 90, 91, 192), ("16:00", "20:00", 92, 94, 87, 93, 768)])

    def test_sparse_rows_keep_the_schedule_anchor_and_leave_gaps(self):
        self.assertEqual(four_hour(FULL, [
            ("05:15", 100, 101, 99, 100, 1), ("09:15", 103, 110, 102, 109, 2),
            ("09:30", 109, 111, 95, 96, 4), ("17:30", 92, 93, 88, 89, 8),
        ]), [("04:00", "08:00", 100, 101, 99, 100, 1), ("08:00", "12:00", 103, 111, 95, 96, 6),
             ("16:00", "20:00", 92, 93, 88, 89, 8)])

    def test_empty_premarket_opens_the_eight_o_clock_bar_at_the_regular_open(self):
        self.assertEqual(four_hour(FULL, [("09:30", 109, 111, 95, 96, 1), ("12:00", 98, 120, 97, 119, 2)]),
                         [("08:00", "12:00", 109, 111, 95, 96, 1), ("12:00", "16:00", 98, 120, 97, 119, 2)])

    def test_early_close_groups_through_the_close_and_clips_at_post_end(self):
        self.assertEqual(four_hour(EARLY, [
            ("09:15", 103, 110, 102, 109, 1), ("09:30", 109, 111, 95, 96, 2),
            ("12:45", 98, 120, 97, 119, 4), ("13:00", 119, 125, 118, 124, 8),
            ("15:45", 124, 126, 93, 94, 16), ("16:00", 95, 96, 91, 92, 32),
        ], "2026-11-27"), [("08:00", "12:00", 103, 111, 95, 96, 3), ("12:00", "16:00", 98, 126, 93, 94, 28),
                           ("16:00", "17:00", 95, 96, 91, 92, 32)])

    def test_schedule_break_starts_a_new_anchor(self):
        self.assertEqual(four_hour(
            [("pre", "04:00", "09:00"), ("regular", "09:30", "16:00"), ("post", "16:00", "18:00")],
            [("08:45", 100, 101, 99, 100, 1), ("09:30", 109, 111, 95, 96, 2), ("13:15", 96, 99, 94, 97, 4),
             ("13:30", 98, 120, 96, 119, 8), ("17:15", 119, 121, 90, 91, 16), ("17:30", 92, 93, 88, 89, 32)],
        ), [("08:00", "09:00", 100, 101, 99, 100, 1), ("09:30", "13:30", 109, 111, 94, 97, 6),
            ("13:30", "17:30", 98, 121, 90, 91, 24), ("17:30", "18:00", 92, 93, 88, 89, 32)])

    def test_regular_only_schedule_starts_at_the_open(self):
        self.assertEqual(four_hour([("regular", "09:30", "13:00")],
                                   [("09:30", 109, 111, 95, 96, 1), ("12:45", 98, 120, 97, 119, 2)]),
                         [("09:30", "13:00", 109, 120, 95, 119, 3)])

    def test_days_never_join(self):
        midnight = stamp("2026-12-22", "00:00")
        page = {"periods": {"2026-12-21": [[midnight - 7200, midnight, "post"]],
                            "2026-12-22": [[midnight, midnight + 7200, "pre"]]}}
        self.assertEqual(feed.bounds(page, midnight - 900, feed.FOUR), (midnight - 7200, midnight))
        self.assertEqual(feed.bounds(page, midnight, feed.FOUR), (midnight, midnight + 7200))


class History(unittest.TestCase):
    def test_early_close_keeps_source_rows(self):
        page = feed.parse(fixture(), True)
        bars = feed.roll(page, feed.FOUR)
        self.assertEqual([bar[-1] for bar in bars], [24, 10])
        self.assertFalse(page["holes"])
        self.assertEqual(len(page["rows"]), 17)
        self.assertEqual(page["rows"][0][1] - page["rows"][0][0], 900)

    def test_dst_keeps_new_york_clock(self):
        for day, utc in [("2026-03-06", 13), ("2026-03-09", 12), ("2026-10-30", 12), ("2026-11-02", 13)]:
            page = feed.parse(fixture(day, "16:00"), True)
            bars = feed.roll(page, feed.FOUR)
            self.assertEqual(bars[0][0] // 3600000 % 24, utc)
            self.assertEqual([bar[:2] for bar in bars], [[stamp(day, c) * 1000 for c in pair] for pair in
                             (("08:00", "12:00"), ("12:00", "16:00"), ("16:00", "20:00"))])
            self.assertEqual([bar[-1] for bar in bars], [24, 32, 2])

    def test_unknown_schedule_and_gap(self):
        data = fixture()
        data["meta"].pop("tradingPeriods")
        self.assertFalse(feed.parse(data, True)["rows"])
        self.assertTrue(feed.parse(data, True)["holes"])
        data = fixture()
        data["indicators"]["quote"][0]["open"][1] = None
        self.assertTrue(feed.parse(data, True)["holes"])
        self.assertEqual(feed.parse(data, True)["rows"][0][1], stamp("2026-11-27", "09:15"))

    def test_resident_calendar_preserves_first_and_last(self):
        data = fixture()
        first = stamp("1970-01-02", "09:30")
        data["timestamp"] = [first + i * 86400 for i in range(20001)]
        for key, series in data["indicators"]["quote"][0].items():
            data["indicators"]["quote"][0][key] = [series[0]] * 20001
        page = feed.parse(data, False)
        self.assertEqual(len(feed.roll(page, feed.DAY)), 20001)
        for ms in (feed.DAY, feed.DAY * 7, feed.DAY * 30):
            bars = feed.roll(page, ms)
            self.assertGreater(bars[0][0], 0)
            self.assertLessEqual(bars[0][0], first * 1000)
            self.assertGreater(bars[-1][1], data["timestamp"][-1] * 1000)
            self.assertEqual(sum(b[-1] for b in bars), 40002)
        data["timestamp"] *= 3
        with self.assertRaises(ValueError):
            feed.parse(data, False)

    def test_legacy_upgrade_preserves_offline_and_refreshes_overlap(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            old = feed.parse(fixture(), False)
            old["request"] = ["1d", "10y", old["asof"]]
            feed.write_json_atomic(feed.path(root, "IBM", False), old)
            calls = []

            def fetch(symbol, grain, period):
                calls.append(period)
                if len(calls) == 1:
                    raise TimeoutError()
                data = fixture()
                if len(calls) == 2:
                    data["timestamp"][0] = stamp("1970-01-02", "09:30")
                return data

            with self.assertRaises(TimeoutError):
                feed.refresh(root, "IBM", False, fetch)
            self.assertEqual(feed.cached(root, "IBM", False), old)
            full = feed.refresh(root, "IBM", False, fetch)
            for _ in range(2):
                recent = feed.refresh(root, "IBM", False, fetch)
                self.assertEqual(recent["rows"][0], full["rows"][0])
            self.assertEqual(calls, ["since-1970", "since-1970", "1mo", "1mo"])

    def test_explicit_dates_and_wrong_granularity(self):
        import io
        import json
        from unittest.mock import patch
        from urllib.parse import parse_qs, urlsplit
        data = fixture()
        data["meta"].update(symbol="IBM", dataGranularity="1mo")
        raw = json.dumps({"chart": {"result": [data]}}).encode()
        with patch.object(feed, "urlopen", return_value=io.BytesIO(raw)) as request:
            with self.assertRaises(ValueError):
                feed.fetch_chart("IBM", "1d", "since-1970")
            params = parse_qs(urlsplit(request.call_args.args[0].full_url).query)
            self.assertEqual(params["period1"], ["0"])
            self.assertIn("period2", params)
            self.assertNotIn("range", params)
            self.assertEqual(params["interval"], ["1d"])

    def test_short_full_response_does_not_replace_resident_cache(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            data = fixture()
            data["timestamp"][0] = stamp("1970-01-02", "09:30")
            old = feed.refresh(root, "IBM", False, lambda *args: data)
            with self.assertRaises(ValueError):
                feed.refresh(root, "IBM", False, lambda *args: fixture(), force_full=True)
            self.assertEqual(feed.cached(root, "IBM", False), old)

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
        bar, following = feed.roll(p, feed.FOUR)
        # Premarket and regular quotes share the bar that holds the open.
        opening = stamp("2026-11-27", "09:30")
        for i, price in enumerate([13, 8, 11]):
            self.assertTrue(q.add(p, feed.FOUR, {"price": price, "quoteTime": opening - 1 + i, "dayVolume": 400 - i}))
        self.assertFalse(q.add(p, feed.FOUR, {"price": 1, "quoteTime": opening}))
        self.assertIsNone(q.join(None, opening - 1, opening + 2))
        self.assertEqual(q.join(bar, opening - 1, opening + 2), [*bar[:2], 10, 13, 8, 11, 24])
        self.assertIsNone(q.join(following, opening - 1, opening + 2))
        self.assertIsNone(q.join(bar, opening + 1, opening + 2))
        noon = stamp("2026-11-27", "12:00")
        self.assertEqual(bar[1], noon * 1000)
        self.assertIsNone(q.join(bar, opening, noon))
        # Noon starts a new bar. The 13:00 early close does not.
        close = stamp("2026-11-27", "13:00")
        for quote_time, price in [(noon, 14), (close - 1, 7), (close, 10)]:
            self.assertTrue(q.add(p, feed.FOUR, {"price": price, "quoteTime": quote_time}))
        self.assertIsNone(q.join(bar, noon, close + 1))
        self.assertEqual(q.join(following, noon, close + 1), [*following[:2], 10, 14, 7, 10, 10])

    def test_daily_provisional_rejects_extended_quotes(self):
        from market.provisional import QuoteSummary
        p = feed.parse(fixture(), True)
        q = QuoteSummary()
        opening, close = (stamp("2026-11-27", clock) for clock in ("09:30", "13:00"))
        for quote_time, accepted in [(opening - 1, False), (opening, True), (close, False), (close - 1, True)]:
            quote = {"price": 45, "quoteTime": quote_time, "marketHours": "regular"}
            self.assertEqual(q.add(p, feed.DAY, quote), accepted)

    async def test_calendar_switches_reuse_daily_until_refresh(self):
        import asyncio
        import equity_feed
        from unittest.mock import patch
        output = asyncio.Queue()
        page = feed.parse(fixture(), False)

        def publish(gen, **message):
            if "bars" in message:
                output.put_nowait(gen)

        with tempfile.TemporaryDirectory() as tmp, patch.object(equity_feed, "refresh", return_value=page) as fetch:
            chart = equity_feed.Chart(Path(tmp), "IBM", publish)
            task = asyncio.create_task(chart.history_loop())
            try:
                for gen, ms in enumerate((feed.DAY, 7 * feed.DAY, 30 * feed.DAY, 30 * feed.DAY), 1):
                    chart.select(gen, ms)
                    self.assertEqual(await asyncio.wait_for(output.get(), 3), gen)
                    self.assertEqual(fetch.call_count, 1 if gen < 4 else 2)
            finally:
                task.cancel()
                with self.assertRaises(asyncio.CancelledError):
                    await task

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
            legacy = feed.parse(fixture(), False)
            legacy["request"] = ["1d", "10y", legacy["asof"]]
            feed.write_json_atomic(feed.path(root, "AAPL", False), legacy)
            chart = equity_feed.Chart(root, "AAPL", publish)
            chart.select(1, feed.DAY)
            task = asyncio.create_task(chart.history_loop())
            try:
                await asyncio.wait_for(failures.wait(), 5)
                self.assertTrue(output[0]["bars"])
                self.assertIn("limited history", output[-1]["status"])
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
            self.assertEqual(calls, ["since-1970", "1mo", "1mo", "since-1970"])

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
            self.assertIn("close", chart.history)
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

    def test_only_new_regular_gaps_retry(self):
        import equity_feed
        from unittest.mock import patch
        chart = equity_feed.Chart(None, "AAPL")
        chart.select(1, feed.FOUR)
        now = stamp("2026-11-27", "21:00")
        with patch.object(feed.time, "time", return_value=now):
            for skipped, retry in [((), False), ((3, 5), True), ((5,), False),
                                   ((5, 7), True), ((5, 7), False), ((), False)]:
                data = fixture()
                for index in reversed(skipped):
                    data["timestamp"].pop(index)
                    for series in data["indicators"]["quote"][0].values():
                        series.pop(index)
                page = feed.parse(data, True)
                self.assertEqual(page["holes"], bool(skipped))
                self.assertEqual(len(page["rows"]), len(data["timestamp"]))
                chart.schedule_correction(page, now)
                self.assertEqual(chart.due, now + 15 if retry else float("inf"))

    def test_friday_close_corrections_without_quotes(self):
        import equity_feed
        from unittest.mock import patch
        for day, end in [("2026-11-27", "13:00"), ("2026-12-18", "16:00")]:
            close = stamp(day, end)
            post = stamp(day, "20:00")
            for ms in (feed.DAY, 7 * feed.DAY, 30 * feed.DAY):
                output = []
                chart = equity_feed.Chart(None, "SPY", lambda gen, **msg: output.append(msg))
                chart.select(1, ms)
                data = fixture(day, end)
                friday = stamp(day, "09:30")
                data["timestamp"] = [friday - 2 * 86400, friday]
                fields = data["indicators"]["quote"][0]
                for key in fields:
                    fields[key] = fields[key][:2]
                for now, due in [(close - 60, close + 3), (close + 3, close + 900),
                                 (close + 900, post), (post, float("inf"))]:
                    if now >= close + 114:
                        fields["close"][-1], fields["volume"][-1] = 12, 42
                        # The provider may already have rolled its current schedule.
                        data["meta"]["tradingPeriods"] = {}
                    with patch.object(feed.time, "time", return_value=now):
                        page = feed.parse(data, False)
                        chart.display(page, "Regular")
                        chart.schedule_correction(page, now)
                    self.assertEqual(chart.due, due)
                    prior = 0 if ms == feed.DAY else 2
                    self.assertEqual(output[-2]["bars"][-1][-2:],
                                     [12, prior + 42] if now >= close + 114 else [11, prior + 2])
                self.assertIn("snapshot", chart.history)

    def test_backoff_does_not_skip_known_close(self):
        import equity_feed
        chart = equity_feed.Chart(None, "SPY")
        chart.select(1, feed.DAY)
        close = stamp("2026-11-27", "13:00")
        chart.schedule_correction(feed.parse(fixture(), False), close - 60)
        chart.schedule_failure(close - 1)
        self.assertEqual(chart.due, close + 3)
        chart.schedule_failure(close + 3)
        self.assertEqual(chart.due, close + 33)

    def test_no_post_deadline_without_vendor_hours(self):
        import equity_feed
        chart = equity_feed.Chart(None, "SPY")
        chart.select(1, feed.DAY)
        data = fixture()
        del data["meta"]["tradingPeriods"]["post"]
        page = feed.parse(data, False)
        close = stamp("2026-11-27", "13:00")
        chart.schedule_correction(page, close + 1)
        self.assertEqual(chart.due, close + 3)
        chart.schedule_correction(page, close + 900)
        self.assertEqual(chart.due, float("inf"))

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
