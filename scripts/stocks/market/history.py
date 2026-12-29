"""Split-only Yahoo OHLC, in exchange calendar periods or announced trading sessions."""
import json
import math
import time
from datetime import datetime, timedelta
from urllib.request import Request, urlopen
from zoneinfo import ZoneInfo

from ._json_store import write_json_atomic

ET = ZoneInfo("America/New_York")
DAY = 86400000
FOUR = 14400000
MAX_ROWS = 48000  # Same bound as CandleSeriesBuffer::maxObservedBars.
MAX_BYTES = 8 << 20
FIRST_DAY = datetime(1970, 1, 1, tzinfo=ET)
END_SECONDS = 4102444800


def fetch_chart(symbol, grain, period):
    # Yahoo range=max can silently return monthly data even for interval=1d.
    window = f"period1=0&period2={int(time.time())}" if period == "since-1970" else f"range={period}"
    url = (f"https://query1.finance.yahoo.com/v8/finance/chart/{symbol}"
           f"?interval={grain}&{window}&includePrePost={'true' if grain == '15m' else 'false'}&events=splits")
    with urlopen(Request(url, headers={"User-Agent": "Mozilla/5.0"}), timeout=12) as response:
        raw = response.read(MAX_BYTES + 1)
        if len(raw) > MAX_BYTES:
            raise ValueError("Oversized Yahoo response")
        data = json.loads(raw)["chart"]["result"][0]
    if data["meta"]["symbol"] != symbol or data["meta"]["dataGranularity"] != grain:
        raise ValueError("Unexpected Yahoo series")
    return data


def schedule(meta):
    periods = meta.get("tradingPeriods") or {}
    result = {}
    if not isinstance(periods, dict):
        periods = {"regular": periods}
    for kind in ("regular", "pre", "post"):
        for group in periods.get(kind, []):
            for segment in group:
                start, end = segment["start"], segment["end"]
                day = datetime.fromtimestamp(start, ET).date().isoformat()
                if start < end:
                    result.setdefault(day, []).append([start, end, kind])
    # Daily responses may include only today's explicit schedule.
    for kind, segment in (meta.get("currentTradingPeriod") or {}).items():
        if kind in ("pre", "regular", "post") and segment:
            start, end = segment["start"], segment["end"]
            day = datetime.fromtimestamp(start, ET).date().isoformat()
            entries = result.setdefault(day, [])
            if end > start and not any(item[2] == kind for item in entries):
                entries.append([start, end, kind])
    return result


def segment_at(periods, stamp):
    day = datetime.fromtimestamp(stamp, ET).date().isoformat()
    return next((p for p in periods.get(day, []) if p[0] <= stamp < p[1]), None)


def session_at(periods, stamp):
    """Announced periods that touch form one session. A break or a new day starts another."""
    start, end, _ = segment_at(periods, stamp)
    day = sorted(periods[datetime.fromtimestamp(stamp, ET).date().isoformat()])
    for left, right, _ in reversed(day):
        if left < start <= right:
            start = left
    for left, right, _ in day:
        if left <= end < right:
            end = right
    return start, end


def parse(data, intraday):
    meta = data["meta"]
    if meta["exchangeTimezoneName"] != ET.key:
        raise ValueError("Unsupported exchange")
    periods = schedule(meta)
    fields = data["indicators"]["quote"][0]
    times = data.get("timestamp", [])
    if len(times) > MAX_ROWS or any(type(t) is not int or not 0 < t < END_SECONDS for t in times):
        raise ValueError("Unsupported history range")
    rows = {}
    malformed = False
    missing = set()
    now = int(time.time())
    source = 0
    for i, stamp in enumerate(times):
        if intraday:
            segment = segment_at(periods, stamp)
            # Yahoo may append an instantaneous quote, even with null fields.
            # It is neither a source candle nor a missing scheduled observation.
            if i == len(times) - 1 and stamp % 900 and (
                    not segment or (stamp - segment[0]) % 900):
                continue
            if not segment or (stamp - segment[0]) % 900:
                malformed = True
                continue
        values = [fields[k][i] for k in ("open", "high", "low", "close", "volume")]
        o, h, low, c, v = values
        if (not all(isinstance(x, (int, float)) and math.isfinite(x) for x in values)
                or not 0 < low <= min(o, c) <= max(o, c) <= h or v < 0):
            malformed = True
            continue
        source = max(source, stamp)
        if intraday:
            end = min(stamp + 900, segment[1])
        else:
            stamp = int(datetime.fromtimestamp(stamp, ET).replace(hour=0, minute=0, second=0, microsecond=0).timestamp())
            end = int((datetime.fromtimestamp(stamp, ET) + timedelta(days=1)).timestamp())
        rows[stamp] = [stamp, end, *values]
    if intraday:
        for segments in periods.values():
            for start, end, kind in segments:
                # Quiet extended sessions need not have trades in every slot.
                if kind != "regular":
                    continue
                missing.update(t for t in range(start, min(end, now), 900)
                               if min(t + 900, end) <= now and t not in rows)
    splits = {str(s["date"]): s["splitRatio"] for s in data.get("events", {}).get("splits", {}).values()}
    return dict(rows=sorted(rows.values()), periods=periods, holes=malformed or bool(missing),
                missing=sorted(missing), splits=splits,
                asof=now, source=source)


