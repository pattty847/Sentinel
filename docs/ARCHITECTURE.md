# Sentinel Architecture

## Overview

Sentinel is a GPU-accelerated trading terminal with a mandatory client–server design. The server runs as a headless daemon for data ingestion and aggregation; the client is a Qt6/QML visualizer that connects remotely.

**Core principles**

- **Client–server split** — Ingestion and visualization are decoupled. Server owns data and data/trading config; client owns rendering, UI and visual preferences.
- **GPU-resident rendering** — Heatmaps and labels are rendered on GPU via client-side price binning of sparse recording chunks and an MSDF atlas.
- **Hot-path efficiency** — Bounded buffers, binary heatmap chunks and raw live tails feed client-side GPU binning; control messages use JSON.
- **Deterministic threading** — Network I/O (Boost.Beast), journal/recording workers and rendering have separate execution contexts. Qt data handoffs use queued connections; Asio executor posts and synchronized snapshots handle other thread boundaries.

## Major Subsystems and Ownership Boundaries

Sentinel is rigidly divided into three main operational theaters: **Core**, **GUI**, and **App Bootstraps**.

### 1. Core (`libs/core`)
**Responsibility:** Business logic, networking, state management, and data aggregation.
**Ownership & Boundaries:**
- The Core uses QtCore (QObject/signals, QTimer, QByteArray, QString) and QtNetwork (local sockets and metrics HTTP). It cannot have any Qt GUI, Quick, QML or scene-graph dependencies.
- **`marketdata`:** Owns the exchange connections and feed parsing (`MarketDataCoreEngine`).
- **`sentinel_profile` (`profile`):** Qt-free immutable period slabs from minute flow rows, exact integer Time/Volume folds and statistics. The caller supplies the symbol, fixed price tick, minute coverage and revisions. Source bins must fit wholly inside a profile bin; unknown-side volume remains unlocated. Periods fill low to high for Time. Ranges are minute-aligned, periods anchor at their start, and adjacent profiles merge at period edges without changing accumulators. Both measures use 70% value area, growing pairs with ties toward the price-range centre (then lower price); IB uses the first hour's minute extrema. The library owns no calendar, fetching, cache or rendering. `fold` borrows pointers to immutable cached slabs; adjacent profile merge already borrows references. `ProfileTicks.hpp` freezes the seven supported product grids; unknown symbols have no profile. Sealed partial minutes retain their rows and a separate partial coverage count.
- **`sentinel_book_analytics` (`marketdata/analytics`):** Qt-free, bounded snapshot/trade analytics: price-aligned liquidity diffs, level age/flicker and sampled history. `sentinel_core` links it publicly. Consumers own these non-thread-safe objects on the GUI thread and supply monotonic snapshots; symbol/tick changes and book withdrawal reset state. This library has no GUI wiring or feed ownership.
- **`servermodel`:** Owns the central state of the server. It aggregates journal-fed trades into candles via `TimeframeAggregator` (100 ms and 1 s windows are rebuilt from the journal by the roller worker at startup and installed once, `roller/CandleRestore`), retains execution history for trade-history replies, and serves recording chunks and raw live tails.
- **`roller`:** Offline RAWL2 v1/v2 reading, shared journal feed parsing, daily product grids and deterministic BookRecorder driving/checkpoints. Capture owns the exchange connections; both live serving and batch conversion consume its journal. See [ROLLER.md](ROLLER.md).
- **`heatmap`:** GUI-independent sparse heatmap model (`SparseColumns`, `TimeComposer`, `binCell`/`binColumn` CPU reference, `ChunkCodec`, `HeatmapResolution`); see "Sparse heatmap core model" below.
- **`protocol`:** Owns the client-server websocket communication (`SentinelStreamClient`, `SentinelStreamServer`). See `docs/SENTINEL_STREAM_CLIENT.md` for the stream client’s DTO decoding and delivery.
- **`trading`:** Owns simulated order execution, local order storage, position tracking, and the shared replay/paper-trading backtest core. `SimulationBroker` keeps full event history and summary statistics for replays; `LiveTradingSession` creates it with `HistoryRetention::None`, so the server publishes events without keeping them.

