#include "chart/feeds/FlowFeed.hpp"
#include "chart/core/ChartViewController.hpp"
#include "chart/core/FootprintLod.hpp"
#include "chart/core/PublishedFrame.hpp"
#include "chart/feeds/FlowNativeRows.hpp"
#include "chart/shell/LayerVisibility.hpp"
#include "datasources/IGridDataSource.hpp"
#include "render/GridViewState.hpp"
#include <algorithm>
#include <cmath>
#include <limits>
#include "SentinelLogging.hpp"

namespace chart {
namespace {
bool grid(double native, double drawn) {
    if (!(native > 0) || !std::isfinite(native) || !(drawn > 0)) return false;
    const double ratio = std::max(native, drawn) / std::min(native, drawn);
    return std::isfinite(ratio) && ratio < 1e9 && std::abs(ratio - std::round(ratio)) < 1e-6;
}
// One native bar has 16-bit row offsets, independent of the multi-bar snapshot budget.
using RowOffset = decltype(sentinel::flow::Row::offset);
static_assert(std::numeric_limits<RowOffset>::digits == 16);
using FlatRows = std::array<FlowCell, std::numeric_limits<RowOffset>::max() + 1>;
enum class Added { Yes, Outside, Invalid, Oversized, Full };
struct VisibleTime { double start, end; };
VisibleTime visibleTime(const MappingFrameContext& frame) {
    // During a drag the stored window can be entirely outside the native rows being drawn.
    const bool nativeDrag = !frame.raster.tickSupplied && frame.viewportDragging;
    if (!nativeDrag && frame.viewportValid && frame.viewportTimeEnd > frame.viewportTimeStart)
        return {double(frame.viewportTimeStart), double(frame.viewportTimeEnd)};
    return {frame.raster.drawnStartMs, frame.raster.drawnEndMs};
}
bool barTouches(const sentinel::flow::FlowBar& bar, VisibleTime visible) {
    return double(bar.startMs) < visible.end && double(bar.startMs) + bar.timeframeMs > visible.start;
}
// Reset the publication without clearing the fixed-capacity arrays.
void resetSnapshot(FlowSnapshot& out, const MappingFrameContext& frame) {
    const auto& cam = frame.raster;
    out.valid = false; out.windowState = FlowSnapshot::WindowState::Loading;
    out.barCount = 0; out.cellCount = 0; out.visibleBarCount = 0; out.maxRowVolume = 0;
    out.skippedBars = 0; out.truncatedBars = 0; out.bandRows = 1;
    out.tick = cam.tick; out.tickSupplied = cam.tickSupplied; out.timeframeMs = frame.activeTimeframeMs;
    out.nativePrice = 0;
    out.fromMs = out.windowFromMs = cam.drawnStartMs; out.toMs = out.windowToMs = cam.drawnEndMs;
    out.low = out.windowLow = cam.drawnMinPrice; out.high = out.windowHigh = cam.drawnMaxPrice;
}
bool unresolved(const FlowSeriesBuffer::Range& range) {
    using Status = SentinelStreamClient::FlowStatus;
    return range.status == Status::Building || (range.status == Status::Partial && !range.sealed);
}
int prepareNativeRows(FlatRows& rows, const sentinel::flow::FlowBar& bar, FootprintStep step) {
    if (bar.rows.size() > UINT16_MAX) return -2;
    const auto native = FlowNativeRows::read(bar);
    if (bar.rows.empty()) return native.step.units && !bar.sellVol && !bar.buyVol && !bar.delta ? 0 : -1;
    const auto multiple = native.step.multipleOf(step);
    // A finer bar in the margin may still fit exactly into the visible grid.
    const auto divisor = multiple ? 1 : step.multipleOf(native.step);
    const auto span = std::max<int64_t>(1, multiple);
    if (!divisor || native.extent > FlowNativeRows::kMaxRow / span) return -1;
    int count = 0;
    for (const auto& row : bar.rows) {
        const auto index = bar.lowRow + row.offset;
        const auto start = divisor == 1 ? index * span : index / divisor - (index % divisor < 0);
        rows[size_t(count++)] = {start, span, row.bidVol, row.askVol};
    }
    return count;
}
int prepareRows(FlatRows& rows, const sentinel::flow::FlowBar& bar, double tick) {
    if (bar.baseScale <= 0 || !grid(bar.nativeTick, tick)) return -1;
    if (bar.rows.size() > rows.size()) return -2;
    const int64_t span = std::max<int64_t>(1, std::llround(bar.nativeTick / tick));
    int count = 0;
    for (const auto& row : bar.rows) {
        const double index = std::floor((double(bar.lowRow) + row.offset) * bar.nativeTick / tick + 1e-7);
        if (!std::isfinite(index) || std::abs(index) > 9e15 || row.bidVol < 0 || row.askVol < 0 ||
            row.bidVol > INT64_MAX - row.askVol) return -1;
        rows[size_t(count++)] = {int64_t(index), span, row.bidVol, row.askVol};
    }
    std::sort(rows.begin(), rows.begin() + count, [](const auto& a, const auto& b) { return a.row < b.row; });
    return count;
}
// Coarse native bins stay whole: a band spans a multiple of the native span.
void bandRows(FlatRows& rows, int count, int64_t factor) {
    if (count == 0 || factor <= 1) return;
    const int64_t span = rows[0].span, band = span * ((factor + span - 1) / span);
    if (band <= span) return;
    for (int i = 0; i < count; ++i) rows[size_t(i)] = {footprintBandStart(rows[size_t(i)].row, band), band,
                                                        rows[size_t(i)].bidVol, rows[size_t(i)].askVol};
}
int mergeRows(FlatRows& rows, int count) {
    int used = 0;
    for (int i = 0; i < count; ++i) {
        const auto row = rows[size_t(i)];
        if (!used || rows[size_t(used - 1)].row != row.row) rows[size_t(used++)] = row;
        else {
            auto& held = rows[size_t(used - 1)];
            if (held.bidVol + held.askVol > INT64_MAX - (row.bidVol + row.askVol)) return -1;
            held.bidVol += row.bidVol; held.askVol += row.askVol;
        }
    }
    return used;
}
bool inPrice(const FlowCell& row, double tick, double low, double high) {
    return (double(row.row) + row.span) * tick > low && double(row.row) * tick < high;
}
Added addBar(FlowSnapshot& out, const sentinel::flow::FlowBar& bar, FlatRows& rows,
             const chart_raster::RasterCamera& cam, FootprintStep native, VisibleTime visible) {
    int count = out.tickSupplied ? prepareRows(rows, bar, out.tick) : prepareNativeRows(rows, bar, native);
    if (count == -2) return Added::Oversized;
    if (count >= 0) bandRows(rows, count, out.bandRows);
    if (count < 0 || (count = mergeRows(rows, count)) < 0) return Added::Invalid;
    FlowColumn column{bar.startMs, bar.baseScale, bar.sellVol, bar.buyVol, bar.delta, 0, out.cellCount, 0};
    if (count) { column.lowRow = rows[0].row; column.highRow = rows[size_t(count - 1)].row + rows[size_t(count - 1)].span; }
    for (int i = 0; i < count; ++i) {
        const auto& cell = rows[size_t(i)];
        column.maxSideVol = std::max({column.maxSideVol, cell.bidVol, cell.askVol});
        column.maxRowVol = std::max(column.maxRowVol, cell.bidVol + cell.askVol);
        if (inPrice(cell, out.rowPrice(), out.low, out.high)) ++column.cellCount;
    }
    if (out.barCount == FlowSnapshot::kMaxBars || out.cellCount + column.cellCount > FlowSnapshot::kMaxCells)
        return Added::Full;
    out.bars[size_t(out.barCount++)] = column;
    const bool visibleBar = barTouches(bar, visible);
    for (int i = 0; i < count; ++i) {
        const auto& cell = rows[size_t(i)];
        if (!inPrice(cell, out.rowPrice(), out.low, out.high)) continue;
        out.cells[size_t(out.cellCount++)] = cell;
        if (visibleBar && inPrice(cell, out.rowPrice(), cam.drawnMinPrice, cam.drawnMaxPrice))
            out.maxRowVolume = std::max(out.maxRowVolume, double(cell.bidVol + cell.askVol) / bar.baseScale);
    }
    return Added::Yes;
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
    const double px = out.tickSupplied ? cam.rowPxF : cam.pxPerPrice() * price;
    if (!(px > 0) || !std::isfinite(px)) return {};
    const double columns = double(cam.widthDev) / cam.colPxF, rowsShown = double(cam.heightDev) / px;
    const int64_t bars = footprintSpanCount(columns), rows = footprintSpanCount(rowsShown);
    Budget plan;
    plan.band = std::max(footprintBandRows(px / cam.dpr, stage, previous),
                         footprintBudgetBandRows(bars, rows, FlowSnapshot::kMaxCells, previous));
    const double perBar = double(std::max<int64_t>(1, FlowSnapshot::kMaxCells / bars - 1));
    plan.padPrice = std::clamp((perBar * double(plan.band) - double(rows)) * 0.5, 0.0, height / price) * price;
    plan.padMs = std::clamp((FlowSnapshot::kMaxBars - 2 - columns) * 0.5 * double(out.timeframeMs), 0.0, width);
    return plan;
}
Added visit(FlowSnapshot& out, const sentinel::flow::FlowBar& bar, FlatRows& rows,
            const chart_raster::RasterCamera& cam, FootprintStep native, VisibleTime visible) {
    const bool sameTimeframe = bar.timeframeMs == out.timeframeMs;
    if (barTouches(bar, visible)) ++out.visibleBarCount;
    else if (sameTimeframe && !out.tickSupplied && !native.units) return Added::Outside;
    const auto result = sameTimeframe ? addBar(out, bar, rows, cam, native, visible) : Added::Invalid;
    if (result == Added::Invalid) ++out.skippedBars;
    if (result == Added::Oversized || result == Added::Full) ++out.truncatedBars;
    return result;
}
int64_t barKey(double ms) { return int64_t(std::clamp(ms, -9e15, 9e15)); }
auto drawnBars(const FlowSeriesBuffer::Series& series, const chart_raster::RasterCamera& cam, double tf) {
    const auto first = barKey(std::floor(cam.drawnStartMs - tf)), end = barKey(std::ceil(cam.drawnEndMs));
    const auto hi = series.bars.lower_bound(end);
    return std::pair{first < end ? series.bars.upper_bound(first) : hi, hi};
}
FootprintStep visibleStep(const FlowSeriesBuffer::Series& series, const MappingFrameContext& frame, VisibleTime visible) {
    FlowNativeRows grid;
    auto [it, end] = drawnBars(series, frame.raster, double(frame.activeTimeframeMs));
    for (; it != end; ++it) {
        const auto& bar = it->second.bar;
        if (bar.timeframeMs == frame.activeTimeframeMs && barTouches(bar, visible))
            grid.include(FlowNativeRows::read(bar));
    }
    return grid.step;
}
// Visible bars newest first, so a full snapshot trims the far past and never the live
// edge; then overscan outward from the nearer view edge. No candidate allocation.
void collect(FlowSnapshot& out, const FlowSeriesBuffer::Series& series, FlatRows& rows,
             const chart_raster::RasterCamera& cam, FootprintStep native, VisibleTime visible) {
    const double tf = double(out.timeframeMs);
    const auto [lo, hi] = drawnBars(series, cam, tf);
    for (auto it = hi; it != lo;)
        if (visit(out, (--it)->second.bar, rows, cam, native, visible) == Added::Full) return;
    auto left = lo, right = hi;
    for (;;) {
        const bool leftOk = left != series.bars.begin() && double(std::prev(left)->first) + tf > out.fromMs;
        const bool rightOk = right != series.bars.end() && double(right->first) < out.toMs;
        if (!leftOk && !rightOk) return;
        const bool takeLeft = leftOk && (!rightOk ||
            cam.drawnStartMs - tf - double(std::prev(left)->first) <= double(right->first) - cam.drawnEndMs);
        const auto& bar = takeLeft ? (--left)->second.bar : (right++)->second.bar;
        if (visit(out, bar, rows, cam, native, visible) == Added::Full) return;
    }
}
} // namespace
FlowMailbox::FlowMailbox(FootprintCoverage* coverage) : coverage_(coverage), back_(std::make_unique<FlowSnapshot>()), pending_(std::make_unique<FlowSnapshot>()) {}
bool FlowMailbox::post() {
    bool changed = false;
    if (coverage_) {
        changed = !sameFootprintTick(*coverage_, *back_) || coverage_->timeframeMs != back_->timeframeMs;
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
    fresh_ = false;
    return true;
}
FlowFeed::FlowFeed(FlowMailbox& mailbox) : mailbox_(mailbox) {
    timer_.setSingleShot(true);
    connect(&timer_, &QTimer::timeout, this, &FlowFeed::publishRows);
}
void FlowFeed::bind(ChartViewController& view, const PublishedFrame& published,
                    LayerVisibility& visibility, FootprintPresentation& presentation) {
    ports_.frame = [&published] { return published.current(); };
    ports_.symbol = [&view] { return view.session().symbol; };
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
    connect(&view, &ChartViewController::symbolChanged, this, [this] { // withdraw the old symbol's cells now
        selectSymbol();
        onFrameChanged();
    });
    connect(view.viewPtr(), &GridViewState::panVisualOffsetChanged, this, &FlowFeed::onFrameChanged);
}
void FlowFeed::bindSource(IGridDataSource& source) {
    disconnect(sourceConnection_);
    buffer_.bind(source);
    sourceConnection_ = connect(&source, &IGridDataSource::flowBarsReceived, this, &FlowFeed::receive);
    if (enabled_) publishRows();
}
void FlowFeed::selectSymbol() {
    const auto symbol = ports_.symbol ? ports_.symbol() : QString{};
    if (symbol == symbol_) return;
    symbol_ = symbol;
    ++scopeGeneration_;
    band_ = {};
    buffer_.clear();
    withdraw();
}
void FlowFeed::post() {
    // Partial history can change one candle even when the viewport as a whole
    // remains uncovered. Notify only when per-bar coverage actually changes.
    if (mailbox_.post() && coverageChanged_) coverageChanged_();
}
void FlowFeed::withdraw() {
    auto& out = mailbox_.back();
    resetSnapshot(out, {});
    out.serial = ++serial_;
    out.scopeGeneration = scopeGeneration_;
    post();
}
void FlowFeed::receive(SentinelStreamClient::FlowBatchPtr batch) {
    // A hidden stage still keeps the batch: a local source holds no history of its own.
    if (!enabled_) return;
    selectSymbol();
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
    selectSymbol();
    const auto frame = ports_.frame ? ports_.frame() : MappingFrameContext{};
    if (!visible(frame)) return;
    if (!timer_.isActive()) timer_.start(kIntervalMs);
}
bool FlowFeed::visible(const MappingFrameContext& frame) {
    const auto& cam = frame.raster;
    const auto next = cam.valid && cam.dpr > 0 && frame.activeTimeframeMs >= 1000
        ? footprintLod(cam.colPxF / cam.dpr, cam.rowPxF / cam.dpr, lod_, {spine_}) : FootprintStage::Hidden;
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
bool FlowFeed::binRows(FlowSnapshot& out, const FlowSeriesBuffer::Series& series, const MappingFrameContext& frame,
                       FootprintStage stage, BandHistory previous) {
    const auto& cam = frame.raster;
    resetSnapshot(out, frame);
    const double width = cam.drawnEndMs - cam.drawnStartMs, height = cam.drawnMaxPrice - cam.drawnMinPrice;
    if (!validWindow(out, cam, width, height)) return false;
    const auto visible = visibleTime(frame);
    const auto native = cam.tickSupplied ? FootprintStep{} : visibleStep(series, frame, visible);
    out.nativePrice = native.price();
    if (previous.timeframeMs && (previous.timeframeMs != out.timeframeMs ||
        previous.tickSupplied != out.tickSupplied || previous.price != out.rowPrice())) previous.rows = 0;
    const auto plan = budget(cam, out, width, height, stage, previous.rows);
    out.bandRows = plan.band;
    out.fromMs = cam.drawnStartMs - plan.padMs; out.toMs = cam.drawnEndMs + plan.padMs;
    out.low = cam.drawnMinPrice - plan.padPrice; out.high = cam.drawnMaxPrice + plan.padPrice;
    // Reused on the GUI thread; fixed storage also bounds malformed/oversized bars.
    thread_local FlatRows rows;
    collect(out, series, rows, cam, native, visible);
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
        out.windowState == FlowSnapshot::WindowState::Unavailable ? "unavailable" : "loading";
    sLog_Probe("flow.timing", "footprint bin symbol=" << symbol_ << " tfMs=" << out.timeframeMs << " binMs=" << ms
               << " bars=" << out.barCount << " visibleBars=" << out.visibleBarCount << " cells=" << out.cellCount
               << " band=" << out.bandRows << " window=" << state
               << " sourceBars=" << (series ? series->bars.size() : 0));
}
void FlowFeed::publishRows() {
    if (!enabled_) return;
    timing_.start();
    selectSymbol();
    const auto frame = ports_.frame ? ports_.frame() : MappingFrameContext{};
    if (!visible(frame)) return;
    auto& out = mailbox_.back();
    out.serial = ++serial_;
    out.scopeGeneration = scopeGeneration_;
    const auto* series = buffer_.series(symbol_, frame.activeTimeframeMs);
    // Numbers off caps the stage at Cells, as the layer does, so bands stay at the Cells height.
    const auto stage = !numbers_ && lod_ == FootprintStage::Numbers ? FootprintStage::Cells : lod_;
    if (!series) resetSnapshot(out, frame);
    else if (binRows(out, *series, frame, stage, band_)) {
        band_ = {out.bandRows, out.timeframeMs, out.rowPrice(), out.tickSupplied};
        out.windowState = windowState(*series, frame);
    }
    if (!out.valid) band_ = {};
    reportTiming(out, series);
    report(out);
    post();
    if (ports_.update) ports_.update();
}
} // namespace chart
