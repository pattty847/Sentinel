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

## Wire format and errors

All times are UTC epoch milliseconds. Requests use HTTP/1.1 with `Host: localhost` or
`Host: 127.0.0.1`, optionally followed by a port. POST requires a nonempty JSON object,
`Content-Type: application/json`, and no query string. GET accepts no body. Unknown fields
and query parameters are rejected where the endpoint specifies them. Reads observe GUI-held
state; they do not fetch history.

Most successful replies use this envelope. `selectionEpoch`, operation IDs, frame IDs and
viewport versions are decimal strings where present. `meta.coverage` is `complete`, `partial`
or `unknown`; `meta.stale` follows the GUI connection. `meta.truncated` marks a limited result.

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

Trade rows contain `receivedAtMs`, nullable `eventTimeMs` and `id`, `side`, `price`, and
`qty`. The summary covers all matches before the row limit: `count`, `buyQty`, `sellQty`,
`unknownQty`, `deltaQty`, and nullable `vwap`. `meta.truncated` indicates omitted rows.
Book prices, spread, band and receive time can be `null` until data arrives.

## Viewport and selection

| Operation | Request | `data` response | Additional errors |
| --- | --- | --- | --- |
| `GET /api/v1/viewport` | Optional active `symbol`. | `startMs`, `endMs`, `priceMin`, `priceMax`, linked `heatmapTimeframeMs` and `candleTimeframeMs`, `followLive`, `autoScale`, `lockMid`, `viewportVersion`, `widthPx`, `heightPx`, `zoom`, `drawn`. Unknown values are `null`. | `400 invalid_parameter`; `409 symbol_mismatch`. |
| `POST /api/v1/symbol` | `{"symbol":"BASE-QUOTE"}`; each uppercase alphanumeric part is 2..20 characters. | `symbol`, `operationId`, `status`. A subscription switch can start as `pending`. | `422 invalid_body`, `invalid_symbol`; `503 chart_unavailable`; switch failure appears on the operation as `409 connection_cap`, `switch_timeout`, or `disconnected`. |
| `POST /api/v1/timeframe` | `heatmapTimeframeMs` and/or `candleTimeframeMs`: positive integer at most `INT_MAX`, advertised in `state.serverConfig.heatmap.servedTimeframesMs`. If both are present they must match. | `linked:true`, both timeframe fields, `operationId`, `status`. | `422 invalid_body`, `invalid_field`, `invalid_timeframe`, `timeframe_mismatch`, `timeframe_unavailable`; `503 chart_unavailable`. |
| `POST /api/v1/viewport` | Nonempty subset of paired `startMs,endMs`, paired `priceMin,priceMax`, `followLive`, `autoScale`, `lockMid`; or `{"fit":"time"|"price"|"both"|"default"}`. | `viewportVersion`, `followLive`, `autoScale`, `lockMid`, optional `fit`, `operationId`, `status`. | `422 invalid_body`, `invalid_field`, `invalid_range`, `invalid_follow`, `invalid_auto_scale`, `invalid_lock_mid`, `invalid_fit`; `409 fit_unavailable`; `503 chart_unavailable`, `viewport_unavailable`. |

The viewport's top-level bounds are the stored view. `drawn` is the last frame's raster
camera: `startMs`, `endMs`, `priceMin`, `priceMax`, `rowPx`, `colPx`, and `dpr`. It is
`null` before a frame exists and can differ from the stored view during a zoom glide.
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

## Heatmap