### 2. GUI (`libs/gui`)
**Responsibility:** GPU-accelerated rendering, declarative UI, and data sourcing for the visualizer.
**Ownership & Boundaries:**
- The GUI layer exclusively owns rendering logic, QSG node generation, and visual widget behavior. It heavily employs Qt6, QML, and QSG.
- **`sentinel_chart_core`:** Chart state, raster mapping, time authority, frame construction, and the `PublishedFrame` GUI/render handoff. It links `sentinel_core` and QtCore, with no GUI Qt dependency; `sentinel_gui_lib` links it publicly. The Quick shell supplies surface DPR and keeps QSG ownership.
- **`datasources`:** Acts as the ingress point from the Core network layer. `RemoteGridDataSource` receives book, trade, candle and flow messages and dispatches them to the renderer; the heatmap arrives through `HeatmapDataService` (chunks and the live raw tail).
- **`render`:** The performance-critical hot-path. Owns the generation of QSG structures (e.g., `HeatmapTileNode`, `MsdfGlyphNode`). Must avoid manipulating `QObject` trees on the render thread to ensure low-lag performance. The Qt Quick shell delegates frame construction to `chart/core/ChartViewController` and publication to `chart/core/FrameProducer`; see the chart-core section below for ownership.
- **`lab`:** Benchmark and inspection harness using the production heatmap GPU components, with local recording or server-stream input, hosted by its own Quick item rather than `UnifiedGridRenderer`.
- **`qml` & `widgets`:** Owns the declarative scenes (e.g., `DepthChartView`) and the dockable window management (e.g., `ChartDock`, `OrderBookDock`).
- **DOM (`models/DomModel`, `widgets/OrderBookDock`):** the datasource ingests every book delta; the dock stores every active-symbol trade (price, size, exchange trade time, aggressor) in a fixed 8,192-event ring even before a book arrives or while hidden. A visible, non-minimized 67 ms timer publishes 2,001 contiguous integer price buckets to a retained table model, including empty levels; scrolling pins the price window and Recenter / follow restores automatic centering. Bid/Ask bars use a square-root scale against the maximum of the rows the viewport shows; that maximum rises at once and decays over about 300-500 ms. Bar colours sample the heatmap's default palette image (`HeatmapPalette`), size text uses contrasting ink against the bar and background, with a dark backing where Pulse marks cross the digits, the best bid and best ask size cells are filled in the side colour, and prices draw their last three digits bright and the leading digits dim. A Σ toggle in the heading (persisted in the shared `Sentinel/SentinelTerminal` settings) switches Bid/Ask to cumulative size from the touch outward; otherwise a faint cumulative depth line runs inside the bars. The ladder fits a 180 px dock with Bid / Price / Ask; buy/sell volume columns collapse first, leaving a slim signed delta at intermediate widths, then delta collapses at the narrowest widths. The default layout requests a compact 260 px DOM (Qt may adjust for neighboring dock constraints). Sizes default to Adaptive (three significant digits, raised to five to distinguish neighboring sizes, with a leading zero); Compact drops the leading zero and keeps three digits, while Adaptive + dim de-emphasizes small USD notionals; tooltips show the float precision the server sends (7 significant digits) and data roles keep full values; prices retain tick precision. There is no horizontal scrollbar. Two single-line metadata rows carry tick/units, bucketed spread and freshness; full book-top/count-window details remain in tooltips. Resting quantities use base units; prices/tick and bucketed spread use quote units. Buy/Sell are traded volume in base units and Delta is net signed volume over the trailing 60 s by exchange trade time (BTC peaked at 3,365 trades per minute over 2026-10-13..23, so the ring covers the minute; if evictions ever drop trades inside the minute, the summary names the span after the newest evicted stamp). One rule decides window membership for volumes and the summary: now - 60 s < trade time <= now + 1 s; trades stamped further ahead wait for their time. Δ magnitudes below the selected format's dust floor show ≈0; unsigned dust is marked below that floor (1e-8 in Adaptive, 1e-4 in Compact). Unknown aggressors stay in the ring but are excluded from buy/sell/delta; trades without an exchange time are not windowed. The status bar shows the active symbol, state and age of the last accepted book message. The DOM shows the state, including Live, at every width. Its tooltip gives the full state, any reason and the shared `MarketHealth` book age or the local book’s last-change age when known. Quiet books are not stale merely because their prices do not change. Every product's replica uses the server-published tick unchanged, preserving shared resolution for chart book-top lines and the Agent API; BTC-USD uses the configured tick and other products use the server's metadata-derived tick. The GUI datasource has no roller dependency. Effective ticks above 1% of midpoint or best levels collapsed to zero suppress the ladder and spread with an explicit server-aggregation explanation; the client cannot recover precision lost upstream. No hub visibility hook, core throttling, or per-event table-item construction is used. **Liquidity Pulse** (heading toggle "Pulse", persisted as `OrderBookDock/pulse`, default on): on every exposed 67 ms tick, changed or not, the dock feeds `sentinel::book::BookDiffClassifier` the rows just published (the visible rows plus 8 each way, at most 256, ascending by price) with the trades received since the previous tick; trades and snapshots share one monotonic clock and trades are stamped on receipt, never by exchange time (`dom.pulse` probe shows out-of-interval trades). Each classified change flashes on its price row for 1.2 s: added = a bright segment growing outward on the bar with a `+size` tag, pulled = a grey dashed outline of the removed size with a `-size` tag, eaten = the row flashes in the aggressor's side colour (buyers eat asks: bid colour) with a `×size` tag. On the solid best bid and ask fills, the trade tag has a dark backing that stays opaque for the first half of the flash and fades out by expiry. Changes under 5% of that side's largest visible level are not flashed. A footer sums pulled and eaten per side over the last 10 s (all sizes, rows on screen plus margin) and names the biggest pull. Flash state and tag strings (capacity reserved once, refilled in place) are preallocated per row and rotate with the window; tags are drawn from glyph strips rendered once per font, scale and colour, so fresh flashes add no allocation to publish or paint; fading rows repaint through `DomModel::needsRepublish`, which settles once the last flash ends. Hidden, minimized or Pulse off does no classification; returning starts from a fresh baseline, as do a symbol switch, a tick change and a withdrawn book. **Row grouping** (aggregation-row menu `domGrouping`, persisted as `OrderBookDock/grouping` and `OrderBookDock/groupTick`, client side only): each row sums `group` native levels on the absolute grid `[k*group, (k+1)*group)` of native level indices (`models/DomGrouping`, the chart-edge ladder's convention). Choices are native plus the heatmap tick presets (`heatmap::presetLadderUnits`) that are whole multiples of the native tick, at most 1,000 levels and 1% of the mid. Auto (default) takes the smallest choice at which at least 60% of the 20 rows each side of the touch hold size, through a 750 ms hold; Link follows the heatmap selector's Manual tick at once and falls back to the nearest choice when that tick is not a whole multiple (INV-178). Bars, sizes, Σ, Buy/Sell/Δ (by trade price), best-cell marks, Pulse rows and the price column (each row's lower edge at the row precision) follow the grouped rows; the header spread and Lean stay native. A grouping change or a server tick change keeps the price at the middle of the rows on screen on its row (owner, 2026-10-25). Link follows any whole multiple of the native tick exactly (no cap), tested in integer price units (the heatmap's units and price scale against the native tick's exact decimal, on their least common scale, all products checked); a native tick that is not a decimal of at most 9 digits or a price scale that is not an integer in [1, 1e9] is Unsupported (nearest offered size, tooltip names both), and a tick coarser than the replica band shows the whole book in one row (tooltip says so). Native keys stay below 2^49 and the group at most the band, and the window top is clamped to a window beyond the band, so every group x key product fits int64 and Pulse keys stay in range (`DomGrouping.hpp` static_asserts); Auto and the fixed menu keep the 1,000-level and 1%-of-mid caps (short menu, bounded Auto search). Grouped rows are filled only for the rows on screen plus 32 each side, widened to 4,096 native levels; a scroll that exposes rows past them republishes before paint. Σ beyond the filled rows comes from `LiveOrderBook::sumRange` (exact sums cached per 64-slot block, recomputed only after a change in the block; also used per row for rows coarser than 128 levels), so a far-pinned view costs its edges plus one read per block (`dom.publish` probe: cost, levels, depthReads, rows; `dom.group`: Auto target and changes). Auto needs 70% (FinerFill) to step to a finer size.

### 3. Application Bootstraps (`apps/`)
**Responsibility:** Executable entry points.
**Ownership & Boundaries:**
- **`sentinel-server`:** CLI bootstrap that instantiates the Core data daemon.
- **`sentinel-capture`:** Thin CLI bootstrap for per-product exchange capture and RAWL2 journal/fan-out output.
- **`sentinel-gui`:** UI bootstrap that instantiates the Qt `QApplication` and connects to the server daemon.
- **`sentinel-roll` / `hmc2_diff`:** Thin QtCore bootstraps for the core roller and decoded recording comparison; output policy and conversion logic live in `libs/core/roller`.
- **`sentinel-backtest`:** Minimal CLI bootstrap that replays RAWL2 journal trades or imported CSV through the shared trading simulation core, with a CSV dump for identity/gap comparisons. Legacy binary tick input is removed.
- **`sentinel-lab`:** Benchmark and inspection harness for the production heatmap GPU path (S5c): `LocalChunkTransport` -> `ChunkFetcher` -> `HeatmapSourceController` on a heatmap-data thread (`lab/LabData`) -> `HeatmapTileNode` in a plain `QQuickItem` (`lab/LabItem`). Headless `--screenshot`, `--tick-change-frames`, `--s5-bench` (vs the B1 hybrid) and the binner compute `--bench`; interactive `--window-screenshot`; tick controls (`--tick`, `--zoom-rows-px`, `--no-crossfade`), `--end-utc` (a pinned closed range), `--band-edges` (E4) and `--charts`.

## Data pipeline

### Server

```
Exchange → capture → RAWL2 journal + fan-out → roller → ServerDataModel + HMC2 → SentinelStreamServer → WebSocket
```

- **MarketDataCoreEngine** — Capture-only exchange connections, feed parsing, order book updates. See `docs/MARKETDATA.md`.
- **ServerDataModel** — Central hub for all symbols; coordinates persistence and streaming.
- **JournalTradeEventSource** — Reads RAWL2 trades for backtests independently of the book feed, preserving IDs and converting maker sides to aggressor sides. No legacy tick files are read or written.
- **TimeframeAggregator** — Journal-clock aggregation (e.g. 100 ms, 1 s): bars close only on the product's journal time (its trades and the feed watermark); there is no wall-clock candle timer.
  `exportSeries`/`restoreSeries` move one timeframe's bars between aggregators without emitting; an opt-in, only-rising journal floor (`seedJournalFloor`) drops stale trades while a seeded timeframe has no bar. `roller/CandleRestore` (`rebuildCandles`) rebuilds the newest 30 min of 100 ms and 1 s bars from at most 4 journal files ending at a given record (installed by the serving roller at startup).
- **SentinelStreamServer** — Serves binary heatmap chunks, raw live tails and related streams to clients over TLS WebSocket. Each client session is owned until explicit teardown, serializes model events on its Asio executor, and enforces bounded event/write backlogs. Live subscriptions accept captured products only; chart lifetimes do not acquire or release upstream feeds.

`FlowChunkStore` builds sealed `.flc` files on a separate utility-priority worker beside the FLD1 `FlowStore`.
FlowStore owns their shared per-product RAWL2 catalog and inventory, source identity primitives, and recorder-grid
lookup/fallback. Archive refresh has its own lock; chunk cancellation does not wait for a complete FLD1 replay.
The chunk store owns only its output files, per-instrument epoch/fences, and availability index. History-worker
reads validate files and recheck fences/epochs before returning exact section bytes. It has no wire or live-model
consumer yet. The server stops the chunk worker before FlowStore and the journal roller.

### Client

```
TLS WebSocket → SentinelStreamClient
                ├→ RemoteGridDataSource → chart feeds → UnifiedGridRenderer → GPU
                └→ HeatmapDataService → HeatmapGpuLayer ────────────────┘
```

- **SentinelStreamClient** — Boost.Beast WebSocket client; parses, validates, and emits typed slice DTOs. Flow live JSON/FLB1 and its replay barrier share the bounded FIFO decode worker; sealed SCK1 chunks use the same bounded decoder, with immutable batches delivered through queued Qt connections. See `docs/SENTINEL_STREAM_CLIENT.md`.
- **FlowChunkClient / FlowChunkView / FlowSeriesBuffer** — `RemoteGridDataSource` owns the process flow service beside its stream connection and joins it before destroying the client. The `flow-chunks` thread owns fetching and composition; the thread-safe 256 MiB cache owns historical bytes. View wants carry drawn bounds, timeframe and pan direction; 5a's planner owns levels, padding and ordering. Footprint reads rows, CVD/footer read summary (current held rows can satisfy summary). `FlowChunkView` combines immutable sealed chunks with bounded live previews; sealed coverage replaces live regardless of revision, and never relinquishes ownership to a preview. Availability precedes subscribe, subscribe resets live revisions, the FIFO replay barrier ends replay, and refusals retry with 100 ms..5 s backoff. `FlowSeriesBuffer` is the GUI-owned drawn window plus a screen of margin per side (within 8,194 buckets), replaced by a generation-fenced publication. CVD's reset-prefix summary is a scalar, not a second history store. There is no minute-and-higher FHE1 client path, edge sample or seal probe. One-second flow temporarily uses `FlowSecondHistory`: bounded FHE1 pages from RAM/journal replay, at most one flight with a 30 s deadline, 100 ms..5 s retries, and no requests at/after the live bucket. Its GUI buffer holds at most 8,194 seconds including the CVD prefix. Ownership metadata uses a 32-selection LRU and is cleared on host changes. `flow.timing` measures view-to-visible-fill for cache/fetch/live and the existing feed build times; `client.mem` reports composed-buffer, candle and replica memory.
- **Fixed Footprint grouping** — `FlowMailbox` records the visible row metadata consumed at sync. A lock captures a uniform, complete Auto band increment after native rounding, even when the window is still loading. `FootprintStep` stores the reduced price fraction. `FlowFeed` accepts only whole multiples of each native increment on the source’s own scale. It groups from absolute zero, computes whole-column peaks before clipping and trims optional overscan before checking the 131,072-cell bound. A malformed or incompatible visible column or a visible overflow withdraws all cells and spine coverage for that window. `ChartTextLayer` places the pause cue over candles. The saved lock survives the pause. Changes of symbol, timeframe or lock synchronously withdraw old coverage and advance a generation shared by the feed and render layers. Fixed stage and text decisions use the current frame without retained thresholds.
- **FlowFeed / FootprintCellsLayer** — The GUI feed bins flow into three reusable heap snapshots per chart (back, pending and current). Each holds 4 MiB of cells plus 8,194 column slots. The GUI thread shares 2 MiB of scratch across bars and charts because one bar uses 16-bit row offsets. Retained footprint geometry peaks at 1,671,192 coloured vertices per chart (about 19.13 MiB of vertex data, excluding backend copies). Each bar needs at most two quads for its card and divider, and each cell needs at most two for its bid and ask. Per-bar extrema and maximum single-side volume include offscreen rows. A shared GUI-published `FootprintPresentation` carries formatting settings and per-bar coverage; render sync owns the common LOD history. `FootprintLod` picks the stage from the logical column width only: Hidden only for an invalid raster or a non-positive column; Strip for any column below 24 px down to the chart's shared zoom-out limit (each strip fills exactly its column, no overlap) (one band-wide cell tinted by the dominant side, no spine, full candles), Cells from 24 px, Numbers from the 13 px mono text width; 2 px hysteresis. Auto Footprint groups rows on the supplied raster tick. Before a tick arrives, the camera uses a one-device-pixel interval for mapping. Only Footprint derives a row price from the greatest common divisor of valid visible bars' native increments, including the source row step and using each bar's own price scale. Withdrawals keep empty columns without contributing a row price. Overscan cannot establish or refine the grid. Cells, labels, dust and spine coverage use the row price. A zoom or resize reprojects cached native rows through the current camera until the feed rebins. A changed pixel interval alone leaves candle coverage intact. The snapshot retains the camera tick and its origin so a real tick replacing an equal pixel interval invalidates the old rows. Bands start at multiples of the row price times the band size, anchored at zero (`footprintBandStart`). Each bar rounds its band size up to a whole number of native bins. The grouping factor k is the larger of the stage minimum (`footprintBandRows`, 6 px or 17 px for Numbers) and the budget minimum (`footprintBudgetBandRows`, at most 131,072 cells across all visible bars). Disabling numbers caps the feed at Cells. Both factors retain hysteresis on the same symbol, timeframe, grid and tick origin. A smaller stage factor must clear the minimum by 1 px. `footprintSpanCount` counts columns and rows from device pixels (`widthDev / colPxF` and `heightDev / rowPxF`, using `pxPerPrice() * rowPrice` in place of `rowPxF` on a derived grid), so panning on that grid preserves grouping. The camera maximum is 8,192 selected-timeframe intervals, independent of logical width, DPR and enabled layers. `HeatmapChartPort` carries the heatmap density limit separately for raster and zoom policy; it does not clamp the stored camera. The heatmap admits stored spans up to `heatmap::maxTimeSpanMs(itemLogicalWidth, tf)` and suspends beyond it (see heatmap admission below). Admitted views retain the existing camera arithmetic; wider views use continuous time scaling. Price zoom limits remain `PriceCameraLimits` (chart/core), independent of the tick. `kMaxChartSurfaceBars` (8,194, including two partial edges) bounds the composed `FlowSeriesBuffer` viewport, footprint snapshot and `CvdSeries`. In Auto, time and price overscan shrink before any visible bar. Visible bars are binned newest first, so if one still cannot fit the far past goes, never the live edge. `ChartNumberFormat` is Qt-free, fixed-buffer magnitude formatting shared by every chart layer. The layer reuses geometry for opaque chart-background cards, centre spines and outward proportional bid/ask bars; dust suppresses side labels in split cells and filters the combined amount in narrow strips. `CandlestickOverlayItem` draws a left pill/wick only for covered bars in spine mode. The layer publishes fixed-capacity card rectangles during geometry update. `ChartTextLayer` passes a span of those rectangles to heatmap label layout, which omits intersecting whole label boxes before glyph submission; text submission order stays unchanged. No ChartFrame field or UGR state is involved. QML, the Agent API and the Footprint and Order Flow settings pages share the persisted footprint and CVD settings model. The cells layer is the only footprint: the footprint layer is on or off and has no source setting. The standalone stock chart has no flow presentation.
- **Pane layout and rendering** — Qt-free `PaneLayout` arranges price, the optional flow footer and the indicators above the time axis. `PaneArrangement` orders Volume, CVD and RSI, retains hidden slots and maximizes one indicator without changing saved sizes. `PaneLayoutQml` sends a single settings patch through `LayerVisibility` on a move or committed resize. Price takes the remainder with an 80 px minimum, or the full available height in a shorter chart. The footer hides before indicators compress. Resizing a divider commits the affected heights on release. Passive compression preserves preferred heights. Two-pixel QML rules cross the value axis using the existing gap and the next pane’s top padding, with unchanged hit areas. The price rectangle still bounds the heatmap, candles, overlays and price fitting. Indicator surfaces share horizontal pan, time zoom, fit and a single time cursor. Each indicator gutter scales its own `PaneValueAxis` on drag and returns to automatic on double-click. The GUI stores validated RSI ranges and Volume zoom ratios by chart, symbol and interval. Render sync resolves a restored Volume ratio against the first available peak. CVD starts each session on automatic scale because its zero depends on the selected window or calendar rule.
- **VolumeFeed / VolumeState / VolumeBarLayer** — During GUI polish the Volume overlay selects real bars from `CandleSeriesBuffer` for the drawn camera, including a partial left bucket. The selected symbol and interval identify the series. The camera supplies the column width. Explicit equity ends determine both overlap and the span of shortened sessions. Only positive finite volumes from visible bars contribute to the maximum. `PaneRenderSource` holds two reusable snapshots in `VolumeState`. After item synchronization, while the GUI is blocked, the overlay takes the latest pending snapshot and advances its revision. The layer checks the submitted viewport, time window and camera cadence. Joined bars project each time boundary independently. Spaced bars use the candle body geometry. A reusable second geometry draws an inset, one-device-pixel edge, shared by adjacent bars. The render link retains only plain state and belongs to one window.
- **StockSessionFeed / StockSessionState / StockSessionLayer** — A 15m or 4h stock page carries its announced extended hours, and `CandleSeriesBuffer` keeps them in the same series as the bars, so replacing or discarding one replaces or discards the other. The GUI feed publishes the hours of the selected symbol and interval into `PaneRenderSource` with the saved colours and opacities. The price plot (fields plane, below volume and candles) and the Volume pane each own one layer instance over that state. `forEachSessionBand` maps every boundary by its own time on the frame's camera, snapped to device pixels when the time axis rests, and cuts it at the plot. A layer keeps one mesh, creates it only when there are hours to shade and rewrites it only when the hours, style or time axis change.
- **CvdFeed / CvdState / CvdLayer** — `cvdStripPx > 0 || flowFooter` enables flow publication independently of Footprint. One three-buffer mailbox supplies the cumulative series and footer totals to both panes in either sync order. `CvdFeed` and `CvdHistory` own visible, day, week and session resets, prefix coverage and the display zone. The CVD title names the basis and its value follows the cursor. `ChartPaneItem::coverageDetail` gives the hover the start of a partial total, and `LayerVisibility::cvdSnapshotPosted` refreshes an open one. `TimeReadout::ahead` marks a bucket that has not begun on the frame's clock, which the panes leave empty. Its badge keeps the most recent value in view. A missing bucket has no reading. The existing `cvdStripPx` setting stores the requested height up to 400 logical px, with zero meaning disabled.
- **FlowFooterLayer** — The saved `flowFooter` switch defaults off. Colored cells use 72 logical px for the header and Delta, Cum and Vol rows. The cursor reads the bucket’s interval, unthinned totals and unit. Quiet buckets carry proven zeros, missing buckets stay empty, and a subpixel bucket sampled for a device column is identified as a sample. A 100 ms chart uses whole one-second flow buckets. Adaptive uses 55 px and a label stride anchored to absolute bar indices. The saved `footerMode` selects colored cells (`exact`) or adaptive text (`adaptive`).
- **RsiPaneFeed / RsiState / RsiLayer** — RSI 14 starts hidden. The saved `rsiStripPx` stores its preferred height, with zero meaning disabled. The GUI feed computes Wilder RSI from closed candles with positive volume. The first value uses 14 price changes from 15 traded closes. A gap restarts warmup unless coverage proves a quiet interval. The layer maps its 30–70 band and dotted levels through the same automatic or held scale as the line. The badge shows the latest available closed reading in view. Both indicators share retained grid, marker and text geometry through `PaneFurniture`.
- **Pane frame handoff and text** — `ITimeAxisMappingProvider` supplies a retained, plain `PaneRenderSource`. The shell copies the mapping beside the bubbles publication when price nodes are submitted. Pane roots consume it after synchronization while the GUI is blocked, as the bubbles item does. Each pane builds a local frame with its own bounds, preserving fractional time columns and translation exactly. Each text renderer shares the chart atlas. Cursor movement can update a title or marker while retaining the curve and footer table. Time-axis text has its own item beneath the last pane, bounded to the price canvas width. `AxisTextService` publishes its tick snapshots into plain `TimeAxisText` state. `SENTINEL_FRAME_PROFILE` reports the price shell plus separate `FRAME PROFILE` lines ending in `pane=volume`, `pane=cvd`, `pane=rsi`, `pane=footer` and `pane=timeAxis`. Comparisons include the cost of each visible pane.

- **ProfileFeed / ProfileStreamController / ProfileDataCache** — The feed is off by default; the independent `ProfileLayer` owns activation when attached to a chart. Standalone data consumers retain the explicit `SENTINEL_PROFILE_DATA=1` override. Disabled feeds hold no wants or live subscription. The feed selects whole visible sessions plus one neighbour each side in `DisplayTime`'s zone (the persisted `profileSession`: day, week or month, or the Asia/London/New York sessions on their cities' clocks; 15-minute engine periods anchored at each session start), with no session cap. Edge-session bounds avoid calendar enumeration during pans inside the same first/last sessions. Its independent ID shares `FlowStreamController`'s `FlowChunkClient`. Sparse background wants select at most 16 missing, availability-listed 1m rows hours (the shared fetcher still admits only two at once); they rank below every foreground visible/padding key and are released after slab construction. Sealed slabs retain source epoch/hash identities and survive decoded chunk eviction; availability changes and revision/hide events invalidate them. Arrivals compose on a 50 ms debounce; source-hour dirtiness limits slab revalidation and session folding to changed inputs. Terminal failures/unavailable keys are skipped until reconnect or a relevant availability change, and unchanged background wants are no-ops that preserve other consumers' failures. Invalidation identities follow only the selected instrument. Selected slabs survive budget pressure; the 64 MiB LRU evicts only unselected sealed slabs, while cancelled provisional selections are discarded. Pre-recording sessions retain empty unrecorded results without minute slabs. Results reuse sealed prefixes and remain published during selection changes until a replacement arrives. Worker composition checks a cancellation token between slabs; a weak GUI relay makes consumer destruction nonblocking. Sealed chunks replace provisional minutes, including across reconnect; partial/unrecorded minutes are holes. The Agent API exposes both numerical measures and independent profile layer controls. The market profile is the chart's only profile: the server has no separate profile publisher or REST candle fill. Background insertion at the shared chunk cache LRU tail remains deferred; profile wants retain their existing lower priority.
- **ProfileLayer / profile renderer** — GUI publication forwards immutable profile snapshots through a mailbox; sync copies plain presentation settings. The Profiles plane hosts a lazy node, clipped to the price pane. A binary search selects visible sessions; only their row arrays are retained. Immutable profile identity changes with input revision, and row arrays rebuild only on that change or a measure switch. Each session draws one RHI quad with a storage buffer of fixed-tick row widths and engine-supplied value-area/POC classes. Pan and zoom update uniforms, never statistics. The shader analytically integrates every row under a pixel and the periodic horizontal gap; there is no minimum row height or sampling cap. GPU resources are released through QRhi cleanup callbacks. The TPO look reuses `TpoOverlayRenderer` through its scene input only (squares, letters, levels, IB, buy/sell histogram, stats box); its squares fold the engine's 15-minute periods into the persisted `profileSquares` width (15 or 30 minutes) without a refetch.
- **RemoteGridDataSource** — Owns the book, candle, flow and profile controllers. Footprint cells use sealed rows chunks and live flow previews; CVD/footer use summary chunks; the market profile folds rows chunks.
- **HeatmapDataService / HeatmapGpuLayer** — The heatmap: chunk requests and the live raw tail on the heatmap-data thread, drawn by `HeatmapTileNode` (S5-S6; the legacy band renderer was removed in S8a).
- **History workers** — SentinelStreamServer separates local history from remote calls: two disk workers admit at most eight queued/running jobs (heatmap/flow chunks and availability, flow/trade history); two network workers admit at most four (candle REST). Completions re-enter the owning session through its Asio executor. Shutdown joins both pools before waiting for sessions. Jobs cancelled before worker entry skip work and delivery while still releasing worker-side flights and settling session bookkeeping; already-running jobs retain their cancellation checks and deadlines.
- **ChartViewController** — Owns `GridViewState`, the chart session, `ZoomGlideState`, `ChartCamera`, `ZoomGlide`, `ZoomController`, `PriceFitter`, `LivePlacement`, `TimeframeSwitch`, `PriceCarryPolicy`, `MidLock` and `KeyboardPan`; `advanceFrame` advances a held pan key, the glide policy and the lock's spring, and `framePending` keeps the shell's polish loop running while any of them needs frames. `ZoomGlide` handles glide start, advance, end and translations. The policy emits raster, viewport, polish and update requests through direct shell connections; UGR retains the reused polish timer. `PriceFitter` owns time/price fitting, candle-dirty refits, reusable candle scratch and price carry. It reads candles through `ICandleSource` (`CandleBufferSource` in the shell), fits to whole rows of the Manual tick the frame predicts (`chart_raster::fitToPredictedTick`). The controller forwards the committed view and limits through the heatmap port. `ChartCamera` computes rest, drawn and predicted-end cameras, drawn time windows and pan shifts through value ports. `chart::camerasFor` composes captured `CameraInputs` without following GUI state; camera results and the sync frame share `BinView`.
- **ZoomController** — Owns click rungs, continuous zoom, gesture position, the lazy settle timer and route/axis wheel carry. It uses `ChartCamera`, `ZoomGlide` and `LivePlacement` directly; UGR retains Qt event adaptation and a direct update-request connection; `ChartViewQml` owns the QML zoom, pan, fit, timeframe and follow controls. `WheelInterpreter::classify` is Qt-free and distinguishes notches, gesture ends, continuous input and ignored input. The timer is injectable for tests without an event loop; `PolicyTimer` supplies the shared QtCore single-shot implementation for zoom and price carry. Span helpers preserve the separate ordinary and directional clamp expressions.
- **FrameProducer / ChartFrame / FrameAck** — `ChartViewController::frameInputs()` captures viewport, surface, time, activation and camera/glide values while the GUI is blocked. `FrameProducer` uses those values and `ITickAuthority` to choose the tick, compose cameras and publish the mapping before sibling items sync; it never follows a `ChartCamera` or GUI-state reference. `HeatmapChartPort` supplies the tick authority. Raster-surface comparison belongs to the producer; the Quick shell retains probe logging, profiler marks and the queued raster/viewport notification. `FrameAck` owns GUI control atomics, sync-time frame IDs and submission, and rendered completion publication. A frame's `viewportVersion` is the camera revision captured with its viewport (`chart::PaneCameraSnapshot`, `GridViewState::publishCamera` advances it with `viewportChanged`), not the last control's; the surface size has its own revision. `PublishedFrame` locks its one mutex separately for step reads, step writes and frame publication. Producer arithmetic allocates nothing; the existing heatmap tick authority can queue Qt calls on tick changes.

- **MidLock** — Lock to mid (`view.lockToMid`, Agent API `lockMid`, off by default). A critically damped spring (`kStiffnessPerSec`) moves the centre of the stored price window toward the book mid (`ChartSession::bookMidValid`; else the last trade) through `setGpuViewportSelf(..., preservePlacement)`, so the drawn camera moves by whole device pixels; it never steps away from its target, rests within half a device pixel and asks for frames (`polishRequested`) only when a book top or trade moves the target out of that band. It holds while a price glide or price gesture owns the drawn price and adopts any window another route committed. It and the auto price scale are exclusive (either turning on turns the other off). Routes: `GridViewState::setPriceLocked` keeps chart drags time-only; `ZoomController` anchors chart wheel and pinch price zoom at the locked centre (`zoomAnchorY`), so the lock keeps the new span; price-axis routes, explicit bounds (`ViewCommands::releasePrice`) and keyboard price pans release it.
- **KeyboardPan** — Arrows and Shift+WASD on a time axis. A press steps one displayed bar, or `kPriceStepFrac` of the height, through `ViewCommands::panDevicePixels`. That commits whole device pixels with the released drag's `ChartCamera::panShift`, moves a zoom glide with the picture, and releases follow-live (time) or the auto price scale and `MidLock` (price). After `kHoldDelayMs` the hold moves at a constant share of the plot per second, measured from the frame clock with stalled frames capped, and commits each frame so history loads as it is reached. Only a press the policy saw starts a hold: key repeats are taken and ignored. The release, another command, a mouse drag, a symbol switch or lost focus clears it, and nothing coasts. `ChartInputRouter::ownsKeys` answers before every movement whether the plot still owns the keyboard (scene focus, no drawing input, menu or dialog), and `DepthChartView` stops the hold on focus loss. It also stops the hold when a paper TP/SL drag begins and withholds F and the pan keys until that drag ends, because the drag reads its price from the plot's scale. An execution axis is refused and keeps `GridViewState`'s 10% arrow steps.
- **LivePlacement / LiveEdge** — `LivePlacement` owns follow padding, placement flags, initial-view settings and the lazy 50 ms bootstrap timer. `LiveEdge` selects the live-time authority: heatmap anchor at one minute and above (exclusive-end ceiling unchanged), newest accepted active-symbol trade timestamp below one minute (`ChartSession::lastTradeMs`, reset with the symbol). A trade at an exact boundary belongs to the bucket ending one timeframe later. Follow runs only when the trade bucket changes; late and other-symbol trades cannot advance it. Trades more than `LivePlacement::kMaxTradeLeadMs` (5 s) ahead of the injected clock are rejected. Below one minute, startup waits for an active symbol and an explicit timeframe choice (the implicit 100 ms default cannot seed), then uses a frozen provisional clock placement until a trade; the first trade replaces it even backwards while following, preserving pristine resize behavior. A book can seed price independently. A pair opened from a candles-only chart is placed at the clock (`placeAtClock`) once its timeframe is restored, with span and follow-live kept: the old window says nothing on the new axis. The exception is a detached BTC-USD clock window left for a live BTC series, which comes back unchanged on the same product (`returnFromLiveSeries`). Pair-to-pair switches keep their time window. `PriceFitter` uses this same authority for return-to-live, time fit and default view; `TimeframeSwitch` captures the previous and next live-bucket ends separately. Time steps preserve MidLock's price spring. Clock and timer are injectable for policy tests without Qt GUI; tick, auto-scroll and update requests use direct shell connections. Price-carry storage remains in `PriceFitter`, with application wired to `PriceCarryPolicy` by the controller. The last-price line is the forming candle's close, else the newest trade: `ChartViewController::linePrice` reads the candle source's newest live bar (seq > 0) of the shown symbol and timeframe at frame time, falling back to `ChartSession::tradePrice`.
- **TimeframeSwitch** — Captures the old drawn camera and span before changing layer limits, then supplies value inputs and camera probes to pure `planTimeframeSwitch`. The controller sequences glide termination, deferred limits, plan application and view sync. Its direct `timeframeChanged` shell hook requests an update and emits the QML notification in that order.
- **PriceCarryPolicy** — Captures manual price scale across symbols and reapplies it when the new price scale is known, or when its injectable single-shot timer expires for a live-only symbol. Carry storage and candle scratch remain in `PriceFitter`; limits and price-interaction reactions delegate to the policy. `ICandleSource::available` preserves the shell buffer's lifetime check before the newest-close fallback.
- **IChartLayer / LayerRegistry / ChartLayers** — `registerChartLayers(registry, owned)` updates heatmap, footprintCells, profiles, drawings, priceLine, ladder, text, drawingReadouts, lastPriceLabel and crosshair in that order. The crosshair hands its time readout to the time-axis pane through `PaneRenderSource::crosshairTime`. Its output planes give one fixed chart stack: fields (UGR content), volume bars (child depth 1), bubbles when configured below candles (2), candles (3), the market profile (4), default bubbles (5), and foreground ladder/panes/text (6). Candles and bubbles are children of UGR; layer enable flags never change their depth. Two retained child items host the profile and foreground subtrees. Plain-C++ render links attach each subtree as soon as both roots exist, independent of item sync order; either root can be rebuilt or destroyed first, and window changes replace the links. `IChartLayer::createContainer()` supplies each layer's retained root when the registry builds the chart root; heatmap supplies the opacity gate containing the tile, and text supplies the text renderer root. The tile also draws the now column: the replica book (`chart/feeds/NowBookFeed`), binned on the CPU at the live picture's tick (`render/heatmap/NowColumn`), in the market's current bucket. The average the live bin holds for its forming bucket never draws: it is cut out of every picture, and once the market is past that bucket it shows the loading hatch until the average rolls over. Book messages carry no time, so the bucket needs two sources to agree (`render/heatmap/MarketTime`): the newest exchange time seen on a trade or in the average, and the local clock; after the local clock passes a boundary the book is withdrawn until one of them confirms the new bucket. The book's known prices run from the lowest to the highest level received since its snapshot. No book, an unconfirmed bucket and prices outside that range draw nothing, and a card in the pane says which (`HeatmapLayer::submitNowNotice`). Below 1m nothing is recorded or averaged, so the now column is the whole heatmap: the previous timeframe's picture is dropped at the switch, the pane says there is no depth history, the bucket is the one open on the corrected clock while an exchange time was seen in the last minute, and a followed view moves with it. The optional extension (`extendHeatmap`, the header's Extend) repeats that column to the pane's right edge, so it sits with the heatmap under every other layer and draws nothing while the heatmap's gate is closed. Lazy overlay nodes cannot change that order. The registry marks profiler stages between layers. `HeatmapLayer` owns tile preparation, label layout/signature state and atomic after-render checks; its shell callbacks queue GUI work. `ChartTextLayer` owns the atlas, axis snapshot service and begin/axis/labels/end pass. Frames retain both the unsnapped item bounds used by axis text and the rounded render surface.
- **BookLadderFeed / LadderLayer** — The book ladder at the price pane's right edge (off by default; `layers.ladderLayerEnabled`, zone width `layers.ladderWidthPx`, `FrameContext::overlays.ladderPx`). No strip is reserved: the plot reaches the price axis whether the ladder is on or off, and the ladder draws in the foreground plane over the rightmost `ladderPx` of the pane (over candles, the market profile and the heatmap's extension). `UnifiedGridRenderer::setLiveBook(const LiveOrderBook&)` hands every replica update to the GUI-thread feed: it forwards the global top to `LivePlacement` on every update (ladder on or off), and while the ladder is on and the chart exposed it arms one 67 ms coalescing timer (also armed by `rasterChanged`, a committed viewport change, `panVisualOffsetChanged` and the layer's republish request). The timer bins the replica's dense capture onto the published frame's drawn rows in native server-level indices (`floorDiv(base + idx, displayTick/serverTick)`, absolute bins `[k, k+1) * tick` as the heatmap) and posts a `LadderSnapshot` (generation, validity, completeness from the capture's known scan range) through a pointer-swap mailbox. `LadderLayer` takes it in `sync`, draws when the snapshot is valid, of the frame's tick and overlaps the frame's drawn bins. Snapshots contain only whole bins known on both sides; the layer clips its bars and badge candidates to those rows and draws them under the zone's clip, every bar ending at the pane's right edge and growing left by the zone width times its size over the largest drawn size (either side; a bin holding both sides draws its ask in the upper half of the row and its bid in the lower half, or, in a row under two device pixels, the shorter bar over the longer); otherwise its gate is at opacity 0 and, once per snapshot built for another frame, it asks for a republish after rendering. A symbol switch starts a new generation (old rows never survive); an empty update withdraws without advancing the receive time. **Wall radar** (`layers.wallRadarEnabled`, threshold `layers.wallMultiple`, off by default): `chart/feeds/LadderTracker` feeds each valid and complete snapshot's bin rows (window plus margin) into a `sentinel::book::LevelTracker` on the GUI thread against the feed's wall reference and writes per-row wall age (how long the level has been at or above the multiple; a drop below that ends within the flicker window keeps the clock, a longer one restarts it), flicker counts (saturated to 32/16 bits), wall and hot flags (a flicker within 10 s), the side medians and the nearest native wall per side beyond each drawn edge (by real price; none when no level there passes the multiple; capped when the side's scan stopped short of the band end) into the snapshot. A side's reference median is taken over its nonempty display bins among the 32 from its touch outward (`BookLadderFeed::kWallReferenceBins`), from the whole capture, so dust far from the market at a wide zoom does not make every level a wall; an incomplete capture classifies its known rows against the captured reference without changing the tracker's last observed reference. Ages survive any view change on the same bin grid (pan, resize, a price zoom that keeps the display tick). An incomplete snapshot is no tracker observation (unknown prices are omitted; known wall rows can still show notional badges, and age/flicker history does not advance); an invalid one, every withdrawal, a symbol generation, a resnapshot (`LiveOrderBook::epoch()`, advanced by `initialize` and `clear`, is part of the series id), a display tick change and radar off restart the series. The tracker clock is a monotonic port, forced strictly increasing; the receive time stays wall time. While the radar is on and the feed active it republishes every 67 ms (15 Hz), and the timer takes the earliest requested deadline. The layer draws wall bars in the straight palette top colours (premultiplied at compile time) instead of the plain bar colours; a hot wall keeps its side's colour, lifted toward white (bars and badge text alike). With the text atlas built it also lays out (`chart/layers/LadderBadges`, render thread, in the labels stage; partial captures submit badges first and exclude overlapping heatmap cell labels) one badge per wall row or thin-row price band over the chart, right-aligned at the ladder zone's left edge and wholly inside the pane (a pane too narrow for a pill shows none) (the formatted notional only, with the size text right-aligned at the pill's fixed right edge whether or not the heatmap draws cell value labels; the tracker still computes wall age and flickers and uses recent flickers to set the hot colour, but neither value appears in badge text; the larger notional's side when both are walls, ties to the ask; thin rows share absolute price bands of `ceil(pillHeight * dpr / rowPxF)` rows, so membership is fixed during a pan; candidates are tried largest-notional first, with lower-ranked walls available when a band's winner cannot fit; pills must be wholly inside the surface and clear of edge pills and selected row pills; at most 64 strongest eligible bands, with later bands counted in the `ladder.badges` probe), and up to four edge pills (an arrow, the wall's notional and, dimmed, its distance from the drawn edge; ask nearest the edge, bid inward; a hollow arrow when that side's scan stopped short) for the found candidates, placed by real price against the current drawn window, so a candidate the camera has since brought on screen draws none. Backgrounds and arrows are a second vertex-colour node under the gate but outside the zone's clip; the text goes through the labels stage (`ChartTextLayer` calls `LadderLayer::submitLabels` before the heatmap labels on partial captures and after them on full captures, between `beginFrame` and `endFrame`). On its first radar frame per scene-graph root the layer calls `ChartTextRenderer::reserve` for its five text colours (bid, ask, their hot variants and the dim edge-pill distance), which makes each colour's node, shared atlas binding, material and glyph capacity at once (and zeroes the new vertex tail on the next update), so a colour first used later allocates nothing. Badge candidate, band and selection storage is reserved at construction and reused; collision distances are measured on the price grid before pixel snapping. `chart/shell/LadderBinding` wires the ports, triggers and exposure.
- **TradeBubbleFeed** — Owns the GUI-ingested tape, bubble settings and sync-time frame publication. `TradeBubbleOverlayItem` takes `ITradeBubbleFrameSource`, obtains the shared frame through it and consumes it after synchronizing without casting to UGR. The shell retains symbol filtering and the QML settings notification at its original point within settings assignment.
- **LayerVisibility / ChartLookSettings** — Shell policies own the layer exclusion rules and the tone, candle and TPO look state (the market profile's squares). `ChartLookSettings` sequences client and server config application, including the existing final tone sync. UGR exposes constant QObject groups: `view` (`ChartViewQml`), `candles` (`ChartLookSettings`), `tpo` (`ChartTpoQml`: the market profile's TPO look, owned by the look settings), `debug` (`ChartDebugQml`) and `layers` (`LayerVisibility`). The `view` property retains its concrete `ChartViewQml*` meta-type so inline grouped handlers run in QML notification order; `Connections` function slots run after dependent bindings. Signals are emitted on their owning group at the original notification points. Mapping consumers use `ITimeAxisMappingProvider::viewNotifications()` for view signals; frame reads remain on the mapping provider.
- **AgentApiFacade** — `mainwindow/AgentApiFacade` owns the GUI Agent API server, snapshots, controls, session/selection epoch, receive timestamps and trade tape. MainWindow injects explicit state getters and named UI actions, forwards selection/connection/timeframe and data-arrival events, and starts the server before connecting the data source. At teardown it destroys the server before detaching the chart or destroying any callback dependency; the facade remains at the former server member position.
- **ChartAgentPort** — `mainwindow/ChartAgentPort` captures the controller's stored-view snapshot and `PublishedFrame::current().raster` separately, applies viewport requests through the controller, and binds the Agent API control revision to `FrameAck`. AgentApiFacade supplies metadata and obtains the port through its renderer context; viewport JSON fields belong to the port and codec.
- **UnifiedGridRenderer** — Qt Quick item and `updatePaintNode()` (one root: the gated `HeatmapTileNode`, then the overlays and text); retains item lifecycle, render sync and policy wiring during the chart-core migration.
- **HeatmapTileNode** — QSG render node; bins and draws the span sources on the GPU with the chart palette.
- **ChartTextNode** — Colour buckets, pane text, profile tags and TPO letters share one atlas texture per window scene graph. Nodes retain the upload; the last node releases it, and scene-graph invalidation clears every material before releasing the texture. A rebuilt atlas replaces the upload even at the same dimensions. Independent charts with identical atlas images share the same upload; each upload remembers both matching and rejected image identities, so new colour/session nodes compare each distinct image at most once. Steady frames only compare image identity. Textureless nodes block scene-graph traversal while retaining their geometry. Shader parameters, glyph geometry and the disk atlas cache are unchanged.
- **MsdfGlyphNode** — QSG node for MSDF glyph quads from atlas textures.

