#pragma once
// A fresh symbol/timeframe waits for its latched reference price and current offered
// presets, then locks referenceTickFor(price) to the nearest offered preset (ties finer).
// Waiting avoids a zoom-derived tick or another symbol's scale before the price is known.
// A later loaded preset may bring the default closer to that fixed reference; zoom
// never selects the default. Remembered Manual ticks win. The Manual fallback keeps its 0.25
// switch margin; it is independent of the removed Auto tick settings.
#include "HeatmapCellQuery.hpp"
#include "LabelRetryPolicy.hpp"
// The main chart's GPU heatmap layer: LabItem without view ownership. UnifiedGridRenderer owns one per
// chart (GUI thread) and gives it the symbol, timeframe, the committed view of
// its GridViewState and the chart settings; the layer owns:
// - a controller handle from the process HeatmapDataService (one per chart),
// - the latest SpanSet, LiveSnapshot and ResolutionSummary,
// - the tick policy (interaction spec rules 1-4) with its TickKey cache,
//   Manual tick memory per (symbol, timeframe) and the offered presets,
// - the per-chart node frame inputs (palette, style, budgets) and HeatmapTileStats.
// chooseTickForView() and prepareFrame() run in updatePaintNode (render thread,
// GUI thread blocked): the first takes the freshest snapshot, chooses the tick
// (cached by TickKey: no work when nothing changed) and queues the tick request to
// the controller; the second fills the HeatmapTileNode frame for the raster
// camera's drawn view in the same frame. No allocation per frame beyond the lab's
// (the node frame holds shared pointers).
#include "HeatmapDataService.hpp"
#include "HeatmapPalette.hpp"
#include "HeatmapTileNode.hpp"
#include "HeatmapLabelMatch.hpp"
#include "MarketTime.hpp"
#include "heatmap/HeatmapChartSettings.hpp"
#include "heatmap/HeatmapResolution.hpp"
#include "heatmap/HeatmapSpanPlanner.hpp"
#include <QJsonObject>
#include <QVariantMap>
#include <QObject>
#include <QTimer>
#include <atomic>
#include <memory>
#include <optional>
#include <vector>

namespace heatmap::gpu {
// Median best-bid/best-ask midpoint over the newest columns (the price a fresh
// view centres on). 0 when none.
double medianRecentMid(const SparseColumns &data);

class HeatmapGpuLayer final : public QObject {
    Q_OBJECT
public:
    explicit HeatmapGpuLayer(QObject *parent = nullptr);
    ~HeatmapGpuLayer() override;

    // GUI thread. The process service must outlive the layer's controller
    // (setService(nullptr) or setActive(false) destroys it first).
    void setService(HeatmapDataService *service);
    HeatmapDataService *service() const { return service_; }
    // Active (gpu renderer): a controller exists and follows the chart. Inactive:
    // the controller is destroyed; the node goes with the chart's gpu root.
    void setActive(bool active);
    bool active() const { return active_; }
    void setSymbol(const std::string &symbol);
    void setTimeframeMs(int64_t tfMs);
    // GUI thread: GridViewState's stored integer-ms bounds (never the rest raster).
    // priceKnown false while the price window is a
    // placeholder (cold start, symbol switch): nothing is drawn, no tick chosen.
    void setView(const ViewWindow &view, bool priceKnown);
    // Chart surface (logical px) and device pixel ratio: density and the row floor.
    void setSurface(double widthPx, double heightPx, double dpr);
    // Chart settings. A Manual tick comes from the settings only when
    // explicitManualTick (an explicit choice, remembered for symbol/timeframe);
    // otherwise the remembered tick or reference-price default stays.
    void setSettings(const HeatmapChartSettings &settings, bool explicitManualTick = false);
    const HeatmapChartSettings &settings() const { return settings_; }
    void setTone(PaletteTone tone);
    // The chart's reference price (PriceCameraLimits referencePrice; 0 = unknown). The
    // first positive one after a symbol change latches the symbol's reference tick
    // (referenceTickFor): the tick the sensitivity window applies at, which panning,
    // zooming and later prices never move (HeatmapPalette.hpp, tick brightness).
    void setReferencePrice(double price);
    double referenceTick() const { return referenceTick_; }
    // Process-wide Manual tick memory (owner decision 5), loaded by the host.
    void setTickMemory(const ManualTickMemory &memory);
    const ManualTickMemory &tickMemory() const { return tickMemory_; }

