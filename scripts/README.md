# Sentinel Python Scripts

The stock research and SEC helpers run on demand. The main chart keeps one equity
subprocess open while an equity is selected.

## Setup

Requires [uv](https://docs.astral.sh/uv/). From this directory (`scripts/`):

```bash
uv sync
```

That's it. `uv run python <script>` will auto-activate the venv from `pyproject.toml` here.

---

## Equity chart

Search by company or ticker, or enter an explicit key such as `EQ:AAPL`.
The GUI starts `scripts/.venv/bin/python stocks/equity_feed.py TICKER CACHE_DIR`
from this directory. For a worktree without the sibling Edgar project,
`uv sync --frozen --no-install-package copetech-edgar` installs the feed dependencies.

Choose 15m, 4h, 1D, 1W or 1M. The adapter fills its own Yahoo cache on demand
and draws from two stored sources. The 15m and 4h views share 60 days of native
15m history with extended hours. Daily and longer views share regular
split-adjusted daily bars. The first daily request covers available history from
January 1970, the chart's earliest supported exchange month. Older ten-year
caches display during the upgrade. Panning does not request history. Gaps can
reflect unavailable provider coverage.

The stored candles draw first, with the time Yahoo was last checked. A switch or
a new visit asks Yahoo again only if something new can be due:

- 15m and 4h: a new quarter hour has started since the last check.
- 1D, 1W and 1M: 15 minutes have passed, or a regular close or the end of
  postmarket has.

Selecting the same ticker again always asks. A later 15m request starts at the
exchange day of the last stored bar, so that day's corrections arrive with the
missing time. New values win by timestamp. The newest 60 session days stay. A
cache older than 59 days, or a reply that does not reach the stored bars, needs
the whole window again. A reply that ends before the last stored bar counts as a
failure. A new split, or prices that no longer overlap the stored ones, discards
the stored rows and rebuilds them. A daily refresh overlaps by a month.

Four-hour candles count from the start of the day's announced trading hours,
including premarket and postmarket. On a normal day they start at 04:00, 08:00,
12:00 and 16:00 New York time, so the 09:30 open falls inside the 08:00 candle.
An early close does not restart the count. A break in the announced hours or a
new day does. The last candle ends when the announced hours end, even if that is
less than four hours. If Yahoo announces no premarket hours, the count starts at
the regular open. Candles use only the 15m bars Yahoo returned. Quiet slots are
not filled, and four hours without a bar have no candle. The candle's open is its
first returned bar's open, which can be later than the candle's start time.

The 15m and 4h stock charts shade the premarket and after-hours periods Yahoo
reports, even when no trades occurred. Overnight shading needs an after-hours
close and a premarket open on the very next New York date. A Friday close and
a Monday open cannot form a band. If Yahoo supplies only premarket and regular
hours, the premarket keeps its shading and the following night stays plain.
Malformed or overlapping hours suppress shading for that date and both adjacent
nights. The schedule comes from the same stored page as the bars. A gap in the
bars never marks a session, and unusable hours never remove a bar.

Yahoo intraday volume may differ from daily totals. Extended volume can be missing
or zero. Quotes can be delayed and do not supply candle opens or volume.
The last off-grid quote is excluded from history. One refetch checks a new set of
missing completed slots. Failures back off for 5 seconds, 30 seconds, 5 minutes,
15 minutes and an hour. After that the feed waits for a quote at least an hour
later, a reconnect or explicit reselection.

The chart shows a healthy status as two marks with the full text on hover
(`libs/gui/qml/FeedMarks.qml`). It writes out short problems and any part it does not
recognize, so add a new routine part there too.

During regular hours Yahoo can be late with the open 15m bar. The status then reads
`Waiting for Yahoo’s 09:30 ET candle. Check again in a bit.` with the last quote. The chart
shortens it to `09:30 ET candle missing`.
The feed asks once more a minute later, then returns to its normal schedule. The
quote never becomes a candle. A quiet premarket or postmarket slot is not late.

An optional local loading image goes in `Sentinel/avatars/casting.png` under
Qt's generic data directory (`~/Library/Application Support` on macOS).
Without the image the chart shows loading text.

Each stdin line contains the generation and interval in milliseconds separated by a
space. The GUI sends the latest pending selection. Repeating an interval on the
next generation retries it. A jump in generations can mean a quick switch away
and back, so the child republishes the page and keeps its refresh schedule.
Each stdout line is JSON with that generation and either `bars` or `status`.
Rows contain UTC start ms, exclusive UTC end ms, open, high, low, close and volume.
A 15m or 4h message also has `sessions`, sorted rows of UTC start ms, exclusive UTC
end ms and `pre`, `post` or `overnight`. A message without them has no known hours.
Run `cd stocks && ../.venv/bin/python -m unittest test_equity_feed` for offline checks.

## 1. Stock Candles — `stocks/fetch_daily_ohlcv.py`

Fetches daily OHLCV candle history for any stock ticker via yfinance.

**Usage:**
```bash
uv run python stocks/fetch_daily_ohlcv.py <TICKER> [PERIOD]
```

| Arg      | Values                         | Default |
|----------|-------------------------------|---------|
| `TICKER` | `AAPL`, `NVDA`, `MSFT`, etc.  | —       |
| `PERIOD` | `1y` `2y` `5y` `10y` `max`   | `5y`    |

**Output (stdout):**
```
OHLCV_DATA:{"ticker":"AAPL","period":"5y","count":1256,"candles":[{"date":"2020-02-18","ts_ms":1582...,"open":...,"high":...,"low":...,"close":...,"volume":...}, ...]}
```
On error:
```
ERROR_DATA:{"error":"<message>"}
```

**Parse pattern (Python):**
```python
import subprocess, json

result = subprocess.run(
    ["uv", "run", "python", "stocks/fetch_daily_ohlcv.py", "AAPL", "1y"],
    capture_output=True, text=True, cwd="path/to/scripts"
)
for line in result.stdout.splitlines():
    if line.startswith("OHLCV_DATA:"):
        data = json.loads(line[len("OHLCV_DATA:"):])
        candles = data["candles"]  # list of dicts: date, ts_ms, open, high, low, close, volume
```

**Good for:** cron jobs that pull daily candles for a watchlist, TA indicator pipelines, backtests.

---

## 2. SEC Filings — `sec/`

Fetches SEC EDGAR data: insider transactions (Form 4), financial summaries, and filing lists.
See [`sec/README.md`](sec/README.md) for the full module breakdown.

Set a real name or organization and contact email in the SEC Filing Viewer
or use `SEC_API_USER_AGENT` for the command-line helpers. The GUI runs the
installed `scripts/.venv` interpreter and supplies the contact to each SEC
request. Each report has its own CLI entry point.

| Script                      | What it fetches                                  |
|-----------------------------|--------------------------------------------------|
| `sec/sec_fetch_filings.py`  | Recent filing list for a ticker (10-K, 10-Q, 8-K, etc.) |
| `sec/sec_fetch_financials.py` | [Annual and quarterly statements](sec/README.md#compare-financial-periods) and latest observations from SEC Company Facts |
| `sec/sec_fetch_transactions.py` | Recent insider transactions (Form 4)         |
| `sec/sec_fetch_signals.py` | Insider signal aggregates for stock charts |

Each command prints a tagged JSON line.
```bash
uv run python sec/sec_fetch_filings.py AAPL 10-K
uv run python sec/sec_fetch_financials.py AAPL
uv run python sec/sec_fetch_transactions.py AAPL
uv run python sec/sec_fetch_signals.py AAPL 180
```

Output lines are prefixed with a data-type tag (e.g. `FILINGS_DATA:`, `FINANCIALS_DATA:`, `TRANSACTIONS_DATA:`) followed by JSON — same parse pattern as above.

The scripts cache responses under `data/edgar/` and share an aggregate
request budget. See [SEC setup and output contracts](sec/README.md).

---

## The Subprocess Pattern

All scripts follow the same convention so any caller (C++, Python, shell, cron) can use them identically:

1. Call `uv run python <script> <args>` with `cwd` set to this `scripts/` directory.
2. Scan stdout line by line for a line starting with `<TAG>:`.
3. Parse everything after the colon as JSON.
4. Any line not starting with a known tag is a log/debug line — ignore or print it.
5. Inspect `ERROR_DATA:` even on a nonzero exit. SEC errors include user guidance
   and technical details. A nonzero exit always indicates failure.

```python
import subprocess, json

def run_script(script: str, args: list[str], scripts_dir: str) -> dict | None:
    result = subprocess.run(
        ["uv", "run", "python", script, *args],
        capture_output=True, text=True, cwd=scripts_dir
    )
    for line in result.stdout.splitlines():
        for tag in ("OHLCV_DATA:", "FILINGS_DATA:", "FINANCIALS_DATA:", "TRANSACTIONS_DATA:", "INSIDER_SIGNALS_DATA:", "ERROR_DATA:"):
            if line.startswith(tag):
                return json.loads(line[len(tag):])
    return None
```