### Portfolio

View → Portfolio opens a disconnected dock beside Watchlist. Load Webull and
Refresh each request one read of the selected CopeNet account. No timer polls
the broker. The timestamp records the fetch time on this machine. Prices may
be older. Arrow keys, Home, End, Page Up and Page Down only change the
inspector. Clicking a row or allocation segment, or pressing Enter or Space on
a row, opens the chart through the Watchlist handler. Explicitly chosen
charts follow normal symbol logging. Chart prices never update this snapshot.

The GUI embeds the adapter and pipes it into the trusted local CopeNet virtual
environment. It reads account balance and positions through the existing SDK.
It skips the gateway, snapshot cache, history, enrichment and order paths.
Before constructing the trade client, the adapter checks both CopeNet's
authorization status and the SDK's exact local record. It rechecks that
record immediately before the SDK requests server validation. Missing,
malformed or expired authorization requires renewal in CopeNet. The one-shot
interpreter suppresses SDK log and token file writes. A request times out after 30 seconds. A verified failure
for the same account leaves the last snapshot marked stale. Unknown or changed
identity clears the display. The first loaded account stays pinned until exit.

Only USD equities and ETFs are shown. A partial warning covers skipped positions,
missing fields and totals that do not reconcile within one cent. Short positions,
negative cash and incomplete data suppress allocation. Broker net liquidation,
cash, market value and unrealized gains remain independent. The summary sums
available position gains only when every holding has basis and gain. Fractional
shares and costs retain the precision supplied by the normalizer.

