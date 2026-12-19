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


if __name__ == "__main__":
    unittest.main()
