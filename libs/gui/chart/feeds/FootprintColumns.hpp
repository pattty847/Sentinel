#pragma once
#include "chart/feeds/FlowFeed.hpp"
#include "chart/feeds/FlowNativeRows.hpp"
#include <algorithm>
#include <cmath>
#include <limits>

namespace chart::footprint {
inline bool grid(double native, double drawn) {
    if (!(native > 0) || !std::isfinite(native) || !(drawn > 0)) return false;
    const double ratio = std::max(native, drawn) / std::min(native, drawn);
    return std::isfinite(ratio) && ratio < 1e9 && std::abs(ratio - std::round(ratio)) < 1e-6;
}
// One native bar has 16-bit row offsets, independent of the multi-bar snapshot budget.
using RowOffset = decltype(sentinel::flow::Row::offset);
static_assert(std::numeric_limits<RowOffset>::digits == 16);
using FlatRows = std::array<FlowCell, std::numeric_limits<RowOffset>::max() + 1>;
enum class Added { Yes, Outside, Invalid, Oversized, Full, Incompatible };
struct VisibleTime { double start, end; };
inline VisibleTime visibleTime(const MappingFrameContext& frame) {
    // During a drag the stored window can be entirely outside the native rows being drawn.
    const bool nativeDrag = !frame.raster.tickSupplied && frame.viewportDragging;
    if (!nativeDrag && frame.viewportValid && frame.viewportTimeEnd > frame.viewportTimeStart)
        return {double(frame.viewportTimeStart), double(frame.viewportTimeEnd)};
    return {frame.raster.drawnStartMs, frame.raster.drawnEndMs};
}
struct ColumnWindow {
    VisibleTime visible, selected;
    bool required(int64_t start, int64_t tf) const {
        return double(start) < selected.end && double(start) + tf > selected.start;
    }
};
inline bool barTouches(const sentinel::flow::FlowBar& bar, VisibleTime visible) {
    return double(bar.startMs) < visible.end && double(bar.startMs) + bar.timeframeMs > visible.start;
}
inline int prepareNativeRows(FlatRows& rows, const sentinel::flow::FlowBar& bar, FootprintStep step, FlowNativeRows native) {
    if (bar.rows.size() > UINT16_MAX) return -2;
    if (bar.rows.empty()) return native.step.units && !bar.sellVol && !bar.buyVol && !bar.delta ? 0 : -1;
    const auto multiple = native.step.multipleOf(step);
    // A finer bar in the margin may still fit exactly into the visible grid.
    const auto divisor = multiple ? 1 : step.multipleOf(native.step);
    const auto span = std::max<int64_t>(1, multiple);
    if (!divisor || native.extent > FlowNativeRows::kMaxRow / span) return -1;
    int count = 0;
    for (const auto& row : bar.rows) {
        const auto index = bar.lowRow + row.offset;
        const auto start = divisor == 1 ? index * span : footprintRowIndex(index, divisor);
        rows[size_t(count++)] = {start, span, row.bidVol, row.askVol};
    }
    return count;
}
inline int prepareRows(FlatRows& rows, const sentinel::flow::FlowBar& bar, double tick) {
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
inline void bandRows(FlatRows& rows, int count, int64_t factor) {
    if (count == 0 || factor <= 1) return;
    const int64_t span = rows[0].span, band = span * ((factor + span - 1) / span);
    if (band <= span) return;
    for (int i = 0; i < count; ++i) rows[size_t(i)] = {footprintBandStart(rows[size_t(i)].row, band), band,
                                                        rows[size_t(i)].bidVol, rows[size_t(i)].askVol};
}
inline int mergeRows(FlatRows& rows, int count) {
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
inline bool inPrice(const FlowCell& row, double tick, double low, double high) {
    return (double(row.row) + row.span) * tick > low && double(row.row) * tick < high;
}
// Peaks and extents belong to the complete grouped column. Clip only the
// retained cells and the window normaliser, never the histogram denominator.
inline Added append(FlowSnapshot& out, const sentinel::flow::FlowBar& bar, const FlatRows& rows, int count,
                    bool visibleBar, bool required) {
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
    for (int i = 0; i < count; ++i) {
        const auto& cell = rows[size_t(i)];
        if (!inPrice(cell, out.rowPrice(), out.low, out.high)) continue;
        out.cells[size_t(out.cellCount++)] = cell;
        if (!inPrice(cell, out.rowPrice(), out.windowLow, out.windowHigh)) continue;
        if (required && (cell.bidVol || cell.askVol)) out.visibleCells = true;
        if (visibleBar)
            out.maxRowVolume = std::max(out.maxRowVolume, double(cell.bidVol + cell.askVol) / bar.baseScale);
    }
    return Added::Yes;
}
inline void includeStep(FlowSnapshot& out, FlowNativeRows source, int64_t scale, const FlatRows& rows, int count) {
    if (!source.complete) out.grouping.include({});
    else if (count) out.grouping.include(footprintBandStep(out.rowPrice(), rows[0].span, source.step, scale));
}
inline Added rowError(const FlowSnapshot& out, const sentinel::flow::FlowBar& bar, FlowNativeRows source) {
    if (!source.complete || out.grouping.fixed || !out.tickSupplied || grid(bar.nativeTick, out.tick))
        return Added::Invalid;
    // A withdrawal has no interval to conflict with the visible price grid.
    return source.extent ? Added::Incompatible : Added::Outside;
}
inline Added addBar(FlowSnapshot& out, const sentinel::flow::FlowBar& bar, FlatRows& rows,
                    FootprintStep gridStep, bool visible, bool required) {
    const bool fixed = out.grouping.fixed;
    const auto source = (fixed || required || !out.tickSupplied) ? FlowNativeRows::read(bar) : FlowNativeRows{};
    if (fixed && !source.complete) return Added::Invalid;
    if (fixed && !source.fits(gridStep, bar.priceScale)) return Added::Incompatible;
    int count = out.tickSupplied && !fixed ? prepareRows(rows, bar, out.tick) :
        prepareNativeRows(rows, bar, gridStep, source);
    if (count == -2) return Added::Oversized;
    if (count < 0) return rowError(out, bar, source);
    bandRows(rows, count, out.bandRows);
    count = mergeRows(rows, count);
    if (count < 0) return Added::Invalid;
    if (!fixed && required) includeStep(out, source, bar.priceScale, rows, count);
    return append(out, bar, rows, count, visible, required);
}
inline void recordFailure(FlowSnapshot& out, Added result, bool required) {
    if (required && result != Added::Outside) {
        if (result == Added::Full) out.grouping.issue = FootprintRowIssue::Capacity;
        else if (result == Added::Incompatible) out.grouping.issue = FootprintRowIssue::Incompatible;
        else out.grouping.issue = FootprintRowIssue::Invalid;
    }
    if (out.grouping.fixed) return; // excess padding is optional, a paused window is never truncated
    if (result == Added::Oversized || result == Added::Full) ++out.truncatedBars;
    else ++out.skippedBars;
}
using FlowEntry = decltype(FlowSeriesBuffer::Series::bars)::value_type;
inline Added visit(FlowSnapshot& out, const FlowEntry& entry, FlatRows& rows,
            FootprintStep grid, ColumnWindow window, bool drawn) {
    const auto& bar = entry.second.bar;
    const bool sameTimeframe = bar.timeframeMs == out.timeframeMs;
    const bool required = drawn && window.required(entry.first, out.timeframeMs);
    const bool visible = barTouches(bar, window.visible);
    if (visible) ++out.visibleBarCount;
    else if (sameTimeframe && !out.tickSupplied && !grid.units) return Added::Outside;
    if (required && bar.startMs != entry.first) out.grouping.issue = FootprintRowIssue::Invalid;
    const auto result = sameTimeframe ? addBar(out, bar, rows, grid, visible, required) : Added::Invalid;
    if (result != Added::Yes) recordFailure(out, result, required);
    return result;
}
inline int64_t barKey(double ms) { return int64_t(std::clamp(ms, -9e15, 9e15)); }
inline auto drawnBars(const FlowSeriesBuffer::Series& series, VisibleTime time, double tf) {
    const auto first = barKey(std::floor(time.start - tf)), end = barKey(std::ceil(time.end));
    const auto hi = series.bars.lower_bound(end);
    return std::pair{first < end && time.start < time.end ? series.bars.upper_bound(first) : hi, hi};
}
// Only on menu open and commit. The camera tick is a display choice and can
// be coarser than the prices actually available in the cached trade bars.
struct ManualGrid {
    FootprintStep minimum;
    int64_t maxScale = 0;
    bool accepts(FootprintStep step) const {
        return step.multipleOf(minimum) && step.multipleOf({1, maxScale});
    }
};
inline ManualGrid manualGrid(const FlowSeriesBuffer::Series& series, const MappingFrameContext& frame) {
    const auto& cam = frame.raster;
    const auto visible = frame.viewportDragging ? VisibleTime{cam.drawnStartMs, cam.drawnEndMs} : visibleTime(frame);
    auto [it, end] = drawnBars(series, visible, double(frame.activeTimeframeMs));
    ManualGrid grid;
    for (; it != end; ++it) {
        const auto& bar = it->second.bar;
        if (it->first != bar.startMs || bar.timeframeMs != frame.activeTimeframeMs) return {};
        const auto native = FlowNativeRows::read(bar);
        if (!native.complete) return {};
        if (!native.extent) continue;
        grid.minimum = grid.minimum.units ? grid.minimum.commonMultiple(native.step) : native.step;
        if (!grid.minimum.units) return {};
        grid.maxScale = std::max<int64_t>(bar.priceScale, grid.maxScale);
    }
    return grid;
}

inline std::vector<FootprintStep> manualSteps(ManualGrid grid, FootprintStep current) {
    std::vector<FootprintStep> steps;
    if (!grid.minimum.units) return steps;
    for (const auto multiple : {1, 2, 4, 5, 10, 20, 25, 50, 100, 200, 500, 1000}) {
        if (grid.minimum.units > INT64_MAX / multiple) break;
        const auto step = footprintStep(grid.minimum.units * multiple, grid.minimum.scale);
        if (grid.accepts(step)) steps.push_back(step);
    }
    if (grid.accepts(current) && std::find(steps.begin(), steps.end(), current) == steps.end())
        steps.insert(std::lower_bound(steps.begin(), steps.end(), current, [](auto a, auto b) {
            return a.price() < b.price();
        }), current);
    return steps;
}
inline FootprintStep visibleStep(const FlowSeriesBuffer::Series& series, const MappingFrameContext& frame, VisibleTime visible) {
    FlowNativeRows grid;
    auto [it, end] = drawnBars(series, {frame.raster.drawnStartMs, frame.raster.drawnEndMs}, double(frame.activeTimeframeMs));
    for (; it != end; ++it) {
        const auto& bar = it->second.bar;
        if (bar.timeframeMs == frame.activeTimeframeMs && barTouches(bar, visible))
            grid.include(FlowNativeRows::read(bar));
    }
    return grid.step;
}
// Visible bars newest first, so a full snapshot trims the far past and never the live
// edge; then overscan outward from the nearer view edge. No candidate allocation.
inline void collect(FlowSnapshot& out, const FlowSeriesBuffer::Series& series, FlatRows& rows,
             const chart_raster::RasterCamera& cam, FootprintStep native, ColumnWindow columns) {
    const double tf = double(out.timeframeMs);
    VisibleTime window{cam.drawnStartMs, cam.drawnEndMs};
    if (out.grouping.fixed)
        window = {std::max(window.start, columns.selected.start), std::min(window.end, columns.selected.end)};
    const auto [lo, hi] = drawnBars(series, window, tf);
    for (auto it = hi; it != lo;) {
        if (visit(out, *--it, rows, native, columns, true) == Added::Full || out.grouping.paused()) return;
    }
    auto left = lo, right = hi;
    for (;;) {
        const bool leftOk = left != series.bars.begin() && double(std::prev(left)->first) + tf > out.fromMs;
        const bool rightOk = right != series.bars.end() && double(right->first) < out.toMs;
        if (!leftOk && !rightOk) return;
        const bool takeLeft = leftOk && (!rightOk ||
            cam.drawnStartMs - tf - double(std::prev(left)->first) <= double(right->first) - cam.drawnEndMs);
        const auto& entry = takeLeft ? *--left : *right++;
        if (visit(out, entry, rows, native, columns, false) == Added::Full) return;
    }
}
inline void collectWindow(FlowSnapshot& out, const FlowSeriesBuffer::Series& series,
                          const chart_raster::RasterCamera& cam, FootprintStep native, ColumnWindow window) {
    // Reused on the GUI thread; fixed storage also bounds malformed/oversized bars.
    thread_local FlatRows rows;
    collect(out, series, rows, cam, native, window);
    const bool padded = out.low < out.windowLow || out.high > out.windowHigh;
    if (out.grouping.fixed && out.grouping.issue == FootprintRowIssue::Capacity && padded) {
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
}
} // namespace chart::footprint