Amounts, quantities and notes start hidden. Tickers and percentages remain
visible. Edit note keeps up to 500 characters per account and instrument in
memory until exit. Layouts retain placement and visibility. The sample preview
is for injected test fixtures only.

### Live BTC tick candles

On a confirmed BTC-USD main subscription the existing interval control and keyboard
accept `10T`, `100T` and `1000T`. Choose any clock interval in that same control to return.
The heatmap price tick stays independent. Changing N leaves the real product lease in
place and preserves the previous clock preference. A pending switch blocks entry.
Reconnect requires the manager to confirm the held BTC lease again.

`MainWindowGPU` routes a tagged `ChartInterval`. The local series `TICK:LIVE:BTC-USD`
belongs to the chart, buffer and read-only API. Market consumers, the watchlist and
subscription manager retain `BTC-USD`. The layer mask suspends heatmap, studies,
drawings and order actions without rewriting the user's layer preferences.
`LiveTickChart` keeps one `LiveExecutionFeed` per GUI source, checks the selection
generation, step and publication revision, and withdraws the projection on departure
or loss of proof. Stale replies cannot repopulate a different selection.

`LiveTickPolicy` maps the drawn half-open window to inclusive numeric IDs.
Following tracks the occupied edge with ordinary padding. A detached retune keeps
an observed ID at its original horizontal fraction. Only the storage pin is shortened
when the viewport spans over 200 aligned blocks. Camera bounds remain independent
of the pin. The execution clock maps each priced slot to its first observed exchange
time, including out-of-order timestamps. See [market data](MARKETDATA.md#live-btc-tick-coverage)
and the [Agent API](AGENT_API.md) for coverage and coordinates.

### Live BTC 1 BTC candles

The same control offers `1 BTC` after the three tick sizes, on the same confirmed lease.
It is a `ChartInterval` of kind `LiveVolume`: a quantity, never a duration, a count or a
saved timeframe. `LiveTickChart` owns the one `LiveExecutionFeed` for both kinds. A change
between a tick size and 1 BTC is `retune` with `Selection::oneBtc()` or a tick selection on
the same wire slot and lease, and the other local series is retired first. The local key
is `TICK:VOLUME:BTC-USD`. `instrument::liveSeries` is true for either local key, and every
guard that keeps a local series away from subscriptions, the book, studies, drawings,
orders and saved settings uses it. The clock view saved on the way in survives changes
between local series, so leaving returns to the original interval and camera. A detached
clock window returns with both ends unchanged on the same product. A followed one, and
any other product, is placed at the clock (`LivePlacement::returnFromLiveSeries`).

`LiveVolumeMap` (chart core, no Qt GUI) holds the delivered groups per UTC hour and places
them: one equal slot per group, one empty slot per coalesced unpriced range between or
after shown groups. Groups the worker holds outside its delivered window and the unpriced
past before the first shown group are a crop and get no slot. A slot is found by lookup in
both directions and is never derived from an ID. One `apply` replaces groups, slots, the
inverse lookup and the separators and reports its cost. It refuses an update whose kept
part it does not hold, and the series is then withdrawn. At most 32,768 positions are shown.

`LiveVolumeChart` turns each `volumeChanged` publication into one `CandleSeriesBuffer`
update after checking sender, selection, generation, revision and quantity. While
following, the oldest surviving group keeps its slot and `LivePlacement` follows the
newest priced group, moving back when a withdrawal does. The first priced groups place
the view once, also when follow was turned off while the chart was still empty, because
the entry placeholder is nowhere near a slot. While detached, it reads the
execution under the pointer (else the group nearest the middle of the view) before the
update and the map keeps that execution's slot, so the camera does not move. If that
execution leaves the delivery, the surviving groups stay in place, the notice says why
and one narrow request asks for it again. `LiveVolumePolicy` bounds a detached request
to the shown groups up to the nearest separator and to 200 aligned ID blocks.
Hover reads the real group: exact amount, whole trade count, how it closed and its first
and last exchange times in ID order.

### Tick candles, offline replay

`sentinel-gui --event-replay <file> --event-replay-sha256 <hex> --event-replay-origin <id>:<rank>`
shows BTC-USD candles of 100, 250 or 1000 executions from one pinned local file. It needs
`--agent-host`, opens no server connection and refuses every other instrument. Optional
`--event-replay-from <epoch ms>` and `--event-replay-speed <0.1..1000>` set the replay clock.
The launch supplies the execution rank origin for this offline chart.

**Tools → Open Offline BTC Tick Replay…** opens the same thing without a terminal, for one
approved recording only (`approvedBtcReplay`): Coinbase BTC-USD, 17-18 December 2026, by SHA-256
and an experimental origin, from 18 December 14:00 UTC at 20x. `OfflineReplayLauncher`
(`mainwindow/OfflineReplay`) asks for the file, checks it on its own thread with
`ExecutionTape::load`, and starts this executable detached as `--offline-btc-replay <file>`. That
process checks the file again, keeps settings and caches in a private temporary directory that it
removes on exit, and opens neither a server connection nor the Agent API. It logs as
`sentinel-replay-*.log`. A replay window has no feed state or book age in its status bar and
no menu item for another replay.

1. `ExecutionTape` decodes the file and accepts it only if the decoded bytes match the pinned
   SHA-256 and an unbroken run of ids and ranks reaches the pinned id at its pinned rank. The
   first missing id ends the run. It keeps 24 bytes per execution, at most four million.
2. `EventReplaySession` feeds `EventCandleReducer` in id order up to the replay clock. An
   execution arrives once its time and all earlier ones are reached, so nothing later can
   show. Changing the candle size regroups the arrived executions. A candle cut by the start
   of the input is never drawn. The status line says provisional, verified or gap.
3. `EventReplayFeed` runs both on a worker behind the `EquityFeed` interface and extends the
   GUI's `CandleSeriesBuffer` through `extendObserved`.
4. The instrument key `TICK:<pair>` selects `ExecutionAxis`: positions are ranks times 1000,
   held in the camera's and the buffer's time fields, and every candle has an equal slot. A
   detached view keeps its executions while candles arrive or the size changes. Only
   `ExecutionClock` maps a position back to an exchange time, for `TimeAxisModel` labels and
   the crosshair. Where no candle exists there is no time. Layers, panes and drawings that
   are placed by time are unavailable.

### Equity candles

1. The search field and watchlist resolve typed instrument keys. A bare BTC or ETH
   requires a market choice. Pairs use the server subscription manager. Selecting
   `EQ:AAPL` releases pair leases and can work with the recorder disconnected.
   Equities suspend book, flow, profiles and trading. The header and API expose
   only 15m, 4h, 1D, 1W and calendar 1M. The first selection uses 1D.
2. The Yahoo adapter runs a child on a worker thread for the viewed ticker.
   Interval changes reuse the worker and socket. A generation accompanies every
   command and reply. Only current snapshots replace the GUI's observed bars.
   Source bars and schedules live in an application cache partitioned by grain,
   session and adjustment basis. Quotes are displayed separately.
   15m and 4h draw one native 15m source. 1D, 1W and 1M draw one daily source.
   The stored page draws first and carries the time of its request. A visit or
   switch asks the provider only after a source boundary, a regular close or a
   15-minute daily age. A request in flight belongs to its source and survives a
   change of interval. Partial 15m replies join the stored rows by timestamp, and
   keep the hours of days they do not cover. They must reach the last stored bar.
   A split, or an overlap on another price basis, discards the source.
3. Exchange-local dates use America/New_York. Native 15m rows belong to dated
   premarket, regular or postmarket segments. The 4h clock starts at the first
   announced segment of a continuous session. Starting at 04:00 puts the 09:30
   open inside the 08:00–12:00 candle. A scheduled break or a new day restarts
   the clock. The final candle ends with the session. Empty buckets stay empty.
   Missing schedules cannot establish a session. A late regular 15m row shows a
   waiting status beside the separate quote and earns one recheck, never a bar.
   The same schedule travels with the 15m and 4h bars as shaded premarket,
   after-hours and overnight spans. Overnight needs both edges announced on
   consecutive dates. Unusable hours drop the spans and keep the bars.
   Regular split-adjusted daily OHLC supplies local calendar days, Monday weeks
   and calendar months. Holidays with no rows stay blank. UTC ends are exclusive.
   Zoom uses a nominal 30-day month. Refreshes respect the follow-live switch.
4. A 1D chart skips weekends (`skipStockWeekends`). `WeekdayAxis` maps an instant to
   New York weekdays: a weekday is one column, a weekend lies on the seam between Friday's
   end and Monday's start, and a holiday keeps its column. Only the picture counts weekdays.
   `GridViewState` and `RasterCamera` hold positions on the axis, so pan, zoom, glide and
   follow-live stay linear. Everything else keeps epoch milliseconds and converts at the
   camera: `TimeAxisMapping` (its bounds and helpers), `MappingFrameContext`,
   `ChartViewController::snapshot` and `realWindow`, the heatmap view, the Agent API and QML.
   `RasterCamera::xDev` and `drawnStartMs` are axis positions. For real times use
   `epochToXDev`, `epochAtXDev` and `drawnEpochWindow`. A null axis is elapsed time and
   passes values through unchanged.
   `TimeAxisPolicy` chooses the axis when a page, symbol, interval or the setting changes,
   never per frame, and converts the stored view in the same step. It lands a zoom and
   commits a drag first. Each axis has its own whole-pixel column history. Going back to the
   axis a view came from restores that window and its columns, unless the view moved or the
   selection changed in between. A symbol or interval is always left on elapsed time. One candle
   that no weekday can hold puts the whole series on elapsed time.
   Drawings keep epoch anchors and are never rewritten. Moving a whole mark shifts its
   anchors by one elapsed time, so its width can change by up to two columns when an end
   crosses a weekend. The date range tool reports real elapsed time.
5. **Add a subscription provider.** Implement another feed behind the factory. Keep credentials,
   venue mapping, rate limits, reconnects and entitlements inside that adapter. Give each
   source its own cache namespace and include adjustment basis and session in cache identity
   if configurable. Keep quotes, consolidated trades and depth distinct. Before enabling
   another source, replay the same fixture through both adapters, test late deliveries after
   cancellation, split corrections, holidays, daylight saving transitions and provider loss,
   then compare overlapping regular-session bars on the same basis. Expose delay and
   provenance before letting users switch. A depth subscription would require an explicit
   capability and a separate book feed. A candle subscription alone grants no book access.

## Chart readouts and commands

`ChartInputRouter` passes the pointer from price and the lower panes to
`CandleReadoutQml` on the GUI thread. It uses the same raster camera and device pixel
as the crosshair. The candle source supplies bars and coverage for the selected symbol
and interval. A lookup checks the delivered start and exclusive end, so a gap cannot
borrow a neighboring price. The readout refreshes under a stationary pointer as the
camera or data changes. `CandleHover` lists those events once, for the readout and the
crosshair. On each one the router also gives `CrosshairLayer` the hovered candle's
interval. At sync the layer checks it against the drawn camera and puts the vertical
guide on the wick, using the overlay's geometry (`CandlePixelGeometry`). The panes take
that column and the candle's start from `PaneRenderSource::crosshairTime`. Without a
single drawn candle the guide stays on the pointer. The readout's opaque QML overlay
accepts no input and takes no plot space.

`ChartViewController::linePrice` is the one price behind the dotted line and the last-price
tag. For a live tick or 1 BTC series it is `ICandleSource::liveClose`: the newest candle's
close while the verified stream ends in that candle, otherwise nothing. A view pinned more
than 32,768 groups back does not hold the newest 1 BTC group and shows neither.

`LayerVisibility` owns the independent session switches for the last price and countdown.
`BarCountdown` uses the live candle's own end and a recent trade in that candle. It
schedules a single wakeup for the next second while counting. `LastPriceLabel` uses
the same frame price as the dotted line and reserves its rectangle during sync.
`AxisTextService` omits ticks under it and `CrosshairLayer` shifts an overlapping
pointer badge inward. All three use the same frame's layout.

`DepthChartView` routes search, interval entry and shortcut help only from an idle,
focused chart body. `ChartInputRouter::viewKey` (F and `KeyboardPan`) then takes its keys before
the single-letter commands. `HeaderStripModel` checks interval text against the current header
choices and reuses its selection signal. `ShortcutBinder` supplies the reference dialog.
The header's manual screenshot action asks `MainWindowGPU` to copy the chart image
after saving. The file-only path covers agent hosts, the controller hook and input
delivered by `AgentApi::InputDispatcher`, including its timeout release.

## Chart drawings

The main chart and Sketch Lab use the same stroke recognizer and hold-versus-pan policy in
`libs/gui/drawing/Geometry`. The chart input router waits for movement beyond five logical
pixels before starting a pan. A stationary 300 ms hold shows a cue. Pointer event timestamps
distinguish a delayed pan from a drawing. Each sample is mapped into the camera at press
time so the preview follows live market motion. The recognizer fits in that same coordinate
system at release. Drawing waits for the selected symbol’s price to be seeded.

The drawing mailbox owns per-symbol, in-memory objects keyed by stable IDs. Canonical
time/price anchors and source samples generate geometry for both picking and rendering.
Resized bounds and whole-mark translation are stored separately so switching to ink
preserves the original stroke and switching back restores the resized shape. A draft
overlays a committed object until accepted. Tapping the same draft leaves it open.
New sketches auto-accept after six active seconds. Reopened edits have no timer.
The chart-owned editor exposes compact controls through `view.drawings`, pauses on
hover, hide and inactivity, and keeps favorites for the session. During live camera
motion the picker moves only if a handle becomes obstructed and hover has ended.
An ordinary drag pans unless it starts on an unlocked handle or a reopened
drawing. An interruption restores the pre-drag draft. Switching symbols accepts the
previous draft, while changing timeframe keeps the draft open. Undo cancels an open
draft first. Each symbol has its own bounded undo/redo history of 64 changes.

Price levels store a single price and display precision. The renderer spans the
current plot width. A Shift-drag stores both time and price anchors in drag order.
Levels and ranges enter history on release. Hiding drawings applies to all symbols
and leaves a Shift-drag measurement temporary. Clearing unlocked drawings saves the
current symbol's drawing order in a single undo step.

`DrawingEditor` reads the active candle buffer on the GUI thread and puts range
statistics in the mailbox. Each touched candle contributes its full volume, even
at an exact open. The elapsed time and signed move use the original endpoints.
The body covers exactly the two endpoints. Nothing marks the whole candles counted.
`DateRange.hpp` distinguishes quiet bars, missing slots and partial coverage.
Tick counts require the instrument increment and never use the heatmap row size.
Candle updates share a 150 ms timer for placed ranges. `DrawingReadouts` reuses
atlas badges for prices and range labels. A camera change reprojects the anchors.

Long and Short are explicit position drawings in the compact picker. They never
place orders. Entry owns the start time and price. Target and stop have independent
prices and share an end time. The initial stop distance is half the reward. Toggling
direction reflects both distances around entry. Resizing rejects crossed levels and
nonpositive spans. Position dimensions survive conversion through Ink and whole-mark
translation. The layer draws clipped reward and risk fills before the styled borders
and divider. The picker reports price risk and reward divided by risk, without
assuming an account balance or a trade size.

The candle magnet is one mode of the chart, off at start and kept in the drawing
mailbox for the session with its strength, Weak at start. It changes only points placed
or dragged while it is on. Toggling it or changing its strength leaves marks, an open
draft, history and an armed level alone.
`CandleMagnet.cpp` holds the rule and the gestures. `candleTarget` takes the candle
whose own interval holds the pointer (`candle_readout::guideCandle`, the rule of the
crosshair's vertical guide) and the nearest of its high, low, open and close within the
strength's reach up or down: 9.5 logical pixels for Weak, 14 for Strong, inclusive.
`candlePoint` applies it for every gesture. The point is that unrounded price at the
candle's real midpoint. Gaps, quiet intervals, closed hours, line style, hidden candles, candles that
share a pixel and execution charts offer none. The symbol, timeframe and source must
match the synchronized camera. At sync `DrawingLayer` records whether the frame draws
candles as spines beside footprint cells. Those wicks are off the midpoint, so a
covered candle offers none.

`ChartInputRouter` keeps raw positions for its click, pan and hold thresholds.
`DrawingEditor` gives a target to both ends of a Shift-drag, a placed level, the first
and last point of a held line, and a dragged corner of a line, shape, Fibonacci or
range. A stroke is recognized from its raw samples. The snapped ends sit beside them in
`GestureSource` and only a line reads them. While a held stroke is plainly straight and
an end has a target, the preview is that one line instead of the ink. Whole-mark moves, position and study
handles never snap. A corner that would collapse its mark stays free.

The target is chosen when the pointer moves. While the button is down, a still pointer
keeps the one it was shown, so a release commits it even if the live candle moved. When
the camera moves under a hovering pointer, sync queues one new lookup on the GUI
thread. Nothing polls. The foreground layer rings the target, also while marks are
hidden. During a gesture and while a level is armed, the crosshair's row, price and
column stand on it (`crosshair::Pointer::price`). A plain hover keeps its free row. A
target is withdrawn when the gesture is cancelled, the pointer leaves, or the symbol,
timeframe or candle source changes. A new strength drops it and looks again at once.
The strength menu (`MagnetButton.qml`) takes the keyboard while open and gives it back.
An armed level survives that, unlike any other loss of the plot's focus.

Anchored VWAP and fixed profiles use the chart's flow stream. `DrawingStudyFeed`
coalesces notifications on the GUI thread and checks for cleared buffers and changed
time boundaries every 100 ms while studies exist. Only anchors and style enter
history. A display cache keyed by drawing ID holds the curve or histogram. The picker
reports the effective interval and any coverage problem. Switching symbols,
timeframes or sources withdraws old results. Vertical guides remain selectable
without data.

The interval is at least one second. On minute and higher time charts, VWAP
drawings share one unpadded summary request using the chart's chunk cache
and live stream. Footprint rows and the CVD reset keep their own ranges.
One-second flow shares its bounded replay window across these studies.

Short VWAPs keep every point from the anchor. For a longer line the flow
worker sums verified daily, hourly and minute summaries up to the detailed
window. It walks back once across the distinct anchor buckets, recording
the cumulative base and quote totals at each one. A gap invalidates only
anchors that need it. The GUI receives those scalar results with the detailed
buckets and draws from the preceding midpoint for clipping. Dashed lines
start their pattern at the first retained point. A narrow live view can
include earlier buckets of unsealed hours so that replay, corrections and
delayed closes use the same path as visible live bars.

VWAP starts at the bucket containing the anchor. Each point divides cumulative
quote volume by cumulative base volume after normalizing each bar by its own
scales. Points sit at bucket centers. A covered closed neighbor can complete a
clipped segment without changing the displayed value. A missing neighbor leaves
the visible curve alone.

The current bucket can be the first point. It needs an explicitly open live
record with complete coverage and positive traded base volume. Each update
replaces that bucket's cumulative totals. Several buckets can await a close
together because the server's receive watermark trails the frame clock. The
curve includes those trades and stays provisional until their closes arrive.
An earlier correction changes every later point. Advancing the frame clock
alone cannot close a live record.

A complete, empty closed bucket can carry an existing value. A missing, empty
or incomplete current update leaves the line at the preceding valid point.
A gap, partial bar or unconfirmed empty bucket in the required history from
the anchor invalidates the curve. Candle prices never substitute for flow volumes.

A profile includes both endpoint buckets, requires closed buckets with complete
footprint rows and counts bid plus ask volume across all prices. Compatible
price rows group into at most 128 contiguous bands. The highlighted point of
control (POC) is the centre of the highest-volume band, with the lower band
winning a tie.

One study can detail up to 8,194 flow buckets. A GUI publication processes at most
16,388 buckets and 65,536 profile rows across all studies in drawing order.
Required history takes priority over an optional neighbor or live point at the
cap. Long VWAPs share a limit of 2,048 distinct historical anchor starts and
2,048 requested summary keys per chart, including their detailed window.
Whole 16-day chunks can span about 89 years within the recording domain.
Finer fallback and partial edges reduce that reach. More recent anchors
take priority when the history limit is reached.

The foreground `DrawingLayer` reads the mailbox only during scene synchronization while
the GUI is blocked. It projects through the same frame mapping as candles and reuses a
single colored triangle mesh below price, ladder and text overlays. It clips each path
before subdividing dashes and carries the stroke phase across connected segments.

## Rendering pipeline

**Server:** capture journal → roller (`BookRecorder` history plus live lead) → ChunkService / LiveService raw tail → SentinelStreamServer (binary chunk replies to `heatmap_chunk_request`, the `heatmap_live_subscribe` raw tail and `heatmap_availability`). ChunkService serves 1m chunks from HMC2 and the 1h/1d levels from `RollupStore`, a derived store beside the HMC2 tree that its own background thread builds from closed days of minutes (docs/MARKETDATA.md, "Rollup levels").
**Client:** HeatmapDataService → HeatmapGpuLayer → UnifiedGridRenderer → HeatmapTileNode, MsdfGlyphNode, CandlestickOverlayItem, and other overlays → GPU.

No per-cell QML rendering is used. Labels use the MSDF atlas; candlesticks are a GPU-batched overlay on the same coordinate plane.

### Sparse heatmap core model (integration slice S1)

`libs/core/heatmap` owns the GUI-independent `SparseColumns`, `TimeComposer`,
CPU `binCell`/`binColumn` reference, and `HeatmapResolution` policy. Each time
column retains native constituents with config/tick identity, original size
scale, packed row/side codes, observation duration, and per-side coverage runs.
Raw minute entries occupy eight bytes; entry-duration sidecars are omitted when
every entry uses the constituent's observed duration. Composed constituents are
explicitly marked and validation requires their exact numerator sidecar.
Composition creates exactly the selected UTC-epoch timeframe (including 16m
and 90m); only levels that divide it participate. Sealed hour scan ranges take
precedence over minutes, including gaps. `RecordingLoader` is an HMC2 adapter
for tests/lab use; hour multiples load deep hours plus the newest open hour's
minute tail, while odd timeframes use minutes. `startMs/endMs` is only a bounding
extent: explicit `scannedRanges` proves complete output buckets. `bucketState()`
distinguishes `NotLoaded`, recorder `Gap`, and `Present`; unscanned chunks and
incomplete edge buckets never become known gaps. Partial output aggregates are
omitted, so controllers retain raw input chunks until a full bucket is loaded.

Composition accumulates native rows in bounded dense scratch vectors, with a
sorted sparse merge for wide row spans, and groups time buckets in a sorted
vector. Coverage is merged by endpoint sweeps. The CPU reference normalizes each native
row/side by its own covered duration, then weights physical grids by observed
duration; config/size-scale changes on the same tick share the denominator.
Composed entries retain decoded duration-weighted numerators in memory alongside
their rounded 15-bit codes, avoiding a second log quantization before final
price binning. GPU source construction and the chunk codec preserve this precision
contract to keep zero-code-step page parity. Missing columns remain sparse, covered zero
cells stay valid, incomplete coverage stays invalid, and incompatible grids
make only their output column unknown. `binCell` remains the independent oracle;
`binColumn` sweeps each native constituent once and bins the whole price range
for labels/walls.

A chart's now column draws the live book, not the forming average, so with a live book
(`HeatmapGpuLayer::setNowBook`) no cell query uses that average either: `LabelRequest::rawNow`
leaves the forming bucket and everything after it without valid cells, and `scanWalls` ends
there. `addRestingBook` then answers from the book itself, on the GUI thread at answer time,
through the renderer's own placement (`MarketMoment::place`) and binning (`NowColumn`). It is
a separate `resting` section, never part of a peak, mean or column count. With liquidity labels enabled,
the open column shows resting quantities wherever the text fits. A candle body or wick
entering a cell hides its label. Extend repeats the color without repeating the label.

Closed buckets in the live average can keep their labels while the forming bucket updates.
For up to 64 closed buckets, the worker compares each fully observed bucket across consecutive
controller publications. Every source must agree exactly, including values hidden by another
source, and the window, pass order and GPU packing must stay compatible. Before the node
prepares the frame, the label matcher checks that the labels, last draw, any pending upload
and target all belong to that bucket's uninterrupted run on the same grid. Corrections and
omissions break the affected run. Controller resets, subscription changes and rollover
invalidate continuity. Without this proof the usual exact live version match applies.
Span ownership, loading, held pictures and fades get no exception.

### Heatmap tick and zoom contract (integration slice T)

The price camera has an exact zero floor. Stored viewport bounds are doubles in price,
while heatmap ticks use fixed-point integer units converted by the symbol's price scale.
`floorPriceWindow` translates a window crossing zero upward without changing its span;
`GridViewState::setViewport` applies it to every commit, including explicit/restored bounds,
keyboard pans, fits and automatic refits. Raster cameras also constrain their price origin
so drag previews, glides and resized surfaces never draw below zero. A drag consumes excess
motion at the floor and responds immediately when reversed. Zooms keep the cursor anchor
until the floor binds, then expand upward. The coverage clamp holds zero at the bottom
while a coarser tick is pending. There is one accepted imperfection: only while coverage
is clamped (rows thinner than 1/7 device pixel, with a coarser tick pending), a zoom that
started above zero and reaches zero drops the picture to zero in one frame by at most
`(1 - fracY) * H * (rho - 1)` device pixels. Here `fracY` is the cursor fraction from the
top, `H` is the device-pixel height, and `rho` is the intended/clamped price-span ratio.
The picture then holds until the tick commits. It never draws below zero; a zoom starting
at the floor has no such artefact. A gesture settles to its nearest rung about zero while
the shown view is floor-bound, and about the cursor after leaving the floor. Glide drags
and their commits use the current surface's device pixels, even across a DPR change.
MidLock's target respects the floor, so mid updates below it do not wake a settled spring.

`HeatmapResolution.hpp` holds the pure policy in integer price units: the preset
ladder `{1, 2, 2.5, 5} x 10^k`, Manual preset offering (any preset some
loaded grid can build), `ManualTickMemory` per (symbol, timeframe), the one-device-pixel
floor (`flooredTickUnitsIf`: the drawn tick has rows of at least one device pixel;
a finer request draws the finest coarser preset that builds with such rows, from
the whole ladder; back to the finer one only at rows of `1.25`; a fixed point) and the time
clamp (zoom-out one column per logical px, `kMinChartCellLogicalPx`). Price zoom limits do
not read the tick: `PriceCameraLimits` (chart/core) allows spans from four rows of the finest
offered preset up to twice the price rounded up to a power of two (no maximum before a
price is known; the maximum bounds a zoom-out only: a span grows no wider than it or the
current span on every zoom route (`ZoomController::zoomOutLimit`: clicks, continuous updates,
stored-view zoom, a gesture's release, which on a wider view keeps its view rather than settle
inward past the nearest rung), a fit is never cropped, and a new limit never moves the resting view). A
continuous gesture joining price mid-glide adopts the drawn window as the stored one, uncropped
even when wider than the maximum (`GridViewState::adoptShownPriceSpan`), so it then behaves as a
resting view that wide; a click that ends a gesture steps from the gesture's view and never settles
it against the click's direction. There is no auto-timeframe: a column is exactly the
selected timeframe. Without a remembered Manual tick, a symbol/timeframe starts at
`referenceTickFor` of the latched reference price, snapped to the nearest offered preset
(ties finer); it waits to draw until that price and the presets are known. The main chart's `FrameProducer` asks `HeatmapGpuLayer` to choose the tick for
every valid view, regardless of enabled layers, using the current resolution
summary. A changed tick is proposed during render sync and committed on the GUI
thread before a later frame draws it. Manual draws the locked preset, or with rows under
one device pixel the finest coarser preset with rows of one device pixel that still builds every row it
builds; when none does, the finest such preset on the grids it builds on in view (`alignedToBuiltGrids`:
$5 on a $1 source, never $2.50), else the plain floor: the floor wins over coverage (the choice, its
memory and the header's tick stay; the indicator says "Showing $X: $Y rows are too thin at this
zoom", and "Some $Y data in view is veiled at $X" when the drawn tick does not keep its rows, as the
chooser decided over the merged history and live summary); rows no source builds veil (data never coarsens the view). `chooseTick`,
`predictTickUnits` (the zoom rungs and price fitting) apply the same floor. When nothing coarser builds, the drawn tick is the plain one-pixel floor
(the rows veil). While
no snapshot of the symbol and timeframe is chosen from (a switch pending) the kept tick is
floored the same way; a symbol switch clears the tick (none: the camera draws rows of one
device pixel of the stored span). So a resting tick has rows of at least one device pixel
unless the requested tick is past the end of the preset ladder. A fit with a tick is
searched as a fixed point of the frame's prediction (`fitToPredictedTick`), so it lands on
whole rows of the tick the frame draws; with no tick yet, or when the search finds none, the
raw window stays (it rests free). A glide or gesture frame never draws rows thinner than the
coverage loop covers (`withMinRows` until the coarser tick commits); that clamp constrains only what
the frame draws (`Cameras`: `drawn = withinCoverage(intended)`): zoom scale accumulates on the
unclamped camera (`ChartCamera::intendedCameraNow`) and the stored span, as the commit does,
while the time and price under the cursor are read from the drawn picture. The tile node does not
draw a held or fading bin of another tick whose rows are that thin; when the whole held
picture is that thin it stops holding, and the target's ready spans and live bin draw (its
pending spans draw loading). A tick change keeps the stored price bounds and
the limits; with the auto price scale on, a price outside the view refits. A price fit
contains the visible candles' high/low plus the margin, never cropped by a tick.
Bins are keyed by span, tick, source passes and output scale; uncovered rows trigger re-binning.
A pan inside the binned rows is a mapping change. A 150 ms crossfade (0 =
hard switch) fades the previous picture out over the new one. The binner owns
its readback results and registers a QRhi cleanup callback: whichever of the
binner and its QRhi goes first, in-flight readbacks complete before their result
is freed and nothing calls into a destroyed QRhi (FM-099). The veil is a neutral
grey hatch, distinct from the background, data and the blue loading hatch.

### GPU heatmap price binning (integration slice S4)

`libs/gui/render/heatmap` (target `sentinel_heatmap_gpu`) bins price on the GPU.
Time is never binned there: a worker composes `SparseColumns` at exactly the
selected timeframe (`TimeComposer`), and `buildGpuSource` turns it into an
immutable `gpu::GpuSource`. That source holds per-bucket slots (column,
`NotLoaded` or `Gap`), native-tick groups pooled exactly as `binColumn` pools
them, merged full-coverage runs, a 16-row entry index, and per-row values
(numerator / pooled coverage * group weight, in double) as compact 8-byte
or wide 12-byte float-float entries. `HeatmapGpuBinner` pages a source into fresh buffers within a per-frame
byte budget, into two grow-only buffer sets (active + spare, at most one
pending source), while the previous source keeps drawing; entries are split into
≤ 64 MiB pages for D3D11, both sets together are capped (512 MiB default), and a
failed or refused pending source never disturbs the active one; it is reported
once and not retried every frame (allocation failures back off 2 s doubling to
60 s). That active/spare pair now serves only the precision self-test, the parity
tests and the compute benchmark; the chart path uses the binner's resident pool
(below). One compute invocation per
output cell sums its bin's rows per side in float-float and encodes the 15-bit
code through a threshold table that is exact against `recording::encodeSize`.
Codes, side and validity therefore equal `binColumn`. Metal compiles with fast
math, so the fast kernel launders float-float intermediates through an XOR with a
runtime zero; without it, two-sum error terms fold away (FM-094). Because that
relies on observed compiler behaviour, a runtime precision self-test runs once
per backend/device once a source is active (its CPU fixture is built on a worker); until it passes (and forever if it fails) the binner uses a
GLSL `precise` kernel variant. The re-bin key is source, grid, output size scale
and kernel variant.
Each cell carries one of four states: data, veil (scanned but unproven, or an
incompatible grid), loading (not scanned, or outside the row clip) and no data
(outside the advertised availability). The grid is anchored to absolute UTC
buckets and price bins with a guard margin, so a pan inside it only changes the
draw mapping. `HeatmapTileNode` records compute passes in
`QSGRenderNode::prepare()` and draws in `render()` inside the normal scene graph;
`tests/render/test_qsg_compute_spike.cpp` guards that mechanism. For each source used in a cell, the display tick must be a multiple of its
native tick; the renderer fills from compatible sources and veils rows no source can build.
The production chart uses this path through `HeatmapGpuLayer` and `HeatmapTileNode`.

### Heatmap span planning and source controller (slice S5b)

Heatmap density uses `heatmap::maxTimeSpanMs(itemLogicalWidth, tf)`:
`min(8192, max(1, itemLogicalWidth)) * tf`. The GUI thread admits the
stored integer-ms span from `GridViewState` exactly at or below this limit. It
never decides source admission from the rounded rest camera or a drawn/gliding
view. DPR, pixel snapping and hysteresis do not participate. Resize reevaluates
admission without clamping the camera to density.

Within the limit, the raster, zoom ladder and live padding retain their existing
arithmetic with the density limit. Beyond it the time axis stays continuous up to
8192 intervals, with no column snapping or step hysteresis. Wheel clicks follow
the existing ladder down to its exact limit rung (fractional at some DPRs), then
use ratio steps; returning inward lands on that exact rung before resuming the
ladder. Gesture release retains continuous widths below that rung.

Suspension cancels this chart's span waiters and label query, releases history/live
interest immediately, and publishes empty content. Queued reconciles and late
workers cannot restart demand. Shared caches and other charts survive; outstanding
workers retain ledger charges until they drain. Returning inside resumes normal
cache/budget admission, even for the same view. Settings, Manual ticks and the
same-symbol liquidity-slider range survive. Recent mid and finest offered tick
are retained as scalars, read only while density-suspended and for the same symbol,
and cleared on symbol change. Suspended availability can supply new grid metadata
without requesting spans. Only source density suspension suppresses tick warnings.

Each render sync additionally requires source admission and a drawn/bin union no
larger than the density limit times `(1 + 1e-9)`, using the item's logical width,
not the rounded raster rectangle. Source suspension destroys the tile child once
and draws no heatmap, labels, loading hatch, veil or live extension. Reentry creates
one child lazily. A frame-only rejection hides the tile and clears drawn/label
gauges while preserving residency; a fresh admitted frame reopens it. Suspension
is not complete data. CPU-ceiling refusals, existing loading/veil meanings, and the
separate 16,000-cell label gate remain unchanged. Ordinary label-only gate closure
retains its cached result and reopening headroom.


`HeatmapSpanPlanner` (core, pure) plans epoch-aligned tile spans for several
chunk sources: per span and source id, the chunk keys (`tiles::chunksFor`) and
the source's availability clipped to the span; ranks visible > fallback > optional label-query reloads >
prefetch (by tile distance, at least 2 tiles or one view width per side) >
recent-tf. Source ids are data (`kChunkSources`); nothing branches on them.
Its `ResolutionSummary` is tick-free: per column and source, the native ticks,
their LCM and the full-coverage price bands. Manual offers every preset some loaded source builds, and
`veiledRanges` names the columns and price ranges a locked tick veils. The Manual
one-pixel floor uses the same merged history/live summary to preserve buildable rows.

`HeatmapSourceController` (`libs/gui/render/heatmap`, QtCore only; it lives in
the GUI library because it builds `gpu::GpuSource` images) runs per chart on
the heatmap-data thread with the `ChunkFetcher`. It wants chunks by rank
priority, peeks the store on `chunkStored`/`chunkRevised`, and builds each
(span, source) on the process-wide `SpanSourceCache` (2-thread pool, bounded
queue, byte-bounded LRU plus a weak registry of published builds), keyed by
source, tf, span, clipped availability and chunk generations, so charts share
one build. For minute history at hour-dividing timeframes above 1m (including
5m and 15m), each job composes one hour. Each source also wants one hour ahead,
keeping four fetch slots available across the two sources; both hours count in
the CPU projection. Shared immutable prefixes retain the complete display columns
and exact numerators; sealed decoded inputs become evictable after each job.
The final job joins the columns without recomposing them and builds the unchanged
GPU upload format. Open inputs stay wanted for revisions. Intermediate prefix keys include their progress boundary; published
keys retain the full chunk-generation identity. Each chart admits one unfinished
span's demand and reservations at a time, advancing in rank order as builds
complete. Lost fallback pictures rebuild immediately outside that wave. Deferred
spans remain loading and cancel obsolete queued work. The projection reserves
expected prefix growth in addition to decoded inputs and the final image. Each
completed hour updates that forecast from the largest measured piece; it survives
refusal, preventing an underestimated span from restarting indefinitely. Chunk
estimates use the last measured key size or recent sizes for the same
symbol/source/level; source estimates use the maximum of eight recent builds of
the same symbol/source/timeframe. Measurements replace cold estimates in the CPU
ledger, and composed prefixes remain charged through running cancellation.
Published sources release their prefixes; open-hour revisions recompose the span.
`SENTINEL_PROBES=heatmap.cache.history` reports hourly progress, input commitment
and composed bytes.
It publishes an immutable, tick-free `SpanSet` (spans by rank,
sources coarsest common tick first, stale flags, merged `ResolutionSummary`)
through a mutex-guarded latest pointer and a queued signal. A tf switch keeps
the previous tf's built visible spans as fallback until the new view is built,
then as recent-tf (switching back republishes them). Retained sources neither
want inputs nor build missing sources unless explicit GPU loss requires recovery.
Admission is strictly by rank, after every surviving slot has taken its
new rank: visible and fallback always enter; prefetch needs GPU room, CPU tier
room and node credit of bytes + 10%; eviction removes only content ranked below
what it admits. The node reports through `HeatmapCapacity` whenever its
resident bytes change (free bytes, uploaded span sources, GPU loss); credit is
free bytes minus the controller's outstanding (not yet uploaded) reservations,
and an uploaded source's CPU image is released (rebuilt from chunks after a
loss). The span-source tier pins claimed images; above it the cache drops the
lowest-rank prefetch/recent-tf slots of all charts. A process-wide CPU ceiling
(1 GiB default) bounds wanted decoded chunks plus span images: each chart
commits its share to a ledger and, above the ceiling, gives up recent-tf,
prefetch, fallback, then the visible spans farthest from its view centre (they
draw as loading and are listed in `SpanSet::refused`); its nearest visible span
always stays. A built source keeps only its open chunks wanted. Controllers remove
obsolete build waiters when their view, desired source key or retained slots change.
Jobs with remaining consumers continue; otherwise queued jobs release their inputs
and admission immediately, while running jobs stop cooperatively and keep their
ledger commitments until acknowledgement. Already-built fallback content and
pending keys still needed by the new view survive a timeframe switch. A build
completed before observing cancellation remains reusable in the shared cache,
without a callback to removed waiters. Process-wide cancellation counts appear as
`controllerStats.spanQueuedCancels` and `controllerStats.spanRunningCancels` in
`GET /api/v1/heatmap/state`; `SENTINEL_PROBES=heatmap.cache.cancel` logs each batch.
The running count includes workers finished but still awaiting completion delivery.
The chunk store never evicts a key some chart wants.

