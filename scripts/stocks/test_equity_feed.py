import asyncio
from concurrent.futures import ThreadPoolExecutor
from contextlib import redirect_stderr
import io
import json
import tempfile
import threading
import unittest
from pathlib import Path
from datetime import datetime
from unittest.mock import patch
from urllib.parse import parse_qs, urlsplit
from zoneinfo import ZoneInfo

import equity_feed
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


def shaded(days):
    """Sessions of synthetic {day: hours} as (kind, start, end). Times are New York days and clocks."""
    def clock(ms):
        return datetime.fromtimestamp(ms / 1000, ET).strftime("%d %H:%M")

    page = {"periods": {day: [[stamp(day, a), stamp(day, b), kind] for kind, a, b in hours]
                        for day, hours in days.items()}}
    return [(kind, clock(start), clock(end)) for start, end, kind in feed.sessions(page)]


def own(day, close="16:00", end="20:00"):
    return [("pre", f"{day} 04:00", f"{day} 09:30"), ("post", f"{day} {close}", f"{day} {end}")]


class Sessions(unittest.TestCase):
    REGULAR = [("regular", "09:30", "16:00")]

    def test_overnight_joins_only_consecutive_dates_at_their_announced_edges(self):
        self.assertEqual(shaded({"2026-12-21": FULL, "2026-12-22": FULL}),
                         [*own(21), ("overnight", "21 20:00", "22 04:00"), *own(22)])

    def test_early_close_moves_both_edges_with_it(self):
        self.assertEqual(shaded({"2026-12-21": EARLY, "2026-12-22": FULL}),
                         [*own(21, "13:00", "17:00"), ("overnight", "21 17:00", "22 04:00"), *own(22)])

    def test_weekend_and_holiday_stay_unmarked(self):
        self.assertEqual(shaded({"2026-12-18": FULL, "2026-12-21": FULL}), [*own(18), *own(21)])
        self.assertEqual(shaded({"2026-12-24": EARLY, "2026-12-28": FULL}), [*own(24, "13:00", "17:00"), *own(28)])

    def test_unknown_edge_leaves_the_night_unmarked(self):
        self.assertEqual(shaded({"2026-12-21": self.REGULAR, "2026-12-22": self.REGULAR}), [])
        self.assertEqual(shaded({"2026-12-21": FULL[:2], "2026-12-22": FULL}), [own(21)[0], *own(22)])
        self.assertEqual(shaded({"2026-12-21": FULL, "2026-12-22": FULL[1:]}), [*own(21), own(22)[1]])
        self.assertEqual(feed.sessions({"periods": {}}), [])

    def test_break_inside_a_day_is_not_a_session(self):
        hours = [("pre", "04:00", "09:00"), ("regular", "09:30", "16:00"), ("post", "16:30", "20:00")]
        self.assertEqual(shaded({"2026-12-21": hours}),
                         [("pre", "21 04:00", "21 09:00"), ("post", "21 16:30", "21 20:00")])

    def test_overnight_keeps_the_exchange_clock_across_a_time_change(self):
        # Synthetic dates: no exchange trades on this weekend.
        for days, elapsed in ((("2026-03-07", "2026-03-08"), 7), (("2026-10-31", "2026-11-01"), 9)):
            page = {"periods": {day: [[stamp(day, a), stamp(day, b), kind] for kind, a, b in FULL] for day in days}}
            night, = [span for span in feed.sessions(page) if span[2] == "overnight"]
            self.assertEqual(night[1] - night[0], elapsed * 3600000)

    def test_malformed_day_marks_nothing_and_bounds_no_night(self):
        def at(clock, day="2026-12-22"):
            return stamp(day, clock)

        regular = [at("09:30"), at("16:00"), "regular"]
        for name, bad in {
            "overlap": [[at("04:00"), at("10:00"), "pre"], regular],
            "reversed": [[at("09:30"), at("04:00"), "pre"], regular],
            "empty": [[at("04:00"), at("04:00"), "pre"], regular],
            "missing time": [[None, at("09:30"), "pre"], regular],
            "text time": [[str(at("04:00")), at("09:30"), "pre"]],
            "fractional time": [[at("04:00") + .5, at("09:30"), "pre"]],
            "unknown kind": [[at("04:00"), at("09:30"), "lunch"], regular],
            "wrong order": [[at("04:00"), at("09:30"), "post"], regular],
            "past midnight": [regular, [at("16:00"), at("02:00", "2026-12-23"), "post"]],
            "another date": [[at("04:00", "2026-12-23"), at("09:30", "2026-12-23"), "pre"]],
            "short row": [[at("04:00"), at("09:30")]],
            "no list": None,
        }.items():
            with self.subTest(name):
                full = {day: [[stamp(day, a), stamp(day, b), kind] for kind, a, b in FULL]
                        for day in ("2026-12-21", "2026-12-23")}
                good = [span for day in full for span in feed.sessions({"periods": {day: full[day]}})]
                self.assertEqual(len(good), 4)
                self.assertEqual(feed.sessions({"periods": full | {"2026-12-22": bad}}), good)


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
                for generation, ms in enumerate((feed.DAY, feed.FOUR, feed.FIFTEEN, 30 * feed.DAY), 1):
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


