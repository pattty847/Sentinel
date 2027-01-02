# Sentinel configuration

Sentinel uses two YAML configs: server (authoritative for data and trading) and client (UI and rendering). Each has an optional override file that is not tracked in git.

## Files and load order

| Role | Default | Override (optional) |
|------|---------|---------------------|
| Server | `config/server_config.yaml` | `config/.server_config.yaml` (overrides default) |
| Client | `config/client_config.yaml` | `config/.client_config.yaml` (overrides default) |

Copy the defaults to the override names to customize; override values take precedence.

`sentinel-server` starts normally with no arguments. Add `--require-recording` to require
recording in the configured directory (exit 75 if unavailable). With or without that flag,
`-h` or `--help` prints usage to stdout and exits 0. Any unsupported argument, even alongside
help, prints usage to stderr and exits 2. Both paths exit before logging or loading config.

`server.bind_address` is a string that selects the stream listener's numeric IPv4 or IPv6
address (default `"127.0.0.1"`, port 8080). The existing flat server config uses the equivalent
top-level `bind_address` key; a wrapped config places it under `server:`. An invalid address
or an address not assigned to a local interface is validated in `apps/sentinel-server/main.cpp`
before `SentinelServerApp` is constructed; it logs an error and exits with code 1 before recording
or feeds start. Other stream listener failures (such as missing TLS files or a port already in use)
are logged and leave the process recording with no client listener. Nothing retries the listener: restart the server process once the cause is fixed. Only the log shows the failure today.
For remote clients, set this to the Mac's Tailscale address and use Tailscale for access control.
For example, `"100.89.99.21"` is the owner's Mac tailnet address on 2026-10-07; it is an example,
not a default. Explicit `"0.0.0.0"` or `"::"` allows all interfaces and logs
`listening on all interfaces without client auth`. The stream has no client authentication.
This setting does not affect the Prometheus HTTP listener, which remains on `127.0.0.1:8090`.

## Ownership

**Server-authoritative (client cannot override):**

- Chart timeframes and retained execution history
- Order book tick size and band percent
- Candle gating
- Market data connection and TLS
- Default symbols
- Trading mode and paper slippage

**Client-only:**

- Visual tuning (gamma, contrast, labels, colors)
- GUI settings (API port, screenshot dir, font)
- Client cache sizing and local UI preferences

`candles.update_tick_size` sets the price tick for immediate 1m and coarser
close updates; zero (the default) uses that symbol's current live-book wire tick.
Until the book provides a valid tick, close changes use the coalescing timer.
New buckets, first trades, and new highs/lows also send immediately. Other 1m+
changes coalesce on a per-session timer, even when no further trade arrives.
`candles.update_coalesce_ms` defaults to 200 and is clamped to 100..250 ms.
The `update_*_fast` keys continue to govern 100 ms and 1 s candles. The former
slow bps, tick multiplier, volume, and silence thresholds are removed.

`orderbook.tick_size` remains the configured BTC-USD live-book tick (default 0.1 USD).
For other products the server derives a live-book tick when metadata and an accepted raw book are
both available, using the current raw BBO midpoint:
about one basis point, rounded to the nearest 1-2-5 step, then rounded up to a multiple of
Coinbase's exact `quote_increment`. Metadata comes from the capture journal header. Until it is valid,
the live aggregated book is unavailable; no global tick or guessed increment is used. The server
retains the bounded native-price snapshot and all in-band deltas while metadata is pending. When
metadata arrives, it builds the live aggregation from that current raw state without reconnecting
the upstream feed or interrupting recording. Actual upstream invalidation clears the raw state and
still requires the provider's next snapshot. The tick stays fixed for that aggregated book until
the next upstream snapshot, and both snapshots and deltas publish it. GUI replicas
use that wire tick unchanged for chart book-top lines, the Agent API and the DOM. `band_pct` remains
server-configured. The server sums raw price levels in each live tick bucket, including BTC-USD;
recorded HMC2 grids are independent of this live-book setting.

## Explanatory tooltips

Tools → Show explanatory tooltips is an app-level learning mode, off by default.
It persists as `ui/showExplanatoryTooltips` in the `Sentinel/SentinelGUI` QSettings
store, alongside `ui/fontFamily`, using the app's default settings format (including
isolated agent-host settings). Changes apply immediately to existing docks.
Off keeps compact DOM values, current grouping fallback reasons, Lean's hidden-width
reason, and watchlist refusal reasons. It suppresses tooltips that only repeat a
visible label or marker; other controls keep their name. On preserves the explanatory text. This currently
covers DOM rows and controls, watchlist rows and the status bar's book age. Chart
Settings help popovers and chart-canvas tooltips are independent. The Agent API
currently exposes chart settings, not app-level UI preferences.

## Example snippets

**Server (`config/server_config.yaml` or `.server_config.yaml`):**

```yaml
stream_port: 8080
bind_address: "127.0.0.1"
# bind_address: "100.89.99.21"  # Example only: use the Mac's current local Tailscale address.
chart:
  timeframes_ms: [1000, 60000, 300000, 900000, 3600000, 14400000, 86400000]
  default_timeframe_ms: 60000
trade_overlays:
  retention_columns: 8192

recording:                # recording v2: near and deep order-book layers
  enabled: true
  source: roller           # required; primary has no feed and is refused at startup
  dir: /Volumes/T7/sentinel-data/recording # protected archival root, unused for serving
  fallback_dir: data/recording   # protected archival fallback root
  near_tick: 1              # $ rows within near_pct of the mid
  near_pct: 0.05
  deep_tick: 5              # $ rows across [mid*deep_low_frac, mid*deep_high_mult]
  deep_low_frac: 0.25
  deep_high_mult: 4
  live_publish_ms: 500      # open-minute live publication interval (2 Hz); clamped to [250, 5000]
  # rollup_dir: /Volumes/T7/sentinel-data/hmc2-rollups # derived 1h/1d levels; default <roller_shadow.dir>-rollups
  # advanced: price_scale (100), size_floor (1e-6), codes_per_octave (819), lateness_ms (2000)

roller_shadow:
  enabled: true
  journal_dir: /Volumes/T7/sentinel-data/raw-l2
  dir: /Volumes/T7/sentinel-data/hmc2
  products: [BTC-USD]

mdc:
  ssl_ca_bundle: resources/certs/ca-bundle.crt  # REST candle-history TLS
```

`recording.rollup_dir` (default empty: `<roller_shadow.dir>-rollups`, a sibling of the HMC2 tree) is where the server keeps the stored 1h and 1d heatmap levels it builds from recorded minutes (docs/MARKETDATA.md, "Rollup levels"). A path that is the HMC2 tree or inside it is refused (logged; minutes are then served at every timeframe). The directory is derived data: deleting it is safe and the server rebuilds it in the background.

`recording.flow_dir` (default empty: `<roller_shadow.dir>-flow`) holds derived 1m flow bars at `<symbol>/60000/<YYYY-MM-DD>.flb`. The server refuses paths equal to, inside, or containing the HMC2 tree, `roller_shadow.journal_dir`, `recording.rollup_dir` (including its default), or the protected recording roots (`recording.dir` and `recording.fallback_dir`, when set), including symlink aliases. Refusal disables the flow store and logs an error. RAWL2 and HMC2 remain unchanged.

A low-priority worker replays contiguous runs of missing sealed hours newest first through the shared `FlowBarBuilder`. Any layer's committed hour watermark seals an hour; the recorder derives it from its minute watermark (floored to the hour). It reads the day's near tick, price scale, and size scale from the recorder's HMC2 day header. When no HMC2 day exists, it logs a journal-grid fallback. Base volume scale follows the product's `base_increment`; quote volume scale is 100,000,000, matching live flow bars. Replay includes a one-minute receive-time tail, matching the journal trade-history reader; bucket assignment uses exchange time. Requests for missing, stale, corrupt or unsealed hours return `building`.

Each FLD1 day file carries a fingerprint of source journal names, sizes and modification times, including the replay warmup segment through the built hours' receive-time tail. A growing journal tail is fingerprinted through complete RAWL2 blocks at that fence; later appends do not invalidate the bars. An open tail must contain a durable record past the fence before its hour is built. Source changes rebuild the day. A checksummed `.flb.state` sidecar records completed hours, including empty ones, and the recorder grid values used for those bars; it binds them to the exact day bytes. Appending another HMC2 minute with the same grid does not rebuild sealed flow hours. Both files are replaced by synced temporary-file renames; interrupted or corrupt pairs are refused and rebuilt. These files are disposable derived data. The builder stops and joins before the roller is destroyed.

`recording.flow_chunk_dir` defaults to `<roller_shadow.dir>-flc2` for the v2 builder. The separate default leaves the v1 `<roller_shadow.dir>-flc` tree available for rollback. An explicit path keeps its configured location and applies the builder migration there. Each `<venue>/<symbol>/` contains an `epoch` file and sealed `<YYYY-MM-DD>.flc` days. The chunk root has the same overlap checks as `recording.flow_dir` and must also be disjoint from the FLD1 root and trade-fill directory. A refusal logs an error. `chunk_request` serves `flow.summary` and `flow.rows` from these days. FHE1 one-second history uses the same execution admission as the chunk builder.