### Shared heatmap data service (S6a)

`HeatmapDataService` in `libs/gui/render/heatmap` owns the process heatmap-data
thread, `ChunkStore`, `ChunkFetcher`, `SpanSourceCache`, controller creation and
destruction, and the 250 ms stats timer. Its transport factory runs on the data
thread; an optional start callback runs only after the consumers are attached.
The factory may parent ancillary clients/timers to the supplied context. At
shutdown controllers die before caches, the fetcher before its transport, and
the transport before context-owned clients; queued calls are drained while the
service is still alive. `LabData` configures local HMC2 or its own reconnecting
server client and delegates shared lifecycle/stats to this service.

The main window creates a service around `RemoteGridDataSource::streamClient()`
before connecting that client. It also installs GUI
hello/config callbacks before connecting. The adapter learns connection state
only from signals: attaching after connect misses both that state and the
initial subscription availability push. The main-chart controller may receive
its view/timeframe before availability; its availability callback replans that pending view.

`HeatmapChartSettings` is a core value type with no GUI types; validation,
QSettings storage, layout snapshots and the GUI-thread synthetic input adapter
belong to GUI. The chart has one GPU renderer; the API no longer exposes
renderer selection fields in chart settings, heatmap state, UI state or walls responses.

### Heatmap tile node (slice S5c)

