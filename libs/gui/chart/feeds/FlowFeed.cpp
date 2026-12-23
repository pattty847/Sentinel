#include "chart/feeds/FlowFeed.hpp"
#include "chart/core/ChartViewController.hpp"
#include "chart/core/FootprintLod.hpp"
#include "chart/core/PublishedFrame.hpp"
#include "chart/feeds/FootprintColumns.hpp"
#include "chart/shell/LayerVisibility.hpp"
#include "datasources/IGridDataSource.hpp"
#include "render/GridViewState.hpp"
#include <algorithm>
#include <cmath>
#include <limits>
#include "SentinelLogging.hpp"

namespace chart {
namespace {
using namespace footprint;
// Reset the publication without clearing the fixed-capacity arrays.
void resetSnapshot(FlowSnapshot& out, const MappingFrameContext& frame) {
    const auto& cam = frame.raster;
    out.valid = false; out.windowState = FlowSnapshot::WindowState::Loading;
    out.barCount = 0; out.cellCount = 0; out.visibleBarCount = 0; out.maxRowVolume = 0;
    out.skippedBars = 0; out.truncatedBars = 0; out.bandRows = 1;
    out.tick = cam.tick; out.tickSupplied = cam.tickSupplied; out.timeframeMs = frame.activeTimeframeMs;
    out.nativePrice = 0; out.grouping = {}; out.visibleCells = false;
    out.fromMs = out.windowFromMs = cam.drawnStartMs; out.toMs = out.windowToMs = cam.drawnEndMs;
    out.low = out.windowLow = cam.drawnMinPrice; out.high = out.windowHigh = cam.drawnMaxPrice;
}
bool unresolved(const FlowSeriesBuffer::Range& range) {
    using Status = SentinelStreamClient::FlowStatus;
    return range.status == Status::Building || (range.status == Status::Partial && !range.sealed);
}
bool validWindow(const FlowSnapshot& out, const chart_raster::RasterCamera& cam, double width, double height) {
    return cam.valid && std::isfinite(cam.tick) && cam.tick > 0 && out.timeframeMs >= 1000 &&
        cam.colPxF > 0 && cam.rowPxF > 0 && cam.widthDev > 0 && cam.heightDev > 0 &&
        std::isfinite(cam.drawnStartMs) && std::isfinite(cam.drawnMinPrice) &&
        std::isfinite(width) && std::isfinite(height) && width > 0 && height > 0;
}
struct Budget { int64_t band = 1; double padMs = 0, padPrice = 0; };
// Bands coarsen until every visible bar's worst case fits kMaxCells; only overscan
// shrinks to fit. Every count comes from device pixels (never subtracted world bounds),
// so a pan cannot change it.
// Overscan is at most one view each side.
Budget budget(const chart_raster::RasterCamera& cam, const FlowSnapshot& out, double width, double height,
              FootprintStage stage, int64_t previous) {
    const double price = out.rowPrice();
    const double px = out.tickSupplied && !out.grouping.fixed ? cam.rowPxF : cam.pxPerPrice() * price;
    if (!(px > 0) || !std::isfinite(px)) return {};
    const double columns = double(cam.widthDev) / cam.colPxF, rowsShown = double(cam.heightDev) / px;
    const int64_t bars = footprintSpanCount(columns), rows = footprintSpanCount(rowsShown);
    Budget plan;
    if (!out.grouping.fixed)
        plan.band = std::max(footprintBandRows(px / cam.dpr, stage, previous),
                             footprintBudgetBandRows(bars, rows, FlowSnapshot::kMaxCells, previous));
    const double perBar = double(std::max<int64_t>(1, FlowSnapshot::kMaxCells / bars - 1));
    plan.padPrice = std::clamp((perBar * double(plan.band) - double(rows)) * 0.5, 0.0, height / price) * price;
    plan.padMs = std::clamp((FlowSnapshot::kMaxBars - 2 - columns) * 0.5 * double(out.timeframeMs), 0.0, width);
    return plan;
}
} // namespace
FootprintGrouping FlowWindow::rowStatus() const {
    using Issue = FootprintRowIssue;
    auto result = grouping;
    if (result.issue != Issue::None || visibleCells) return result;
    if (visibleBarCount) result.issue = Issue::Outside;
    else if (windowState == WindowState::Unavailable) result.issue = Issue::Unavailable;
    else if (windowState == WindowState::Incomplete) result.issue = Issue::Incomplete;
    else if (windowState == WindowState::Ready) result.issue = Issue::Empty;
    else result.issue = Issue::Loading;
    return result;
}
FlowMailbox::FlowMailbox(FootprintCoverage* coverage) : coverage_(coverage), back_(std::make_unique<FlowSnapshot>()), pending_(std::make_unique<FlowSnapshot>()) {}
bool FlowMailbox::post() {
    bool changed = false;
    if (coverage_) {
        changed = !sameFootprintTick(*coverage_, *back_) || coverage_->timeframeMs != back_->timeframeMs ||
            coverage_->fixed != back_->grouping.fixed || coverage_->scopeGeneration != back_->scopeGeneration;
        coverage_->fixed = back_->grouping.fixed;
        coverage_->scopeGeneration = back_->scopeGeneration;
        const int oldCount = coverage_->barCount;
        coverage_->barCount = 0;
        coverage_->tick = back_->tick; coverage_->tickSupplied = back_->tickSupplied;
        coverage_->timeframeMs = back_->timeframeMs;
        if (back_->valid) for (int i = 0; i < back_->barCount; ++i) {
            const auto& bar = back_->bars[size_t(i)];
            if (bar.cellCount) {
                const FootprintCoverage::Bar next{double(bar.startMs), double(bar.startMs) + back_->timeframeMs,
                    bar.lowRow * back_->rowPrice(), bar.highRow * back_->rowPrice()};
                auto& previous = coverage_->bars[size_t(coverage_->barCount++)];
                changed = changed || previous != next;
                previous = next;
            }
        }
        changed = changed || oldCount != coverage_->barCount;
        if (changed) ++coverage_->revision;
    }
    std::lock_guard lock(mutex_);
    back_.swap(pending_);
    fresh_ = true;
    return changed;
}
bool FlowMailbox::take(std::unique_ptr<FlowSnapshot>& current) {
    std::lock_guard lock(mutex_);
    if (!fresh_) return false;
    current.swap(pending_);
    drawn_ = *current;
    fresh_ = false;
    return true;
}
FootprintGrouping FlowMailbox::drawnRows(const MappingFrameContext& frame, uint64_t generation) {
    std::lock_guard lock(mutex_);
    const auto current = [&](const FlowWindow& view) {
        return view.scopeGeneration == generation && view.sameWindow(frame.raster, frame.activeTimeframeMs);
    };
    // A pending volume update with the same interval need not disable the menu.
    if (!current(drawn_) || (fresh_ && (!current(*pending_) || pending_->rowStatus() != drawn_.rowStatus())))
        return {{}, false, FootprintRowIssue::Loading};
    return drawn_.rowStatus();
}
FlowFeed::FlowFeed(FlowMailbox& mailbox) : mailbox_(mailbox) {
    timer_.setSingleShot(true);
    connect(&timer_, &QTimer::timeout, this, &FlowFeed::publishRows);
}
void FlowFeed::bind(ChartViewController& view, const PublishedFrame& published,
                    LayerVisibility& visibility, FootprintPresentation& presentation) {
    ports_.frame = [&published] { return published.current(); };
    ports_.symbol = [&view] { return view.session().symbol; };
    ports_.timeframe = [&view] { return view.session().timeframeMs; };
    ports_.update = [&visibility] { if (visibility.requestUpdate) visibility.requestUpdate(); };
    coverageChanged_ = [&visibility] { emit visibility.layerVisibilityChanged(); };
    const auto apply = [this, &visibility, &presentation] {
        presentation.enabled = visibility.footprintEnabled();
        presentation.numbers = visibility.footprintNumbers();
        presentation.spineCandles = visibility.candlesVisible() && visibility.footprintCandle() == "spine";
        const bool layoutChanged = numbers_ != presentation.numbers || spine_ != presentation.spineCandles;
        numbers_ = presentation.numbers;
        spine_ = presentation.spineCandles;
        presentation.dustNotional = visibility.footprintDustNotional();
        presentation.fill = visibility.footprintFillMode();
        presentation.windowIntensity = visibility.footprintIntensity() == "window";
        setEnabled(presentation.enabled);
        if (layoutChanged) onFrameChanged(); // crossing the Numbers threshold changes band height
    };
    connect(&visibility, &LayerVisibility::layerVisibilityChanged, this, apply);
    apply();
    connect(view.viewPtr(), &GridViewState::viewportChanged, this, &FlowFeed::onFrameChanged);
    const auto scopeChanged = [this] { selectScope(0); onFrameChanged(); };
    connect(&view, &ChartViewController::symbolChanged, this, scopeChanged);
    connect(&view, &ChartViewController::timeframeChanged, this, scopeChanged);
    connect(view.viewPtr(), &GridViewState::panVisualOffsetChanged, this, &FlowFeed::onFrameChanged);
}
void FlowFeed::bindSource(IGridDataSource& source) {
    disconnect(sourceConnection_);
    buffer_.bind(source);
    sourceConnection_ = connect(&source, &IGridDataSource::flowBarsReceived, this, &FlowFeed::receive);
    if (enabled_) publishRows();
}
void FlowFeed::setRowLookup(RowLookup lookup) {
    lookup_ = std::move(lookup);
    refreshRows();
}
void FlowFeed::refreshRows() {
    const auto previous = scopeGeneration_;
    selectScope(ports_.frame ? ports_.frame().activeTimeframeMs : 0, true);
    if (scopeGeneration_ == previous) return;
    onFrameChanged();
    if (ports_.update) ports_.update();
}
void FlowFeed::selectScope(int64_t frameTimeframe, bool reload) {
    const auto symbol = ports_.symbol ? ports_.symbol() : QString{};
    const auto tf = ports_.timeframe ? ports_.timeframe() : frameTimeframe;
    const bool changed = symbol != symbol_ || tf != timeframeMs_;
    if (!changed && !reload) return;
    const auto step = lookup_ ? lookup_(symbol, tf) : FootprintStep{};
    if (!changed && step == fixed_) return;
    if (symbol != symbol_) buffer_.clear();
    symbol_ = symbol;
    timeframeMs_ = tf;
    fixed_ = step;
    ++scopeGeneration_;
    band_ = {};
    lod_ = FootprintStage::Hidden;
    withdraw();
}
FootprintSelection FlowFeed::rowSelection() const {
    using Issue = FootprintRowIssue;
    FootprintSelection selection{symbol_, timeframeMs_, scopeGeneration_, {fixed_, fixed_.units > 0}};
    if (!enabled_) selection.rows.issue = Issue::Hidden;
    else if (timeframeMs_ < 1000) selection.rows.issue = Issue::Unsupported;
    else if (symbol_.isEmpty() || !ports_.frame || lod_ == FootprintStage::Hidden) selection.rows.issue = Issue::Loading;
    else {
        const auto frame = ports_.frame();
        auto rows = mailbox_.drawnRows(frame, scopeGeneration_);
        if (!frame.raster.valid || frame.activeTimeframeMs != timeframeMs_) rows = {{}, false, Issue::Loading};
        if (fixed_.units) selection.rows.issue = rows.issue;
        else selection.rows = rows;
    }
    return selection;
}
void FlowFeed::post() {
    const auto status = mailbox_.back().rowStatus();
    const bool changed = status != posted_;
    posted_ = status;
    if ((mailbox_.post() || changed) && coverageChanged_) coverageChanged_();
}
void FlowFeed::withdraw() {
    auto& out = mailbox_.back();
    resetSnapshot(out, {});
    out.serial = ++serial_;
    out.scopeGeneration = scopeGeneration_;
    out.grouping = {fixed_, fixed_.units > 0};
    post();
}
void FlowFeed::receive(SentinelStreamClient::FlowBatchPtr batch) {
    // A hidden stage still keeps the batch: a local source holds no history of its own.
    if (!enabled_) return;
    selectScope(ports_.timeframe || !ports_.frame ? 0 : ports_.frame().activeTimeframeMs);
    if (!batch || batch->symbol != symbol_) return;
    buffer_.receive(*batch);
    onFrameChanged();
}
void FlowFeed::setEnabled(bool enabled) {
    if (enabled_ == enabled) return;
    enabled_ = enabled;
    if (enabled_) onFrameChanged();
    else { timer_.stop(); buffer_.clear(); withdraw(); }
}
void FlowFeed::onFrameChanged() {
    if (!enabled_) return;
    const auto frame = ports_.frame ? ports_.frame() : MappingFrameContext{};
    selectScope(frame.activeTimeframeMs);
    if (!visible(frame)) return;
    if (!timer_.isActive()) timer_.start(kIntervalMs);
}
bool FlowFeed::visible(const MappingFrameContext& frame) {
    const auto& cam = frame.raster;
    const auto previous = fixed_.units ? FootprintStage::Hidden : lod_;
    const auto next = cam.valid && cam.dpr > 0 && frame.activeTimeframeMs == timeframeMs_ && timeframeMs_ >= 1000
        ? footprintLod(cam.colPxF / cam.dpr, cam.rowPxF / cam.dpr, previous, {spine_}) : FootprintStage::Hidden;
    if (next == FootprintStage::Hidden) {
        timer_.stop();
        if (lod_ != next) withdraw();
    }
    lod_ = next;
    return lod_ != FootprintStage::Hidden;
}
bool FlowFeed::bin(FlowSnapshot& out, const FlowSeriesBuffer::Series& series, const MappingFrameContext& frame) {
    const auto& cam = frame.raster;
    return bin(out, series, frame, cam.dpr > 0 ? footprintLod(cam.colPxF / cam.dpr, cam.rowPxF / cam.dpr) : FootprintStage::Hidden);
}
bool FlowFeed::bin(FlowSnapshot& out, const FlowSeriesBuffer::Series& series, const MappingFrameContext& frame,
                   FootprintStage stage, int64_t previousBand) {
    return binRows(out, series, frame, stage, {previousBand});
}
bool FlowFeed::binFixed(FlowSnapshot& out, const FlowSeriesBuffer::Series& series, const MappingFrameContext& frame,
                        FootprintStep step) {
    const auto fixed = footprintStep(step.units, step.scale);
    if (!fixed.units) { resetSnapshot(out, frame); return false; }
    return binRows(out, series, frame, FootprintStage::Hidden, {}, fixed);
}
bool FlowFeed::binRows(FlowSnapshot& out, const FlowSeriesBuffer::Series& series, const MappingFrameContext& frame,
                       FootprintStage stage, BandHistory previous, FootprintStep fixed) {
    const auto& cam = frame.raster;
    resetSnapshot(out, frame);
    const double width = cam.drawnEndMs - cam.drawnStartMs, height = cam.drawnMaxPrice - cam.drawnMinPrice;
    if (!validWindow(out, cam, width, height)) return false;
    out.grouping = {fixed, fixed.units > 0};
    const auto visible = visibleTime(frame);
    const auto selected = frame.viewportDragging ? VisibleTime{cam.drawnStartMs, cam.drawnEndMs} : visible;
    const ColumnWindow window{fixed.units ? selected : visible, selected};
    const auto native = fixed.units ? fixed : cam.tickSupplied ? FootprintStep{} : visibleStep(series, frame, visible);
    out.nativePrice = native.price();
    if (previous.timeframeMs && (previous.timeframeMs != out.timeframeMs ||
        previous.tickSupplied != out.tickSupplied || previous.price != out.rowPrice())) previous.rows = 0;
    const auto plan = budget(cam, out, width, height, stage, previous.rows);
    out.bandRows = plan.band;
    out.fromMs = cam.drawnStartMs - plan.padMs; out.toMs = cam.drawnEndMs + plan.padMs;
    out.low = cam.drawnMinPrice - plan.padPrice; out.high = cam.drawnMaxPrice + plan.padPrice;
    // Reused on the GUI thread; fixed storage also bounds malformed/oversized bars.
    thread_local FlatRows rows;
    collect(out, series, rows, cam, native, window);
    if (out.grouping.fixed && out.grouping.issue == FootprintRowIssue::Capacity && plan.padPrice > 0) {
        // Test the actual clipped cells before declaring a lock too dense.
        out.low = out.windowLow; out.high = out.windowHigh;
        out.barCount = out.cellCount = out.visibleBarCount = 0;
        out.visibleCells = false; out.maxRowVolume = 0;
        out.grouping.issue = FootprintRowIssue::None;
        collect(out, series, rows, cam, native, window);
    }
    if (out.grouping.paused()) {
        out.barCount = out.cellCount = 0;
        out.visibleCells = false; out.maxRowVolume = 0;
    }
    if (!out.grouping.fixed && (!out.visibleCells || out.grouping.issue != FootprintRowIssue::None)) out.grouping.step = {};
    std::sort(out.bars.begin(), out.bars.begin() + out.barCount,
              [](const auto& a, const auto& b) { return a.startMs < b.startMs; });
    out.valid = true;
    return true;
}
FlowSnapshot::WindowState FlowFeed::windowState(const FlowSeriesBuffer::Series& series,
                                                 const MappingFrameContext& frame) {
    using Status = SentinelStreamClient::FlowStatus;
    const auto [fromMs, toMs] = visibleTime(frame);
    const double tf = double(frame.activeTimeframeMs);
    if (!std::isfinite(fromMs) || !std::isfinite(toMs) || !(tf >= 1000) || toMs <= fromMs)
        return FlowSnapshot::WindowState::Loading;
    const double start = std::floor(fromMs / tf) * tf;
    const double end = std::ceil(toMs / tf) * tf;
    double coveredThrough = start;
    bool building = false, incomplete = false, refused = false;
    for (const auto& [key, range] : series.coverage) {
        if (double(key) >= end) break;
        if (double(range.toMs) <= start) continue;
        if (range.status == Status::Refused) refused = true;
        else if (unresolved(range)) building = true;
        else {
            incomplete |= range.status == Status::Partial;
            if (double(range.fromMs) <= coveredThrough)
                coveredThrough = std::max(coveredThrough, double(range.toMs));
        }
    }
    if (refused) return FlowSnapshot::WindowState::Unavailable;
    if (building || coveredThrough < end) return FlowSnapshot::WindowState::Loading;
    if (incomplete) return FlowSnapshot::WindowState::Incomplete;
    return FlowSnapshot::WindowState::Ready;
}
void FlowFeed::report(const FlowSnapshot& out) {
    sLog_Probe("footprint.feed", "symbol=" << symbol_ << " bars=" << out.barCount << " cells=" << out.cellCount
               << " skipped=" << out.skippedBars << " truncated=" << out.truncatedBars);
    if (!out.skippedBars && !out.truncatedBars) return;
    static sentinel::log_throttle::Site warning;
    uint32_t suppressed = 0;
    if (warning.admit(5000, sentinel::log_throttle::nowMs(), suppressed))
        sLog_Warning("Footprint snapshot incomplete: symbol=" << symbol_ << " skipped=" << out.skippedBars
                     << " truncated=" << out.truncatedBars << sentinel::log_throttle::Suppressed{suppressed});
}
uint64_t FlowFeed::contentSignature(const FlowSnapshot& out) {
    uint64_t signature = FeedTiming::mix(FeedTiming::mix(0, out.barCount), out.cellCount);
    signature = FeedTiming::mix(FeedTiming::mix(signature, int64_t(out.windowState)), out.bandRows);
    signature = FeedTiming::mixValue(FeedTiming::mixValue(signature, out.rowPrice()), out.maxRowVolume);
    signature = FeedTiming::mix(signature, out.tickSupplied);
    for (auto value : {int64_t(out.grouping.fixed), out.grouping.step.units, out.grouping.step.scale,
                       int64_t(out.grouping.issue)}) signature = FeedTiming::mix(signature, value);
    signature = FeedTiming::mixValue(FeedTiming::mixValue(signature, out.low), out.high);
    signature = FeedTiming::mix(FeedTiming::mix(signature, out.valid), out.visibleBarCount);
    for (int i = 0; i < out.barCount; ++i) {
        const auto& bar = out.bars[size_t(i)];
        for (const int64_t value : {bar.startMs, bar.baseScale, bar.bidVol, bar.askVol, bar.delta, bar.maxRowVol,
                                    int64_t(bar.firstCell), int64_t(bar.cellCount), bar.maxSideVol, bar.lowRow,
                                    bar.highRow})
            signature = FeedTiming::mix(signature, value);
    }
    for (int i = 0; i < out.cellCount; ++i) {
        const auto& cell = out.cells[size_t(i)];
        for (const int64_t value : {cell.row, cell.span, cell.bidVol, cell.askVol})
            signature = FeedTiming::mix(signature, value);
    }
    return signature;
}
// flow.timing: one line per change of the binned bars, cells or window state.
void FlowFeed::reportTiming(const FlowSnapshot& out, const FlowSeriesBuffer::Series* series) {
    if (!timing_.on()) return;
    const int64_t tf = std::max<int64_t>(1, out.timeframeMs);
    uint64_t signature = FeedTiming::mix(uint64_t(qHash(symbol_)), tf);
    signature = FeedTiming::mix(signature, FeedTiming::bucket(out.windowFromMs, tf));
    signature = FeedTiming::mix(signature, FeedTiming::bucket(out.windowToMs, tf));
    signature = FeedTiming::mix(signature, contentSignature(out));
    signature = FeedTiming::mix(signature, series ? int64_t(series->bars.size()) : -1);
    const double ms = timing_.finish(signature);
    if (ms < 0) return;
    const char* state = out.windowState == FlowSnapshot::WindowState::Ready ? "ready" :
        out.windowState == FlowSnapshot::WindowState::Unavailable ? "unavailable" :
        out.windowState == FlowSnapshot::WindowState::Incomplete ? "incomplete" : "loading";
    sLog_Probe("flow.timing", "footprint bin symbol=" << symbol_ << " tfMs=" << out.timeframeMs << " binMs=" << ms
               << " bars=" << out.barCount << " visibleBars=" << out.visibleBarCount << " cells=" << out.cellCount
               << " band=" << out.bandRows << " fixed=" << out.grouping.fixed
               << " step=" << out.grouping.step.price() << " window=" << state
               << " sourceBars=" << (series ? series->bars.size() : 0));
}
void FlowFeed::publishRows() {
    if (!enabled_) return;
    timing_.start();
    const auto frame = ports_.frame ? ports_.frame() : MappingFrameContext{};
    selectScope(frame.activeTimeframeMs);
    if (!visible(frame)) return;
    auto& out = mailbox_.back();
    out.serial = ++serial_;
    out.scopeGeneration = scopeGeneration_;
    const auto* series = buffer_.series(symbol_, frame.activeTimeframeMs);
    // Numbers off caps the stage at Cells, as the layer does, so bands stay at the Cells height.
    const auto stage = !numbers_ && lod_ == FootprintStage::Numbers ? FootprintStage::Cells : lod_;
    if (!series) resetSnapshot(out, frame);
    else if (binRows(out, *series, frame, stage, band_, fixed_)) {
        if (!fixed_.units) band_ = {out.bandRows, out.timeframeMs, out.rowPrice(), out.tickSupplied};
        out.windowState = windowState(*series, frame);
    }
    if (!out.valid) { band_ = {}; out.grouping = {fixed_, fixed_.units > 0}; }
    reportTiming(out, series);
    report(out);
    post();
    if (ports_.update) ports_.update();
}
} // namespace chart
