"""One process per active chart selection. Stdout carries newline-delimited JSON."""
import asyncio
import json
import math
from pathlib import Path
import re
import sys
import time

from market._json_store import write_json_atomic
from market.intraday import IntradayService, IntradayStore, resolve
from market.live_quote import LiveQuoteSubscription
from market.price_cache import PriceCache

INTERVALS = {900000: "15m", 3600000: "1h", 14400000: "4h"}
DAY = 86400000
CALENDAR = {DAY: "daily", 7 * DAY: "weekly", 30 * DAY: "monthly"}


def send(**message):
    print(json.dumps(message, allow_nan=False, separators=(",", ":")), flush=True)


def seed(root, relative, source=Path.home() / ".copenet" / "market"):
    # Import on first use only. Never let the two applications race to rewrite a cache.
    target = root / relative
    original = source / relative
    if not target.exists() and original.is_file():
        write_json_atomic(target, json.loads(original.read_text(encoding="utf-8")))


def history(root, symbol, ms, *, cached_only=False):
    seed(root, f"prices/{symbol}.json")
    prices = PriceCache(root / "prices")
    if ms in CALENDAR:
        result = prices.load(symbol) if cached_only else prices.refresh(symbol, max_age_seconds=300)
        return (result.derive(timeframe=CALENDAR[ms]) if result else []), ""
    interval = INTERVALS[ms]
    grain = resolve(interval).grain.key
    seed(root, f"intraday/{symbol}.{grain}.json")
    daily = prices.load(symbol)
    service = IntradayService(IntradayStore(root / "intraday"),
                              splits_for=lambda _: daily.splits if daily else [])
    result = service.series(symbol, interval, cached_only=cached_only)
    return result.bars, result.unavailable or " ".join(result.warnings)


def rows(bars):
    return [[b.t * 1000, b.o, b.h, b.l, b.c, b.v] for b in bars[-20000:]
            if 0 < b.t <= time.time() + 60 and b.v >= 0
            and all(map(math.isfinite, (b.o, b.h, b.l, b.c, b.v)))
            and 0 < b.l <= min(b.o, b.c) <= max(b.o, b.c) <= b.h]


class Seconds:
    """Quote OHLC. Day volume is cumulative and may reset or be missing."""
    def __init__(self):
        self.bar = None
        self.volume = None
        self.timestamp = 0

    def add(self, quote):
        stamp = quote["quoteTime"]
        if stamp < self.timestamp:
            return None
        self.timestamp = stamp
        start = int(stamp) * 1000
        price = quote["price"]
        volume = quote["dayVolume"]
        if not self.bar or start != self.bar[0]:
            self.bar = [start, price, price, price, price, 0]
        bar = self.bar
        bar[2] = max(bar[2], price)
        bar[3] = min(bar[3], price)
        bar[4] = price
        if volume is not None:
            if self.volume is not None:
                bar[5] += max(0, volume - self.volume)
            self.volume = volume
        return bar.copy()


async def stream(symbol):
    seconds = Seconds()

    async def receive(event):
        if event["quote"]:
            bar = seconds.add(event["quote"])
            if bar:
                send(quote=bar)
        else:
            send(status="Yahoo quotes · " + event["status"])

    live = LiveQuoteSubscription(receive)
    try:
        while True:
            await live.subscribe(symbol, "chart")
            await asyncio.sleep(30)
    finally:
        await live.close()


def run(symbol, ms, root):
    if not re.fullmatch(r"[A-Z][A-Z0-9]{0,9}(?:[.-][A-Z])?", symbol):
        raise ValueError("Invalid ticker")
    symbol = symbol.replace(".", "-")
    if ms == 1000:
        asyncio.run(stream(symbol))
        return
    if ms not in CALENDAR and ms not in INTERVALS:
        raise ValueError("Unsupported equity interval")
    cached, _ = history(root, symbol, ms, cached_only=True)
    previous = rows(cached)
    if previous:
        send(bars=previous)
        send(status="Yahoo · cached candles · checking for updates")
    while True:
        bars, warning = history(root, symbol, ms)
        page = rows(bars)
        if page and previous != page:
            send(bars=page)
            previous = page
        send(status=warning or ("Yahoo · candles only" if page else "Yahoo · no candles for " + symbol))
        time.sleep(300)


if __name__ == "__main__":
    # The GUI owns stdin. A closed pipe also stops a quiet socket after a GUI crash.
    if len(sys.argv) == 5 and sys.argv[4] == "--parent-pipe":
        import os
        import threading

        def watch_parent():
            sys.stdin.buffer.read()
            os._exit(0)

        threading.Thread(target=watch_parent, daemon=True).start()
    run(sys.argv[1], int(sys.argv[2]), Path(sys.argv[3]))