`HeatmapTileNode` (render thread) draws a `SpanSet`. Each span source build is
uploaded once into the binner's resident pool (per-frame byte budget; the binner
drops its CPU reference when the upload completes) and reported uploaded, so the
controller releases the image. Per visible span and tick the node bins the rows
around the view (one view height each side) into its own buffers: the coarsest
source first, then each finer resident source as a fill pass
(`heatmap_bin.comp` `dims.w` bit 1) that replaces only cells left veiled, and
only with valid ones (owner decision 1; `tiles::fillVeiled` is the CPU oracle).
A finer source is resident while the rows around the view overlap its bands.
Transitions: the last picture holds until every visible span of a new
(timeframe, tick) is ready, a tick change then crossfades (each change its own
fading layer), and a span whose content changed draws its previous bin until the
new one is ready. The node keeps everything it draws (current, held, fading,
fallback) resident with its sources and retires it itself; it enforces the
per-chart GPU cap (320 MiB) by evicting sources the snapshot dropped, then
recent-tf, then prefetch far to near (never visible, fallback or drawn), and
reports `HeatmapCapacity::report(free, uploaded, lost, missing)` whenever
resident bytes change (`missing`: keys it evicted after reporting them uploaded,
or released images it never held; the controller rebuilds or forgets them).
Visible spans the CPU ceiling refused draw the loading hatch. The chunk store has
no blocking loader any more: bodies arrive only through `put()`.