| Operation | Request | `data` response | Additional errors |
| --- | --- | --- | --- |
| `GET /api/v1/heatmap/state` | Optional active `symbol`. | Effective `settings`, `ui`, `service`, and live layer metrics including tick, presets, settlement, frame and memory statistics. | `400 invalid_parameter`; `409 symbol_mismatch`; `503 heatmap_unavailable`. |
| `POST /api/v1/heatmap/settings` | Nonempty subset of [settings keys](#heatmap-setting-keys), plus optional `persist` (boolean, default `true`). | The same heatmap state fields, `persist`, `operationId`, `status`. | `422 invalid_body`, `invalid_settings`; `503 chart_unavailable`. |
| `GET /api/v1/heatmap/walls` | Optional active `symbol`, time and price bounds, `tick`, `minQty`, `limit`; see below. | `basis`, `bandTick`, `tick`, `loadedRange`, `recordedColumns`, `missingColumns`, `unknownRows`, `range`, `note`, `walls`. | `400 invalid_parameter`; `409 symbol_mismatch`, `selection_changed`; `422 invalid_parameter`, `invalid_limit`, `invalid_range`, `bad_tick`, `scan_limit`; `503 heatmap_unavailable`. |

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

For walls, `from_ms`/`to_ms` or `startMs`/`endMs` select a half-open time range; the
`from_ms`/`to_ms` form requires both bounds. Duplicate forms of one bound are an error.
Without bounds the query uses the visible time range and a price range extended by one
view height on each side. `priceMin` and `priceMax` select overlapping cells. `tick`
must be positive and representable in source price units. `minQty` defaults to `0`
and must be nonnegative. `limit` defaults to 20, max 100. The scan reads held data
and caps work at 16 million cells. `range` reports the effective time and price range.
Each wall has `rank`, `bucketStartMs`, `priceLow`, `priceHigh`, `side`, `qty`,
`notional`, `forming`, `meanQty`, `firstSeenMs`, `lastSeenMs`, and `columns`.
These are aggregated resting sizes per price cell and side, not individual orders.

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
| `palettePreset` | `Electric`, `Fire`, `Ocean`, `Monochrome`, `Matrix`, or `Custom`. |
| `bidGradient`, `askGradient` | Arrays of 2..16 `{position,color}` stops, from position 0 to 1, with ordered positions and `#RRGGBB[AA]` colors. |
| `sensitivityMin`, `sensitivityMax`, `opacity` | Numeric liquidity range and opacity controls. |
| `showTrades`, `tradesAboveCandles`, `showPriceLine` | Boolean trade bubbles and price line controls. |
| `tradeMinNotional` | Number: `-1` for visible median, `0` for all trades, positive for a quote-currency minimum. |
| `bubblePlacement` | `individual`, `auto`, or `slot`; see [Trade bubbles](#trade-bubbles). |
| `bubblesOverFootprint` | `over` or `dim`. |
| `paperPositionStyle` | `tag` or `band`. |
| `timeZoneId` | `local`, `UTC`, or an available IANA ID listed by the schema. |
| `showLabels`, `labelCurrencySymbol` | Boolean heatmap label controls. |
| `labelCurrency` | `usd` or `asset`. |
| `textMinPx`, `textMaxPx`, `textPadPx` | Integer chart text sizing in logical pixels. |
| `candleUpColor`, `candleDownColor`, `candleWickColor` | `#RRGGBB`; wick also accepts `auto`. |
| `candleBodyOpacity`, `candleBodyFraction`, `volumeBandPercent`, `volumeOpacity` | Numeric candle and volume sizing. |
| `candleWickWidth`, `candleMaxBodyPx` | Integer candle widths. |
| `showVolumeBars` | Boolean candle volume display. |
| `candleStyle` | `candle`, `hollow`, or `line`. |
| `flowFooter`, `footprintNumbers`, `showLadder`, `showWallRadar` | Boolean flow, footprint and ladder controls. |
| `cvdStripPx`, `ladderWidthPx` | Integer strip and ladder widths in logical pixels. |
| `cvdReset` | `visible`, `day`, `week`, or `session`. |
| `cvdStyle` | `line` or `area`. |
| `cvdFillAnchor` | `auto`, `zero`, `edge`, or `none`. |
| `footprintIntensity` | `bar` or `window`. |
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
| `footprintIntensity`, `footprintCandle`, `footprintDustNotional`, `footprintNumbers` | Chart settings described in [Heatmap setting keys](#heatmap-setting-keys). |

When the profile feed is disabled, its GET result has `status:"disabled"` and an
empty array. With a feed, status is `building`, `ready`, or `unavailable`.
Available results include `unit`, `zone`, `slabBytes`, `slabBudget`, `slabCount`,
`chunkBytes`, and `chunkWantedBytes`. The `profiles` array contains visible sessions.
Each profile has `title`, `startMs`, `endMs`, `periodLenMs`, `tickUnits`, `priceScale`,
`baseScale`, `time`, `volume`, `naked`, `periods`, and `coverage`. `time` and `volume`
each hold `total`, `unlocatedVolume`, `extremes`, `initialBalance`, and `valueArea`.
`naked.time` and `naked.volume` hold nullable `poc`, `vah`, and `val` runs.
`periods` has `count`, `traded`, and `occupiedRows`. `coverage` has `state`,
`completeMinutes`, `unrecordedMinutes`, `partialMinutes`, and `buildingMinutes`.
Counts and price units are integers; use an integer-preserving JSON parser for large values.

## Docks and input

| Operation | Request | `data` response | Additional errors |
| --- | --- | --- | --- |
| `GET /api/v1/docks` | No query. | `visible`: map of available dock IDs to boolean visibility. | `400 invalid_parameter`; `503 docks_unavailable`. |
| `POST /api/v1/docks` | Exactly one of `{"visible":{"id":true}}` (nonempty partial map) or `{"focus":"id"}`; optional boolean `persist` (default `false`). | Resulting `visible` map, effective `persist`, `operationId`, `status`. | `422 invalid_body`, `invalid_field`, `invalid_docks`, `unknown_dock`, `hide_all_docks`. |
| `POST /api/v1/input` | `kind`, `target`, `x`, `y`; wheel also requires `deltaY`; optional `modifiers`. | `kind`, `target`, `operationId`, `status`. | `422 invalid_body`, `invalid_field`, `invalid_kind`, `invalid_target`, `invalid_position`, `invalid_delta`, `invalid_modifiers`; `409 no_drag`, `drag_active`; `503 chart_unavailable`, `input_unavailable`. |

Dock IDs are `heatmap`, `orderBook`, `watchlist`, `sec`, `copenet`, `stockChart`,
`paperTrading`, and `telemetry` when those docks exist. A dock behind an inactive tab
can still report `true`. `focus` hides other docks and raises the chosen dock.
At least one dock must remain visible. Hosted GUI dock changes always persist to the
host's dock profile, so the response may report `persist:true` even if omitted.

Input `kind` is `wheel`, `dragStart`, `dragMove`, `dragEnd`, `click`, or `doubleClick`.
`target` is `chart`, `priceAxis`, `timeAxis`, `cvd`, `footer`, or `header`.
Coordinates are finite, nonnegative logical pixels relative to that target's top-left,
strictly inside its visible region and at most 1,000,000 at decode time. A hidden pane
returns `input_unavailable`. Wheel `deltaY` is a nonzero integer in `-12000..12000`
(120 is one notch); omit it for other kinds. `modifiers` is a distinct array of
`shift`, `control`, `alt`, and `meta`. Drags use the left button; move and end require
an active drag on the same target. The GUI releases an idle drag after 10 seconds.

## Operations and screenshots

| Operation | Request | Response | Additional errors |
| --- | --- | --- | --- |
| `GET /api/v1/operations/<id>` | Operation ID from a POST; optional `waitMs` (0..5000, default 0). | Envelope `data`: `operationId`, `status`, `viewportVersion`; `frameId` when rendered. | `400 invalid_parameter`; `422 invalid_wait`; `404 unknown_operation`; `409` with the failed operation's code. |
| `GET /api/v1/screenshot` | Optional `name` (up to 80 ASCII letters, digits, `_`, `-`, `.`), `target`, `afterOperation`, `waitMs` (0..5000). | Flat JSON: `ok`, saved `path`, `target`, decimal-string `frameId`, `viewportVersion`, `selectionEpoch`. | `400 invalid_parameter`; `422 invalid_name`, `invalid_target`, `invalid_operation`, `invalid_wait`; `403 forbidden_in_agent_host`, `forbidden_path`; `404 unknown_operation`; `408 render_timeout`; `409 operation_not_rendered` or failed operation code; `429 screenshot_rate_limited`; `500 screenshot_failed`. |
| `GET /screenshot` | Optional `name` and `target` query values. | Same flat screenshot response. | `403 forbidden_in_agent_host`, `forbidden_path`; `422 invalid_target`; `429 screenshot_rate_limited`; `500 screenshot_failed`. |

POSTs return `status:"applied"` when accepted, or `"pending"` while a symbol
subscription is in flight. Poll the operation until `"rendered"`. An operation can
also become `"superseded"`; failed symbol switches return their error on read.
`waitMs` waits for a rendered frame but returns the current `pending` or `applied`
status if the wait expires. The server retains the newest 256 operations.
An acknowledged frame orders the control and rendering. It does not promise complete
historical data, and a hidden chart may leave an operation applied without a frame.

Use `target=window` for the Sentinel window or `target=heatmap` for the chart.
Other widget targets are `orderBook`, `watchlist`, `stockChart`, `paperTrading`, `sec`,
`copenet`, `telemetry`, `statusBar`, `toolbar`, `chartmenu`, and `settings` or
`settings:Chart|Tick|Look|Budgets|Live|Debug|TPO`. Show a hidden dock first.
`main` is a screen-region target allowed only outside agent-host mode; agents must use
the Sentinel widget targets above. `afterOperation` makes the v1 route wait for the
operation's frame before capture. The process accepts at most one screenshot per second.
The `/screenshot` route does not support a frame guard; use `/api/v1/screenshot` or
the host client's `shot --after` for frame evidence.
