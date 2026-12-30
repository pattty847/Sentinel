"""One child per viewed ticker. Interval commands replace pending work, never the socket."""
import asyncio
from collections import deque
from contextlib import suppress
from datetime import datetime, timezone
import json
import os
from pathlib import Path
import re
import sys
import threading
import time

from market.history import (DAY, ET, INTRADAY, awaited, cached, close_deadlines, fresh, path, refresh,
                            regular_gaps, roll, segment_at, sessions, unchecked)
from market.live_quote import LiveQuoteSubscription


def send(generation, **message):
    print(json.dumps(dict(generation=generation, **message), allow_nan=False, separators=(",", ":")), flush=True)


def utc(stamp):
    return datetime.fromtimestamp(stamp, timezone.utc).strftime("%Y-%m-%d %H:%M UTC")


SOURCES = {True: "15m extended", False: "Regular"}


class Chart:
    def __init__(self, root, symbol, publish=send):
        self.root, self.symbol, self.publish = root, symbol, publish
        self.generation = self.ms = self.failures = 0
        self.changed = asyncio.Event()  # Wakes the loop. Only wanted or due reaches the provider.
        self.requests = deque()
        self.history = "Loading…"
        self.quote = "Waiting for first quote"
        self.last_quote = 0
        self.disconnected = False
        self.wanted = False
        self.due = float("inf")
        self.source_end = 0
        self.last_gap = set()
        self.late = None
        self.gap_due = self.late_due = float("inf")
        self.close_deadlines = set()
        self.periods = {}
        self.pages = {}  # The stored page of each source, keyed by whether it is intraday.
        self.scheduled = None
        self.fetching = None
        self.resumed = False
        self.label = "Cached"
        self.awaiting = None
        self.expires = float("inf")
        self.displayed = 0

    @property
    def intraday(self):
        return self.ms in INTRADAY

    def select(self, generation, ms):
        if generation <= self.generation or ms not in (*INTRADAY, DAY, 7 * DAY, 30 * DAY):
            return
        # Qt sends only the latest pending selection. A skipped generation
        # can be a round trip (15m → 4h → 15m). Republish for its new id.
        if ms == self.ms and generation == self.generation + 1:
            # A consecutive repeat is an explicit retry, even on a fresh page.
            self.pages.pop(self.intraday, None)
            self.label = "Cached"
            self.failures = 0
            self.wanted = True
        elif not self.ms or (ms in INTRADAY) != self.intraday:
            self.history = "Loading…"
            self.wanted = self.resumed = False
            self.failures = self.source_end = 0
            self.due = self.expires = float("inf")
            self.awaiting = None
            self.close_deadlines = set()
        self.generation, self.ms = generation, ms
        self.changed.set()

    def request(self):
        self.wanted = True
        self.changed.set()

    def status(self):
        parts = [self.history + (" · stale / refresh failed" if self.failures else ""), self.quote]
        if self.awaiting and time.time() < self.awaiting + 900:
            clock = datetime.fromtimestamp(self.awaiting, ET).strftime("%H:%M ET")
            parts = [f"Waiting for Yahoo’s {clock} candle. Check again in a bit.", self.quote, parts[0]]
        self.publish(self.generation, status="Yahoo · " + " · ".join(parts))

    async def event(self, event):
        quote = event["quote"]
        if quote:
            stamp = quote["quoteTime"]
            if stamp <= self.last_quote:
                return
            self.last_quote = stamp
            self.quote = f"Last {quote['price']:g} · {utc(stamp)}"
            segment = segment_at(self.periods, stamp)
            if self.source_end and stamp >= self.source_end and (self.failures or self.intraday or
                    (segment and segment[2] == "regular") or not segment):
                self.source_end = 0
                self.request()
        elif event["status"] in ("reconnecting", "unavailable"):
            self.disconnected = True
            self.quote = "Quotes offline"
        elif event["status"] == "waiting" and self.disconnected:
            self.disconnected = False
            self.quote = "Waiting for first quote"
            self.request()
        self.status()

    def display(self, page, label):
        self.label = label
        self.periods = page["periods"]
        message = {"bars": roll(page, self.ms)}
        if self.intraday:
            message["sessions"] = sessions(page)  # The hours of this page, in the same message as its bars.
        self.publish(self.generation, **message)
        self.history = f"{label} snapshot · source {utc(page['source'])} · checked {utc(page['asof'])}"
        if page["holes"]:
            self.history += " · gaps / unknown hours"
        self.awaiting = awaited(page) if self.intraday else None
        self.expires = self.awaiting + 900 if self.awaiting else float("inf")
        if self.intraday:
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
        if self.intraday:
            end = page["rows"][-1][1]
            if end > now:
                self.due = end + 3
            self.source_end = max(end, int(now // 900 + 1) * 900)
            if page is not self.scheduled:
                self.schedule_recheck(page, now)
            self.due = min(self.due, self.gap_due, self.late_due)
        else:
            # Retain announced deadlines even when currentTradingPeriod rolls
            # forward before the late closing print.
            self.close_deadlines |= close_deadlines(page["periods"])
            self.due = self.next_close(now)
            self.source_end = max(page["rows"][-1][1], int(now) + 900)

    def schedule_recheck(self, page, now):
        """One more look at a newly missing slot. The open slot gets its own, later look."""
        self.scheduled = page
        gap = regular_gaps(page)
        self.gap_due = now + 15 if (gap - self.last_gap) & unchecked(page) else float("inf")
        self.last_gap = gap
        slot = awaited(page)
        if slot != self.late:
            self.late = slot
            # The first request of a late slot may belong to an earlier visit. Two mean it was rechecked.
            asked = sum(at >= slot for *_, at in page.get("ranges", [])) if slot else 2
            self.late_due = now + 60 if asked < 2 else float("inf")
        elif self.late_due <= now:
            self.late_due = float("inf")
        if self.late_due < float("inf"):
            self.gap_due = float("inf")  # One request answers both.

    async def show(self):
        """Draw the stored page for the current selection. Ask the provider only if it can be out of date."""
        generation, intraday = self.generation, self.intraday
        page = self.pages.get(intraday) or await asyncio.to_thread(cached, self.root, self.symbol, intraday)
        if generation != self.generation:
            return
        self.displayed = generation
        first, self.resumed = not self.resumed, True
        if not page:
            if first:
                self.wanted = self.wanted or self.fetching != intraday
            elif self.failures:
                self.publish(generation, bars=[])
                self.status()
            return
        self.pages[intraday] = page
        if not first:
            # The source did not change, so its deadlines, backoff and pending request stand.
            self.display(page, self.label)
        elif fresh(page, intraday, time.time()):
            self.display(page, SOURCES[intraday])
            self.schedule_correction(page, page["asof"])
            if self.due <= time.time():
                self.due = time.time() + 15  # A recheck left over from an earlier view.
        else:
            self.display(page, "Cached")
            self.wanted = self.wanted or self.fetching != intraday

    def receive(self, response):
        intraday, self.fetching = self.fetching, None
        current = intraday == self.intraday
        try:
            page = self.pages[intraday] = response.result()
            if current:
                # The reply belongs to the source. Draw it for whichever interval is selected now.
                self.failures = 0
                self.wanted = False
                self.display(page, SOURCES[intraday])
                self.displayed, self.resumed = self.generation, True
                self.schedule_correction(page, page["asof"])
        except Exception as error:
            print(type(error).__name__, file=sys.stderr, flush=True)
            stored = cached(self.root, self.symbol, intraday)
            if not stored:
                self.pages.pop(intraday, None)
            if current:
                self.schedule_failure(time.time())
                if not stored:
                    self.publish(self.generation, bars=[])
                    self.history, self.awaiting = "No supported history", None
                self.status()
        # A split seen in one source removes the other source's stored prices.
        if not path(self.root, self.symbol, not intraday).exists():
            self.pages.pop(not intraday, None)

    async def history_loop(self):
        response = None
        try:
            while True:
                wake = self.expires if response else min(self.due, self.expires)
                with suppress(TimeoutError):
                    await asyncio.wait_for(self.changed.wait(), timeout=max(.01, wake - time.time()))
                self.changed.clear()
                if response and response.done():
                    self.receive(response)
                    response = None
                if self.displayed != self.generation:
                    try:
                        await self.show()
                    except Exception as error:
                        # A stored page that cannot be drawn must not end the feed.
                        print(type(error).__name__, file=sys.stderr, flush=True)
                        self.pages.pop(self.intraday, None)
                        self.wanted = True
                now = time.time()
                if now >= self.expires:
                    self.expires = float("inf")
                    self.status()
                # One request at a time. It outlives a change of interval or source.
                if response or not self.ms or not (self.wanted or now >= self.due):
                    continue
                self.wanted = False
                self.due = float("inf")
                self.source_end = 0
                while self.requests and self.requests[0] <= now - 60:
                    self.requests.popleft()
                if len(self.requests) >= 6:
                    self.due = self.requests[0] + 60
                    continue
                self.requests.append(now)
                self.fetching = self.intraday
                response = asyncio.create_task(
                    asyncio.to_thread(refresh, self.root, self.symbol, self.fetching))
                response.add_done_callback(lambda _: self.changed.set())
        finally:
            if response:
                response.cancel()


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
