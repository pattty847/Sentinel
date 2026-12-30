"""Split-only Yahoo OHLC, in exchange calendar periods or announced trading sessions."""
import json
import math
import time
from datetime import date, datetime, timedelta
from urllib.request import Request, urlopen
from zoneinfo import ZoneInfo

from ._json_store import write_json_atomic

ET = ZoneInfo("America/New_York")
DAY = 86400000
FOUR = 14400000
FIFTEEN = 900000
INTRADAY = (FIFTEEN, FOUR)  # Both draw the one native 15m source.
SESSION_DAYS = 60
REACH = 59 * 86400  # Yahoo refuses a 15m start older than 60 calendar days.
MAX_ROWS = 48000  # Same bound as CandleSeriesBuffer::maxObservedBars.
MAX_BYTES = 8 << 20
FIRST_DAY = datetime(1970, 1, 1, tzinfo=ET)
END_SECONDS = 4102444800
KINDS = ("pre", "regular", "post")  # In trading-day order.


def fetch_chart(symbol, grain, period):
    # Yahoo range=max can silently return monthly data even for interval=1d.
    start = 0 if period == "since-1970" else period[5:] if period.startswith("from-") else None
    window = f"range={period}" if start is None else f"period1={start}&period2={int(time.time())}"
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


def day_hours(day, segments):
    """One date's announced hours in order. Empty when any are malformed, overlap or leave that date."""
    try:
        midnight = datetime.fromisoformat(day).replace(tzinfo=ET)
        edge, closing = (int(t.timestamp()) for t in (midnight, midnight + timedelta(days=1)))
        rank, ordered = 0, sorted(map(tuple, segments))
        for start, end, kind in ordered:
            if type(start) is not int or type(end) is not int or not edge <= start < end <= closing:
                return []
            if KINDS.index(kind) < rank:
                return []
            edge, rank = end, KINDS.index(kind)
        return ordered
    except (TypeError, ValueError):
        return []


def sessions(page):
    """Extended hours as [start ms, end ms, kind]: announced pre and post, whether or not anything traded.

    Overnight runs only from an announced post close to the announced pre open of the very next date.
    Weekends, holidays and days with unknown hours have no such pair, so they stay unmarked."""
    spans, closed = [], {}
    for day, segments in sorted(page["periods"].items()):
        hours = day_hours(day, segments)
        if not hours:
            continue
        opens, _, first = hours[0]
        if first == "pre" and closed.get(day, opens) < opens:
            spans.append((closed[day], opens, "overnight"))
        spans += [segment for segment in hours if segment[2] != "regular"]
        _, closes, last = hours[-1]
        if last == "post":
            closed[(date.fromisoformat(day) + timedelta(days=1)).isoformat()] = closes
    return [[start * 1000, end * 1000, kind] for start, end, kind in spans]


def day_start(stamp):
    return int(datetime.fromtimestamp(stamp, ET).replace(hour=0, minute=0, second=0, microsecond=0).timestamp())


def gaps(rows, periods, now):
    """Completed regular slots without a row. Quiet extended sessions need not trade in every slot."""
    return {t for day in periods.values() for start, end, kind in day if kind == "regular"
            for t in range(start, end, 900) if min(t + 900, end) <= now and t not in rows}