### Coordinate system: TimeAxisMapping

All chart layers (heatmap, candles, labels, market profile, footprint) share one mapping: **TimeAxisMapping** (`libs/gui/render/TimeAxisMapping.hpp`). It is produced once per frame by `UnifiedGridRenderer::prepareSyncFrame()` (render thread, GUI blocked, connected to `QQuickWindow::beforeSynchronizing`, so it is published before any item syncs) and consumed by all renderers in that frame; overlay items (candles, algo, paper trading) read it through `currentFrameContext()` in their own `updatePaintNode` in any sync order.

`FrameContextBuilder` samples the profile live mark's injectable wall clock
(`QDateTime::currentMSecsSinceEpoch()` by default) for the frame's epoch presentation
time. No market event is needed to establish time.
Profile rendering uses this same captured time; only its GUI-thread session-boundary
timer takes a separate clock sample.
The server's `TimeframeAggregator` supplies live quiet candles, including the forming
bucket, at the last close. The client never extends candles beyond the last received
bar, regardless of its wall clock. At intervals of at least one second it retains
interior fill only between received bars in fetched coverage; unfetched spans stay
empty. This remains necessary for sparse minute-and-coarser REST backfill:
`StreamSessionCandles` serves those pages from `CandleHistoryCache`, which records
missing buckets without inventing bars. In contrast, 100ms/1s history comes from
aggregator memory, restored by replaying journal trades and watermarks through the
same carry logic (up to 300 empty buckets per advance). The restore discards closed
minute-and-coarser bars because their history comes from REST. The 100ms chart draws
only traded buckets; 1s and coarser charts also draw server-supplied flat bars.

**Whole-pixel mapping (raster camera, owner decision 2026-10-08).** The mapping is `chart_raster::toMapping(camera)` of one raster camera per frame (`libs/gui/render/ChartRaster.hpp`, `computeRaster`). The continuous camera is what `GridViewState` stores (exact; `setViewport()`/`viewportVersion` unchanged, INV-003). The raster camera is what is drawn: an integer number of device pixels per heatmap row (P) and per column (C), stepping only 0.1 px beyond the half-integer (2 -> 3 at 2.6 px, back at 2.4; no setting); the top row edge `n * tick / P` and left column edge `m * tf / C` on device pixels; the zoom anchor (`GridViewState::rasterAnchor`, the cursor of the last zoom, the view end while following live) kept within half a device pixel across a step; an active drag applied as `llround(drag * dpr)` whole device pixels. Rows are whole pixels only when the stored price span is a whole-row view of the drawn tick (`chart_raster::wholeRowView`: `heightDev * tick / span` is a whole P >= 1, to within 1e-4 device px over the height). Wheel and axis rungs, gesture settles and price fits always store such a span. Any other stored span (after a tick change, a resize, an explicit price window, a zoom fallback without a rung) with rows of at least one device pixel rests free on the price axis: the drawn price window is exactly the stored one, rows are fractional and the heatmap draws them with coverage (as during a pinch), and every overlay maps through the same free camera; columns stay whole. A tick change then never rescales the picture. A stored span finer than one device pixel per row rests on whole rows of one pixel and draws less than it stores (heightDev 320, tick $1, stored span $640: P = 1 draws $320); the effective-tick landing removes that state. A translation (pan, drag commit, follow-live step) keeps the previous rest's class at the same tick and stored scale (`RasterStep::freePrice`, `storedRowPx`). The coverage loop of `heatmap_display.frag` reads up to `chart_raster::kCoverageCellsPerAxis` (8) cells per axis. The drawn time window can differ from the stored one because column sizes are rounded; price fits are widened to `heightDev * tick / P` so the drawn window equals the fitted one. A release commits exactly the drawn shift (`GridViewState::PanShift`); a column is at most tf device px (at least one ms per device pixel), so that commit is always a whole number of ms. Zooms (smooth zoom, below) keep the content drawn under the cursor: an axis the zoom changes is solved about the drawn camera's time/price at the cursor, not about the stored bounds, and an axis it does not zoom (the auto price scale's price, a span at its limit) keeps its bounds and anchor exactly. A historical timeframe switch keeps the Now column where it is drawn; following live, the view stays anchored at its end: when the destination camera's column width equals the drawn one, the Now column stays exactly where it is drawn (whole device pixels) and follow-live keeps that padding (`LivePlacement::followPadding`, for that window, timeframe and `GridViewState::placementVersion`; every explicit placement advances the generation even at identical bounds, while automatic refits and follow steps preserve it); when a cap changes the column width (at most tf px, at least one column per px) the chart re-lays out at the nominal live end of the new timeframe. Follow-live shifts only when its target is more than one drawn pixel of time away, by whole buckets (`chart_raster::followShift`). Price fits select candles over the drawn time window of the fitted window. A tick chosen at render time is only a proposal: `HeatmapGpuLayer::commitProposedTick` makes it the drawn tick on the GUI thread, and `tickChanged` moves the axis models and the sibling overlays before the frame that draws it (no frame mixes two mappings); a proposal carries the tick-policy generation and is dropped if the symbol, timeframe, chart settings or Manual memory changed before its commit. The axis models, grid lines and the controller's view (`syncGpuView`) all use the camera (`UnifiedGridRenderer::rasterCameraNow()` on the GUI thread, same inputs as the next frame). `surfaceBounds` is the item's whole device pixels. At rest on whole rows the heatmap display shader draws the one cell under each pixel centre (`floor()`, no blending); a free price axis blends with coverage.

**Smooth zoom (slice A2, owner design 2026-10-08).** At rest and while panning, the picture is the whole-pixel camera above. A *click* (a mouse wheel notch: no scroll phase, no precise-device signal, and a nonzero 120-unit angle multiple even with pixel deltas (device type never vetoes a notch: Cocoa can share a primary device whose TouchPad promotion is sticky); an axis wheel notch; the axis arrow keys; zoom in/out) moves the stored view to the next *rung* (`chart_raster::columnRung`, `rowRung`): whole device pixels per column and, at the tick the chart draws there, per row. The tick of a price rung is predicted on the target's own window (`HeatmapGpuLayer::predictTickUnits`: the Manual tick and its one-pixel floor), so a rung lands on whole rows. One click aims at `chart_raster::kZoomStepRatio` (1.25, one constant, owner-tunable, no setting) and a rung is always at least one pixel away (no dead click); batched clicks walk the same rungs one click at a time. A wheel event applies at most four clicks; only a partial notch carries to the next event, on the same route (chart, time axis, price axis) and axes and in the same direction. The tick is predicted over exactly the time bounds the click commits (the stored ones when time does not zoom). Price fits contain the raw candles plus margin over the drawn time window and use `chart_raster::fitToPredictedTick` to fit whole rows of the predicted Manual tick, retaining the rounded-centre placement. Without a tick or a valid containing fit, the raw bounds stay. Panning retains its existing path. The stored view changes once per click (one `viewportVersion` step; the controller sees the target); only the drawn camera glides, and time and price glide independently (`chart::AxisGlide`; a frame composes the axes, `chart_raster::composeAxes`). A glide's end is fixed when it starts: the stored view's rest camera at the tick it will be drawn with (`intendedEndNow`: the predicted Manual tick or its floor, not the tick still committed), so the glide animates toward the rung's scale from the first frame and a tick commit is no retarget; reaching its end before the frame's rest camera equals it (the tick not committed yet) it holds the end. `UnifiedGridRenderer::updatePolish` advances the glides once per frame on the GUI thread (`kZoomGlideMs` = 130 ms, cubic ease-out; the next frame's polish comes from a reused zero timer, never from inside `updatePolish`), and `chart_raster::glideRaster` interpolates the scales geometrically and moves the cursor's time and price linearly between where the start and end cameras draw them (within half a device pixel of the cursor). One retarget rule: a drag, a pan commit and a follow-live step move both ends by the same amount (no rebase; a drag 1:1 in device pixels, a follow-live step by its world shift); any other change of an end (an auto-price or capped Manual refit, a resize, another device pixel ratio, a tick other than the predicted one) continues from the camera last drawn to the new end (`onSurface` puts a start camera on a new surface), and no glide lands later than its click + 2 x `kZoomGlideMs`, then on the current rest camera. A click glides every axis whose end it changed (the auto price fit of the new time window included) from the drawn camera and steps on from that axis's target rung (auto price fits follow the candles without a monotonic span floor); a running glide on the other axis keeps its course. Timeframe and symbol switches and explicit views (API, fits, reset) land the glides at once. A *gesture* (a pinch, `QNativeGestureEvent` zoom; a trackpad scroll, identified by scroll phases or `QWheelEvent::source() == MouseEventSynthesizedBySystem` on the chart (QML axes have no source and use phase/deltas), or non-notch pixel deltas; an axis drag) zooms the stored view continuously and draws `chart_raster::continuousRaster` (fractional) on the axes it zooms, each joining from its drawn camera; an axis it does not zoom keeps its glide or its rest (whole pixels); its end (gesture end, `ScrollEnd`, the release, or a pause) eases to the nearest rung. While the drawn camera is free (`RasterCamera::free`, `rowPxF`/`colPxF`) the display shader covers each pixel's footprint and blends in linear light (`cover()`: RGB x f^(1/2.2), alpha x f; `tone.w` = 2.2, 0 at rest) and the node bins the union of the glides' start and end windows once (`HeatmapTileNode::Frame::binView`); an axis lands when the frame's rest camera equals its end, so the landing frame is the rest frame. Every layer follows the drawn camera on every glide frame (`rasterChanged`/`viewportChanged` from `updatePolish`: axis models, grid lines, candles, overlays; `MappingFrameContext::raster` is the free camera, expressed at the committed tick). A drawn tick change during a glide uses the tick crossfade. Approximation during a transition: at a whole-chunk tile seam the edge pixel takes the tile's clamped edge cell.

