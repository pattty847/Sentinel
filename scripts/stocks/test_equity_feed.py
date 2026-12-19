import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

import equity_feed as feed
from market.intraday import IntradayStore
from market.models import MarketBar


class EquityTests(unittest.TestCase):
    def test_quote_revisions_and_gaps(self):
        seconds = feed.Seconds()

        def add(t, p, v):
            return seconds.add(dict(quoteTime=t, price=p, dayVolume=v))

        self.assertEqual(add(10, 8, 100), [10000, 8, 8, 8, 8, 0])
        self.assertEqual(add(10.4, 9, 103), [10000, 8, 9, 8, 9, 3])
        self.assertEqual(add(10.7, 7, None), [10000, 8, 9, 7, 7, 3])
        self.assertIsNone(add(10.6, 1000, 6000))
        self.assertEqual(add(15, 6, 2), [15000, 6, 6, 6, 6, 0])

    def test_cache_import_is_independent_and_fifteen_minutes_uses_five(self):
        with tempfile.TemporaryDirectory() as d:
            source = Path(d) / "source"
            target = Path(d) / "target"
            bars = [MarketBar(1704205800, 8, 9, 7, 8, 1), MarketBar(1704206100, 8, 12, 8, 11, 3)]
            IntradayStore(source / "intraday").merge("ABC", "5m", bars, split_fingerprint="")
            relative = "intraday/ABC.5m.json"
            feed.seed(target, relative, source)
            (source / relative).write_text("{}")
            feed.seed(target, relative, source)
            with patch("market.intraday.service.fetch_grain", side_effect=AssertionError):
                result, warning = feed.history(target, "ABC", 900000)
            self.assertFalse(warning)
            self.assertEqual(feed.rows(result), [[1704205800000, 8, 12, 7, 11, 4]])

    def test_calendar_rollups(self):
        from market.price_history import resample_bars
        # January 31, February 1 and February 29, 2024.
        days = [MarketBar(t, 8, 10, 6, 9, 3) for t in (1706659200, 1706745600, 1709164800)]
        months = resample_bars(days, feed.CALENDAR[30 * feed.DAY])
        self.assertEqual([(b.t, b.v) for b in months], [(1704067200, 3), (1706745600, 6)])
        weeks = resample_bars(days, feed.CALENDAR[7 * feed.DAY])
        self.assertEqual([b.v for b in weeks], [6, 3])

    def test_reject_invalid_rows_and_paths(self):
        self.assertFalse(feed.rows([MarketBar(10, 8, 7, 6, 9, 1), MarketBar(11, 1, 2, 1, float("nan"), 1)]))
        with self.assertRaises(ValueError):
            feed.run("../ABC", 1000, Path("."))


if __name__ == "__main__":
    unittest.main()