class Yahoo:
    """Synthetic wire for four sessions, the last an early close. A bar's prices come from its time."""
    DAYS = {"2026-12-21": "16:00", "2026-12-22": "16:00", "2026-12-23": "16:00", "2026-12-24": "13:00"}

    def __init__(self, day, clock):
        self.now = stamp(day, clock)
        self.calls = []
        self.closes, self.splits = {}, {}
        self.scale = 1
        self.keep = lambda t: True
        self.current = None  # Overrides the day that currentTradingPeriod announces.
        self.during = lambda: None
        self.fail = False

    def hours(self, day):
        close = self.DAYS[day]
        end = "17:00" if close == "13:00" else "20:00"
        return [(kind, stamp(day, a), stamp(day, b)) for kind, a, b in
                (("pre", "04:00", "09:30"), ("regular", "09:30", close), ("post", close, end))]

    def row(self, t):
        base = (100 + t // 900 % 50) * self.scale
        return [base, base + 2, base - 2, self.closes.get(t, base + 1), 10]

    def __call__(self, request, timeout):
        query = {k: v[0] for k, v in parse_qs(urlsplit(request.full_url).query).items()}
        self.calls.append(query)
        sent = self.now
        self.during()
        if self.fail:
            raise TimeoutError
        start = int(query.get("period1", 0))
        today = datetime.fromtimestamp(sent, ET).date().isoformat()
        days = [day for day in self.DAYS if day <= today and self.hours(day)[-1][2] > start]
        if query["interval"] == "15m":
            times = [t for day in days for _, a, b in self.hours(day) for t in range(a, b, 900)]
        else:
            times = [self.hours(day)[1][1] for day in days]
        times = [t for t in times if start <= t <= sent and self.keep(t)]
        fields = dict(zip(("open", "high", "low", "close", "volume"), zip(*map(self.row, times)))) or dict.fromkeys(
            ("open", "high", "low", "close", "volume"), [])
        meta = {"symbol": "IBM", "dataGranularity": query["interval"], "exchangeTimezoneName": ET.key,
                "currentTradingPeriod": {kind: {"start": a, "end": b}
                                         for kind, a, b in self.hours(self.current or today)}}
        if query["interval"] == "15m":
            meta["tradingPeriods"] = {kind: [[{"start": a, "end": b}] for day in days
                                             for k, a, b in self.hours(day) if k == kind]
                                      for kind in ("pre", "regular", "post")}
        data = {"meta": meta, "timestamp": times, "indicators": {"quote": [fields]}}
        if self.splits:
            data["events"] = {"splits": {k: v for k, v in self.splits.items() if v["date"] >= start}}
        return io.BytesIO(json.dumps({"chart": {"result": [data]}}).encode())


class Visit:
    """One child process's chart. Leaving ends it. The stored files stay."""

    def __init__(self, test):
        self.test, self.yahoo, self.output = test, test.yahoo, []
        self.chart = equity_feed.Chart(test.root, "IBM", lambda gen, **message: self.output.append((gen, message)))

    async def __aenter__(self):
        self.task = asyncio.create_task(self.chart.history_loop())
        return self

    async def __aexit__(self, *error):
        self.task.cancel()
        with self.test.assertRaises(asyncio.CancelledError):
            await self.task

    async def settle(self):
        """The test's single worker thread runs in order, so an empty job follows any pending request."""
        quiet = 0
        while quiet < 3:
            before = len(self.output), len(self.yahoo.calls)
            await asyncio.to_thread(int)
            for _ in range(20):
                await asyncio.sleep(0)
            quiet = quiet + 1 if before == (len(self.output), len(self.yahoo.calls)) else 0

    async def until(self, done):
        async with asyncio.timeout(10):
            while not done():
                await asyncio.sleep(.002)

    async def requests(self, action):
        before = len(self.yahoo.calls)
        await action
        await self.settle()
        return len(self.yahoo.calls) - before

    async def _select(self, ms):
        self.chart.select(self.chart.generation + 1, ms)

    async def select(self, *intervals):
        """HTTP requests for each selection in turn."""
        return [await self.requests(self._select(ms)) for ms in intervals]

    async def wait(self, seconds):
        async def advance():
            self.yahoo.now += seconds
            self.chart.changed.set()  # Deadlines are real timers. Wake the loop at the new time.
        return await self.requests(advance())

    async def quote(self, price=123.45, ago=0):
        return await self.requests(self.chart.event({"quote": {"price": price, "quoteTime": self.yahoo.now - ago}}))

    @property
    def bars(self):
        """What the GUI shows: it drops replies for any older generation."""
        return next((m["bars"] for gen, m in reversed(self.output) if gen == self.chart.generation and "bars" in m), None)

    @property
    def sessions(self):
        """The hours sent with the bars on screen. None when that message carried none."""
        return next((m.get("sessions") for gen, m in reversed(self.output)
                     if gen == self.chart.generation and "bars" in m), None)

    @property
    def status(self):
        return next(m["status"] for gen, m in reversed(self.output) if gen == self.chart.generation and "status" in m)


class StoredSources(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self):
        asyncio.get_running_loop().set_default_executor(ThreadPoolExecutor(1))
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.yahoo = Yahoo("2026-12-23", "11:07")
        self.enterContext(patch.object(feed, "urlopen", lambda *args, **kw: self.yahoo(*args, **kw)))
        self.enterContext(patch.object(feed.time, "time", lambda: self.yahoo.now))
        self.enterContext(redirect_stderr(io.StringIO()))

    def stored(self, intraday=True):
        return feed.cached(self.root, "IBM", intraday)

    def cold(self):
        """What a first visit would store now."""
        with tempfile.TemporaryDirectory() as empty:
            calls = len(self.yahoo.calls)
            page = feed.refresh(Path(empty), "IBM", True)
            del self.yahoo.calls[calls:]
            return page

    async def test_coalesced_switch_back_publishes_for_the_new_generation_without_a_retry(self):
        async with Visit(self) as visit:
            for ms in (feed.FIFTEEN, feed.DAY):
                self.assertEqual(await visit.select(ms), [1])
                bars = visit.bars
                requests = len(self.yahoo.calls)
                # The GUI has already switched away and back. Only its last
                # pending selection reached the child, so one id was skipped.
                visit.chart.select(visit.chart.generation + 2, ms)
                await visit.settle()
                self.assertEqual(visit.bars, bars)
                self.assertEqual(len(self.yahoo.calls), requests)
                self.assertEqual(await visit.select(ms), [1])  # explicit retry

    async def test_switches_and_a_quick_return_reuse_both_sources(self):
        async with Visit(self) as visit:
            self.assertEqual(await visit.select(feed.FIFTEEN), [1])
            native = visit.bars
            self.assertEqual(native, [[t * 1000, (t + 900) * 1000, *self.yahoo.row(t)]
                                      for t, *_ in self.stored()["rows"]])
            self.assertEqual(await visit.select(feed.FOUR, feed.FIFTEEN), [0, 0])
            self.assertEqual(visit.bars, native)
            self.assertEqual(await visit.select(feed.DAY, 7 * feed.DAY, 30 * feed.DAY), [1, 0, 0])
            self.assertEqual(await visit.select(feed.FOUR, feed.DAY, feed.FIFTEEN), [0, 0, 0])
        self.yahoo.now += 15
        async with Visit(self) as visit:
            self.assertEqual(await visit.select(feed.FOUR, feed.DAY, feed.FIFTEEN, feed.DAY * 7), [0, 0, 0, 0])
            self.assertIn("checked 2026-12-23 16:07 UTC", visit.status)
            self.assertNotIn("Cached", visit.status)
            # Selecting the same view again is a retry, however recent the page is.
            self.assertEqual(await visit.select(feed.DAY * 7), [1])
        self.assertEqual([call.get("range") for call in self.yahoo.calls], ["60d", None, "1mo"])

    async def test_quarter_hour_brings_the_correction_and_the_next_bar(self):
        self.yahoo.now = stamp("2026-12-23", "11:59") + 56
        async with Visit(self) as visit:
            await visit.select(feed.FIFTEEN)
        before = self.stored()
        last = before["rows"][-1]
        self.assertEqual(last[0], stamp("2026-12-23", "11:45"))
        self.yahoo.closes[last[0]] = last[5] - 2.5
        self.yahoo.now += 10
        async with Visit(self) as visit:
            self.assertEqual(await visit.select(feed.FIFTEEN, feed.FOUR), [1, 0])
            self.assertEqual([bar[5] for bar in visit.bars[-2:]], [last[5] - 2.5, self.yahoo.row(last[0] + 900)[3]])
            # The open bar's own end is the next request.
            self.assertEqual(await visit.wait(14 * 60), 0)
            self.assertEqual(await visit.wait(60), 1)
        self.assertEqual(self.yahoo.calls[1]["period1"], str(stamp("2026-12-23", "00:00")))
        self.assertNotIn("range", self.yahoo.calls[1])
        after = self.stored()
        self.assertEqual(after["rows"][:len(before["rows"]) - 1], before["rows"][:-1])
        self.assertEqual(after["rows"], self.cold()["rows"])

    async def test_partial_refresh_on_a_later_day_matches_a_first_visit(self):
        async with Visit(self) as visit:
            await visit.select(feed.FOUR)
            first = visit.bars[0]
        for clock in ("09:46", "12:20", "16:50"):
            self.yahoo.now = stamp("2026-12-24", clock)
            async with Visit(self) as visit:
                self.assertEqual(await visit.select(feed.FOUR), [1])
                self.assertEqual(visit.bars[0], first)
                self.assertEqual([datetime.fromtimestamp(bar[0] // 1000, ET).hour for bar in visit.bars[:9]],
                                 [4, 8, 12, 16, 4, 8, 12, 16, 4])
                cold = self.cold()
                self.assertEqual(visit.bars, feed.roll(cold, feed.FOUR))
                stored = self.stored()
                self.assertEqual([stored[k] for k in ("rows", "missing", "holes")],
                                 [cold[k] for k in ("rows", "missing", "holes")])
                self.assertEqual({d: sorted(p) for d, p in stored["periods"].items()},
                                 {d: sorted(p) for d, p in cold["periods"].items()})
        self.assertEqual([call.get("range") for call in self.yahoo.calls], ["60d", None, None, None])

    def test_window_keeps_the_newest_session_days(self):
        with patch.object(feed, "SESSION_DAYS", 2):
            feed.refresh(self.root, "IBM", True)
            self.yahoo.now = stamp("2026-12-24", "09:46")
            page = feed.refresh(self.root, "IBM", True)
        self.assertEqual(sorted(page["periods"]), ["2026-12-23", "2026-12-24"])
        self.assertEqual(page["rows"][0][0], stamp("2026-12-23", "04:00"))
        # Yahoo refuses a start older than 60 days, so an old cache needs the whole window.
        self.yahoo.now += feed.REACH
        with patch.dict(Yahoo.DAYS, {datetime.fromtimestamp(self.yahoo.now, ET).date().isoformat(): "16:00"}):
            feed.refresh(self.root, "IBM", True)
        self.assertEqual(self.yahoo.calls[-1]["range"], "60d")

    def test_incomplete_reply_never_joins_or_counts_as_checked(self):
        before = feed.refresh(self.root, "IBM", True)
        last = before["rows"][-1][0]
        self.yahoo.now = stamp("2026-12-24", "09:46")
        for keep in (lambda t: False, lambda t: t < last, lambda t: t > last):
            self.yahoo.keep = keep
            with self.assertRaises(ValueError):
                feed.refresh(self.root, "IBM", True)
            self.assertEqual(self.stored(), before)
        # A partial reply that misses the stored bars falls back to the whole window once.
        self.assertEqual([call.get("range") for call in self.yahoo.calls], ["60d", None, None, None, "60d"])
        self.yahoo.keep = lambda t: t != last
        page = feed.refresh(self.root, "IBM", True)
        self.assertEqual([row for row in page["rows"] if row[0] <= last], before["rows"])

    def test_new_price_basis_replaces_both_sources(self):
        split = stamp("2026-12-24", "09:30")
        for announced in (True, False):
            with self.subTest(announced=announced):
                self.yahoo = Yahoo("2026-12-23", "11:07")
                feed.path(self.root, "IBM", True).unlink(missing_ok=True)
                for intraday in (True, False):
                    feed.refresh(self.root, "IBM", intraday)
                self.yahoo.now, self.yahoo.scale = split + 960, .5
                if announced:
                    self.yahoo.splits = {str(split): {"date": split, "splitRatio": "2:1"}}
                page = feed.refresh(self.root, "IBM", True)
                self.assertEqual([row[2:] for row in page["rows"]], [self.yahoo.row(row[0]) for row in page["rows"]])
                self.assertEqual(page["rows"][0][0], stamp("2026-12-21", "04:00"))
                self.assertEqual([call.get("range") for call in self.yahoo.calls[2:]], [None, "60d"])
                self.assertEqual(bool(self.stored(False)), not announced)

    async def test_split_seen_in_one_view_retires_the_other(self):
        async with Visit(self) as visit:
            await visit.select(feed.FIFTEEN, feed.DAY)
            self.yahoo.scale = .5
            at = stamp("2026-12-23", "09:30")
            self.yahoo.splits = {str(at): {"date": at, "splitRatio": "2:1"}}
            await visit.select(feed.DAY)
            self.assertEqual(await visit.select(feed.FIFTEEN), [1])
            self.assertEqual([bar[2:] for bar in visit.bars], [self.yahoo.row(bar[0] // 1000) for bar in visit.bars])

    async def test_a_gap_earns_one_recheck_across_visits(self):
        hole = stamp("2026-12-21", "10:00")
        self.yahoo.keep = lambda t: t != hole
        async with Visit(self) as visit:
            self.assertEqual(await visit.select(feed.FIFTEEN), [1])
            self.assertEqual(await visit.select(feed.DAY, feed.FOUR), [1, 0])
        self.yahoo.now += 20
        async with Visit(self) as visit:
            self.assertEqual(await visit.select(feed.FIFTEEN), [0])
            self.assertIn("gaps", visit.status)
            self.assertEqual(await visit.wait(15), 1)
            self.assertEqual(self.yahoo.calls[-1]["period1"], str(stamp("2026-12-21", "00:00")))
            self.assertEqual(await visit.wait(60), 0)
        self.assertEqual(self.stored()["missing"], [hole])
        self.yahoo.now += 900
        async with Visit(self) as visit:
            self.assertEqual(await visit.select(feed.FIFTEEN), [1])
            self.assertEqual(self.yahoo.calls[-1]["period1"], str(stamp("2026-12-23", "00:00")))
            self.assertEqual(await visit.wait(15), 0)
            self.assertIn("gaps", visit.status)

    def test_unusable_extended_row_stays_flagged_until_yahoo_repairs_it(self):
        bad, close = stamp("2026-12-23", "08:15"), self.yahoo.closes
        close[bad] = None
        self.assertEqual(feed.refresh(self.root, "IBM", True)["missing"], [bad])
        self.assertFalse(feed.unchecked(self.stored()))
        self.yahoo.now += 900
        self.assertTrue(feed.refresh(self.root, "IBM", True)["holes"])
        del close[bad]
        self.yahoo.now += 900
        self.assertFalse(feed.refresh(self.root, "IBM", True)["holes"])

    async def test_late_open_waits_and_rechecks_once(self):
        opening = stamp("2026-12-23", "09:30")
        self.yahoo.now = opening + 480
        self.yahoo.keep = lambda t: t != opening
        waiting = "Waiting for Yahoo’s 09:30 ET candle. Check again in a bit."
        async with Visit(self) as visit:
            self.assertEqual(await visit.select(feed.FIFTEEN), [1])
            self.assertEqual([await visit.quote(123.45 + i, 3 - i) for i in range(3)], [0, 0, 0])
            self.assertIn(waiting + " · Last 125.45 · 2026-12-23 14:37 UTC", visit.status)
            self.assertIn("checked 2026-12-23 14:38 UTC", visit.status)
            self.assertLessEqual(len(visit.status), 320)  # The GUI cuts longer notes.
            self.assertEqual(visit.bars[-1][0], (opening - 900) * 1000)
            self.assertEqual(await visit.select(feed.FOUR), [0])
            visit.chart.select(visit.chart.generation + 1, feed.DAY)
            self.assertEqual(await visit.quote(), 1)  # The first daily request. The quote asks for nothing.
            daily = [m["status"] for gen, m in visit.output if gen == visit.chart.generation and "status" in m]
            self.assertGreater(len(daily), 1)
            self.assertNotIn("Waiting for Yahoo", " ".join(daily))
            self.assertEqual(await visit.select(feed.FIFTEEN), [0])
        # The recheck belongs to the slot, not to the visit or the view.
        self.yahoo.now += 10
        async with Visit(self) as visit:
            self.assertEqual(await visit.select(feed.FIFTEEN), [0])
            self.assertEqual([await visit.wait(49), await visit.wait(1)], [0, 1])
            self.assertIn(waiting, visit.status)
            self.assertEqual([await visit.wait(60), await visit.quote()], [0, 0])
        async with Visit(self) as visit:
            self.assertEqual(await visit.select(feed.FOUR), [0])
            self.assertEqual(await visit.wait(70), 0)
            self.assertIn(waiting, visit.status)
            # Without a new reply the message ends with its slot.
            self.yahoo.now = opening + 899
            self.assertEqual(await visit.wait(2), 0)
            self.assertNotIn("Waiting for Yahoo", visit.status)
            self.yahoo.keep = lambda t: True
            self.assertEqual(await visit.quote(), 1)
            self.assertEqual(await visit.select(feed.FIFTEEN), [0])
            self.assertEqual([bar[0] // 1000 for bar in visit.bars[-2:]], [opening, opening + 900])
            self.assertNotIn("Waiting for Yahoo", visit.status)
            self.assertNotIn("gaps", visit.status)
        drawn = [value for _, message in visit.output for bar in message.get("bars", []) for value in bar[2:6]]
        self.assertNotIn(123.45, drawn)

    async def test_manual_retry_keeps_the_one_automatic_recheck(self):
        opening = stamp("2026-12-23", "09:30")
        self.yahoo.now = opening + 480
        self.yahoo.keep = lambda t: t != opening
        async with Visit(self) as visit:
            await visit.select(feed.FIFTEEN)
            self.yahoo.now += 20
            self.assertEqual(await visit.select(feed.FIFTEEN), [1])
            self.assertEqual([await visit.wait(s) for s in (39, 1, 60, 60)], [0, 1, 0, 0])

    async def test_longest_status_reaches_the_chart_whole(self):
        opening = stamp("2026-12-23", "09:30")
        hole = stamp("2026-12-22", "10:00")
        self.yahoo.now = opening + 480
        self.yahoo.keep = lambda t: t not in (opening, hole)
        async with Visit(self) as visit:
            await visit.select(feed.FIFTEEN)
            await visit.quote(100000)
            self.yahoo.fail = True
            await visit.select(feed.FIFTEEN)
            for part in ("09:30 ET", "Last 100000", "gaps", "stale / refresh failed"):
                self.assertIn(part, visit.status)
            self.assertLessEqual(len(visit.status), 320)

    async def test_quiet_extended_slot_is_not_late(self):
        quiet = stamp("2026-12-23", "08:15")
        self.yahoo.now = quiet + 300
        self.yahoo.keep = lambda t: t != quiet
        async with Visit(self) as visit:
            self.assertEqual(await visit.select(feed.FIFTEEN), [1])
            self.assertEqual([await visit.quote(), await visit.wait(120)], [0, 0])
            self.assertNotIn("Waiting for Yahoo", visit.status)
            self.assertNotIn("gaps", visit.status)

    async def test_one_request_answers_changes_made_while_it_runs(self):
        asyncio.get_running_loop().set_default_executor(ThreadPoolExecutor(4))
        feed.refresh(self.root, "IBM", False)
        gate, entered = threading.Event(), threading.Event()
        self.addCleanup(gate.set)

        def during():
            entered.set()
            gate.wait(10)

        self.yahoo.during = during
        async with Visit(self) as visit:
            visit.chart.select(1, feed.FIFTEEN)
            await visit.until(entered.is_set)
            visit.chart.select(2, feed.DAY)
            await visit.until(lambda: visit.bars)  # Stored daily bars do not wait for the 15m reply.
            visit.chart.select(3, feed.FIFTEEN)
            visit.chart.select(4, feed.FOUR)
            await asyncio.sleep(0)
            self.assertFalse(visit.bars)
            gate.set()
            await visit.until(lambda: visit.bars)
            self.assertEqual({gen for gen, message in visit.output if "bars" in message}, {2, 4})
            self.assertEqual(visit.bars, feed.roll(self.stored(), feed.FOUR))
            await visit._select(feed.DAY)
            await visit._select(feed.FIFTEEN)
            await visit.until(lambda: visit.bars)
            self.assertEqual(len(visit.bars), len(self.stored()["rows"]))
        self.assertEqual([call["interval"] for call in self.yahoo.calls], ["1d", "15m"])

    async def test_retry_during_a_request_asks_again_only_if_it_fails(self):
        for fail, expected in ((False, 1), (True, 2)):
            with self.subTest(fail=fail):
                self.yahoo = Yahoo("2026-12-23", "11:07")
                feed.path(self.root, "IBM", True).unlink(missing_ok=True)
                async with Visit(self) as visit:
                    def during():
                        self.yahoo.during = lambda: setattr(self.yahoo, "fail", False)
                        self.yahoo.fail = fail
                        loop.call_soon_threadsafe(visit.chart.select, 2, feed.FIFTEEN)

                    loop = asyncio.get_running_loop()
                    self.yahoo.during = during
                    self.assertEqual(await visit.select(feed.FIFTEEN), [expected])
                    self.assertEqual(visit.chart.generation, 2)
                    self.assertTrue(visit.bars)
                    self.assertNotIn("stale", visit.status)

    async def test_reply_that_lands_after_a_boundary_is_not_current(self):
        self.yahoo.now = stamp("2026-12-23", "11:59") + 56

        def during():
            self.yahoo.during = lambda: None
            self.yahoo.now += 10

        self.yahoo.during = during
        async with Visit(self) as visit:
            self.assertEqual(await visit.select(feed.FIFTEEN), [2])
            self.assertEqual(visit.bars[-1][0], stamp("2026-12-23", "12:00") * 1000)

    async def test_outage_keeps_the_page_and_its_backoff(self):
        async with Visit(self) as visit:
            await visit.select(feed.FIFTEEN)
            page, bars = self.stored(), visit.bars
            self.yahoo.fail = True
            self.assertEqual(await visit.wait(900), 1)
            self.assertEqual(await visit.select(feed.FOUR, feed.FIFTEEN), [0, 0])
            self.assertEqual(visit.bars, bars)
            self.assertIn("stale / refresh failed", visit.status)
            self.assertIn("checked 2026-12-23 16:07 UTC", visit.status)
            self.assertEqual([await visit.wait(s) for s in (4, 1, 29, 1)], [0, 1, 0, 1])
            self.assertEqual(self.stored(), page)
            self.yahoo.fail = False
            self.assertEqual(await visit.wait(300), 1)
            self.assertNotIn("stale", visit.status)

    async def test_retries_reach_yahoo_at_most_six_times_a_minute(self):
        async with Visit(self) as visit:
            self.assertEqual(await visit.select(*[feed.FOUR] * 8), [1] * 6 + [0, 0])
            self.assertTrue(visit.bars)
            self.assertEqual([await visit.wait(59), await visit.wait(1)], [0, 1])

    async def test_reconnect_asks_even_when_the_page_is_recent(self):
        async with Visit(self) as visit:
            await visit.select(feed.FIFTEEN)
            await visit.chart.event({"status": "reconnecting", "quote": None})
            self.assertEqual(await visit.requests(visit.chart.event({"status": "waiting", "quote": None})), 1)

    async def test_daily_close_still_due_after_yahoo_announces_the_next_session(self):
        close = stamp("2026-12-23", "16:00")
        self.yahoo.now = close - 60
        async with Visit(self) as visit:
            self.assertEqual(await visit.select(feed.DAY), [1])
        self.yahoo.current = "2026-12-24"
        self.yahoo.now = close + 600
        async with Visit(self) as visit:
            self.assertEqual(await visit.select(feed.DAY), [1])
        self.yahoo.now = close + 906
        bell = stamp("2026-12-23", "09:30")
        self.yahoo.closes[bell] = final = self.yahoo.row(bell)[3] - .5
        async with Visit(self) as visit:
            self.assertEqual(await visit.select(30 * feed.DAY, feed.DAY), [1, 0])
            self.assertEqual(visit.bars[-1][5], final)

    async def test_intraday_bars_carry_the_hours_of_their_own_page(self):
        night = [stamp("2026-12-22", "20:00") * 1000, stamp("2026-12-23", "04:00") * 1000, "overnight"]
        # Nothing traded after the bell on the 22nd. Its announced hours still count.
        self.yahoo.keep = lambda t: not stamp("2026-12-22", "16:00") <= t < night[1] // 1000
        async with Visit(self) as visit:
            await visit.select(feed.FIFTEEN)
            hours = visit.sessions
            self.assertEqual([kind for *_, kind in hours], ["pre", "post", "overnight"] * 2 + ["pre", "post"])
            self.assertEqual(hours[4], [stamp("2026-12-22", "16:00") * 1000, night[0], "post"])
            self.assertEqual(hours[5], night)
            for ms in (feed.DAY, 7 * feed.DAY, 30 * feed.DAY):
                await visit.select(ms)
                self.assertTrue(visit.bars)
                self.assertIsNone(visit.sessions)
            await visit.select(feed.FOUR)
            self.assertEqual(visit.sessions, hours)
        # The next day opens offline: stored bars and stored hours, then both change in one message.
        self.yahoo.now = stamp("2026-12-24", "10:07")
        self.yahoo.fail = True
        async with Visit(self) as visit:
            await visit.select(feed.FOUR)
            self.assertIn("stale / refresh failed", visit.status)
            self.assertEqual(visit.sessions, hours)
            self.yahoo.fail = False
            await visit.select(feed.FOUR)
            self.assertEqual(visit.sessions, hours + [
                [stamp("2026-12-23", "20:00") * 1000, stamp("2026-12-24", "04:00") * 1000, "overnight"],
                [stamp("2026-12-24", "04:00") * 1000, stamp("2026-12-24", "09:30") * 1000, "pre"],
                [stamp("2026-12-24", "13:00") * 1000, stamp("2026-12-24", "17:00") * 1000, "post"]])
            self.assertEqual(visit.bars[-1][0], stamp("2026-12-24", "08:00") * 1000)

    async def test_malformed_hours_keep_every_bar(self):
        async with Visit(self) as visit:
            await visit.select(feed.FIFTEEN)
            bars, hours = visit.bars, visit.sessions
        page = self.stored()
        next(p for p in page["periods"]["2026-12-22"] if p[2] == "pre")[1] += 900  # Overlaps the open.
        feed.write_json_atomic(feed.path(self.root, "IBM", True), page)
        async with Visit(self) as visit:
            self.assertEqual(await visit.select(feed.FIFTEEN), [0])
            self.assertEqual(visit.bars, bars)
            self.assertEqual(visit.sessions, hours[:2] + hours[-2:])

    async def test_stored_page_that_cannot_be_drawn_is_replaced(self):
        async with Visit(self) as visit:
            await visit.select(feed.FOUR)
        page = self.stored()
        page["periods"].pop("2026-12-22")
        feed.write_json_atomic(feed.path(self.root, "IBM", True), page)
        self.yahoo.now += 5
        async with Visit(self) as visit:
            self.assertEqual(await visit.select(feed.FOUR), [1])
            self.assertTrue(visit.bars)


if __name__ == "__main__":
    unittest.main()