**View fits and placement.** Auto price scale starts on. It fits the visible candles' high/low with a `kFitPriceMargin` (6%) margin on each side on viewport and in-view candle changes, in the same `setViewport()` change; an unchanged fit does not advance `viewportVersion`. A drag pans time only and the chart wheel zooms time while Auto is on; a vertical keyboard pan turns it off. A price zoom turns it off; while off, price bounds survive timeframe switches. A symbol switch keeps that mode: Auto fits the new symbol's candles, while manual price scale carries the old span as a fraction of price and keeps the current price at the same screen height. A pending manual carry waits for the new symbol's recorded price scale; if none arrives, it uses the first usable live price after `kCarryLiveOnlyWaitMs` (2 seconds), without a Manual maximum span.

`fitView(time, price)` commits one viewport change and keeps follow-live. Its time fit uses recording availability, then candles, capped by `maxTimeSpanMs`; a following or fully fitting view ends one padding beyond the live bucket, while a historical view keeps its centre within the data. Its price fit turns Auto on and always contains the visible candles plus the margin: neither a tick nor the zoom-out maximum crops it, and it rests on whole rows of the tick the frame draws. With no visible candle, it keeps the span centred on the live price. `fitRecentCandles()` (F) commits both axes the same way over `PriceFitter::recentCandleWindow`: the newest `kRecentCandles` (100) drawn candles in the held series, counted by a doubling lookup within the camera's widest span, with the follow-live padding after them. It requests no history, and returns false with the view and any zoom glide unchanged when no candle is held. A price-axis double-click invokes the price fit. `resetView()` (time-axis double-click) enables Auto and follow-live, restores the initial span from `initial_column_px` per bar, ends one padding past the live bucket, fits price and commits once; it returns false until a live anchor exists. The Agent API's viewport request resolves flags and bounds before one commit. Explicit price bounds, even if unchanged, disable Auto and follow-live; `autoScale:true` fits candles or the live price, and a fit request stands alone. The request returns an empty string on success or `fit_unavailable` / `viewport_unavailable` on failure.

**Invariant:** 1 heatmap slice = 1 candlestick bar (same `appendMs`, epoch-aligned boundaries, same screen mapping).

- **Fields:** `viewStart/EndMs`, `viewMin/MaxPrice` (the drawn window); `dataStart/EndMs`, `actualDataStart/End`, `dataMin/MaxPrice` (ring and data bounds); `appendMs`, `tickSize`, `gridWidth/Height`; `drawRect`, `srcRect`, `cellW`, `cellH` (screen geometry; `cellW = C / dpr`, `cellH = P / dpr`); `dpr`, `rowPxDev`, `colPxDev` (the raster camera's device pixels per row and column, for layers that snap their own geometry); `timeOffset` (heatmap shader only).
- **Helpers:** `timeToScreenX(timeMs)`, `priceToScreenY(price)` (no `timeOffset`); `screenXToTime`, `screenYToPrice`; `bucketStartMsForTime`; `visibleDataStartMs` / `visibleDataEndMs`.
- **Rule:** `timeOffset` is heatmap-shader-only. Candles and labels use `timeToScreenX` / `priceToScreenY` only.

For renderer contracts and forbidden patterns, see **`docs/COORDINATE_SYSTEMS.md`**.

### Protocol data: heatmap chunks and live tail

`heatmap_chunk_request` receives binary `SHE1` envelopes carrying `SHC1` sparse
chunks. `heatmap_live_subscribe` receives raw open-minute tails in `SHC1` live-column frames;
`heatmap_availability` advertises sources and ranges. The legacy `heatmap_slice`
message is removed. Wire fields and limits are in [MARKETDATA.md](MARKETDATA.md).

## Protocol

**TLS WebSocket** — The stream requires TLS 1.3 (default `127.0.0.1:8080`), with a loadable server certificate and key. It has no client authentication. The client enables certificate-chain verification when its configured CA file loads; otherwise it warns and disables peer verification, while keeping TLS.

**JSON and binary** — Subscription handshake, snapshots, `server_config` and control messages use JSON. Heatmap chunks/live tails, sealed flow history (`SHE1/SCK1`; the server retains legacy `FHE1` temporarily) and trades (`TRD1`) use binary frames; flow live updates use JSON carrying base64 `FLB1`. See [MARKETDATA.md](MARKETDATA.md).

### Stream server file map

All files are under `libs/core/protocol/`. There is one `Session` class; its private
header is included only by these implementation files and stream tests.

| File | Owns |
| --- | --- |
| `SentinelStreamServer.cpp` | Listener and accept generations, session ownership, history pools, rollups, start/stop, trading session and broadcasts |
| `StreamSession.hpp` | Private class declaration, nested types, limits and state in initialization order; `postModelEvent` and `offload` member templates; shared inline helpers in `stream_session_detail` |
| `StreamSession.cpp` | Transport, write admission and queue, close lifecycle, message table, subscriptions, `dropSymbol`, market fan-out and the timer shared by heatmap/flow availability |
| `StreamSessionCandles.cpp` | Candle selection, emission gate, coalescing timer and history request |
| `StreamSessionFlow.cpp` | Flow history, live/replay delivery, sealed chunks and availability |
| `StreamSessionHeatmap.cpp` | Heatmap chunks, availability and raw live subscriptions |
| `StreamSessionTrading.cpp` | Trade history and trade/algo commands |

Stream tests include the private header and link the implementation from `sentinel_core`.
The message table and log throttle sites remain function-local in their single
out-of-class definitions. Every stream implementation object shares the stream
compile pool, as do tests that include the Beast-backed session declaration.
### Stream-session transport test seam

`Session` has one always-compiled `transportForTest_(payload, binary, complete)` member
at the single `async_write` site, empty in production. Tests choose immediate success,
a held completion, or a write error; completion posts `on_write_complete` to the session
strand with the payload byte count. Admission, queue ownership, cancellation and accounting
run normally. Flow-store admission only inserts into the queue under its mutex; transport
and completion run after that mutex is released. Production and tests link the same
`Session` implementation, including the two relaxed atomic peak byte/event counters.

## Threading

| Context | Role |
|--------|------|
| Server I/O | Boost.Asio `io_context` for the stream; QtNetwork for local fan-out and metrics; bounded workers for REST/history |
| Server aggregation | Per-product journal/recorder workers; queued model updates on the Qt main thread; candles advance on journal time |
| Client I/O | SentinelStreamClient on Boost.Asio strand |
| Client GUI | Qt event loop; receives data via queued signals |
| Client render | QSG; must not touch QObject graph |

Qt data handoffs use `Qt::QueuedConnection`; blocking queued calls also synchronize heatmap controller creation/destruction, budget changes, controller counts, stats refreshes and shutdown. Asio executor posts, atomics and mutex-protected snapshots/mailboxes handle other boundaries.

## Performance and runtime

- Client aims for 60+ FPS; CPU cost is largely constant (GPU does the work).
- `sentinel-gui` requires a server connection for market data (no local-only mode). Server is authoritative for chart timeframes and trade-history retention; client consumes `server_config` on connect.
- **Screenshot API** — GUI listens on `127.0.0.1`; `GET /screenshot?target=window` captures the Sentinel window as PNG; the default `target=main` grabs screen pixels and can include other apps. Configure via `gui.api_port` and `gui.screenshot_dir` in client config.

## Related documentation

| Document | Description |
|----------|-------------|
| `docs/SENTINEL_STREAM_CLIENT.md` | SentinelStreamClient: WebSocket client, message handling, validation, DTO delivery |
| `docs/MARKETDATA.md` | MarketDataCoreEngine pipeline, transport, auth, threading, TLS, trading stream |
| `docs/COORDINATE_SYSTEMS.md` | Coordinate spaces and renderer contracts |
| `docs/CONFIG.md` | Server and client config files and options |
| `docs/PAPER_TRADING_QUICKSTART.md` | Paper trading setup and usage |
| `docs/README.md` | Documentation index and maintenance scope |

## Trade overlays and recording heatmaps

Market profiles and footprint cells use recorded flow chunks and live flow.
The retained server trade tape serves trade-history replies for bubbles.
Candle history uses the joined network worker pool.
REST uses asynchronous socket operations behind its synchronous worker API, with
one 10-second deadline per call. Blocking system DNS lookups are isolated in at
most four self-owned resolver threads process-wide, so a timed-out caller does
not join a stuck OS resolver. Lookups are shared per host/port; successful
endpoints have a five-minute fresh TTL and stay usable while refresh is pending
or capacity is exhausted. Uncached callers wait within their request deadline
for capacity. No resolver thread retains server/client state.
No detached candle-history task retains a session or server executor. Shutdown joins admitted work before destroying the REST
client or executor.
The legacy HMCL writer, streamer, JSON history and band-projected live path are removed. Existing archives remain untouched. `RecordingPage` and `LiveBuilder` survive only in the test support target as projection oracles; production core does not link them.


### Journal roller and live model feed

`libs/core/roller/ShadowRoller` owns the server's journal pipeline;
`SentinelServerApp` wires configuration, captured products, metrics, the queued
model sink and lifetime. The server requires the roller source; it refuses the
primary source at startup. Each product has independent journal/socket and recorder workers
because daily grids differ. A separate sequential comparison worker produces
incremental same-journal oracles under `shadow-oracle/<product>/<day>`, separate
from served product trees. Oracle checkpoints and completed-hour anchors let the
next comparison resume with a stable day policy. Roller workers feed the model
through queued `ModelSink` hand-offs; REST is used only for candle history.
`BookRecorder` is only the roller core: explicit journal timestamps, lossless blocking
admission, committed history and provisional lead forks. The model owns the live
service and queries roller watermarks. The hourly same-journal self-check is retained;
its primary-versus-roller report is removed. Config and monitoring are in
`ops/monitoring/README.md` under Shadow roller.

HMC2's default writer lease remains exclusive for the entire root. An opt-in
`writerProduct` uses a shared root lock and an exclusive `.writer-<product>.lock`,
and refuses appends for any other symbol. Thus different shadow products can
write distinct files concurrently, while unscoped batch owners and another
writer for the same product are excluded. This does not change file paths,
wire payloads or codecs.
