# SEC reports and insider signals

The SEC Filing Viewer and stock chart use four short-lived Python helpers.
Install the dependencies with `uv sync --project scripts --locked` from the
repository root. Development uses the adjacent CopeTech-Edgar checkout.
The macOS package ships a wheel built from a release tag. Both use the
`copetech_sec.EdgarClient` interface from CopeTech-Edgar 0.2.0.

## Identify SEC requests

In Tools → Open SEC Filing Viewer, select **Set SEC contact**. Supply your
real name or organization and a working contact email. **Use contact** keeps
them for this session. **Remember on this device** explicitly stores them
in plain text. **Forget contact** removes local settings and ends the session
override. See [configuration](../../docs/CONFIG.md#sec-contact) for scope.

The [SEC EDGAR access guidance](https://www.sec.gov/search-filings/edgar-search-assistance/accessing-edgar-data)
and [developer resources](https://www.sec.gov/about/developer-resources) describe the
identifying User-Agent and the aggregate limit of 10 requests a second.
For command-line use, supply `SEC_API_USER_AGENT` through the environment
as `<name or organization> <contact email>` without the angle brackets.
A versioned name followed by the email in parentheses is accepted too.
No credentials or API key are needed. Do not put personal contact information
in a repository, a command argument or a screenshot.

The GUI runs the interpreter under `scripts/.venv` directly. It sends the
identity in the SEC helper's environment. Missing or malformed contact
information is rejected before a request. The provider writes its cache
under `scripts/data/edgar` when run from the scripts directory. In a hosted GUI
session the helper runs in the isolated host data directory instead.
A retrieval time describes when a result was assembled and can include
cached SEC data. It does not imply a new fetch from the SEC.

## Commands and output

Run these entry points with the scripts environment from `scripts/`.

| Command after `uv run python` | Output prefix | Payload |
|---|---|---|
| `sec/sec_fetch_filings.py TICKER [FORM]` | `FILINGS_DATA:` | Symbol, items and metadata |
| `sec/sec_fetch_transactions.py TICKER` | `TRANSACTIONS_DATA:` | Form 4 transactions |
| `sec/sec_fetch_signals.py TICKER [DAYS]` | `INSIDER_SIGNALS_DATA:` | Stock overlay signal payload |
| `sec/sec_fetch_financials.py TICKER` | `FINANCIALS_DATA:` | Company summary and canonical statement comparisons |

Filing results use `symbol`, `items` and `metadata`. Each item carries the provider's
`filing_date`, `form`, `primary_document_description`, `primary_document`, `accession_no`
and source `url`. Metadata includes `retrievedAt`, `daysBack`, `sourceFiles`,
`warnings` and `truncated`. The viewer shows the newest 500 matches at most
and identifies partial results. The 10-K window spans 730 days, 10-Q spans
365, and other single forms span 90. Form 4 includes amendments. Omitting the
form or choosing **All listed** searches 10-K, 10-Q, 8-K, 4 and 4/A over
730 days. An unknown ticker or missing submissions yields an actionable error.

Each helper emits one tagged JSON line. Failures use `ERROR_DATA:` with
`error` for user guidance and `details` for diagnostics, plus a nonzero exit.
The viewer and the stock chart's insider overlay offer **Show details** and
**Copy Details**, including the process exit and captured stderr. The helpers
mark diagnostics that exceed 196,608 characters. The process limits are 90
seconds, 8 MiB stdout and 256 KiB stderr. Exceeding a limit reports an error.
Cancel closes stdin to unwind Python and release HTTP sessions.
A hung helper gets a further two seconds before the process tree is stopped.

The provider spaces HTTP attempts, including retries and archive calls, by
at least 250 ms. SQLite locks in `~/.cache/Sentinel/sec` limit helpers sharing
a home directory to one stock overlay and one report at a time. That budgets
eight attempts per second across these helpers. Coordinate other tools and
machines using the same network separately. A 403 stops immediately. Review
the contact and wait before retrying. The provider backs off on 429 and 503.
The viewer never retries a failed helper on its own.

## Compare financial periods

Choose **Fetch Financials** in the SEC Filing Viewer. The dock shows the
latest annual snapshot, or quarterly data if no annual values are available.
Widen the dock to see the previous period alongside it. Select a metric and
choose **Compare periods** or double-click its row.

In the comparison window, select **Income**, **Balance sheet** or **Cash flow**
and choose **Annual** or **Quarterly**. Selecting any value or row label charts
that metric on a scale that includes zero. Hover over a bar for its exact value.
The arrow keys move through dates and metrics. **Sources** or Enter reveals
the filing dates, accession numbers, concepts, calculation notes and available
quality flags. Bars and the columns beneath them share the same period ends.
Negative values extend below zero. A dash indicates an unavailable observation.
An asterisk marks a derived value. EPS uses dollars per share and diluted
shares are weighted averages.

**R&D expense** follows gross profit when the company reports it for the chosen
cadence. Some companies report only a narrower amount that leaves out the cost
of in-process research bought in acquisitions. The cell detail and **Sources**
then read "Excludes acquired in-process R&D cost". A derived fourth quarter can
combine an annual amount of one kind with quarters of the other. It then reads
"Some sources exclude acquired in-process R&D cost", and **Sources** marks each
narrower filing. Treat that quarter with care, because acquired cost from the
whole year can fall into it.

Use the normal Copy shortcut on a cell for its unscaled amount. **Copy table**
copies tab-separated raw amounts, their units, ISO dates and a second section
identifying reported and derived values with their availability dates.
The **Latest values** tab also includes summary observations without a
comparable series, such as investing and financing cash flows. Their dates may
differ. A missing unit reads **Unknown**. The summary uses only the actual
observation date because its fiscal labels can describe a different filing.

### Data contract

The helper adds `statements` and `assembledAt` to the existing top-level summary.
Each line has a metric, group, label, unit and up to six annual and eight
quarterly observations. Dates align within each statement by the union of
economic period ends, newest periods retained. Ambiguous duplicate windows for
one metric and end date are omitted with a warning. The original source facts,
quality flags, derivation, period start and availability date accompany each
value. Availability is the date of public evidence, which may be later than
the accounting date. These comparisons are unsuitable for pricing backtests.

The helper uses `client.financials.series()` with canonical basis, period-end
alignment and provenance. It leaves accounting calculations such as fourth
quarters and free cash flow to CopeTech-Edgar. For `rnd_expense` the provider
prefers `ResearchAndDevelopmentExpense` for each period and falls back to
`ResearchAndDevelopmentExpenseExcludingAcquiredInProcessCost`. It adds no
quality flag for the fallback, so the viewer reads the concept from each
value's sources. Coverage depends on standard
SEC Company Facts concepts and the provider's supported units. Estimates,
price multiples and trailing periods are outside the comparison.

One client memoizes the issuer's Company Facts snapshot for the duration of a
single helper request. The provider still applies its daily file cache and
local series ledger. A failed file-cache write cannot turn each metric into
another HTTP request. Switching statements, periods and selections is local.

## Verification

For an offline check from `scripts/sec`, run
`../.venv/bin/python -B -m unittest test_sec_requests test_form4_signals`.
The tests use the installed provider with simulated HTTP and local temporary
caches. They do not need a real contact.

To verify live access with authorization, enter the contact directly in the
viewer and leave **Remember** unchecked. Select AAPL and 10-K, then click
**Fetch Filings**. Confirm a dated annual filing and the 730-day coverage.
If the SEC denies the request, check **Show details** for the status and
endpoint before retrying. Avoid sharing the contact editor in captures.