`flow.chunk_cache_bytes` (default 67108864, 64 MiB; nonnegative, 0 disables retention) bounds allocated buffer capacity plus conservative entry, key, node and control-block overhead in the server's shared LRU of finished, compressed SCK1 frames. Evicted buffers still held by senders remain charged until their last owner releases them. If those borrowers leave insufficient room, a new reply bypasses caching without flushing the remaining entries; it is not copy-compacted. Admitted buffers with capacity greater than twice their payload size are compacted. Sealed bytes and the epoch are unchanged. The payload-only sizes in [FLOW_CHUNKS.md](FLOW_CHUNKS.md#sizes) exclude this overhead and outstanding borrowers, so they are not a retained-day guarantee. This is a bounded starting budget, pending the server memory profile. Frames are keyed by instrument, channel, level, start, epoch and payload version; an epoch move drops only that instrument, and a day fence drops every overlapping chunk. Hits, misses and byte-budget evictions are exposed as `sentinel_flow_chunk_cache_{hits_total,misses_total,evictions_total}`. `sentinel_flow_chunk_cache_bytes` reports the charged capacity plus overhead, including evicted buffers still held by senders; services sharing one metrics registry contribute to the same gauge. Flat and wrapped placement follows `flow.seal_window_ms`.

`flow.seal_window_ms` (default 300000, accepted range 0..3600000) is W in the canonical hour scan in [FLOW_CHUNKS.md](FLOW_CHUNKS.md#seal-rule). Flat configs put `flow` at the root; wrapped configs put it under `server`. The running maximum receive time, including the current record, must be strictly below a minute's end plus W to admit a trade. A durable record at or beyond the hour's end plus W permits sealing. Changing W changes each instrument's rule identity and fences its old days until rebuilt. The chunk worker shares FlowStore's journal catalog and source inventory, uses the same recorder-grid lookup and journal fallback, and stops before FlowStore. It writes checksummed files and epoch transitions through synced atomic renames; pending rebuilds resume newest first with a new epoch after a restart.

`recording.live_publish_ms` (default 500, clamped to [250, 5000]) is how often the recorder publishes each layer's open minute to live subscribers (owner decision 2026-10-01: 500 ms, 2 Hz). The live worker paces subscriptions at half of it, so each publication is sent at the next worker turn; refused sends back off from there up to 5 s. It does not change what is recorded on disk. Recorder-thread cost: about 0.4 ms per publication for a BTC-USD book (~23,500 near+deep entries), 0.08% of a core at 2 Hz (`recording_live_bench --publish`).

The roller derives each product's daily native grid and size scale from the journal
metadata and first valid two-sided snapshot (see [ROLLER.md](ROLLER.md)). The
retained `recording.near_tick`, `near_pct`, `deep_tick`, `deep_low_frac`,
`deep_high_mult`, `price_scale` and `lateness_ms` values do not configure the
roller. Display ticks remain native-grid multiples; incompatible historical
generations are represented as unknown rather than resampled onto an invalid grid.

The server's only live source is the capture journal through the roller. It requires
`recording.source: roller` and `roller_shadow.enabled: true`; `primary` is refused.
Subscriptions accept only captured products (`roller_shadow.products`, falling back
to normalized `default_symbols`); there is no GUI feed cap or upstream acquisition.

`ssl_ca_bundle` may appear beside or inside `mdc`, at the YAML root or under `server`.
The nested value overrides its sibling. All former WebSocket keys (`host`, `port`,
`target`, `use_jwt`, timeout keys, `max_connections`) are ignored.
There is no `recording.live_feed` setting; the capture journal is always the live source.
The hourly self-check compares the live roller with a re-roll of the same journal;
there is no independent primary recorder comparison.

Public market data (level2, market_trades, candles) does not require a key; the server runs without `key.json` by default.

**Client (`config/client_config.yaml` or `.client_config.yaml`):**

```yaml
heatmap:
  gamma: 1.05
  contrast: 1.15
  initial_column_px: 8        # time zoom on connect: screen pixels per heatmap column
  initial_price_pct: 5        # price zoom on connect: % of a 2048-row $1 band; 0 = full
  sensitivity_min: 0.05       # colour range in base units (log scale): <= min dark
  sensitivity_max: 50         # >= max brightest
  show_volume_bars: true
  volume_placement: overlay  # overlay or pane
  volume_pane_px: 64         # 24..400 logical pixels
  volume_up_color: auto       # auto follows candles, or use a quoted "#RRGGBB"
  volume_down_color: auto
  volume_custom_width: false  # true uses both volume sizing keys below
  volume_body_fraction: 0.85
  volume_max_body_px: 71
  volume_band_percent: 22    # 10..40% of the price pane
  volume_opacity: 0.45       # 0.1..1.0
  candle_body_fraction: 0.85  # share of a candle column, 0.3..1.0
  candle_max_body_px: 71      # maximum body width in logical px, 5..120

gui:
  api_port: 17100
  screenshot_dir: ./screenshots
```

### SEC contact

Tools → Open SEC Filing Viewer → Set SEC contact accepts a name or organization
and a working email address. Sentinel includes both in the HTTP User-Agent for
SEC reports and stock chart insider data. The default is session only.
**Remember on this device** stores the contact in plain text under
`sec/contact` in the user-scope `Sentinel/SentinelGUI` QSettings store,
outside named layouts. **Forget contact** removes the saved and session copies.
Changing the contact cancels outstanding SEC requests and starts no new request.

A valid `SEC_API_USER_AGENT` in the launch environment takes precedence. The
editor shows the source without revealing that value. An invalid environment
setting blocks automatic use of a saved contact. Correct the environment and
restart or enter a session contact. Hosted runs ignore the inherited contact
and use only their isolated settings. Interactive changes never alter the
application environment. [SEC helpers](../scripts/sec/README.md) describes
the supported header formats, cache, request limits and offline checks.

### Order Book dock

`OrderBookDock/lean` in the `Sentinel` / `SentinelTerminal` QSettings store is a boolean,
default `true`. The heading's Lean toggle shows four native-book imbalance bands at
quote-price distances 5, 15, 50 and 100 from mid, mirrored cumulative depth over 100,
and two minutes of 15-band history sampled about every 500 ms. The strip collapses below
280 px dock width without changing the saved preference. Hidden, collapsed or disabled
strips do no analytics work and reset their history. Symbol/tick changes, withdrawal,
and invalid grids also reset history; a one-sided book uses its remaining touch.
A locked native bucket top is valid: mid is that slot and its bid/ask sizes count in every
band. A crossed top retains the last bands, depth and history, marked stale, without
adding samples. Valid updates resume sampling; no retained values cross symbol/tick resets.

### Heatmap chart settings (S6)

The main chart draws the heatmap through `HeatmapGpuLayer`/`HeatmapTileNode` (S6b), the only renderer since S8a: on-chart liquidity labels come from the S7a cell query (S7b, below), walls use the S7a CPU cell query on request (defaulting to the viewport with optional period and tick), and time zooms out to 8,192 intervals, less where another layer sets a tighter limit. The heatmap itself draws while a column is at least one logical pixel wide, and pauses beyond that. A timeframe change keeps the columns on screen: the time span scales by the timeframe ratio about the view end (1m -> 1h shows 60x more history), inside the clamps (S6d, FM-134).

The process-only `--api-port N` override moves the Agent API off `gui.api_port` for a second GUI process on the same server; it is never persisted.

The palette (`palette_preset`, or `Custom` with `bid_gradient`/`ask_gradient`) and `sensitivity_min`/`sensitivity_max` are chart settings (S6b): `HeatmapTileNode` samples a 512-texel palette image with the tone mapping `heatmap.gamma`, `contrast` and `shader_floor` (the retired legacy renderer's colours, matched in S6). The chart menu's Heatmap palette entries write `palettePreset`.

**Portfolio.** Configure production Webull in a trusted local CopeNet installation,
sign in and select an account there first. The GUI uses
`~/Programming/CopeNet/.venv/bin/python` by default. Set `SENTINEL_COPENET_ROOT`
to an absolute trusted installation directory to override it. This directory
supplies executable code. No external checkout is required to build Sentinel.
The adapter reads literal `WEBULL_KEY`, `WEBULL_SECRET` and optional `WEBULL_ENV`
from that installation's `.env`. Shell expansion and sandbox accounts are
unsupported. Use View → Portfolio → Load Webull. This requires existing,
unexpired local authorization. If access is missing or expired, reauthorize
Webull in CopeNet and select Refresh. A verified same-account authorization
failure marks the previous snapshot stale. A timeout or unknown account
clears the display.

**Tick brightness.** `sensitivity_min`/`sensitivity_max` apply at the symbol's reference tick: the {1,2,5}x10^k step nearest one basis point of its reference price (book mid, else last trade, recorded mid or newest close), latched for the symbol on its first known price (BTC near $90,000 -> $10, ETH near $3,500 -> $0.5). A coarser tick sums the sizes of the finer rows it covers, so a picture drawn at tick T is coloured with the window scaled by (T / Tref)^k in size (both ends shift by k octaves per doubling of the tick; the range stays). Each picture of a tick crossfade or hold, and the labels, use the window of their own tick; the liquidity slider's ends are converted to the reference tick. k defaults to 0.7; `SENTINEL_HEATMAP_TICK_BRIGHTNESS` (a number in [0, 1.5], read once at start; anything else keeps 0.7 and logs a warning) sets it, and 0 colours every tick with the uncorrected window. Before a reference price is known there is no correction.

On first use, per-chart defaults come from the client YAML keys below (also supported under `client.heatmap`). Persisted values override those defaults. `HeatmapSettingsStore` uses the process-default format, user-scope `Sentinel` / `SentinelTerminal` QSettings store, `heatmap/<chartId>/<field>` with camelCase field names; the main chart ID is `main`. Named layout save/restore snapshots the persisted model under `layouts/<name>/heatmap/<chartId>/<field>`, but restoration preserves the current layer visibility switches. `_last_session` never saves or restores heatmap settings, preventing stale close-time snapshots from overwriting live changes after a crash. Agent API patches with `persist:false` affect only that process and are excluded from later unrelated persisted patches and named snapshots. A symbol/timeframe without a remembered tick starts at `heatmap::gpu::referenceTickFor` of its latched reference price, snapped to the nearest offered Manual preset (ties finer); it waits to draw until the reference price and presets are known. The `manualTick` patch field is an explicit choice, never a chart/layout default; the retired YAML `manual_tick` and per-chart stored `manualTick` keys are ignored. Shared manual tick choices live under `heatmap/manualTick/<symbol>/<timeframeMs>` and are independent of layouts. Names are escaped as path segments. Malformed stored fields fall back to their configured defaults.

The main chart saves each explicit timeframe selection in `heatmap/main/timeframeMs`, one value across symbols. Startup restores it before connecting market data, and subsequent server defaults cannot override it while that interval remains served. An absent or invalid value (outside the header’s supported timeframe list) leaves the server default in charge until an explicit selection. If server configuration stops advertising the saved interval in `servedTimeframesMs`, the chart clears that saved pick and follows the server default; the header follows the chart. Camera position is not saved; startup still opens live. `showCandles` and `showProfiles` in the same group save the independent candle and MP switches. Existing settings remember CVD and RSI (`cvdStripPx` and `rsiStripPx`, zero means off), flow footer, trades, ladder, wall radar, price line, volume bars, and heatmap extension. These switches and the timeframe survive symbol switches and named/last-session layout restores. For CVD and RSI, a named layout restores the saved height when that indicator is enabled both now and in the layout. Otherwise the indicator keeps its current visibility and height. The primary chart mode (`primaryField`, 0 heatmap or 1 footprint), `showHeatmap`, and `showFootprint` save together whenever the mode or either switch changes. Startup restores the primary mode first, then both saved switches; both can remain on, or either can remain off even if it is the selected primary mode. Missing or malformed fields retain their startup defaults. Later mode changes apply before subsequent switch changes and save the resulting state. `--agent-host` redirects this same store to its isolated session settings directory.

| YAML key | Default | Validation / meaning |
|---|---|---|
| `crossfade_ms` | 150 | Integer 0..2000; 0 disables |
| `show_band_edges` | false | Boolean; retained in config and settings storage, with no main-chart effect or settings-dialog control. The lab has its own band-edge toggle. |
| `palette_preset` | `Tide` | `Tide`, `Electric`, `Fire`, `Ocean`, `Monochrome`, `Matrix`, `Custom` |
| `bid_gradient`, `ask_gradient` | transparent to blue / transparent to peach | 2..16 `{position, color}` stops in strictly increasing order from 0 to 1. Use opaque `#RRGGBB` or `#RRGGBBAA` with opacity last. |
| `sensitivity_min` | 0.05 | 10^-9..10^12, base quantity at the reference tick |
| `sensitivity_max` | 50 | 10^-9..10^15; raised to twice min when <= min; at the reference tick |
| `opacity` | 1 | 0..1 |
| `gpu_cap_bytes` | 335544320 (320 MiB) | Integer 1 MiB..4 GiB per chart |
| `upload_budget_bytes` | 8388608 (8 MiB) | Integer 1..min(128 MiB, GPU cap) |
| `prefetch_tiles` | 1 | Integer 0..16; retained in config and settings storage, with no settings-dialog control. The span planner uses max(2, view width) tiles instead. |
| `live_min_interval_ms` | 500 | Integer 100..5000; the shortest spacing of the chart's live-edge compositions (S6c: applied live to its controller; the slow-compose backoff stays max(5000, this)) |
| `show_telemetry` | false | Boolean; shows the Heatmap Telemetry dock (View menu, its close button and Settings > Advanced write it) |
| (settings only) `showLabels` | true | Boolean; GPU liquidity labels on the heatmap cells |
| (settings only) `labelCurrency` | `usd` | `usd` (price x size, `1.24M` by default) or `asset` (the size as a plain number, `12.5`) |
| (settings only) `labelCurrencySymbol` | false | Boolean; show `$` before USD heatmap cell labels. Wall labels and edge badges are unaffected. |
| (settings only) `textMinPx`, `textMaxPx`, `textPadPx` | 13, 18, 2 | Chart text rule for heatmap labels, footprint numbers and TPO letters, whole logical px: smallest size 10..24, largest min..32, padding on each side 0..8 (Chart Settings > Chart > Chart text) |
| (settings only) `candleUpColor`, `candleDownColor` | `#2EBD85`, `#F6465D` | Opaque candle body colours (`#RRGGBB`), independent of the liquidity palette. |
| (settings only) `candleWickColor` | `auto` | `auto` follows each body colour; `#RRGGBB` overrides both wicks. |
| (settings only) `candleBodyOpacity` | 1 | 0..1; 1 is fully opaque. |
| (settings only) `candleWickWidth` | 1 | Integer 1..3 device pixels, independent of zoom and display scale. |
| (settings only) `paperPositionStyle` | `tag` | `tag` shows a compact position/PnL pill at a visible entry line; `band` restores the shaded entry-to-mark PnL band. The tag hides when the entry is off-screen. Settings > Chart and the Agent API update it live. |
| (settings only) `skipStockWeekends` | true | Boolean; leaves Saturday and Sunday out of 1D stock charts, so Monday stands next to Friday (Settings > Chart "Daily stocks: Skip weekends"; layouts keep the current choice). A weekday without a candle, such as a holiday, keeps its empty column. Time labels and the crosshair then name New York dates in any `timeZoneId`. Off: candles are spaced by elapsed time and labels follow `timeZoneId`. If a daily candle is dated on a weekend, or does not start at midnight New York, the whole chart uses elapsed time so that no candle is hidden. The time axis tooltip names the axis in use. Switching keeps the dates and prices in view and loads nothing. Candles, volume, prices and drawings keep their real times. Crypto, tick and other stock intervals never skip time. |
| (settings only) `showStockSessions` | true | Boolean; shades premarket, after-hours and overnight time behind the candles and volume of 15m and 4h stock charts (Settings > Chart > Stock sessions; layouts keep the current choice). Regular hours keep the plain background. The hours are the ones Yahoo announces, at their true times: 09:30 falls inside the 08:00 candle on 4h. Overnight is shaded only between two announced, consecutive dates. Weekends, holidays and dates with unknown hours stay plain. Daily and longer intervals, crypto and execution charts never shade. |
| (settings only) `stockPremarketColor`, `stockAfterHoursColor`, `stockOvernightColor` | `#FF9800`, `#2664FF`, `#D500FF` | Shade of each session (`#RRGGBB`). |
| (settings only) `stockPremarketOpacity`, `stockAfterHoursOpacity`, `stockOvernightOpacity` | 0.08 | Each 0..1, clamped. 0 hides that session only. |
| (settings only) `timeZoneId` | `local` | `local` (follows the system), `UTC`, or any IANA ID from Qt's available time zones, e.g. `America/New_York` or `Asia/Kathmandu`. Sets every chart time label and hour/day/week/month grid boundary, with DST rules (weeks start Monday; days may have 23 or 25 hours). Settings > Chart offers a searchable picker and saves the choice across restarts; the Agent API applies it live. The old `timeZone` key is deleted on load/save, so older profiles start in Local. Candle buckets, recorded timestamps and API timestamps remain UTC epoch milliseconds. The resolution notice states the active UTC offset. CVD Day, Week and Session resets follow this zone; a zone change requests a new history anchor. Choose UTC here for UTC day/week resets. |
| (settings only) `cvdReset` | `visible` | Exactly `visible`, `day`, `week`, `session`, shown in Order flow > Resets at as Visible window, Day, Week, Session. Visible window starts at zero on its first bar. Day starts at midnight in `timeZoneId`; Week starts Monday 00:00 there. Session starts with the market profile session (`profileSession`: day, week or month, calendar periods in the chart zone; or sessions, the Asia, London and New York sessions on their cities' clocks). Calendar resets honor DST. The strip names its active mode, including when history is partial. The removed `utcDay`, `tpoSession` and `none` values are ignored on load (fresh/default profiles use Visible window) and rejected by the API; there is no migration. |
| (settings only) `showPriceLine` | true | Boolean; a dotted line across the price plot at the last trade price, or on a 10T, 100T, 1000T or 1 BTC chart at its newest verified close (Settings > Chart "Live price line"; the Agent API updates it live). Round dots of the theme text colour, 2 px wide every 4 px (logical), snapped to device pixels; hidden until the chart symbol's first trade, when the price is outside the visible prices, and over the CVD strip and flow footer. Process-only look knobs: `SENTINEL_PRICE_LINE_DOT_PX` (0.5..16), `SENTINEL_PRICE_LINE_GAP_PX` (1..64), `SENTINEL_PRICE_LINE_ALPHA` (0..1), read at startup; an invalid value keeps the default. |
| (settings only) `crosshair` | true | Boolean pointer mode, one setting for Settings > Chart "Crosshair" and the header's pointer toggle left of Candles (the Agent API updates it live; layouts keep the current choice). On: over the main price plot, thin dashed guides (4 px dashes, 3 px gaps, logical, one device pixel wide, the dim text colour at 60%) follow the pointer. The horizontal guide is free, unsnapped, except while the candle magnet places or edits a drawing or a measurement: it then stands on the price taken. The vertical guide stands on the drawn wick of the candle under the pointer, over price or a lower pane, and stays there across that candle's whole interval. It follows the pointer where no single real candle is drawn: gaps, intervals without trades, line style, hidden candles, several candles in one pixel, a wick outside the plot, and execution charts. The guides come with the price at the pointer on the price axis (the symbol's display unit; where the chart has a price tick, the decimals of the drawn row; on stock and execution charts without one, the decimal place one screen pixel resolves, so zooming in on price shows more digits) and a time on the time axis: the start of the candle the guide stands on, else the pointer's time (the chart time zone; date from 1D, with the clock when that candle starts inside the zone's day, such as a UTC day candle in New York; minutes below a day, seconds below 1m, tenths/hundredths/thousandths below 1s as the timeframe needs; truncated). While the guide stands on a candle, a time-axis label that its time would cover or touch is left out whole. Both readouts follow the drawn camera under a still pointer and stay inside their axis. Hidden when the pointer leaves the plot, the window deactivates or the mode switches. Off: the regular arrow, no guides. |
| (settings only) `bubblesOverFootprint` | `over` | `over` keeps trade bubble fill and ring opacity unchanged; `dim` multiplies both alpha values by 0.35 only while footprint numbers are drawn. Settings > Trades and the Agent API update it live. |
| `candle_body_fraction` / `candleBodyFraction` | 0.85 | YAML default / per-chart setting. Body share of a column, clamped to 0.3..1.0. |
| `candle_max_body_px` / `candleMaxBodyPx` | 71 | YAML default / per-chart setting. Body width cap in logical pixels, clamped to 5..120. At default settings, snapped columns of 1..14 device px retain their previous rest widths; custom settings also apply there. |
| `show_volume_bars` / `showVolumeBars` | true | Show volume bars independently of candle visibility. Hiding Volume keeps its placement and sizes. |
| `volume_placement` / `volumePlacement` | `overlay` | `overlay` draws over price. `pane` puts Volume in the indicator stack below price and the optional flow footer. |
| `volume_pane_px` / `volumePanePx` | 64 | Preferred height of the separate pane, clamped to 24..400 logical pixels. |
| `volume_band_percent` / `volumeBandPercent` | 22 | Overlay height as a percentage of the price pane, clamped to 10..40. |
| `volume_up_color` / `volumeUpColor`, `volume_down_color` / `volumeDownColor` | auto | Follow the matching candle colour independently or override it with a quoted `"#RRGGBB"`. |
| (settings only) `volumeConnected` | true | Join neighbouring volume bars at their time boundaries. Clear **Join adjacent bars** to follow candle widths. |
| `volume_custom_width` / `volumeCustomWidth` | false | Independent sizing takes priority over joined or candle widths. Switching it off restores your previous spacing. |
| `volume_body_fraction` / `volumeBodyFraction` | 0.85 | Custom fraction of the time column, clamped to 0.3..1.0. |
| `volume_max_body_px` / `volumeMaxBodyPx` | 71 | Custom width cap in logical pixels, clamped to 5..120. |
| `volume_opacity` / `volumeOpacity` | 0.45 | Direction-colour opacity, clamped to 0.1..1.0. |
| (settings only) `paneOrder` | `volume,cvd,rsi` | Comma-separated indicator order. Use each of `volume`, `cvd` and `rsi` exactly once, including hidden indicators. |
| (settings only) `rsiStripPx` | 0 | Preferred RSI 14 height in logical pixels, 0..400. Zero hides RSI. |
| (settings only) `footerMode` | `exact` | Colored cells with a readout row (`exact`) or Adaptive text (`adaptive`). |
| (settings only) `footprintFill` | `brightness` | Footprint > Fill shows volume by Brightness, Profile (Length) or Both (`brightness`, `length`, `both`). Bid extends left and ask right from the divider. Both lengths use the largest bid or ask volume at any grouped price level in the whole candle, including levels outside the visible price range. Numbers stay centred in each half. Narrow strips always use brightness. |
| (settings only) `footprintIntensity` | `bar` | Brightness scale uses the largest bid or ask volume in each candle (`bar`) or across the visible window (`window`). It leaves lengths unchanged. Narrow strips scale brightness by total band volume. |
| (settings only) `footprintCandle` | spine | `spine` reserves a 10 logical px gutter for an 8 logical px body and the configured wick on bars with split cells. `full` uses the selected candle appearance. |
| (settings only) `footprintDustNotional` | 2500 | Each side keeps its fill and hides its number when the traded size is below 0.01 base units or size × band midpoint is below the quote threshold. Narrow strips omit the band when the combined size fails either check. Setting the quote threshold to zero leaves the 0.01 check in place. A missing label alone does not indicate zero volume. |
| (settings only) `footprintNumbers` | true | Allows labels in split cells whenever the actual values fit. In Adaptive mode, at about 98.013 logical px with a visible spine or 88.013 logical px with candles hidden or full, the Numbers stage targets bands at least 17 px tall (2 px retention band). Short labels can appear earlier without changing row grouping. Turning numbers off hides all labels and caps grouping at Cells. The chart text rule decides all numbers or none; each number is the shared formatter's text for its own value in the layer's form (same value and same form print the same text in every layer), its ink centred in its half cell on device-snapped positions (within half a device pixel). At an unchanged view at the size limit, a live value that changes length can switch the numbers on or off (accepted). |
| Footprint > Tick size | Adaptive | Follow zoom or choose a manual price per row for this symbol and timeframe. Prices must combine whole trade bins. Choose Adaptive to clear a manual price, even while hidden or paused. |
| (settings only) `extendHeatmap` | false | Boolean; draws the heatmap's now column (the resting book) forward from the live edge to the price axis (the empty future area), same tick, palette and brightness, following each book update; blank where the book is unknown; nothing while the heatmap layer is off (the header's Heatmap menu, "Extend to price axis"). |
| (settings only) `candleStyle` | `candle` | `candle` (filled bodies), `hollow` (up candles drawn as outlines) or `line` (a line through the closes). The header's Candles menu sets it and the Candles layer icon shows it; the settings dialog's Candles section and the Agent API settings route set it too. |
| (settings only) `showLadder` | false | Boolean; the book ladder over the price pane's right edge (chart menu "Order book ladder"). |
| (settings only) `ladderWidthPx` | 64 | Integer 60..240 logical px; the ladder zone's width, the longest bar (chart menu "Ladder width"). Bars end at the price axis edge and grow left; no strip is reserved, the plot keeps its width. |
| (settings only) `showWallRadar` | false | Boolean; wall marks on the ladder (chart menu "Wall radar"; turning it on there also turns the ladder on). |
| (settings only) `wallMultiple` | 4 | Number 1.5..20; a ladder bin is a wall at this multiple of its side's median nonempty display bin among the 32 nearest its touch (chart menu "Wall threshold": 2, 3, 4, 6, 8). |

Volume bars use the candle direction colours by default, even while candles are hidden.
In **Chart settings… → Volume**, clear **Use independent widths** and select
**Join adjacent bars** for a continuous histogram. Clear **Join adjacent bars**
to match the candle widths instead. These settings leave price candles unchanged.

Joined bars fill their time intervals and share a thin dark edge. A missing or zero bar leaves a gap. Equity bars respect shortened session ends. The outline follows volume opacity and stays inside the bar. Marks narrower or shorter than four device pixels keep their whole fill. On automatic scale the largest positive finite volume in the visible window fills the overlay band or the separate pane. Zero and invalid volumes draw no height. In overlay mode the band ends at the price-pane bottom, above the fields and below candles. Volume remains available in hollow and line styles, at 100 ms/1 s and on equities. The separate pane has its own volume scale. The Vol label includes the base unit where available.

The **Vol** control follows the separate pane. For overlaid or hidden bars it sits at the lower left of price. When Volume is hidden, the outlined **Vol off** button opens the same settings so you can show bars again. Hover or Tab to reveal its gear. Click, Space or Enter opens Volume settings. Escape closes the dialog and returns focus to Vol after keyboard activation. The group edits visibility, placement, band and pane heights, opacity, up and down colours, spacing and independent width limits. If independent sizing is off in the configuration and both stored volume widths equal their configured defaults, enabling independent sizing copies the current candle widths. This also applies if you deliberately saved that exact pair. Otherwise the control restores the saved volume widths, including when independent sizing is on by default. Reset volume appearance restores configured styling and band height while keeping visibility, placement, pane height and candle settings. Reset Volume restores its defaults, including joined bars unless independent sizing is configured. Named layouts restore Volume placement and size while preserving current visibility.

**Order flow panes.** On a crypto time chart, choose **Chart menu → Order flow** at the right end of the header. Under **Panes**, turn on **Flow footer**, **CVD** or **RSI 14** independently. The menu row names the panes that are on. Choose **Colored cells** (72 logical px, the default) or **Adaptive text** (55 logical px, fewer printed intervals as you zoom out) under **Footer style**. Choosing a style never opens the footer, and the menu says **Footer off** while it is hidden. Sentinel saves both footer visibility and display mode. On a 100 ms chart, ten candles share each one-second flow total.

RSI starts hidden. It uses closed candles with positive volume. A confirmed quiet interval leaves the calculation unchanged. After a missing close, RSI needs 15 traded closes before it can show a value again.

**Pane controls.** Right-click a lower pane or use its upper-right arrow to open its menu. Hover or Tab to the arrow to reveal the settings gear and, for indicators, the maximize or restore button. Volume opens Volume settings. CVD, RSI and the footer open Order Flow settings. Use **Hide** to close a pane. Reopen hidden panes from **Vol** or **Order flow**.

**Move pane up** and **Move pane down** swap visible indicators. Hidden indicators keep their place. **Maximize pane** temporarily hides the other indicators and footer while keeping 80 logical px of price and the shared time axis. Use **Restore panes** or Escape to leave this view.

With a pane control focused, press Enter or Space for the menu, or S for settings. For an indicator, M toggles maximize, Up and Down move it, Shift+Up and Shift+Down resize it, + and − adjust its value scale, and Home restores automatic scaling.

Drag the divider above Volume, CVD or RSI to resize adjacent panes. The footer moves with price. A shorter chart hides the footer first, then compresses the indicators to keep 80 logical px for price where possible. Enlarging the chart restores the preferred sizes.

Releasing a moved divider commits the displayed heights, including any compression. Sentinel saves Volume, CVD and RSI visibility, preferred heights and order. Hiding an indicator keeps its last saved height. The footer can return on release if the new sizes leave enough room. Canceling the drag or returning the divider to its starting position keeps the previous preferences.

Inside a pane, drag to pan time, scroll or pinch to zoom time, or double-click to fit price. Drag the right axis of Volume, CVD or RSI to scale just that indicator. Double-click its axis or choose **Reset scale** to fit the visible data again. Volume stays anchored at zero and clips taller bars at the top edge.

Sentinel keeps RSI ranges and Volume zoom by chart, symbol and interval. Volume reopens with the saved zoom applied to the first available peak. A zoom outside ¼ to 4 times that peak returns to automatic. RSI restores spans up to 400 points when at least five points fall within its 0–100 domain. CVD uses a moving zero, so it starts on automatic scale each session. The footer displays a table and has no value scale.

Snapped candle bodies use whole device-pixel edges. A moving time axis keeps continuous edges. A minimum 1–2 device-pixel centre span keeps moving and rest widths equal at columns 1–3 px, including with a custom body fraction. Hollow outlines are capped at 3 logical px. The wick width is 1..3 device pixels for regular candles and footprint spines. Volume bars have a thin inner edge when at least four device pixels tall and wide. Consecutive bars share a single boundary.

**Manual Footprint rows.** Each chart remembers a manual price per row under `heatmap/<chartId>/footprintRows/<symbol>/<timeframeMs>` as a reduced fraction in price units. Switching symbol or candle timeframe selects that combination’s own value. Manual prices survive restart and layout restore. The heatmap tick has separate storage. A manual price keeps whole source rows together across zoom and price-scale changes. If a visible column is invalid, its rows cannot fit the chosen increment, or more than 131,072 visible cells are needed, Footprint pauses and keeps the manual price. Zoom to a compatible view or choose **Footprint > Tick size > Adaptive**. The menu also explains the pause when the plot has too little room.

**Liquidity labels and the range filter (S7b, GPU renderer).** A label can appear
on a valid cell above the low end of the liquidity range. The widest visible label
and the total glyph budget decide which numbers fit across the whole layer.
The chart tries the full form, then a compact form with two significant digits.
If neither fits at `textMinPx`, the layer hides all numbers for that frame.

The chart text rule (`libs/gui/chart/core/ChartTextRule.hpp`) sizes labels in
whole logical pixels from `textMinPx` to `textMaxPx` with `textPadPx` on each side.
To appear, grow or return to full precision, text needs 3 px of spare width
and 1 px of spare height. It shrinks or disappears immediately when space runs
out. When you reverse a zoom step, the heatmap can recover its previous label
size and precision if the current values still fit.

The same text rule governs Adaptive footprint numbers and TPO letters. With
Manual rows, Footprint evaluates the current view from scratch each time.
Returning to the same data and view gives the same labels.

Text (`formatChartNumber`, shared with footprint numbers, the flow footer, the CVD gutter and wall badges): at most three significant digits with k/M/B/T, trailing zeros dropped (`$11k`, `$1.2M`, `$1.24M`), leading zero kept, at most three decimals below 1, `<0.001` for a nonzero value that rounds to zero, never an exponent; the asset amount is the number only (`12.5`, `0.358`), owner decision 2026-10-02.

Labels draw only on columns that show exactly the picture they were computed from (the node's drawn span content and live version, and this frame's target); a column in a transition (a live version paging in, a span revision in slot fallback, a crossfade or hold) shows none until both agree.

The chart header's two-handle range slider (log scale) writes `sensitivityMin` (low handle: smaller cells get no colour and no label) and `sensitivityMax` (high handle: colour saturation); its ends span the liquidity of the current label window (5th percentile to maximum), widened to the handles, and hold while zoomed out past the 16,000-cell label window. A drag applies for this process while it moves and is saved on release. Label text and the window are computed off the GUI thread (HeatmapCellQuery); the chart only lays out reused glyph runs per frame.

Candle buckets stay UTC and each bar belongs to the period containing its open time, so on bars of 2 h and longer a Day/Week CVD reset can land one bar after the local grid line; in Session mode the reset follows the market profile session in the chart zone.

**Candle readout.** Hover over price or a pane below it to read the candle at that time.
With the crosshair on, the vertical guide, its time and the lower panes refer to that same candle.
The upper-left strip shows open, high, low, close, the signed percentage change from open
to close, and volume. It works with either pointer mode. A known quiet interval without a
drawn candle reads **No trades**. Beyond the newest candle, in time that has not come, the
strip keeps only the symbol and interval. **No candle data** means coverage is unknown.
The Bid/Ask key stays at the top right. Where the two would meet, the candle values wrap to a
second row. On a chart too narrow for that, the key moves below them.
In that future the order-flow, CVD and RSI panes keep their names and modes and any coverage
warning, without a reading: **CVD day**, or **CVD day partial** when earlier trades of its
period are not loaded. A missing bucket before the future reads **no data**. Point at the CVD
title to see since when it counts.

**Stock feed.** A dot before a stock's symbol shows its quote stream. **LIVE** means the last
quote is less than about two minutes old. **OFFLINE** means the stream is disconnected or the
feed has stopped. A plain grey dot means neither is known, as before the first quote or while
the market is closed. Candle problems, such as stale or missing candles, are separate and can
appear with either state: a triangle marks them, and pointing at it names them. When there are
no candles to show, the chart says why in text.

**Price column.** The price axis is as wide as the longest price it can show: its labels, the
last price and the price at the pointer, at the chart's tick and label size. It narrows again
with a coarser tick or shorter prices. A scaled unit, an enabled countdown and the values of a Volume,
CVD or RSI pane get the room they need while they are on. It holds its width while prices move back and forth
across a digit. The P, L and M buttons keep their size and can cover the end of the time row.
Time labels there are left out.

**Price labels.** Right-click the price axis, or focus it and press Shift+F10. **Last price**
starts on and **Countdown** starts off. Each can appear alone, even with the dotted live
price line off. The two switches last for the chart session. Both labels follow the live
price and disappear outside the visible price range. On 10T, 100T, 1000T and 1 BTC charts the
line and the last price follow the newest candle's close, open or closed. Both are hidden while
the live trades are not verified or that candle has no price. Without a price tick (a stock, an
execution chart, or a pair until its heatmap loads) the last price shows five significant digits,
or more where needed to show cents, and reads the same at every zoom (345.67, 3.4567, 5,432.10).
The pointer then reads to the decimal place one pixel resolves. Countdown shows time to the end of a live crypto
candle of one minute or longer. It needs a trade in that candle less than a minute old. It
stays blank on 100 ms, one-second, equity and execution charts.

**Chart keys.** Press `/` for Quick Search from the plot or a chart header button.
Escape closes the menu and returns to its button. A second Escape focuses the plot.
With plot focus, type a digit to start a timeframe or press F12 for Keyboard Shortcuts. Menus, text
fields, dialogs and active drawings keep their own input. Shift+F10 on the chart body
opens all chart controls. Both that menu and the chart menu offer Keyboard Shortcuts.

On a stock or crypto time chart, `F` frames about the newest 100 loaded candles and their
prices, and turns auto price scale on. It counts candles, so nights, weekends and holidays do not
use them up. With no candles loaded it does nothing. Arrows or Shift+WASD pan. A tap moves one bar,
or about 5% of the height. Hold the key to keep moving, and release it to stop at once. Moving
through time turns follow live off. Moving price turns auto price scale and lock to mid off.
Plain `A` and `L` still toggle follow live. The keys need plot focus. Click the plot or a lower
pane to return it. They pause while you drag a paper TP or SL. A focused axis keeps its own arrows. Tick charts keep their fixed arrow
steps and have no `F` or Shift+WASD.

Enter applies an available header interval. For example, `15` selects `15m`, while
`1s`, `100ms` and `1h` require their units. On equities, `1M` means one month.
An unavailable choice leaves the current interval intact. Escape cancels the entry.
A valid choice follows the same selection and save rules as the header. Execution
charts use their own interval picker.

**Drawings.** On a time chart, select **Drawings → Price level** and click the plot
once, or press Escape to cancel. Shift-drag more than five logical pixels to place
a date and price range on release. Drag a selected range or its endpoints to edit.
The label counts whole candles touched in either direction, including a single candle
on a vertical drag. Bar counts and volume need visible Candle or Hollow bars of at least
one second. Missing or partial data is marked. A trailing `+` indicates a lower bound.
Without an exchange price increment the label reads `ticks n/a`.

**Candle magnet.** The magnet button beside **Drawings** is off when a chart opens and
lasts for the session, for every symbol on that chart. The arrow next to it picks the
strength: **Weak** reaches 9.5 pixels, **Strong** 14. Picking one turns the magnet on.
A chart starts with Weak, and switching the magnet off keeps the strength for next
time. Neither is saved. Turn it on before or during an edit. Existing drawings do not
move. A small ring marks the high, low, open or close that the pointer would take: the
nearest one within reach up or down, anywhere across the candle's width. The magnet
snaps both ends of a Shift-drag, a new price level, the ends of a line you hold to draw,
and a dragged corner of a line, shape, Fibonacci or range. While you place or drag, the
crosshair's price line stands on the same price. Release without moving to keep the
price shown, even if the live candle has changed.
Held rectangles, ellipses and Fibonacci shapes keep the outline you drew. Drag a corner
to snap it. Freehand ink, Long, Short, VWAP, profiles and whole-drawing moves stay
free. The magnet needs separate Candle or Hollow candles. It pauses on candles drawn
beside footprint cells, where the wick is off the candle's middle.

Drawings stay in memory for the session. **Hide on all symbols** keeps the drawings
and makes Shift-drag a temporary measurement. **Clear unlocked** applies only to the
current symbol and leaves locked drawings in place. Undo restores the cleared drawings
in one step. Undo and Redo use the current symbol's history.

**Chart screenshots.** The camera and the visible **Screenshot** menu command save the
chart scene as a PNG in `gui.screenshot_dir`, then copy the image to the clipboard.
A failed save leaves the clipboard alone. Agent hosts and automated captures save files
only.

**Chart menu and layer menus.** Every header menu has one form. A check mark switches one thing on or off. A round dot marks one choice of several. A row that opens a submenu shows the current choice and its unit. A value that is no preset, such as one typed in the settings, shows as a marked row that cannot be picked. The last entry opens that feature's section of the settings.

Open **Chart menu** immediately to the right of **Fullscreen**. With the chart focused, Shift+F10 opens the complete menu, including the layer options.

| Group | Entries |
|---|---|
| Settings | **Chart settings…**, and **More settings** for Candles, Volume, Heatmap, Footprint, Order flow, Trade bubbles, Market profile, Tick and live data, and Advanced |
| Order flow | The panes and the footer style (above) |
| Trade bubbles | The switch and **Minimum trade value** (size × price in the quote currency; Auto uses the median in view) |
| Order book | **Order book ladder** and **Ladder width** (60, 90, 120, 180 or 240 px). **Wall radar** and **Wall threshold** (2, 3, 4, 6 or 8 × the side median). Turning the radar on also shows the ladder. The radar row says **Ladder off** when the ladder is hidden |
| Labels | **Liquidity labels**, **Label currency** (USD or the asset) and **Cell text size** (13–15, 13–18 or 16–22 px). The text size also applies to footprint numbers and profile letters |
| Workspace | **Layouts** (save, restore, reset), **Utilities** (Quick Search, Screenshot, Keyboard Shortcuts, Font) and **Diagnostics** (heatmap telemetry, Advanced settings) |

The layers are icon buttons (the owner's SVGs in `resources/icons/header`; their names are the tooltips). The chevron after each opens its options, live while the layer is off:

| Layer | Options |
|---|---|
| Candles | Candle, Hollow, Line (`candleStyle`; the icon shows the style) |
| Heatmap | Extend to price axis (`extendHeatmap`), Tick size, the liquidity range slider (`sensitivityMin`/`sensitivityMax`, marked Auto fit or Fixed), Palette (`palettePreset`) |
| Footprint | Numbers, Tick size, Fill, Brightness scale, Candle, Dust threshold |
| MP | Measure, Squares, Session, Naked levels |

**Heatmap > Tick size** sets the grid for resting orders. A fresh symbol and timeframe start with a **Suggested** preset near one basis point of the reference price. More history can offer a closer match. Picking a preset, even the current suggestion, makes that tick **Manual**. The selection survives zoom and restart. The heatmap may draw a coarser grid if the chosen rows are too thin. The top-right key shows the drawn step and the Heatmap chevron flags unavailable columns with “!”.

**Footprint > Tick size** sets the price span of each trade row. **Adaptive** starts from the available price grid and combines whole trade levels as needed for zoom, text and cell capacity. For example, two $2 levels can form one $4 row. The chart key shows the resulting $4/row. A **Manual** price of $1 keeps each row at $1 through zoom and heatmap tick changes. The menu offers only prices that combine whole visible trade bins. If the source reports $5 bins, the smallest choice is $5. A brief pan keeps the previous key while the next frame arrives on the same grid.

**Chart Settings.** Choose **Chart menu → Chart settings…**. The left list becomes a section picker in narrow windows. Press Cmd+F on macOS or Ctrl+F on Windows and Linux to find a section or control. Arrow keys step through matching sections. Return focuses a result. Escape clears the search, then closes the dialog.

| Section | What it controls |
|---|---|
| Chart | Time zone, live price line, crosshair, paper positions and shared chart text |
| Candles | Style, colours, opacity and dimensions, with a preview |
| Volume | Visibility, overlay or separate pane, height, colours and width |
| Heatmap | Liquidity range, palette, labels, opacity, extension, smoothing, crossfade and session tone mapping |
| Footprint | Bid and ask distribution, brightness, candle shape, numbers and dust threshold |
| Order Flow | Flow footer, cumulative volume delta, ladder and wall detection |
| Trades | Execution placement, quote filter, bubble style and minimum base size |
| TPO | Market profile theme and element styles across charts |
| Tick | Suggested or manual heatmap tick and live refresh interval |
| Advanced | GPU and process RAM budgets, telemetry and logging |

The dialog, header, telemetry dock and Agent API use one `HeatmapSettingsModel` per chart. Edits take effect immediately. The footer restores the active feature's configured defaults. On Tick, reset the saved selection for the current symbol and timeframe separately from the live refresh interval. On Advanced, reset telemetry independently of the budgets. The budget reset includes GPU settings for this chart and RAM tiers for every chart. The data service must accept RAM changes before the app saves them.

Heatmap shows both ramps for the selected palette, including tone mapping and opacity. Edit Custom switches to the saved custom stops. Choose Bid stops or Ask stops, then edit a position, use the swatch picker or type a hex colour. Low and High stay at 0 and 1. Add stop inserts a midpoint after the selected stop. Each side has its own reset. Reset Heatmap restores both gradients and the session tone controls. The symbol's range has a separate Reset range to auto action.

Tide uses blue bids and peach asks. Built-in palettes fade into the chart background at the low end. The key shows the visible scale in base units, the range source and logarithmic mapping. Sizes above High share the strongest colour. The colour change leaves the range filter and TPO theme alone. Saved palette choices still take precedence.

**Reading candles over dense liquidity.** In **Candles**, set **Wick width** to
**1 px** and choose **Use body colour** beside **Wick colour** to restore the
default thin wicks. Each wick follows its candle’s direction colour. To soften
bright bands without changing the liquidity range or tick size, lower
**Heatmap → Display → Opacity**. This affects the whole heatmap. Restore the
previous opacity to undo it (default **1.00**).

For Custom, an explicit `#000000` remains opaque black. **Fade low to background** sets the Low stop's alpha to zero while keeping its RGB. Uncheck it during the same edit to restore the previous opacity. The renderer now honours a trailing alpha byte in old custom colours too.

Candle style, colours, opacity and dimensions persist under `heatmap/<chartId>/`. Heatmap tick choices use `heatmap/manualTick/<symbol>/<timeframeMs>`. Picking a preset in Tick or the header's Heatmap menu changes that saved choice.

Non-finite stored/config numbers fall back to model defaults. The API requires finite numbers and correct types before clamping. Example custom gradient:

```yaml
heatmap:
  palette_preset: Custom
  bid_gradient: [{position: 0, color: "#000000"}, {position: 1, color: "#00ffff"}]
  ask_gradient: [{position: 0, color: "#000000"}, {position: 1, color: "#ffc800"}]
```

Process budgets use `HeatmapBudgets`, loaded by the main app and sentinel-lab entry point from `heatmap/budgets/decodedChunks`, `spanSources`, and `cpuCeiling` in the same settings domain, with YAML defaults `decoded_chunk_bytes: 536870912`, `span_source_bytes: 268435456`, and `cpu_ceiling_bytes: 1073741824`. Each is clamped to 1 MiB..4 GiB; the ceiling is then raised to at least the sum of the two tiers (up to 8 GiB). The lab passes budgets explicitly through `LabData::configure()` and preserves them across cache clears; direct users/tests use struct defaults without reading YAML or QSettings. The service validates budgets before starting. Chart controllers are created explicitly on its data thread; S6a creates none in the main app. Layouts snapshot chart settings only, not shared CPU budgets or shared manual tick memory.

**Paper trading (server):**

```yaml
trading:
  mode: paper
  slippage_bps: 2
```

`slippage_bps` must be a finite number in [0, 10000). A value outside that range (or NaN/inf) is ignored with a warning and the default `2.0` is used, not the previous value. Limit orders fill at the limit price with no slippage.

## TLS files

| Key | File | Default | Meaning |
|-----|------|---------|---------|
| `tls.cert_file` | `server_config.yaml` | `certs/sentinel-server.crt` | Server certificate chain (PEM). The stream listener does not start without a loadable certificate and key. |
| `tls.key_file` | `server_config.yaml` | `certs/sentinel-server.key` | Server private key (PEM). |
| `client.server.ca_file` | `client_config.yaml` | `certs/sentinel-server.crt` | CA file the client uses to verify the server. If it is empty, missing or cannot be loaded, the client refuses to connect and logs an error naming the configured and resolved path; there is no unverified fallback. |

`ConfigLoader` does not resolve these paths: it copies the string as written. A relative path is therefore opened relative to the process working directory (not the config file's directory), so the default `certs/...` works only when the process starts from the repository root. Use absolute paths when launching from elsewhere. Generate certificates with `certs/gen-certs.sh` (or `gen-certs.ps1` on Windows).

## Full options

See the default files `config/server_config.yaml` and `config/client_config.yaml` for every key and comment. Override only what you need in the `.server_config.yaml` / `.client_config.yaml` copies.

## Market profile (MP)

The market profile is built from flow data (`ProfileStreamController`, the engine in
`libs/core/profile`); the server has no separate profile publisher. Its
TPO look is configured here (`tpo:` in `client_config.yaml`):

| Key | Default | Meaning |
|-----|---------|---------|
| `theme` | `rainbow` | `rainbow`: square colour walks red to violet across the session's periods. `calm`: single blue hue. `sage`: single green hue. `indigo`: indigo `#2e2a78` to sky `#8fc0ff`. A theme saved from Settings or the Agent API wins over this key. |

The removed `tpo.layout`, `tpo.session`, `tpo.period_minutes`, `tpo.sessions` and `tpo.row_px`
keys are ignored if present, like other unrecognized YAML keys; there is no migration. The
squares and the session are chart settings, chosen in the chart header's MP menu (the chevron right
of MP) and saved per chart under `heatmap/<chartId>/`:

| Setting | Default | Meaning |
|---------|---------|---------|
| `profileSquares` | `15m` | `15m` or `30m`: the width of a TPO square. The engine keeps 15-minute periods; 30-minute squares fold two of them, so switching never refetches. Statistics stay on the engine's periods. |
| `profileSession` | `day` | `day`, `week` (from Monday 00:00) or `month`: the calendar session each profile covers in the chart time zone (`timeZoneId`). `sessions`: each day split back to back into Asia (17:00 New York to 08:00 London), London (to 09:30 New York) and New York (to 17:00 New York), every boundary in its city's zone with its DST, every day including weekends; the chart zone changes only labels, never these boundaries. A change selects new sessions from the cached data. Choosing Week or Day in the MP menu also selects 4h or 15m chart bars respectively when served. This leaves square duration alone. While MP is on, chart intervals too fine to fit a full session within 8,192 bars are disabled. The check allows for the longest month and daylight saving changes. Toggling MP, restoring a layout or applying a settings patch does not select an interval. |
| `profileNaked` | `off` | Naked levels: `off`, `poc` (each finished profile's POC) or `all` (POC, VAH and VAL) for the chosen measure, drawn right from the profile's end until the first later minute whose exact traded low-high range contains the level's price (POC: its row's centre; VAH: the top edge; VAL: the bottom edge, the same price the line and tag show). A line never revisited runs to the pane's right edge with a tag (`nPOC 47,655`); a revisited line ends at the touching minute, dimmed and untagged; a line that meets a minute that is not loaded, unrecorded, or partially recorded with no recorded trade before any touch is dashed and stops there (never called naked). Computed on the flow worker from the loaded slabs with every publication, only while not `off` and only for finished sessions. |

The MP toggle and its measure (`time` or `volume`) are session-only: a fresh profile starts with
MP off.

Letters are session-relative: `A`-`Z`, then `a`-`z`, then repeat. They fade out
when a square is too small to read; the coloured squares remain.

**Style.** The rest of the TPO look is one style model (`libs/gui/chart/core/TpoStyle.hpp`),
edited in Chart Settings > TPO and saved for every chart under `tpo/style/<key>` in the GUI
settings (keys `theme` and `<element>.color|opacity|visible|width`). Elements: `cells`
(fill opacity, default 95%, and the gap between squares, default 1 px from 6 px squares), `letters`
(on; off draws blocks), `outsideVa` (rows outside the 70% value area keep 55% brightness),
`valueArea` (an optional band behind the value area), the level lines `poc`, `vah`, `val`, `ibh`,
`ibl` (IB = the high and low of the session's first hour on the profile tick), and `tags` (level
tags at the plot's right edge for the newest session on screen). The POC row and line default to
neutral white. Level lines sit under the squares and reach across the session. Presets: `letters`
(default), `blocks` (letters off) and `indigo` (the indigo theme). Reset in the TPO
tab forgets the saved style.

## Related documentation

- **`docs/ARCHITECTURE.md`** — How server and client use config (e.g. `server_config` on connect).
- **`docs/PAPER_TRADING_QUICKSTART.md`** — Paper trading setup and hotkeys.

## Trade bubble style

`bubbles` in the client YAML sets the initial style (also accepted under `client.bubbles`):

| Key | Default | Meaning |
| --- | --- | --- |
| `fill_opacity` | `0.40` | Buy and sell fill opacity, clamped to 0–1. |
| `max_radius` | `18` | Maximum radius in logical pixels, clamped to 4–48. |
| `minimum_btc` | `0.38` | Inclusive BTC-USD execution-size minimum in BTC; basis for other products. |
| `ring_width` | `1` | Inward ring width in logical pixels, clamped to 0–3. |
| `ring_visible` | `true` | Show the dark ring. |

Settings → Trades uses the same element model as TPO. Buy fill, sell fill and ring
each have colour, opacity, visibility and radius or width.
Buy/sell defaults use the app's positive/negative tokens (`#2EBD85` / `#F6465D`),
and the ring uses the chart-background token (`#0F1114`) at full opacity.
Passive marks (including the first without a predecessor) use 35% of each element's
opacity: 14% fill at the default 40%. A sweep with a price change uses full opacity.
Sliders edit opacity, radius and ring width; the minimum has a product-scaled slider
and exact base-unit input. Logical sizes scale once with the window's DPR.

Element edits are shared by charts and saved under `tradeBubbles/style/<element>.<property>`
in the same `Sentinel/SentinelTerminal` QSettings store as TPO. Base-size minimums
are saved only when the minimum control changes, separately under `tradeBubbles/minimum/<product>`;
appearance edits leave automatic minimums automatic. Editing ETH-USD never
changes BTC-USD's minimum. User edits override YAML. Reset Trades restores the configured
element defaults and removes only the current product's minimum override.

BTC-USD defaults to 0.38 BTC regardless of price. Other USD products use
`minimum_btc × latest observed BTC-USD price / latest product price`. Until a BTC
price is available, the reference is $100,000, matching the existing heatmap auto-sensitivity
convention (thus a $38,000 notional minimum at the shipped default). Until a product
price is available, its automatic base filter is zero. Unsaved automatic minimums
are rounded to two significant figures and refresh on incoming trades only when the
rounded candidate differs from the active minimum by more than 5%; saved minimums
stay fixed. This uses prices already received by the chart feeds and makes no network request.

The base-size filter applies to each completed mark's summed base size after sweep/slot
placement; all fills contribute to a Slot aggregate and its VWAP. The separate quote
minimum is an additional filter applied after sweep merging. Bubbles default above
candles (`tradesAboveCandles=true`, z=2.5; false uses z=1.5). Nearby bubbles stay
separate up to the 4,096-mark geometry budget. Above that budget,
the density fallback merges each side into 6 px spatial bins, then the smallest fitting
6 px multiple if needed. It preserves all qualifying notional with weighted centres,
the largest capsule span and strongest opacity in each bin; no older marks are
dropped. Existing exchange-time/slot placement and sweep semantics are unchanged.

## Chart timeframes and retained trades

`chart.timeframes_ms` configures candle aggregation, the candle-history allowlist,
and advertised chart/recording timeframes. Its default is
`[1000, 60000, 300000, 900000, 3600000, 14400000, 86400000]`; the loader keeps
positive durations, sorts and deduplicates them, and keeps defaults for an empty
result. The checked-in configuration adds 100:
`[100, 1000, 60000, 300000, 900000, 3600000, 14400000, 86400000]`.
`chart.default_timeframe_ms` defaults to 0 (use the first configured
candidate); the checked-in configuration selects 60000.

`chart.timeframes_ms` accepts 100 (100 ms candles), 1000 and minute multiples;
the aggregator rejects any other value with a warning.

`chart.history_bars` maps a configured candle timeframe in ms to the number of
closed bars the server guarantees to keep in RAM for it (only 100 and 1000 are
served from RAM). A key that is not in `timeframes_ms` is ignored with a warning.
A timeframe with an entry keeps between the value and the value + 10 percent
once populated: when it holds more than value + value/10 bars, the oldest are
dropped down to the value. A timeframe without an entry keeps the 10,000-bar
cap: at most 10,000 bars, trimmed to 9,001 once full (9,001..10,000 once
populated). An absent key means no entry; there is no default value. The
checked-in configuration sets `{100: 18000}` (100 ms keeps 18,000..19,800
bars; 18,000 contiguous buckets are 30 minutes) and has no 1000 entry, so 1 s keeps the 10,000-bar
cap. Values are clamped to
[350, 200000] with a warning (350 is one history page; 200,000 bounds the
element count at about 12 MB per product before a trim, allocation up to about
twice that). The value takes effect at the next server start. At every start the
server rebuilds the newest 30 minutes of 100 ms and 1 s bars from the capture
journal (when those timeframes are configured) with these retentions; coarser
RAM history is empty after a restart. There is no knob for the rebuild.

`trade_overlays.retention_columns` defaults to 5120 (8192 in the checked-in config).
Retained execution history uses exactly
`clamp(2 * max(1000, default_timeframe_ms, timeframes_ms...) * max(1024, retention_columns), 300000, 86400000)`
milliseconds.
These sections may be at the YAML root or under `server`. Server `heatmap.*` keys
are retired, with no aliases. Existing `data/heatmap` archives are untouched and
no longer read or written. Deploying this change requires the owner present.

The `trade_overlays` section now contains only `retention_columns`, which controls
the RAM tape used by trade-history replies and is advertised in `server_config`.
The profile-only `grid_height` and `tick_size` settings have no readers or wire
fields. Market profiles and footprint cells use recorded flow data.

## Standalone pristine capture

`sentinel-capture` uses CLI options only and does not read or edit these YAML
files. Its default root is `/Volumes/T7/sentinel-data/raw-l2`; it refuses an
unmounted external volume and the server's recording directory. Defaults are
1-second/1-MiB zstd blocks, fsync after every block, one connection and one RAWL2
v1 stream per product, and one shared disk queue pool:

| Option | Default | Meaning |
|---|---|---|
| `--queue-mib` | `512` | Pool for all products (1..4096 MiB). Allocated only as frames queue; about 0 bytes in steady state. |
| `--queue-floor-mib` | `2` | Per-product share no other product can take (0..256 MiB). Products x floor must not exceed `--queue-mib`, else the capture refuses to start. |
| `--metrics-port` | `8091` | Prometheus `/metrics` and `/ping` on 127.0.0.1; 0 = no listener. |

Use `--root`, `--symbol`, `--symbols`, `--block-ms`, `--block-bytes`, `--fsync-blocks`,
`--zstd-level`, `--duration`, `--key-file`, `--jwt` and `--ca-bundle` to override
the other defaults. The launchd plist passes none of the queue or metrics options. See [the capture runbook](RAW_CAPTURE.md) for detached startup,
SIGTERM shutdown, offline verification and the RAWL2 format.

### Profile blocks

The chart controls menu offers **Market profile** after the primary layers (the header's **MP**). It is
OFF by default and owns activation of `ProfileFeed`: disabling it releases its history wants and
live subscription. `GET /api/v1/profiles` reports `disabled` while off. The standalone data feed
still accepts `SENTINEL_PROFILE_DATA=1` for data-only consumers; an attached chart layer overrides
that initial value with its own toggle.

`ChartLookSettings.profiles` holds `measure` (`time` by default, or `volume`), the square width,
the session and the outside, value-area and POC colours. The layer and measure are session-only and
available through `POST /api/v1/layers` as `profiles` and `profileMeasure`; `profileSquares` and
`profileSession` are saved chart settings (above). Changing measure uses the same immutable
accumulators and does not refetch or refold. Statistics always use the frozen product tick.
The TPO look keeps its period colours and facing volume histogram as you zoom out. Letters
and gaps disappear as space runs out. Periods sharing a device pixel contribute in proportion
to their coverage, including partial coverage at the end of a row. Thin buy and sell bars
share pixels the same way. When the gaps close, the horizontal POC and initial-balance
levels remain even if the side strokes and initial-balance marker no longer fit.

The TPO and volume profiles face each other within the calendar session. At small widths
the two profiles get roughly equal space, with a larger gap between sessions than between
the two shapes. As a full day, week or month widens the split eases back to two thirds for
TPO. Shorter trading sessions stay closer to an even split so the histogram also grows as
you zoom in. Empty periods do not add cells. The same TPO period and visible time bounds
produce the same split regardless of the chart candle interval. When the session grows wider
than the price pane, its volume histogram stays at the session end. Its width is capped at
one third of the pane or the histogram width when the session just fits, whichever is larger.
Panning can move the bars offscreen without rescaling them. Below one device pixel of space
for the volume histogram, only the TPO and levels remain where they fit.

In the Blocks look, Time packs one block for each occupied period at each row, left from its calendar-session start.
Volume draws continuous bars, normalized so the largest row spans the session's period count.
All visible sessions share a time-derived 15-minute block width. The one-device-pixel gap fades
linearly between block widths of 6 and 2 device pixels, disappearing below 2. Thin rows blend by
their exact pixel coverage, except a subpixel POC occupies its centre's device pixel at full POC
colour. Hole-only sessions retain normal colours with no hatch. A building session with data
hatches its live right edge at the end of its newest minute with trade data, without dimming its
body. This edge comes from the profile snapshot and does not depend on a rendering clock. Empty
sessions draw nothing, including future sessions. Coverage state remains available in `/profiles`.
Drawing is clipped to the price pane.