def parse(data, intraday, now=None):
    meta = data["meta"]
    if meta["exchangeTimezoneName"] != ET.key:
        raise ValueError("Unsupported exchange")
    periods = schedule(meta)
    fields = data["indicators"]["quote"][0]
    times = data.get("timestamp", [])
    if len(times) > MAX_ROWS or any(type(t) is not int or not 0 < t < END_SECONDS for t in times):
        raise ValueError("Unsupported history range")
    rows = {}
    malformed = set()
    now = int(time.time()) if now is None else now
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
                malformed.add(stamp)
                continue
        values = [fields[k][i] for k in ("open", "high", "low", "close", "volume")]
        o, h, low, c, v = values
        if (not all(isinstance(x, (int, float)) and math.isfinite(x) for x in values)
                or not 0 < low <= min(o, c) <= max(o, c) <= h or v < 0):
            malformed.add(stamp)
            continue
        source = max(source, stamp)
        if intraday:
            end = min(stamp + 900, segment[1])
        else:
            stamp = day_start(stamp)
            end = int((datetime.fromtimestamp(stamp, ET) + timedelta(days=1)).timestamp())
        rows[stamp] = [stamp, end, *values]
    # Name every unusable 15m stamp, so a later partial response can settle exactly those.
    missing = (malformed | gaps(rows, periods, now)) - rows.keys() if intraday else set()
    splits = {str(s["date"]): s["splitRatio"] for s in data.get("events", {}).get("splits", {}).values()}
    return dict(rows=sorted(rows.values()), periods=periods, holes=bool(missing if intraday else malformed),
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
    for stamp, finish, o, h, low, c, v in page["rows"]:
        start, end = (stamp, finish) if ms == FIFTEEN else bounds(page, stamp, ms)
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


def regular_gaps(page):
    return {t for t in page.get("missing", []) if t + 900 <= page["asof"]
            and (segment_at(page["periods"], t) or [None] * 3)[2] == "regular"}


def unchecked(page):
    """Regular gaps that only the newest request has looked for. Each earns one more look."""
    def looked(request, stamp):
        _, period, at = request
        return at >= stamp + 900 and (not period.startswith("from-") or int(period[5:]) <= stamp)

    earlier = page.get("ranges", [])[:-1]
    return {t for t in regular_gaps(page) if not any(looked(request, t) for request in earlier)
            and ("request" not in page or looked(page["request"], t))}


def awaited(page):
    """The regular slot that was open when this page was requested, if Yahoo had no row for it."""
    segment = segment_at(page["periods"], page["asof"])
    if not segment or segment[2] != "regular":
        return None
    slot = segment[0] + (page["asof"] - segment[0]) // 900 * 900
    return slot if page["rows"][-1][0] < slot else None


def close_deadlines(periods):
    """Only regular 1d bars feed daily OHLC. Late closing prints arrive after the bell."""
    found = set()
    for day in periods.values():
        for _, end, kind in day:
            if kind == "regular":
                found.update((end + 3, end + 900))
            elif kind == "post":
                found.add(end)
    return found


def fresh(page, intraday, now):
    """Nothing new can be due: the same 15m slot, or a recent daily page with no close since."""
    asof = page["asof"]
    if intraday:
        return asof <= now and asof // 900 == now // 900
    # A daily cache without the full-window marker still needs its upgrade.
    return (page.get("dailySince") == 0 and asof <= now < asof + 900
            and not any(asof < t <= now for t in close_deadlines(page["periods"])))


def resume(old, now):
    """First exchange day to request again, or None when only the whole window will do."""
    if old["holes"] and not old.get("missing"):
        return None  # Caches from before gaps were named cannot be settled piecemeal.
    start = day_start(min([old["rows"][-1][0], *unchecked(old)]))
    return start if old["asof"] <= now < start + REACH else None


def split_since(old, page):
    return any(old["splits"].get(k) != v for k, v in page["splits"].items() if int(k) >= old["rows"][0][0])


def rebased(old, page):
    """Prices moved to another basis: a new split, or no shared bar still overlaps its stored range."""
    if split_since(old, page):
        return True
    known = {row[0]: row for row in old["rows"]}
    shared = [(known[row[0]], row) for row in page["rows"] if row[0] in known]
    return bool(shared) and all(a[3] < b[4] or b[3] < a[4] for a, b in shared)


def join(old, page, now):
    """New rows and hours win by timestamp. The rest of the newest 60 session days stays as stored."""
    periods = dict(old["periods"])
    for day, segments in page["periods"].items():
        kinds = {segment[2] for segment in segments}
        periods[day] = segments + [segment for segment in periods.get(day, []) if segment[2] not in kinds]
    begun = sorted(day for day, segments in periods.items() if min(segments)[0] <= now)
    periods = {day: segments for day, segments in periods.items() if day >= begun[-SESSION_DAYS:][0]}
    oldest = min(min(segments)[0] for segments in periods.values())
    known = {row[0]: row for row in [*old["rows"], *page["rows"]] if row[0] >= oldest}
    # Revised hours can leave a stored row outside every session. Report it instead of drawing it.
    rows = {t: row for t, row in known.items() if segment_at(periods, t)}
    settled = day_start(page["rows"][0][0])
    named = {t for t in old.get("missing", []) if oldest <= t < settled} | set(page["missing"]) | known.keys()
    missing = (named | gaps(rows, periods, now)) - rows.keys()
    return page | dict(rows=[rows[t] for t in sorted(rows)], periods=periods, missing=sorted(missing),
                       holes=bool(missing), splits=old["splits"] | page["splits"])


def refresh(root, symbol, intraday, fetch=fetch_chart, *, force_full=False):
    old = cached(root, symbol, intraday)
    grain = "15m" if intraday else "1d"
    now = int(time.time())
    if intraday:
        start = resume(old, now) if old and not force_full else None
        tail = start is not None
        period = f"from-{start}" if tail else "60d"
    else:
        # Old 10y caches (even those most recently patched with 1mo) have no
        # full-window marker. They remain displayable until an atomic upgrade.
        tail = (not force_full and old and old.get("dailySince") == 0
                and 0 <= now - old["asof"] < 20 * 86400)
        period = "1mo" if tail else "since-1970"
    # A page is only as recent as its request. The reply can land after a boundary.
    page = parse(fetch(symbol, grain, period), intraday, now)
    other = cached(root, symbol, not intraday)
    if other and split_since(other, page):
        path(root, symbol, not intraday).unlink(missing_ok=True)
    if old and rebased(old, page):
        path(root, symbol, intraday).unlink(missing_ok=True)
        if tail:
            return refresh(root, symbol, intraday, fetch)
        old = None
    if not page["rows"]:
        raise ValueError("No supported bars")
    if intraday and old:
        last = old["rows"][-1][0]
        if page["rows"][0][0] > last:
            if tail:
                return refresh(root, symbol, True, fetch, force_full=True)
            if now - last < REACH:
                raise ValueError("Incomplete intraday response")
            old = None
        elif page["rows"][-1][0] < last:
            raise ValueError("Incomplete intraday response")
        else:
            page = join(old, page, now)
    if not intraday:
        page["dailySince"] = 0
        if old and (page["rows"][-1][0] < old["rows"][-1][0] or
                    (not tail and page["rows"][0][0] > old["rows"][0][0])):
            raise ValueError("Incomplete daily response")
        if old:
            # Yahoo can announce the next session before the last close has settled.
            page["periods"] = {day: segments for day, segments in old["periods"].items()
                               if any(end + 900 > now for _, end, _ in segments)} | page["periods"]
    if tail and not intraday:
        first = page["rows"][0][0]
        if first > old["rows"][-1][0]:
            return refresh(root, symbol, False, fetch, force_full=True)
        prefix = [r for r in old["rows"] if r[0] < first]
        page["holes"] |= old["holes"] or first > old["rows"][-1][1]
        page["rows"] = prefix + page["rows"]
        page["splits"] = old["splits"] | page["splits"]
    # Track requested windows separately from sparse observations.
    page["request"] = [grain, period, now]
    page["ranges"] = ((old.get("ranges", []) if old and (tail or intraday) else []) + [page["request"]])[-64:]
    write_json_atomic(path(root, symbol, intraday), page)
    return page
