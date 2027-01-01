# GUI Agent API

## Quick guide

The GUI listens on `127.0.0.1` at its configured `gui.api_port` (default `17100`).
Set `--api-port` to give a directly launched agent GUI its own port; port `0` disables the API.
Use a separate `--agent-host <scratch-dir>` for that GUI. The hosted GUI client allocates its
own port and screenshot directory. See [CONTRIBUTING.md](../CONTRIBUTING.md#running-the-gui-and-screenshots)
for isolation, allowed screenshot targets, and visual evidence rules.

```sh
scripts/dev/gui-shot.sh launch --build /absolute/path/to/worktree
scripts/dev/gui-shot.sh api GET /api/v1/state
scripts/dev/gui-shot.sh api POST /api/v1/symbol '{"symbol":"ETH-USD"}'
scripts/dev/gui-shot.sh api GET '/api/v1/operations/o1?waitMs=5000'
scripts/dev/gui-shot.sh shot symbol-check --after o1 --target window
scripts/dev/gui-shot.sh stop
```

The launch reply supplies the hosted GUI's `port` and `shotDir`. Use the `operationId` from
the POST reply in the wait and screenshot commands; `o1` is only an example. A wait may return
`pending` or `applied`, so poll until `rendered` before taking frame evidence. `shot --after`
waits for that operation's rendered frame and saves a PNG under the hosted session directory.
Use `--settle` when the heatmap must finish its current update. Show or focus a hidden dock
with `scripts/dev/gui-shot.sh docks show <id>` or `docks focus <id>` before capturing it.
The [host client](../scripts/dev/gui-shot.sh) also accepts `api GET|POST <path> [json]`.
Use `shot` for screenshots: the client's `api` command rejects any path containing
`screenshot`.

| Hosted GUI behavior | What the agent needs to know |
| --- | --- |
| Symbols | The host allows `BTC-USD`, `ETH-USD`, `SOL-USD`, `FARTCOIN-USD`, `PEPE-USD`, `DOGE-USD`, and `AVAX-USD` by default. `GUI_HOST_SYMBOLS` configures the list. A disallowed symbol returns `422 invalid_symbol`. |
| Safety and lifetime | Hosted mode disables trade commands. The host runs one GUI session at a time and stops it after 1800 seconds idle by default (`GUI_HOST_TTL_S`). |
| Dock profile | Hosted dock changes persist across sessions. Run `profile-reset` while stopped, or `launch --fresh-profile`, to clear that profile. |
| Heatmap range | Before a price is known, the hosted sensitivity range is 0.5..100 base units. With a price, it starts at 50000/price..10000000/price. Once visible liquidity is measured, the low end is at least 5% of the visible high and the high end is twice that high. |

## Wire format and errors

All times are UTC epoch milliseconds. Requests use HTTP/1.1 with `Host: localhost` or
`Host: 127.0.0.1`, optionally followed by a port. POST requires a nonempty JSON object,
`Content-Type: application/json`, and no query string. GET accepts no body. Unknown fields
and query parameters are rejected where the endpoint specifies them. Reads observe GUI-held
state; they do not fetch history.

Most successful replies use this envelope. `selectionEpoch`, operation IDs, frame IDs and
viewport versions are decimal strings where present. `meta.coverage` is `complete`, `partial`
or `unknown`; `meta.stale` follows the GUI connection. `meta.truncated` marks a limited result.
`sessionId` changes on each GUI run. `selectionEpoch` advances when symbol, timeframe,
or connection status changes; compare it across reads to detect a changed selection.

```json
{"ok":true,"meta":{"sessionId":"...","symbol":"BTC-USD","selectionEpoch":"1",
  "observedAtMs":0,"source":"gui-cache","stale":false,"coverage":"unknown",
  "truncated":false},"data":{}}
```

Errors have `{"ok":false,"error":{"code":"...","message":"..."}}`. All routes can return:

| HTTP | Code | Cause |
| --- | --- | --- |
| 400 | `bad_request`, `invalid_content_type`, `invalid_parameter` | Malformed request, wrong body, or invalid query use. |
| 403 | `forbidden_host`, `forbidden_origin` | Host is not loopback or the request has an Origin header. |
| 404, 405 | `not_found`, `method_not_allowed` | Unknown path or unsupported method. |
| 408 | `request_timeout` | A request did not complete before the server deadline. |
| 413, 431 | `body_too_large`, `request_too_large`, `headers_too_large` | Body exceeds 16 KiB, request 24 KiB, or headers 8 KiB. |
| 429 | `too_many_requests` | Eight connections are already open. |
| 500 | `response_too_large` | JSON response exceeds 1 MiB. |

Endpoint tables below name their additional errors. A GET `symbol` parameter, where allowed,
must equal the active symbol; a different symbol returns `409 symbol_mismatch`.

## State and schema

| Operation | Request | `data` response | Additional errors |
| --- | --- | --- | --- |
| `GET /api/v1/state` | Optional `symbol=<active-symbol>`. | `connected`, `serverConfigReady`, `lastSubscriptionRefusal`, `render`, `server`, `serverConfig`, `lastReceivedAtMs`, `layers`. | `400 invalid_parameter`; `409 symbol_mismatch`. |
| `GET /api/v1/schema` | No query. | `heatmapSettings` and `layers` maps keyed by accepted setting names. Each entry describes type, default, persistence, allowed values or bounds, and out-of-range behavior. | `400 invalid_parameter`. |

`state.render` has `frameP50Ms`, `frameP95Ms`, `rateHz`, and `idle`. `server` has `host`
and `port`. `serverConfig` contains `defaultSymbols`, `heatmap` (`configuredTimeframesMs`,
`servedTimeframesMs`, `activeTimeframeMs`, `retentionColumns`), `orderbook` (`tickSize`,
`bandPct`), and `candles` (`bpsFast`, `tickMultFast`, `silenceMsFast`, `volumeFast`,
`tickSize`, `coalesceMs`). An unadvertised server field is `null`, distinct from an
advertised empty array. `lastReceivedAtMs` has `heatmap`, `candles`, `book`, and `trades`.
`layers` reports `heatmap`, `candles`, `footprint`, `profiles`, `ladder`,
`wallRadar`, `profileMeasure`, `profileSquares`, `profileSession`, `profileNaked`,
`tpoTheme`, and the flow, CVD, and footprint setting keys in the
[layers table](#layers-and-profiles). `tpoPreset` appears in the layer POST reply.
`lastSubscriptionRefusal` is `null` or the latest refusal object with `symbol`,
`maxConnections`, and `message`.

The schema comes from the same definitions as settings and layer validation. Read it for
the current defaults, full descriptions, accepted time zones, and numeric clamp rules.

## Market snapshots

| Operation | Request | `data` response | Additional errors |
| --- | --- | --- | --- |
| `GET /api/v1/candles` | `startMs`, `endMs` (required, nonnegative, increasing), `timeframeMs` (required, positive), optional `limit` (default 500, max 2000), optional active `symbol`. | `bars` ordered by time and `nextStartMs` for pagination. Each bar has `startMs`, `endMs`, `open`, `high`, `low`, `close`, `volume`, `closed`, `seq` (string). | `400 invalid_parameter`; `409 symbol_mismatch`; `422 missing_parameter`, `invalid_parameter`, `invalid_range`, `invalid_limit`, `timeframe_unavailable`. |
| `GET /api/v1/book` | Optional `levels` (default 20, max 200) and active `symbol`. | `bestBid`, `bestAsk`, `spread`, `bids`, `asks`, `bandLimited`, `band`, `receivedAtMs`, `scanLimited`. Bids and asks contain `[price, qty]` pairs. | `400 invalid_parameter`; `409 symbol_mismatch`; `422 invalid_parameter`, `invalid_levels`. |
| `GET /api/v1/trades` | Optional `windowMs` (default 60000, max 900000), `limit` (default 100, max 1000), and active `symbol`. | `timeBasis:"received"`, newest-first `trades`, `summary`, `retentionLimited`. | `400 invalid_parameter`; `409 symbol_mismatch`; `422 invalid_parameter`, `invalid_limit`, `invalid_window`. |

| Snapshot | Reading the result |
| --- | --- |
| Candles | The query covers bar starts in `[startMs,endMs)`. It reads locally held bars without requesting history. `nextStartMs` is the next page's start or `null` when done. `meta.truncated` means more bars remain; coverage is `partial` with bars and `unknown` without them. |
| Book | Prices are bucket starts on the product tick; quantities are rounded to 1e-8. A two-sided book can have a spread of zero. Each side scans at most 16,384 occupancy words. `scanLimited:true` with a null best price does not prove that side is empty. |
| Trades | The GUI retains up to 10,000 rows for 15 minutes, by receive time. Rows have `receivedAtMs`, nullable `eventTimeMs` when the source timestamp is not positive, nullable `id` when empty, `side`, `price`, and `qty`. The summary covers all matches before the row limit: `count`, `buyQty`, `sellQty`, `unknownQty`, `deltaQty`, and nullable `vwap`. `meta.truncated` marks omitted rows. |

Book best prices, spread, band and receive time can be `null` until data arrives.

## Viewport and selection

| Operation | Request | `data` response | Additional errors |
| --- | --- | --- | --- |
| `GET /api/v1/viewport` | Optional active `symbol`. | `startMs`, `endMs`, `priceMin`, `priceMax`, linked `heatmapTimeframeMs` and `candleTimeframeMs`, `followLive`, `autoScale`, `lockMid`, `viewportVersion`, `widthPx`, `heightPx`, `zoom`, `drawn`. Unknown values are `null`. | `400 invalid_parameter`; `409 symbol_mismatch`. |
| `POST /api/v1/symbol` | `{"symbol":"BASE-QUOTE"}`; each uppercase alphanumeric part is 2..20 characters. An explicit US ticker uses `EQ:AAPL`. Host allowlists still apply. | `symbol`, `operationId`, `status`. A subscription switch can start as `pending`. | `422 invalid_body`, `invalid_symbol`; `503 chart_unavailable`; switch failure appears on the operation as `409 connection_cap`, `switch_timeout`, or `disconnected`. |
| `POST /api/v1/timeframe` | `heatmapTimeframeMs` and/or `candleTimeframeMs`: positive integer up to `2592000000` (calendar month), advertised in `state.serverConfig.heatmap.servedTimeframesMs`. If both are present they must match. | `linked:true`, both timeframe fields, `operationId`, `status`. | `422 invalid_body`, `invalid_field`, `invalid_timeframe`, `timeframe_mismatch`, `timeframe_unavailable`; `503 chart_unavailable`. |
| `POST /api/v1/viewport` | Nonempty subset of paired `startMs,endMs`, paired `priceMin,priceMax`, `followLive`, `autoScale`, `lockMid`; or `{"fit":"time"|"price"|"both"|"default"}`. | `viewportVersion`, `followLive`, `autoScale`, `lockMid`, optional `fit`, `operationId`, `status`. | `422 invalid_body`, `invalid_field`, `invalid_range`, `invalid_follow`, `invalid_auto_scale`, `invalid_lock_mid`, `invalid_fit`; `409 fit_unavailable`; `503 chart_unavailable`, `viewport_unavailable`. |

The viewport's top-level bounds are the stored view. `drawn` is the last frame's raster
camera: `startMs`, `endMs`, `priceMin`, `priceMax`, `rowPx`, `colPx`, and `dpr`. It is
`null` before a frame exists and can differ from the stored view during a zoom glide.
`colPx` is the actual device pixels per timeframe interval and can be below one;
`rowPx` is the integer price-row rung.

Read `meta.symbol` and the `axis` in the viewport and candle replies before interpreting positions.

- The live BTC chart has `meta.symbol` equal to `TICK:LIVE:BTC-USD`, `axis` equal to `tradeIds`,
  `unitsPerTradeId` equal to 1000, `product` equal to `BTC-USD` and `ticks` equal to 10, 100 or 1000.
  For N ticks and trade ID i the candle starts at `floor(i/N) * N * 1000`. Its exclusive end is
  another `N * 1000` units to the right. Both stored and drawn bounds, `startMs`, `endMs`,
  `nextStartMs` and `zoom.msPerPx` use these position units. Take `timeframeMs` for candle reads
  from the current `candleTimeframeMs`. On 100T it is `100000`. Omit the optional symbol or use
  the exact active key. Continue a truncated read at `nextStartMs` with the same end and step.
  The live chart advertises only `10000`, `100000` and `1000000`. Only its active projection can
  be read. The heatmap timeframe and an unpriced or obsolete drawn view are null.
- The live BTC 1 BTC chart has `meta.symbol` equal to `TICK:VOLUME:BTC-USD`, `axis` equal to
  `volumeGroups`, `interval` equal to `1 BTC`, `product` equal to `BTC-USD`, `satoshisPerGroup`
  equal to 100000000 and `unitsPerSlot` equal to 1000. Every priced group owns one equal slot
  and every unpriced range between or after shown groups owns one empty slot, whatever it hides.
  A slot is a place on the chart only. It has no trade count, trade ID, rank or duration, so the
  reply has no `ticks`, `unitsPerTradeId` or `unitsPerExecution`, and a slot's position cannot
  be computed from an ID. Bounds, `startMs`, `endMs`, `nextStartMs` and `zoom.msPerPx` use slot
  position units. Use `timeframeMs` equal to the current `candleTimeframeMs` (1000) for candle
  reads. It is the only advertised step and is not a duration.
  Each bar adds `state` (`forming`, `threshold` or `short`), `satoshis` (the exact sum of whole
  fills, including the crossing one), `trades` (every fill, also above 65,535),
  `firstTradeId` and `lastTradeId` as decimal strings, `firstMs` and `lastMs` (the exchange
  times of those two trades, so `lastMs` can be the earlier one) and `hourMs` (its UTC hour).
  `exchangeMs` equals `firstMs`. `volume` is the same amount as a rounded number.
  The reply also has `stream`, `generation`, `revision`,
  `groups`, `separators`, `retainedGroups` and `cropped`. One revision owns the bars, their
  positions and the separators together: compare `generation` and `revision` across pages and
  with the viewport, and read again when they differ. An unpriced slot returns no bar. Groups
  outside the delivered window (`cropped`) are omitted and are not gaps. The interval is
  chosen in the chart. `layers`, `heatmap/settings` and `lockMid:true` return `422 candles_only`.
  So does `timeframe` with the advertised 1000. Any other valid timeframe returns
  `422 timeframe_unavailable`. The key cannot be subscribed. After a change to or from this chart
  `drawn` is null until the new chart has been drawn.
- An offline BTC replay has `meta.symbol` equal to `TICK:BTC-USD`, `axis` equal to `executions`
  and `unitsPerExecution` equal to 1000. Its positions count verified execution ranks.
  Calendar and ordinary pair charts keep their time coordinates.
- A 1D stock chart names its `axis` in the viewport reply: `weekdays` when the picture skips Saturday
  and Sunday, `elapsed` when it does not. That is either the `skipStockWeekends` setting or a candle
  that no weekday can hold. `startMs`, `endMs` and `drawn` are real epoch milliseconds on both, in
  reads and writes. On `weekdays` a window that starts in a weekend starts on Monday 00:00 New York,
  one that ends there ends on Saturday 00:00, and one inside a weekend shows the weekday on each
  side. Read the viewport back for the bounds in use. `zoom.msPerPx` leaves the skipped time out.

A live projection includes its decimal-string `generation` and `revision`, and `stream` is
`syncing` or `live`. A syncing projection may already contain observed history. Recheck the
selection and revision when combining reads. On the trade ID chart each priced row includes
`exchangeMs` for its first observed ID, `observed`, `expected`, `conflicts`, `firstPresent`, `lastPresent` and
`coverage` (`complete`, `forming`, `partial`, `conflict`, `loading` or `unavailable`).
Only complete trade ID slots have `closed` true. Missing endpoints make the corresponding open or
close provisional. An entirely missing or quarantined slot has no row, price or clock.
An empty response cannot prove there were no trades.

Choose live tick sizes and 1 BTC in the chart interval control. These series identities cannot be
selected with `POST /api/v1/symbol`. On either live chart, numeric timeframe writes, layer and
heatmap writes and `lockMid:true` are refused. Supported viewport controls use the same
position units as reads. Returning to a clock interval restores ordinary controls.

`zoom` contains nullable `msPerPx` and `pricePerPx`. A viewport version changes when
stored bounds change; a resize alone does not advance it.

Time bounds must be nonnegative safe integers and increasing. Price bounds must be finite,
positive, and increasing. Explicit bounds cannot enable `followLive`; price bounds cannot
enable `autoScale` or `lockMid`. `lockMid:true` cannot accompany `autoScale:true`.
`fit` cannot accompany bounds or any of the three flags. `time` fits available history,
`price` enables auto price scale and fits visible candles, `both` fits both dimensions,
and `default` restores the live default view. A fit without the data it needs returns
`fit_unavailable` without changing the viewport. `lockMid` keeps the price window centered
on the book midpoint when possible. A timeframe change keeps the chart's time columns
at the same on-screen width, subject to viewport limits.

| Control | Current behavior |
| --- | --- |
| Explicit time bounds | Turn `followLive` off. |
| Omitted price bounds | Keep the current price range when auto scale is off. With auto scale on, visible candles refit it; without visible candles the range stays put. |
| `followLive:true` | Moves the time window to the live edge with its current span. Price follows the auto scale state above. |
| `autoScale:true` | Auto scale starts on in the chart. Explicitly enabling it releases `lockMid` and fits visible candles; without candles it centers the current span on the live price, preferring book midpoint, then last trade, then recent decoded price. |
| `lockMid` | Starts off. Enabling it turns auto scale off and centers on the book midpoint, falling back to the last trade for a one-sided book. |

## Heatmap

| Operation | Request | `data` response | Additional errors |
| --- | --- | --- | --- |
| `GET /api/v1/heatmap/state` | Optional active `symbol`. | Effective `settings`, `ui`, `service`, and live layer metrics including tick, presets, settlement, frame and memory statistics. | `400 invalid_parameter`; `409 symbol_mismatch`; `503 heatmap_unavailable`. |
| `POST /api/v1/heatmap/settings` | Nonempty subset of [settings keys](#heatmap-setting-keys), plus optional `persist` (boolean, default `true`). | The same heatmap state fields, `persist`, `operationId`, `status`. | `422 invalid_body`, `invalid_settings`; `503 chart_unavailable`. |
| `GET /api/v1/heatmap/walls` | Optional active `symbol`, time and price bounds, `tick`, `minQty`, `limit`; see below. | `basis`, `bandTick`, `tick`, `loadedRange`, `recordedColumns`, `missingColumns`, `unknownRows`, `range`, `note`, `walls`, `resting`. | `400 invalid_parameter`; `409 symbol_mismatch`, `selection_changed`; `422 invalid_parameter`, `invalid_limit`, `invalid_range`, `bad_tick`, `scan_limit`; `503 heatmap_unavailable`. |

`heatmap/state` supplies `tickUnits`, `tick`, `manualTickUnits`, `offeredPresets`,
`settled`, `drawnTimeframeMs`, `drawnTickUnits`, `indicatorText`, `residentBytes`,
`gpuBytes`, `liveVersion`, `liveAgeMs`, `liveAgeP50Ms`, `liveAgeP95Ms`,
`livePublishP95Ms`, `liveSamples`, `prepareMs`, `lastBinMs`, `gpuFrameMs`,
`slots`, `readySlots`, `loadingSlots`, `holding`, `errors`, `missingDraws`,
`tickChanges`, `snapshotVersion`, `controllerStats`, and `labels`. Layer values
may be `null` before the chart supplies them. `service`
contains `connected`, `availabilityReady`, `committedCpuBytes`, and `chunkRequests`, or
`null` if the service is absent. `ui` describes toolbar, telemetry and settings dialog
state. The read does not create a historical fetch or subscription.

`offeredPresets` is the same buildable tick list shown by the menu. Until W-0447
changes the storage grid, BTC-USD offers $1, $2, $5, $10, $20, $25, $50, $100,
$200 and ETH-USD offers the same list through $100; each is included only when
loaded data can build it. Other symbols keep the full preset policy.
If no tick in a temporary list is buildable, `offeredPresets` uses the original
buildable list. A saved buildable tick outside the menu remains selected and is
labelled hidden in the header and the Tick section of Chart Settings.

For walls, `from_ms`/`to_ms` or `startMs`/`endMs` select a half-open time range; the
`from_ms`/`to_ms` form requires both bounds. Duplicate forms of one bound are an error.
Without bounds the query uses the visible time range and a price range extended by one
view height on each side. `priceMin` and `priceMax` select overlapping cells. `tick`
must be positive and representable in source price units. `minQty` defaults to `0`
and must be nonnegative. `limit` defaults to 20, max 100, and applies to `walls` and to
`resting.levels` separately. `meta.truncated` is true when it left out rows of either that
met `minQty`: raise `limit`, raise `minQty` or narrow the range. It says nothing about
unknown or missing data, which `meta.coverage` covers. The scan reads held data
and caps work at 16 million candidate cells (time buckets times price bins, including
unheld buckets). `range` reports `{from_ms,to_ms,priceMin,priceMax}` for the effective
scan. `loadedRange` is the advertised recording availability, not a promise that the
GUI holds those chunks.

| Wall field | Meaning |
| --- | --- |
| `rank` | One-based rank by descending peak `qty`, then ascending peak bucket, price low, and side (bid first). |
| `priceLow`, `priceHigh`, `side` | One price cell and `bid` or `ask`; each cell and side appears at most once. |
| `qty`, `bucketStartMs`, `notional` | Peak aggregated resting size, the bucket of that peak, and peak size times the cell midpoint. |
| `meanQty` | Mean size over the row's known columns: the recorded columns where this row's cell is valid (not unknown and not still loading). Absent counts as zero and a size below `minQty` as itself, so moving `minQty` never changes it. |
| `columns`, `qualifyingMeanQty`, `qualifyingFraction` | Count of known columns with a positive dominant-side size of at least `minQty`; mean size over those columns; `columns` divided by known columns. |
| `firstSeenMs`, `lastSeenMs`, `forming` | First and last qualifying buckets; `forming` is always false on a chart: the candle still open has no average here. |

Each cell counts for its dominant side only: in a column where the other side is
larger, this side counts as zero. Unrecorded columns, unknown rows and cells still
loading never enter a denominator, so a row's known columns can be fewer than
`recordedColumns` even when `unknownRows` is false.
`minQty` only selects which walls are returned; rank, `qty`, `notional`, and the
seen times come from qualifying columns.

`walls` holds only time-weighted averages of closed columns (`basis`
`recording-twap-sum`). The candle still open is in neither `recordedColumns` nor
`missingColumns`, with or without a live column. A candle that has ended but whose
average is not finished is missing.

Below 1m (100 ms and 1 s) no depth is recorded. `walls` is always empty, every closed column in
the range is in `missingColumns`, `note` says so, and `resting` is the only depth. It is placed in
the bucket open now while an exchange time was seen in the last minute.

`resting` is what the chart draws in the now column: the live book at the time of the
answer, one observation and never an average (`basis` `live-book-instant`). It never
enters the peaks, means or counts in `walls`. It is `null` when the time range selects
neither the open candle nor, with Extend on, the extension to its right. The extension is
the same column repeated, so its levels appear once.

| `resting` field | Meaning |
| --- | --- |
| `status`, `reason` | `known` with `reason` null, or `unknown` with `no_book` (none received, or withdrawn by a disconnect or new subscription, or `tick` is not a whole multiple of the book's), `awaiting_candle` (nothing dated confirms the candle yet), `no_live_column`, or `unknown_prices` (no selected cell is wholly known). |
| `levels` | `rank`, `priceLow`, `priceHigh`, `side`, `qty`, `notional` per occupied cell, dominant side only, by descending `qty`. At least `minQty`, at most `limit`. `[]`: known, and nothing that size rests there. `null`: unknown. |
| `knownRange`, `unknownRows` | The wholly known prices. A cell inside without a level is empty (or below `minQty`, or past `limit`); a cell outside is unknown. `unknownRows` is true when a selected cell is outside. |
| `bucketStartMs`, `extendedToMs` | The candle the book is drawn in, and the time Extend repeats it to (`null`: off). |

`meta.coverage` is `complete` when no selected column is missing, no selected row is
unknown, `resting` is null or wholly known, and there is at least one recorded column or a
known book; `partial` when there is either; otherwise `unknown`. Walls describe
aggregated resting sizes, not individual orders.

### Heatmap setting keys

`GET /api/v1/schema` provides each key's built-in default and exact bounds. Numeric values
must be finite and safe; integer fields reject fractions. Values outside most numeric bounds
are clamped; the schema marks the fields that reject them. Unknown keys and wrong types
return `422 invalid_settings` without applying the patch. `persist:false` changes only
the current process. The reply reports normalized settings after validation.

| Keys | Type and meaning |
| --- | --- |
| `manualTick` | Positive integer price units; snaps to an offered preset for the selected symbol and timeframe. |
| `crossfadeMs`, `gpuCapBytes`, `uploadBudgetBytes`, `prefetchTiles`, `liveMinIntervalMs` | Integer timing and GPU budget controls. |
| `showBandEdges`, `smoothZoomOut`, `showTelemetry`, `extendHeatmap` | Boolean heatmap and UI controls. |
| `palettePreset` | `Tide` (default), `Electric`, `Fire`, `Ocean`, `Monochrome`, `Matrix`, or `Custom`. |
| `bidGradient`, `askGradient` | Arrays of 2..16 `{position,color}` stops, from position 0 to 1, with ordered positions and `#RRGGBB[AA]` colors. Alpha is last and defaults to opaque. Use `00` on the Low stop for a transparent start. |
| `sensitivityMin`, `sensitivityMax`, `opacity` | Numeric liquidity range and opacity controls. |
| `showTrades`, `tradesAboveCandles`, `showPriceLine` | Boolean trade bubbles and price line controls. |
| `crosshair` | Boolean pointer mode: `true` the crosshair (guides with price and time readouts; the vertical one stands on the hovered candle's wick), `false` the regular arrow. |
| `tradeMinNotional` | Number: `-1` for visible median, `0` for all trades, positive for a quote-currency minimum. |
| `bubblePlacement` | `individual`, `auto`, or `slot`; see [Trade bubbles](#trade-bubbles). |
| `bubblesOverFootprint` | `over` or `dim`. |
| `paperPositionStyle` | `tag` or `band`. |
| `skipStockWeekends` | Boolean; `true` leaves Saturday and Sunday out of 1D stock charts. The viewport's `axis` tells which axis is in use. |
| `showStockSessions` | Boolean shading of announced premarket, after-hours and overnight time on 15m and 4h stock charts. |
| `stockPremarketColor`, `stockAfterHoursColor`, `stockOvernightColor` | `#RRGGBB`. |
| `stockPremarketOpacity`, `stockAfterHoursOpacity`, `stockOvernightOpacity` | Numeric 0..1. Zero hides that session. |
| `timeZoneId` | `local`, `UTC`, or an available IANA ID listed by the schema. |
| `showLabels`, `labelCurrencySymbol` | Boolean heatmap label controls. |
| `labelCurrency` | `usd` or `asset`. |
| `textMinPx`, `textMaxPx`, `textPadPx` | Integer chart text sizing in logical pixels. |
| `candleUpColor`, `candleDownColor`, `candleWickColor` | `#RRGGBB`; wick also accepts `auto`. |
| `candleBodyOpacity`, `candleBodyFraction`, `volumeBandPercent`, `volumeOpacity` | Numeric candle and volume sizing. |
| `candleWickWidth`, `candleMaxBodyPx` | Integer candle widths. |
| `volumeUpColor`, `volumeDownColor` | `#RRGGBB` or `auto` to follow that candle colour. |
| `volumeConnected` | Boolean, default true. Adjacent bars meet at their time boundaries in both placements. False matches candle widths. Missing periods stay empty. |
| `volumeCustomWidth` | Boolean. True overrides `volumeConnected` with saved volume sizing. To start at the current candle width, send the candle fraction and cap as `volumeBodyFraction` and `volumeMaxBodyPx` in the same patch. |
| `volumeBodyFraction`, `volumeMaxBodyPx` | Custom volume sizing. Fraction 0.3..1 and integer cap 5..120 logical pixels. |
| `showVolumeBars` | Boolean. Show volume bars even when candles are hidden. |
| `volumePlacement` | `overlay` (default) uses `volumeBandPercent` on price. `pane` uses a separate pane below the optional flow footer, ordered by `paneOrder`. Hiding Volume keeps both sizes. |
| `volumePanePx` | Preferred separate pane height in logical pixels. Integer clamped to 24..400, default 64. |
| `candleStyle` | `candle`, `hollow`, or `line`. |
| `flowFooter`, `footprintNumbers`, `showLadder`, `showWallRadar` | Boolean flow, footprint and ladder controls. |
| `cvdStripPx`, `rsiStripPx` | Integer indicator height in logical pixels, clamped to 0..400. Zero hides the indicator. |
| `paneOrder` | Comma-separated permutation of `volume,cvd,rsi` (default), including hidden indicators. |
| `footerMode` | `exact` (default) for colored cells or `adaptive` for text. Visibility is independent. |
| `ladderWidthPx` | Integer ladder width in logical pixels. |
| `cvdReset` | `visible`, `day`, `week`, or `session`. |
| `cvdStyle` | `line` or `area`. |
| `cvdFillAnchor` | `auto`, `zero`, `edge`, or `none`. |
| `footprintFill` | `brightness` (default), `length`, or `both`. In split cells, bid extends left and ask right. Lengths always use the largest single-side volume across the whole grouped candle, including rows outside the visible price range. |
| `footprintIntensity` | `bar` or `window` sets the brightness scale only. |
| `footprintCandle` | `spine` or `full`. |
| `footprintDustNotional`, `wallMultiple` | Numeric footprint threshold and wall threshold multiplier. |
| `profileSquares` | `15m` or `30m`. |
| `profileSession` | `day`, `week`, `month`, or `sessions`. |
| `profileNaked` | `off`, `poc`, or `all`. |

### Trade bubbles

`showTrades` controls visibility. `bubblePlacement:"individual"` places executions at
exchange time and price. `"slot"` groups each bar and side at its volume-weighted price.
`"auto"` chooses between those forms from column width. `tradeMinNotional` filters by
price times asset size in the quote currency. `bubblesOverFootprint:"dim"` reduces bubble
opacity while footprint numbers draw. All of these keys are effective chart settings and
appear in `heatmap/state.settings`.

## Layers and profiles

| Operation | Request | `data` response | Additional errors |
| --- | --- | --- | --- |
| `POST /api/v1/layers` | Nonempty partial object of keys below. | `layers` map of resulting controls and looks, `operationId`, `status`. | `422 invalid_body`, `invalid_field`, `invalid_layer`; `503 chart_unavailable`. |
| `GET /api/v1/profiles` | Optional active `symbol`. | `status`, `profiles`; when the feed is available, also `error`, `unit`, `zone`, and cache accounting. | `400 invalid_parameter`; `409 symbol_mismatch`. |

| Layer keys | Values and effect |
| --- | --- |
| `heatmap`, `candles`, `footprint`, `profiles`, `ladder`, `wallRadar` | Boolean session toggles. Multiple primary layers may be on. Radar needs the ladder to be visible. |
| `profileMeasure` | `time` or `volume`; session look choice. |
| `tpoTheme` | `rainbow`, `calm`, `sage`, or `indigo`; saved look choice. |
| `tpoPreset` | `letters`, `blocks`, or `indigo`; saved look choice. |
| `profileSquares`, `profileSession`, `profileNaked` | Chart settings described in [Heatmap setting keys](#heatmap-setting-keys). |
| `flowFooter`, `cvdStripPx`, `cvdReset`, `cvdStyle`, `cvdFillAnchor` | Chart settings described in [Heatmap setting keys](#heatmap-setting-keys). |
| `footprintFill`, `footprintIntensity`, `footprintCandle`, `footprintDustNotional`, `footprintNumbers` | Chart settings described in [Heatmap setting keys](#heatmap-setting-keys). |
| `footprintRowMode` | `auto` (default) or `fixed`. Saves or releases the current Footprint increment for this chart, symbol and candle timeframe. |

To lock rows, first enable Footprint and wait for visible rows. In `GET /api/v1/state`
and the layers response, `layers.footprintRowStep` gives the raw price increment before
any display multiplier, or `null` when Auto has no uniform, buildable increment. `layers.footprintRowReason`
is empty when the rows are available. Otherwise it explains what prevents capture or
display. These two fields are read-only.

Send `{"footprintRowMode":"fixed"}` to `POST /api/v1/layers` to capture the increment
in the current view. Partial history can qualify when the visible rows agree. A new
lock without a valid increment returns `422 invalid_settings` and leaves the entire
patch unapplied. Repeating `fixed` keeps the saved increment. It remains visible in
the state even if the layer is hidden or incompatible data pauses the display.
Send `{"footprintRowMode":"auto"}` to release it in any of those states. The command
leaves the heatmap tick alone and is available only on the layers route.

The UI calls `auto` Adaptive and `fixed` Manual. **Footprint > Tick size** also
allows a specific compatible manual price. The API still captures the current
increment and reports the current selection immediately during a pan, even when
the chart key briefly defers a loading notice. In `heatmap/state`, divide
`manualTickUnits` by the price scale to compare the preset with `footprintRowStep`.
`tick` is the grid step chosen for the current view in price units. It can be coarser
than the preset at a wide zoom. `drawnTickUnits` identifies the last rendered
heatmap grid in integer units and can be stale while that layer is hidden.
The quote dust threshold limits printed side amounts, or combined row activity in a
narrow strip. The 0.01 base-unit floor remains in effect at a zero quote threshold.
Neither threshold changes the flow footer totals.

In a hosted GUI, enable the feed with `POST /api/v1/layers` and `{"profiles":true}`.
Until then, the GET result has `status:"disabled"` and an empty array. With a feed, status is
`building`, `ready`, or `unavailable`.
Available results include `unit`, `zone`, `slabBytes`, `slabBudget`, `slabCount`,
`chunkBytes`, and `chunkWantedBytes`. The `profiles` array contains visible sessions.
Each profile has `title`, `startMs`, `endMs`, `periodLenMs`, `tickUnits`, `priceScale`,
`baseScale`, `time`, `volume`, `naked`, `periods`, and `coverage`. `time` and `volume`
each hold `total`, `unlocatedVolume`, `extremes`, `initialBalance`, and `valueArea`.
`naked.time` and `naked.volume` hold nullable `poc`, `vah`, and `val` runs.
`periods` has `count`, `traded`, and `occupiedRows`. `coverage` has `state`,
`completeMinutes`, `unrecordedMinutes`, `partialMinutes`, and `buildingMinutes`.
Counts and price units are integers; use an integer-preserving JSON parser for large values.

| Profile value | Shape and interpretation |
| --- | --- |
| `valueArea` | `null` or `{pocRow,lowRow,highRow}`. |
| `extremes`, `initialBalance` | `null` or `{lowRow,highRow}`. Row bounds are inclusive. |
| `naked.time/volume.poc/vah/val` | `null` or `{row,price2,fromMs,toMs,end}`. `end` is `touched`, `open`, or `unresolved`; a touch ends at the first later minute trading at that price, open reaches known data end, unresolved meets a data gap. |
| Price units | Row `r` spans `[r*tickUnits/priceScale,(r+1)*tickUnits/priceScale)`. A naked level's price is `price2/(2*priceScale)`. Divide integer volume by `baseScale` for base units. |

## Docks and input

| Operation | Request | `data` response | Additional errors |
| --- | --- | --- | --- |
| `GET /api/v1/docks` | No query. | `visible`: map of available dock IDs to boolean visibility. | `400 invalid_parameter`; `503 docks_unavailable`. |
| `POST /api/v1/docks` | Exactly one of `{"visible":{"id":true}}` (nonempty partial map) or `{"focus":"id"}`; optional boolean `persist` (default `false`). | Resulting `visible` map, effective `persist`, `operationId`, `status`. | `422 invalid_body`, `invalid_field`, `invalid_docks`, `unknown_dock`, `hide_all_docks`, `candles_only`. |
| `POST /api/v1/input` | `kind`, `target`, `x`, `y`; wheel also requires `deltaY`; optional `modifiers`. | `kind`, `target`, `operationId`, `status`. | `422 invalid_body`, `invalid_field`, `invalid_kind`, `invalid_target`, `invalid_position`, `invalid_delta`, `invalid_modifiers`; `409 no_drag`, `drag_active`; `503 chart_unavailable`, `input_unavailable`. |

Dock IDs are `heatmap`, `orderBook`, `watchlist`, `sec`, `copenet`, `stockChart`,
`paperTrading`, and `telemetry` when those docks exist. A dock behind an inactive tab
can still report `true`. `focus` hides other docks and raises the chosen dock.
At least one dock must remain visible. Hosted GUI dock changes always persist to the
host's dock profile, so the response may report `persist:true` even if omitted.

While an equity is selected, `orderBook` reports `false`. A request to show or
focus it returns `422 candles_only` and leaves every dock unchanged. Hiding it
explicitly or focusing another dock keeps it hidden on return to crypto.
These changes follow the usual persistence rules. Updates to other docks alone
preserve the Order Book preference.

Input `kind` is `wheel`, `dragStart`, `dragMove`, `dragEnd`, `click`, or `doubleClick`.
`target` is `chart`, `priceAxis`, `timeAxis`, `volume`, `cvd`, `rsi`, `footer`, or `header`.
Coordinates are finite, nonnegative logical pixels relative to that target's top-left,
strictly inside its visible region and at most 1,000,000 at decode time. A hidden pane
returns `input_unavailable`. The `volume`, `cvd` and `rsi` targets include each
indicator’s value gutter, aligned with the price-axis column. A drag in that gutter
scales only that indicator. A double-click there restores automatic scaling.
The `volume` target is unavailable in overlay mode. Start a drag near an indicator’s
top divider to resize it, or inside the plot away from either divider to pan time.
Coordinates follow the target's current position as the divider moves. For example,
with a 64 px Volume pane and enough space, use `dragStart` at `y=1`, `dragMove` at
`y=13`, then `dragEnd` at `y=1` relative to the moved pane to save a 52 px height.
Wheel `deltaY` is a nonzero integer in `-12000..12000`
(120 is one notch); omit it for other kinds. `modifiers` is a distinct array of
`shift`, `control`, `alt`, and `meta`. Drags use the left button; move and end require
an active drag on the same target. The GUI releases an idle drag after 10 seconds.
Wheel zoom glides to its rung over about 130 ms. An operation can acknowledge a frame
mid-glide. Wait about 150 ms, or until `viewport.drawn` stops changing, before taking
evidence of the settled view.

## Operations and screenshots

Both screenshot routes leave the clipboard unchanged. This also applies to
`/api/v1/input` events that activate the chart camera, including the automatic
release of an idle drag. In agent-host mode the chart camera and Screenshot
menu command also save files only.

Portfolio has no Agent API dock or data endpoint. Agent-host mode disables
Webull loading. After the owner loads a broker snapshot, both screenshot
routes reject `main` and `window` for the rest of the session with
`500 screenshot_failed` and message `private_portfolio`, including when
the dock is masked or hidden. Individual retained widget targets still work.

| Operation | Request | Response | Additional errors |
| --- | --- | --- | --- |
| `GET /api/v1/operations/<id>` | Operation ID from a POST; optional `waitMs` (0..5000, default 0). | Envelope `data`: `operationId`, `status`, `viewportVersion`; `frameId` when rendered. | `400 invalid_parameter`; `422 invalid_wait`; `404 unknown_operation`; `409` with the failed operation's code. |
| `GET /api/v1/screenshot` | Optional `name` (up to 80 ASCII letters, digits, `_`, `-`, `.`), `target`, `afterOperation`, `waitMs` (0..5000, default 0). | Flat JSON: `ok`, saved `path`, `target`, decimal-string `frameId`, `viewportVersion`, `selectionEpoch`. | `400 invalid_parameter`; `422 invalid_name`, `invalid_target`, `invalid_operation`, `invalid_wait`; `403 forbidden_in_agent_host`, `forbidden_path`; `404 unknown_operation`; `408 render_timeout`; `409 operation_not_rendered` or failed operation code; `429 screenshot_rate_limited`; `500 screenshot_failed`. |
| `GET /screenshot` | Optional `name` and `target` query values. | Same flat screenshot response. | `403 forbidden_in_agent_host`, `forbidden_path`; `422 invalid_target`; `429 screenshot_rate_limited`; `500 screenshot_failed`. |

POSTs return IDs of the form `o<N>` with `status:"applied"` when accepted, or
`"pending"` while a symbol subscription is in flight. Poll until `"rendered"`.
Every new POST supersedes earlier `applied` or `pending` operations of the same kind.
A guarded screenshot after a superseded ID returns `409 operation_not_rendered`.
Failed symbol switches return their error on operation read. A switch can take about
five seconds before `switch_timeout`. An offline symbol selection stays `pending`
until reconnect; a failed switch restores the last working chart.
`waitMs` waits for a rendered frame but returns the current `pending` or `applied`
status if the wait expires. The server retains the newest 256 operations.
An acknowledged frame orders the control and rendering. It does not promise complete
historical data, and a hidden chart may leave an operation applied without a frame.

Use `target=window` for the Sentinel window or `target=heatmap` for the chart.
Other widget targets are `orderBook`, `watchlist`, `stockChart`, `paperTrading`, `sec`,
`copenet`, `telemetry`, `statusBar`, `toolbar`, `chartmenu`, and `settings` or
`settings:<section>`. The section can be `Chart`, `Candles`, `Volume`, `Heatmap`, `Footprint`,
`Order Flow`, `Trades`, `TPO`, `Tick`, or `Advanced`. Encode spaces as `%20` in URLs, for
example `target=settings:Order%20Flow`. Older targets still work. `Look` opens Heatmap,
`Live` opens the refresh controls in Tick, and `Budgets` and `Debug` open the corresponding
groups in Advanced. Show a hidden dock first.
`main` is a screen-region target allowed only outside agent-host mode; agents must use
the Sentinel widget targets above. `afterOperation` makes the v1 route wait for the
operation's frame before capture. The process accepts at most one screenshot per second.
The v1 route defaults `waitMs` to 0: a guarded shot still waiting for a frame returns
`408 render_timeout` immediately. `gui-shot.sh shot --after` supplies `waitMs=5000`.
`500 screenshot_failed` includes a cause in `error.message`: a hidden dock reports
`<target>_not_visible`; other causes include `toolbar_not_visible`, `window_not_visible`,
`settings_unavailable`, `widget_target_unavailable`, and `grab_failed`. The telemetry
dock refreshes before capture.
The `/screenshot` route does not support a frame guard; use `/api/v1/screenshot` or
the host client's `shot --after` for frame evidence.