    // Render thread, GUI thread blocked (updatePaintNode), in this order each frame:
    // chooseTickForView takes the freshest snapshot and chooses the tick for the
    // continuous view (committed + drag);
    // the chart then computes its raster camera at that tick, and prepareFrame
    // fills the node frame and posts labels for `drawnView`, the raster camera's
    // window (exactly what is on screen) over `rect`. prepareFrame returns false
    // when there is nothing to draw yet (no controller).
    // The tick it chooses is a proposal: commitProposedTick (queued to the GUI thread)
    // makes it the drawn tick and emits tickChanged, so the chart moves every dependent
    // layer before the next frame draws it.
    void chooseTickForView(const ViewWindow &view);
    // coverageGamma: 0 at rest; 2.2 while a zoom transition draws fractional pixels
    // (coverage in linear light). binView: a zoom glide's whole extent (binned once).
    bool prepareFrame(HeatmapTileNode::Frame &frame, const QRectF &rect, const ViewWindow &drawnView,
                      float coverageGamma = 0.0f, std::optional<ViewWindow> binView = std::nullopt);
    // Evaluate even when hidden. Rejection closes labels before any submission.
    bool admitFrame(const QRectF &rect, const ViewWindow &view, std::optional<ViewWindow> binView = std::nullopt);
    bool densitySuspended() const { return active_ && hasView_ && !sourceAdmitted_; }
    void retireFrame(bool keepResident = false); // clear drawn gauges; a frame-only rejection keeps residency
    // GUI thread: the tick a frame would choose for `view` now (the same rule and
    // state as chooseTickForView; nothing changes): the zoom ladder's target tick.
    int64_t predictTickUnits(const ViewWindow &view) const;
    bool hasCurrentResolution() const; // false during startup/symbol/timeframe transients
    // Render thread: the frame's drawn device pixels per row and column and the
    // continuous rows' height (device px) for metrics() (atomics; GUI-thread reads).
    void noteRaster(int rowPx, int colPx, double rowPxContinuous);