def bounds(page, stamp, ms):
    if ms == FOUR:
        start, end = session_at(page["periods"], stamp)
        left = start + (stamp - start) // 14400 * 14400
        return left, min(left + 14400, end)
    day = datetime.fromtimestamp(stamp, ET).replace(hour=0, minute=0, second=0, microsecond=0)
    if ms == 30 * DAY:
        left = day.replace(day=1)
        right = (left + timedelta(days=32)).replace(day=1)
    elif ms == 7 * DAY:
        left = day - timedelta(days=day.weekday())
        right = left + timedelta(days=7)
        # The chart accepts positive instants. Clip the first partial exchange week.
        left = max(left, FIRST_DAY)
    elif ms == DAY:
        left, right = day, day + timedelta(days=1)
    else:
        raise ValueError("Unsupported equity interval")
    return int(left.timestamp()), int(right.timestamp())


def roll(page, ms):
    bars = []
    for stamp, _, o, h, low, c, v in page["rows"]:
        start, end = bounds(page, stamp, ms)
        if not bars or bars[-1][0] != start * 1000:
            bars.append([start * 1000, end * 1000, o, h, low, c, v])
        else:
            bar = bars[-1]
            bar[3] = max(h, bar[3])
            bar[4] = min(low, bar[4])
            bar[5] = c
            bar[6] += v
    if len(bars) > MAX_ROWS or (bars and (bars[0][0] <= 0 or bars[-1][1] > END_SECONDS * 1000)):
        raise ValueError("Unsupported snapshot range")
    return bars


def path(root, symbol, intraday):
    return root / "split-v2" / ("extended-15m" if intraday else "regular-1d") / (symbol + ".json")


def cached(root, symbol, intraday):
    try:
        file = path(root, symbol, intraday)
        if file.stat().st_size > MAX_BYTES:
            return None
        page = json.loads(file.read_text())
        if not isinstance(page, dict) or not page.get("rows"):
            return None
        if not isinstance(page["rows"], list) or len(page["rows"]) > MAX_ROWS:
            return None
        if not all(k in page for k in ("periods", "holes", "source", "asof", "splits", "request")):
            return None
        return page
    except (ValueError, OSError):
        return None


def refresh(root, symbol, intraday, fetch=fetch_chart, *, force_full=False):
    old = cached(root, symbol, intraday)
    grain = "15m" if intraday else "1d"
    now = int(time.time())
    # Old 10y caches (even those most recently patched with 1mo) have no
    # full-window marker. They remain displayable until an atomic upgrade.
    tail = (not intraday and not force_full and old and old.get("dailySince") == 0
            and 0 <= now - old["asof"] < 20 * 86400)
    period = "60d" if intraday else ("1mo" if tail else "since-1970")
    page = parse(fetch(symbol, grain, period), intraday)
    other = cached(root, symbol, not intraday)
    if other and any(other["splits"].get(k) != v for k, v in page["splits"].items()
                     if int(k) >= other["rows"][0][0]):
        path(root, symbol, not intraday).unlink(missing_ok=True)
    if old and any(old["splits"].get(k) != v for k, v in page["splits"].items()
                   if int(k) >= old["rows"][0][0]):
        path(root, symbol, intraday).unlink(missing_ok=True)
        if tail:
            return refresh(root, symbol, False, fetch)
        old = None
    if not page["rows"]:
        raise ValueError("No supported bars")
    if not intraday:
        page["dailySince"] = 0
        if old and (page["rows"][-1][0] < old["rows"][-1][0] or
                    (not tail and page["rows"][0][0] > old["rows"][0][0])):
            raise ValueError("Incomplete daily response")
    if tail:
        first = page["rows"][0][0]
        if first > old["rows"][-1][0]:
            return refresh(root, symbol, False, fetch, force_full=True)
        prefix = [r for r in old["rows"] if r[0] < first]
        page["holes"] |= old["holes"] or first > old["rows"][-1][1]
        page["rows"] = prefix + page["rows"]
        page["splits"] = old["splits"] | page["splits"]
    # Track requested windows separately from sparse observations.
    page["request"] = [grain, period, now]
    page["ranges"] = ((old.get("ranges", []) if tail else []) + [page["request"]])[-64:]
    write_json_atomic(path(root, symbol, intraday), page)
    return page
