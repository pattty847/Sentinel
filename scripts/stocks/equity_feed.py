"""One child per viewed ticker. Interval commands replace pending work, never the socket."""
import asyncio
from collections import deque
from datetime import datetime, timezone
import json
import os
from pathlib import Path
import re
import sys
import threading
import time

from market.history import DAY, FOUR, cached, refresh, roll, segment_at
from market.live_quote import LiveQuoteSubscription


def send(generation, **message):
    print(json.dumps(dict(generation=generation, **message), allow_nan=False, separators=(",", ":")), flush=True)


def utc(stamp):
    return datetime.fromtimestamp(stamp, timezone.utc).strftime("%Y-%m-%d %H:%M UTC")


class Chart:
    def __init__(self, root, symbol, publish=send):
        self.root, self.symbol, self.publish = root, symbol, publish
        self.generation = self.ms = self.failures = 0
        self.changed = asyncio.Event()
        self.requests = deque()
        self.history = "Loading…"
        self.quote = "Waiting for first quote"
        self.last_quote = 0
        self.disconnected = False
        self.due = float("inf")
        self.source_end = 0
        self.last_gap = set()
        self.close_deadlines = set()
        self.periods = {}
        self.daily = None
        self.displayed = 0

    def select(self, generation, ms):
        if generation <= self.generation or ms not in (FOUR, DAY, 7 * DAY, 30 * DAY):
            return
        # Local calendar changes keep the same correction deadlines. An explicit
        # same-key retry or a pending refresh must still reach the provider.
        if (self.daily is not None and ms not in (FOUR, self.ms)
                and not self.changed.is_set() and time.time() < self.due):
            self.generation, self.ms = generation, ms
            self.display(self.daily, "Regular")
            self.displayed = generation
            return
        self.daily = None
        self.generation, self.ms = generation, ms
        self.history = "Loading…"
        self.failures = self.source_end = 0
        self.last_gap = set()
        self.close_deadlines = set()
        self.changed.set()

    def status(self):
        self.publish(self.generation, status=f"Yahoo · {self.history} · {self.quote}")

    async def event(self, event):
        quote = event["quote"]
        if quote:
            stamp = quote["quoteTime"]
            if stamp <= self.last_quote:
                return
            self.last_quote = stamp
            self.quote = f"Last {quote['price']:g} · {utc(stamp)}"
            segment = segment_at(self.periods, stamp)
            if self.source_end and stamp >= self.source_end and (self.failures or self.ms == FOUR or
                    (segment and segment[2] == "regular") or not segment):
                self.source_end = 0
                self.changed.set()
        elif event["status"] in ("reconnecting", "unavailable"):
            self.disconnected = True
            self.quote = "Quotes offline"
        elif event["status"] == "waiting" and self.disconnected:
            self.disconnected = False
            self.quote = "Waiting for first quote"
            self.changed.set()
        self.status()

    def display(self, page, label):
        self.periods = page["periods"]
        bars = roll(page, self.ms)
        self.publish(self.generation, bars=bars)
        self.history = f"{label} snapshot · source {utc(page['source'])} · checked {utc(page['asof'])}"
        if page["holes"]:
            self.history += " · gaps / unknown hours"
        if self.ms == FOUR:
            self.history += " · 60d · close and volume may differ from daily · extended volume may be missing or zero"
        elif page.get("dailySince") == 0:
            self.history += " · available since 1970 or listing"
        elif label == "Cached":
            self.history += " · limited history"
        self.status()

    def next_close(self, now):
        self.close_deadlines = {t for t in self.close_deadlines if t > now}
        return min(self.close_deadlines, default=float("inf"))

    def schedule_failure(self, now):
        # Exhaust a finite retry budget. After that, require a new quote,
        # a known session deadline, a reconnect or an explicit selection.
        delays = (5, 30, 300, 900, 3600)
        self.source_end = 0
        self.due = float("inf")
        if self.failures < len(delays):
            self.due = now + delays[self.failures]
            self.failures += 1
        else:
            self.source_end = now + delays[-1]
        self.due = min(self.due, self.next_close(now))

    def schedule_correction(self, page, now):
        self.failures = 0
        self.due = float("inf")
        # Reconcile at source close. With no schedule, wait for new observations.
        if self.ms == FOUR:
            end = page["rows"][-1][1]
            if end > now:
                self.due = end + 3
            self.source_end = max(end, int(now // 900 + 1) * 900)
        else:
            # Retain announced deadlines even when currentTradingPeriod rolls
            # forward before the late closing print. Only regular 1d bars feed OHLC.
            for day in page["periods"].values():
                for _, end, kind in day:
                    if kind == "regular":
                        self.close_deadlines.update((end + 3, end + 900))
                    elif kind == "post":
                        self.close_deadlines.add(end)
            self.due = self.next_close(now)
            self.source_end = max(page["rows"][-1][1], int(now) + 900)
        gap = set(page["missing"]) if self.ms == FOUR else set()
        if gap - self.last_gap:
            self.due = min(self.due, now + 15)
        self.last_gap = gap

    async def history_loop(self):
        while True:
            try:
                await asyncio.wait_for(self.changed.wait(), timeout=max(.01, self.due - time.time()))
            except TimeoutError:
                pass
            self.changed.clear()
            self.daily = None
            self.due = float("inf")
            gen, intra = self.generation, self.ms == FOUR
            try:
                if self.displayed != gen:
                    page = await asyncio.to_thread(cached, self.root, self.symbol, intra)
                    if gen != self.generation:
                        continue
                    if page:
                        self.display(page, "Cached")
                    self.displayed = gen
                now = time.time()
                while self.requests and self.requests[0] <= now - 60:
                    self.requests.popleft()
                if len(self.requests) >= 6:
                    self.due = self.requests[0] + 60
                    continue
                self.requests.append(now)
                page = await asyncio.to_thread(refresh, self.root, self.symbol, intra)
                if gen != self.generation:
                    continue
                self.display(page, "15m extended" if intra else "Regular")
                self.schedule_correction(page, time.time())
                if not intra:
                    self.daily = page
            except Exception as error:
                if gen != self.generation:
                    continue
                if not cached(self.root, self.symbol, intra):
                    self.publish(gen, bars=[])
                    self.history = "No supported history"
                self.history = self.history.split(" · stale")[0] + " · stale / refresh failed"
                self.status()
                print(type(error).__name__, file=sys.stderr, flush=True)
                self.schedule_failure(time.time())


async def run(symbol, root):
    if not re.fullmatch(r"[A-Z][A-Z0-9]{0,9}(?:[.-][A-Z])?", symbol):
        raise ValueError("Invalid ticker")
    chart = Chart(root, symbol.replace(".", "-"))
    loop = asyncio.get_running_loop()

    def commands():
        for line in iter(lambda: sys.stdin.buffer.readline(128), b""):
            gen, ms = map(int, line.split())
            loop.call_soon_threadsafe(chart.select, gen, ms)
        os._exit(0)

    threading.Thread(target=commands, daemon=True).start()
    live = LiveQuoteSubscription(chart.event)
    task = asyncio.create_task(chart.history_loop())
    try:
        while True:
            await live.subscribe(chart.symbol, "chart")
            await asyncio.sleep(30)
    finally:
        task.cancel()
        await live.close()


if __name__ == "__main__":
    asyncio.run(run(sys.argv[1], Path(sys.argv[2])))