    // Heatmap density envelope (0 = inactive), independent of the camera maximum:
    // item logical width selected-timeframe intervals, capped at 8192.
    double maxTimeSpanMs() const;
    // The price scale is the active symbol's: false while the previous symbol's
    // snapshot is still the newest after a switch, or no snapshot exists yet, or the
    // symbol has no recorded availability (live only). The price-span limits are unknown
    // (0) until then: another symbol's scale must not size them.
    bool priceScaleCurrent() const;
    // Zoom-in floor: kMinZoomColumns columns of the timeframe (0 = none yet).
    static constexpr int kMinZoomColumns = 4;
    double minTimeSpanMs() const;
    // The finest buildable preset before menu filtering (0 = none yet): the chart's
    // price zoom-in floor is a few of its rows.
    double finestOfferedTick() const;
    int64_t tfMs() const { return tfMs_; }
    const std::string &symbol() const { return symbol_; }
    bool manualTickLocked() const { return manualUnits_ > 0; }
    bool tickSuggested() const { return manualUnits_ > 0 && !tickMemory_.get(symbol_, tfMs_); }
    int64_t manualTickUnits() const { return manualUnits_; }
    void resetManualTick();
    int64_t tickUnits() const { return tickUnits_; } // chosen for the last frame
    double priceScale() const;
    double tickPrice() const { return tickUnits_ > 0 ? fromUnits(tickUnits_, priceScale()) : 0.0; }
    // True once the whole view is drawn from complete content of the current
    // timeframe and tick (as LabItem::settled).
    bool settled() const;
    std::shared_ptr<const SpanSet> snapshot() const { return snapshot_; }
    std::shared_ptr<const LiveSnapshot> live() const { return live_; }
    // Newest live open end of the current symbol and timeframe (0: none).
    int64_t liveOpenEndMs() const;
    // Where "live" is for this symbol, independent of the live subscription (a
    // historical view drops it): the newest live open end seen, or the recording's
    // committed end from the service's availability. 0: unknown yet.
    int64_t liveAnchorMs() const;
    // Oldest recorded bucket start of this symbol from the service's availability
    // (any source and level; 0: unknown yet).
    int64_t oldestAvailableMs() const;
    // Wall-clock receive time of the newest live version (ms since epoch; 0: none).
    int64_t liveReceivedAtMs() const { return liveReceivedAtMs_; }
    // The price a fresh view centres on, from the decoded chunks of the newest
    // visible span (0 when none is decoded).
    double recentMidPrice() const;
    std::vector<int64_t> offeredTickUnits() const { return offered_; }
    bool manualTickBuildable() const;
    QString resolutionIndicator() const;
    QString depthNotice() const;
    const HeatmapTileStats &tileStats() const { return *tileStats_; }
    // The stats every node of this layer writes (one object for the layer's life).
    std::shared_ptr<HeatmapTileStats> tileStatsPtr() const { return tileStats_; }
    HeatmapSourceController *controller() const { return controller_; }
    // The chart's live book, GUI thread or render sync; never returns null. With one, the now column
    // draws it, and every cell query leaves the forming average out.
    void setNowBook(std::function<std::shared_ptr<const NowBook>()> source, std::function<bool()> held) {
        nowBook_ = std::move(source);
        nowBookHeld_ = std::move(held);
    }
    // End of the open bucket a bookOnly chart draws the book in (0: none). GUI thread.
    int64_t openBookEndMs() const;
    void scanWalls(const heatmap::WallQuery &query,
                   std::function<void(heatmap::WallsSnapshot)> completion);
    // Agent API heatmap state (plan section 5); refreshes the controller stats
    // asynchronously for the next call.
    QJsonObject state() const;
    // The telemetry panel's values (the lab table: tick, GPU node, live edge, data
    // controller, render). GUI thread, polled at 4 Hz by HeatmapTelemetryDock;
    // atomics and shared pointers only, plus the asynchronous controller stats.
    QVariantMap metrics() const;

