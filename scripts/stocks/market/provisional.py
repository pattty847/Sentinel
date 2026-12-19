"""Replay-only quote join. Publication needs measured forming-row latency first."""
from .history import FOUR, bounds, segment_at


class QuoteSummary:
    """One active bucket, no tick history. A vendor row always owns open and volume."""

    def __init__(self):
        self.last = 0
        self.key = None
        self.high = self.low = self.close = None

    def add(self, page, ms, quote):
        stamp, price = quote["quoteTime"], quote["price"]
        if stamp <= self.last:
            return False
        segment = segment_at(page["periods"], stamp)
        if not segment or (ms != FOUR and segment[2] != "regular"):
            return False
        key = bounds(page, stamp, ms)
        if self.key != key:
            self.high = self.low = price
            self.key = key
        self.last = stamp
        self.high = max(price, self.high)
        self.low = min(price, self.low)
        self.close = price
        return True

    def join(self, bar, through, now):
        if not self.key or not bar or bar[:2] != [t * 1000 for t in self.key]:
            return None
        if self.last <= through or now >= self.key[1]:
            return None
        return [*bar[:3], max(bar[3], self.high), min(bar[4], self.low), self.close, bar[6]]