    // Liquidity labels (S7b, plan sections 3-5). prepareFrame posts a LabelRequest
    // for the frame's picture (the chart's timeframe and the tick chosen for the
    // frame, the current SpanSet and live snapshot) only when its key changes: the
    // view leaves the requested window (the view plus a margin, at most
    // kMaxLabelCells cells) or a version changes. With more than kMaxLabelCells
    // visible cells the gate is closed: nothing is posted or drawn. It reopens
    // with room for one extra overlapping row and column (sub-cell pan hysteresis).
    // Labels are drawn only
    // from the query's CURRENT result (re-read every frame: a cancelled query has
    // none) whose request belongs to this symbol (serial at or after the symbol
    // epoch) and whose timeframe and tick are both the drawn ones (the node's last
    // frame) and this frame's target; none during a crossfade or a hold (the node
    // may start a transition in the frame being prepared).
    static constexpr uint32_t kMaxLabelCells = 16000;
    static constexpr int kLabelRetryMs = LabelRetryPolicy::kFirstMs, kMaxLabelRetryMs = LabelRetryPolicy::kMaxMs;
    // Render thread (updatePaintNode, after prepareFrame), or GUI thread.
    std::shared_ptr<const LabelCells> labelsForFrame() const;
    // Which columns of `labels` show exactly the picture on screen and this
    // frame's target (matchLabelColumns over the node's last drawn segments, the
    // current SpanSet and live snapshot). Returns the matched count.
    size_t matchLabelColumns(const LabelCells &labels, std::vector<uint8_t> &out) const;
    // A result of this symbol, timeframe and target tick exists but the gate holds
    // it back for now (a crossfade, a hold, the node not yet on the target tick).
    bool labelsPending() const;
    // What the next label layout would draw (0: nothing): the result and its
    // matched columns. The chart compares it after a frame to redraw labels once a
    // transition ends on an otherwise idle chart (S7b review).
    uint64_t labelSignature() const;
    static uint64_t labelSignature(const LabelCells *labels, const std::vector<uint8_t> &columns, size_t matched);
    int labelRetryMs() const { return retry_.delayMs(); }
    const DrawStyle &drawStyle() const { return style_; }
    recording::SizeScale displayScale() const { return displayScale_; }
    // The sensitivity window the picture is drawn with (base-asset quantity, as
    // sensitivityMin/Max): the settings' range, or while it is pending
    // (!sensitivityReady) the default range scaled to this symbol's display scale.
    // The liquidity slider's handles show this.
    struct SensitivityRange {
        double min = 0, max = 0;
    };
    SensitivityRange drawnSensitivity() const;
    std::shared_ptr<const HeatmapPalette> palette() const { return palette_; }
    // The liquidity (base-asset quantity, as sensitivityMin/Max) of valid cells
    // in the visible view from the latest current label result: the range slider's
    // ends. Like the sensitivity, at the reference tick: cell sizes divided by
    // (T / Tref)^k. valid false until one arrived; kept while the label gate is closed.
    struct LiquidityRange {
        double lo = 0, hi = 0;
        bool valid = false;
        bool operator==(const LiquidityRange &) const = default;
    };
    LiquidityRange liquidityRange() const { return liquidityRange_; }
    LiquidityRange visibleLiquidityRange() const;
    struct LabelCounters {
        uint64_t posted = 0, results = 0, retries = 0, failures = 0;
        uint64_t lastPostedSerial = 0, epoch = 0;
    };
    const LabelCounters &labelCounters() const { return labelCounters_; }
    // Tests: the request posted last (serial 0: none).
    LabelRequest postedLabelRequest() const { return labelsPosted_ ? postedLabels_ : LabelRequest{}; }
    // Tests: Frame::capture for the next frames (nullptr: none).
    void setCaptureForTest(std::shared_ptr<HeatmapCellCapture> capture) { capture_ = std::move(capture); }
    // Tests: the node draws this live snapshot instead of the controller's (nullptr: the
    // controller's). Only the drawn picture: the tick choice and the live anchor keep theirs.
    void setDrawnLiveForTest(std::shared_ptr<const LiveSnapshot> live) { drawnLiveForTest_ = std::move(live); }
    // GUI thread: the exchange time of an event of this symbol. True when it is the first in its bucket.
    bool noteMarketTime(int64_t eventMs);
    // GUI thread. Keeps one timer on the end of the market's current bucket while a live
    // average is held (bookOnly: a book, with that bucket in view): the book then leaves that
    // bucket without waiting for a message. Call
    // it after anything that can move that end; an unchanged end leaves the timer alone.
    void scheduleBoundary();
    void setMarketClockForTest(std::function<int64_t()> clock) { marketTime_.clock = std::move(clock); }
    struct BoundaryForTest { int64_t localMs = 0; uint64_t starts = 0; bool active = false; };
    BoundaryForTest boundaryForTest() const { return {boundaryMs_, boundaryStarts_, boundary_->isActive()}; }
    // Tests: the chooser over a given snapshot and merged (history and live) summary, its
    // tick committed at once (no controller).
    void chooseTickForTest(std::shared_ptr<const SpanSet> snapshot, std::shared_ptr<const ResolutionSummary> merged,
                           const ViewWindow &view) {
        snapshot_ = std::move(snapshot);
        resolution_ = std::move(merged);
        refreshPresets();
        resolveDefaultTick();
        setView(view, true);
        const int64_t before = tickUnits_;
        tickUnits_ = chooseTick(view);
        publishNotice();
        if (tickUnits_ != before) emit tickChanged();
    }

signals:
    void symbolChanged();
    void priceViewKnown();
    void snapshotChanged();
    void liveChanged();
    void frameRequested(); // style or default tick needs a fresh frame
    void openBucketMoved(); // bookOnly: the open bucket ended, the book moves to the next one
    void tickChanged();     // the drawn or requested tick changed
    void noticeChanged();   // the resolution indicator's decision changed (tick unchanged)
    void presetsChanged();
    void limitsChanged();   // max/min time or price span changed
    void buildFailed(QString message);
    void labelsChanged();         // a new label result (or a retry): the chart redraws
    void liquidityRangeChanged(); // liquidityRange() changed
    void visibleLiquiditySampled(double lo, double hi);

private:
    HeatmapDataService *service_ = nullptr;
    int serviceHook_ = 0;
    HeatmapSourceController *controller_ = nullptr;
    std::shared_ptr<HeatmapCapacity> capacity_;
    bool active_ = false;
    std::string symbol_;
    int64_t tfMs_ = 60'000;
    ViewWindow view_;
    bool hasView_ = false; // setView called: views are posted only from then on
    bool sourceAdmitted_ = false, frameAdmitted_ = false;
    bool suspensionPosted_ = false;
    std::string suspendedSymbol_;
    int64_t suspendedTf_ = 0;
    uint64_t sourceSerialFloor_ = 0;
    bool priceKnown_ = false;
    double widthPx_ = 0, heightPx_ = 0, dpr_ = 1;
    HeatmapChartSettings settings_;
    PaletteTone tone_;
    std::shared_ptr<const HeatmapPalette> palette_;
    DrawStyle style_;
    double referenceTick_ = 0; // latched per symbol (setReferencePrice); 0 = unknown
    recording::SizeScale displayScale_;
    bool displayScaleKnown_ = false;
    std::shared_ptr<const SpanSet> snapshot_;
    std::shared_ptr<const LiveSnapshot> live_, drawnLiveForTest_;
    std::shared_ptr<const ResolutionSummary> resolution_;
    uint64_t lastLiveVersion_ = 0;
    int64_t lastLiveEndMs_ = 0; // newest open end seen for symbol_ (any timeframe)
    int64_t liveReceivedAtMs_ = 0;
    std::shared_ptr<HeatmapTileStats> tileStats_ = std::make_shared<HeatmapTileStats>();
    int64_t manualUnits_ = 0;
    ManualTickMemory tickMemory_;
    std::vector<int64_t> offered_;
    std::vector<int64_t> presentGridCommonUnits_;
    int64_t finestBuildableUnits_ = 0;
    // Scalar camera limits survive releasing all data-bearing snapshots. A cached
    // mid is used only for its symbol, so it cannot seed a newly selected instrument.
    double retainedMidPrice_ = 0, retainedFinestTick_ = 0;
    std::string retainedSymbol_;
    void retainPriceLimits();
    bool tickMenuFallbackLogged_ = false;
    std::shared_ptr<const ResolutionSummary> presetResolution_; // keeps the scanned identity alive
    // Tick state (written in prepareFrame while the GUI thread is blocked).
    int64_t tickUnits_ = 0, postedTickUnits_ = -1;
    struct TickKey {
        uint64_t version = 0;
        const ResolutionSummary *set = nullptr;
        ViewWindow view;
        double heightPx = 0;
        int64_t drawn = 0, manual = 0;
        bool operator==(const TickKey &) const = default;
    } tickKey_;
    int64_t chosenUnits_ = 0; // the tick chooseTick drew for tickKey_
    bool chosenVeils_ = false; // a Manual tick drawn as chosenUnits_ does not keep the rows it builds
    // The chooser's notice as published to the GUI thread (on change only), and for which tick.
    std::pair<int64_t, bool> postedNotice_{0, false};
    std::pair<int64_t, bool> shownNotice_{0, false};
    void publishNotice();
    // Reused by the tick checks (chooseTick, predictTickUnits): the GUI
    // thread, or the render thread while the GUI thread is blocked.
    mutable TickScratch tickScratch_;
    uint64_t tickChanges_ = 0;
    uint64_t viewSerial_ = 0, renderedSerial_ = 0;
    double lastMaxTime_ = -1, lastMinTime_ = -1, lastFinestTick_ = -1;
    struct ControllerStats {
        HeatmapSourceController::Stats stats;
        bool valid = false;
    };
    std::shared_ptr<ControllerStats> controllerStats_ = std::make_shared<ControllerStats>();
    // Labels (GUI thread, or the render thread while the GUI thread is blocked).
    uint64_t labelSerial_ = 0, labelEpoch_ = 1;
    LabelRequest postedLabels_;
    bool labelsPosted_ = false;
    bool labelGateOpen_ = false; // postLabels' cell count for the frame's drawn view
    bool labelResultSeen_ = false;   // the posted request's result arrived (GUI)
    bool labelDropNoticed_ = false;  // ...and a later frame found it dropped (cancel/shed)
    std::shared_ptr<const LabelCells> notifiedLabels_; // the last result that requested a frame
    QTimer *labelRetry_ = nullptr, *boundary_ = nullptr;
    int64_t boundaryMs_ = 0; // boundary_'s deadline on the local clock (0: stopped)
    uint64_t boundaryStarts_ = 0;
    void observeLive(const LiveSnapshot &live);
    int64_t boundaryTfMs() const; // the timeframe whose bucket end boundary_ waits for (0: none)
    void boundaryPassed();
    std::function<std::shared_ptr<const NowBook>()> nowBook_;
    std::function<bool()> nowBookHeld_; // cheap: whether nowBook_ has a book
    MarketTime marketTime_; // GUI thread, or the render thread while the GUI thread is blocked
    LabelRetryPolicy retry_;
    mutable std::vector<HeatmapTileStats::Segment> segmentScratch_; // reused (matchLabelColumns)
    mutable std::vector<uint8_t> signatureColumns_;                 // reused (labelSignature)
    LiquidityRange liquidityRange_;
    LabelCounters labelCounters_;
    // Queued label work checks this on the data thread, including frame-only rejection.
    std::shared_ptr<std::atomic<uint64_t>> labelGeneration_ = std::make_shared<std::atomic<uint64_t>>(0);
    std::shared_ptr<HeatmapCellCapture> capture_;
    std::atomic<int> rowPxDrawn_{0}, colPxDrawn_{0};
    std::atomic<int64_t> proposedTickUnits_{0}; // render thread's choice, committed on the GUI thread
    // The tick policy generation (GUI thread: symbol, timeframe, settings, Manual memory)
    // and the one the pending proposal was chosen under; a mismatch drops the proposal.
    std::atomic<uint64_t> tickPolicy_{0}, proposedPolicy_{0};
    void invalidateTickProposal();
    void commitProposedTick();
    std::atomic<double> rowPxContinuous_{0.0};

    void createController();
    void destroyController();
    void forgetService(); // the service is being destroyed: it deletes the controller itself
    void onSnapshot();
    void onLive();
    bool takeSnapshot();
    void dropDensityPicture();
    void invalidateFrameLabels();
    void postView();
    void postBudget();
    void postLiveInterval();
    void refreshControllerStats() const;
    void postLabels(const ViewWindow &view);
    void onLabels();
    void onLabelRetry();
    void resetLabels(bool newEpoch);
    int64_t chooseTick(const ViewWindow &view);
    // The summary the chooser reads: history merged with the live window's columns.
    const ResolutionSummary &currentSummary() const;
    // `requested` (the Manual choice) with rows of at least one device px
    // in `view` (flooredTickUnitsIf; Manual: a preset that builds every row it builds, else
    // one on the grids it builds on, else the plain floor).
    int64_t drawnTickFor(int64_t requested, const ViewWindow &view,
                         const ResolutionSummary &summary) const;
    // The tick drawn while no snapshot of this symbol and timeframe is chosen from (or the
    // price view is unknown): the kept tick with rows of at least one device px in `view`
    // (the plain floor: nothing to build from).
    int64_t keptTickFor(const ViewWindow &view) const;
    void restoreTick();
    void resolveDefaultTick();
    void refreshPresets();
    void refreshStyle();
    void adoptDisplayScale(const SpanSet &snapshot);
    void viewChanged();
    void noteLimits();
};
} // namespace heatmap::gpu
