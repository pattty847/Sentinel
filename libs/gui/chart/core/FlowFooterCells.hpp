#pragma once
// Exact flow-footer cells: which published bucket owns a pixel, what is known about it, and
// what a pane may draw at a given zoom. Qt-free, allocation-free, no view state of its own.
// It reads the arrays CvdSnapshot already publishes and changes none of them.
//
// - A cell is one published bucket [start, start + dataTf). Below a 1 s chart the feed holds
//   1 s buckets, so one cell spans several candles: its total belongs to the interval and is
//   never divided among them (FooterHit::candlesPerCell > 1).
// - Painter and pointer use one edge function (FooterAxis::x), so a hit cannot disagree with
//   a drawn edge. Cells are half-open: the shared edge belongs to the later cell.
// - Below one device pixel per cell a pixel shows one real cell, the one under the pixel's
//   centre. Painter and pointer both take it from footerPixelCell, so every pointer position
//   in a pixel names the cell that coloured it. The cell also says what it stands for.
// - NoData is not zero. Quiet is a zero that the feed proved.
// - The visitors call `take`: a parameter named emit would vanish, Qt defines that word as empty.
#include "chart/core/CvdSeries.hpp"
#include "chart/core/FlowFooter.hpp"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string_view>

namespace chart {
enum class FooterMode : uint8_t { Adaptive, ExactCells }; // Adaptive uses thinned text columns
enum class FooterDensity : uint8_t { Text, Color, Sampled };
enum class FooterCellState : uint8_t {
    NoData,     // not in the snapshot: a gap, not loaded, or quiet that the feed does not publish
    BeforeView, // Visible reset only: the bucket starts left of the view, so the feed leaves it out
    Quiet,      // sub-minute buckets: history proved that nothing traded
    Bar
};
inline constexpr const char* kFooterRowNames[] = {"DELTA", "CUM", "VOL"};
inline constexpr int kFooterRows = 3;

// Borrowed views of CvdSnapshot::series.points / totals, valid while the snapshot is current.
struct FooterData {
    const CvdPoint* points = nullptr;
    const FlowFooterTotals* totals = nullptr;
    int count = 0;
    int64_t timeframeMs = 0; // the snapshot's, never the camera's
    CvdReset reset = CvdReset::Day;
};
// The pane's time axis: RasterCamera fields and the surface's logical x range.
struct FooterAxis {
    double colPxF = 0, tfMs = 0, leftF = 0, dpr = 0, drawnStartMs = 0;
    double left = 0, right = 0;
    bool valid() const {
        return colPxF > 0 && tfMs > 0 && dpr > 0 && right > left &&
            std::isfinite(colPxF + tfMs + leftF + dpr + drawnStartMs + left + right);
    }
    double x(double timeMs) const { return left + (timeMs * colPxF / tfMs - leftF) / dpr; }
    double timeAt(double px) const { return ((px - left) * dpr + leftF) * tfMs / colPxF; }
    // Device pixels of the surface, counted from its left edge. centre is the sampling point.
    double pixelEdge(double pixel) const { return left + pixel / dpr; }
    double pixelCentre(double pixel) const { return left + (pixel + .5) / dpr; }
    double cellDevicePx(int64_t timeframeMs) const { return colPxF * double(timeframeMs) / tfMs; }
    // FlowFooterLayer's operand order: the stride's ceil() must not flip at an exact fit.
    double cellLogicalPx(int64_t timeframeMs) const { return colPxF / dpr * double(timeframeMs) / tfMs; }
};
struct FooterCell {
    int64_t startMs = 0, endMs = 0;
    FooterCellState state = FooterCellState::NoData;
    double delta = 0, cumulative = 0, volume = 0; // meaningful for Bar and Quiet only
    int64_t resetMs = 0, cumulativeFromMs = 0;
    // The whole buckets this cell is shown for: itself, or in Sampled density every bucket its
    // device pixel touches. The values above are always the one bucket [startMs, endMs).
    int64_t shownFromMs = 0, shownToMs = 0;
    int64_t shownCells = 1;
    bool pixelSample = false; // Millisecond rounding can hide a fractional overlap.
    bool sampled() const { return pixelSample; }
    bool known() const { return state == FooterCellState::Bar || state == FooterCellState::Quiet; }
    // The feed's loaded history starts after the reset: CUM is a partial sum.
    bool cumulativePartial() const { return known() && cumulativeFromMs > resetMs; }
    double value(int row) const { return row == 0 ? delta : row == 1 ? cumulative : volume; }
};
struct FooterSpan {
    double x0 = 0, x1 = 0; // logical px, clipped to [gutterRight, right]
    double centre = 0;     // unclipped cell centre, the text anchor
    bool text = false;
    FooterCell cell;
};
struct FooterView {
    FooterAxis axis;
    double top = 0;
    double gutterRight = 0; // fixed row names occupy [axis.left, gutterRight)
};
struct FooterHit {
    bool inside = false, gutter = false;
    int row = -1; // -1 in the pane's bottom padding
    FooterCell cell;
    int64_t candleStartMs = 0;
    int candlesPerCell = 1; // > 1: one total shared by that many candles; 0: not a whole number
    int cellsPerPixel = 1;  // > 1: the device pixel under the pointer holds several cells (cell.shownCells)
};

namespace footer_cells {
inline int64_t floorDiv(int64_t a, int64_t b) { return a / b - (a % b < 0 ? 1 : 0); }

// The grid bucket drawn at px. The inverse mapping can round across an edge, so the result
// is settled against the edges the painter uses.
inline std::optional<int64_t> indexAt(const FooterAxis& axis, int64_t timeframeMs, double px) {
    if (!axis.valid() || timeframeMs <= 0 || !std::isfinite(px)) return std::nullopt;
    const double index = std::floor(axis.timeAt(px) / double(timeframeMs));
    constexpr double kLimitMs = 9.0e15; // integer milliseconds stay exact in a double
    if (!(std::abs(index) * double(timeframeMs) < kLimitMs)) return std::nullopt;
    auto i = int64_t(index);
    for (int n = 0; n < 4 && px < axis.x(double(i * timeframeMs)); ++n) --i;
    for (int n = 0; n < 4 && px >= axis.x(double((i + 1) * timeframeMs)); ++n) ++i;
    return i;
}
// The device pixel holding px, settled the same way against the edges the painter uses.
inline double pixelAt(const FooterAxis& axis, double px) {
    double p = std::floor((px - axis.left) * axis.dpr);
    for (int n = 0; n < 4 && px < axis.pixelEdge(p); ++n) --p;
    for (int n = 0; n < 4 && px >= axis.pixelEdge(p + 1); ++n) ++p;
    return p;
}
inline char* trimDecimals(char* begin, char* end) {
    if (std::find(begin, end, '.') == end) return end;
    while (end[-1] == '0') --end;
    return end[-1] == '.' ? end - 1 : end;
}
} // namespace footer_cells

inline FooterCell footerCell(const FooterData& data, const FooterAxis& axis, int64_t index) {
    FooterCell out;
    out.startMs = index * data.timeframeMs;
    out.endMs = out.startMs + data.timeframeMs;
    out.shownFromMs = out.startMs;
    out.shownToMs = out.endMs;
    const auto* end = data.points + data.count;
    const auto* point = std::lower_bound(data.points, end, out.startMs,
                                         [](const CvdPoint& p, int64_t t) { return p.timeMs < t; });
    if (point == end || point->timeMs != out.startMs) {
        if (data.reset == CvdReset::Visible && double(out.startMs) < axis.drawnStartMs)
            out.state = FooterCellState::BeforeView;
        return out;
    }
    const auto& totals = data.totals[point - data.points];
    // CvdFeed publishes a point without totals only for a proven quiet bucket below one minute.
    if (!totals.valid && data.timeframeMs >= 60000) return out;
    out.state = totals.valid ? FooterCellState::Bar : FooterCellState::Quiet;
    out.cumulative = point->value;
    out.resetMs = point->resetMs;
    out.cumulativeFromMs = point->loadedFromMs;
    if (totals.valid) { out.delta = totals.delta; out.volume = totals.volume; }
    return out;
}

// Below one device pixel per cell. Painter and pointer branch on this one test.
inline bool footerSampled(const FooterAxis& axis, int64_t timeframeMs) { return !(axis.cellDevicePx(timeframeMs) >= 1); }

// The one cell a device pixel shows in Sampled density, with the whole buckets the pixel
// touches. Pixel edges are taken to the millisecond, the unit of bucket edges, so rounding
// noise never counts a neighbour. Clipping does not enter: a cut pixel keeps its cell.
inline std::optional<FooterCell> footerPixelCell(const FooterData& data, const FooterAxis& axis, double pixel) {
    const auto index = footer_cells::indexAt(axis, data.timeframeMs, axis.pixelCentre(pixel));
    const double from = axis.timeAt(axis.pixelEdge(pixel)), to = axis.timeAt(axis.pixelEdge(pixel + 1));
    if (!index || !(std::abs(from) < 9.0e15 && std::abs(to) < 9.0e15)) return std::nullopt;
    auto cell = footerCell(data, axis, *index);
    const auto first = footer_cells::floorDiv(std::llround(from), data.timeframeMs);
    const auto last = footer_cells::floorDiv(std::llround(to) - 1, data.timeframeMs);
    cell.shownFromMs = first * data.timeframeMs;
    cell.shownToMs = (last + 1) * data.timeframeMs;
    cell.pixelSample = true;
    cell.shownCells = last - first + 1;
    return cell;
}

// Text when every cell holds the formatter's widest label, else colour only. No label
// thinning: a stride would leave cells that look empty.
inline FooterDensity footerDensity(const FooterAxis& axis, int64_t timeframeMs, double labelWidth) {
    if (footerSampled(axis, timeframeMs)) return FooterDensity::Sampled;
    return FlowFooterLayout::stride(axis.cellLogicalPx(timeframeMs), labelWidth + 4) == 1 ? FooterDensity::Text
                                                                                         : FooterDensity::Color;
}

// Every cell of the view, left to right, unknown ones included. At one device pixel per cell
// or wider, each cell once. Narrower, one device pixel at a time with footerPixelCell:
// nothing is summed or averaged. Pixels cut by the gutter or the right edge are clipped, not
// dropped, so spans tile the view in every density. At most one span per pixel plus two.
template<class Take>
int visitFooterCells(const FooterData& data, const FooterView& view, double labelWidth, Take take) {
    const auto& axis = view.axis;
    const double from = std::max(axis.left, view.gutterRight);
    if (!axis.valid() || data.timeframeMs <= 0 || !(from < axis.right)) return 0;
    const auto density = footerDensity(axis, data.timeframeMs, labelWidth);
    int emitted = 0;
    if (density == FooterDensity::Sampled) {
        for (double p = footer_cells::pixelAt(axis, from); axis.pixelEdge(p) < axis.right; ++p) {
            const auto cell = footerPixelCell(data, axis, p);
            if (!cell) continue;
            take(FooterSpan{std::max(from, axis.pixelEdge(p)), std::min(axis.right, axis.pixelEdge(p + 1)),
                            axis.pixelCentre(p), false, *cell});
            ++emitted;
        }
        return emitted;
    }
    const auto first = footer_cells::indexAt(axis, data.timeframeMs, from);
    if (!first) return 0;
    for (auto i = *first;; ++i) {
        const double x0 = axis.x(double(i * data.timeframeMs)), x1 = axis.x(double((i + 1) * data.timeframeMs));
        if (x0 >= axis.right) break;
        const double centre = axis.x(double(i * data.timeframeMs) + double(data.timeframeMs) * .5);
        const bool fits = centre - labelWidth * .5 - 2 >= from && centre + labelWidth * .5 + 2 <= axis.right;
        take(FooterSpan{std::max(x0, from), std::min(x1, axis.right), centre, density == FooterDensity::Text && fits,
                        footerCell(data, axis, i)});
        ++emitted;
    }
    return emitted;
}

// Adaptive selects bars with totals by a stride on absolute bar indices, whole labels only.
template<class Take>
int visitAdaptiveColumns(const FooterData& data, const FooterView& view, double labelWidth, Take take) {
    constexpr int kColumns = 1024;
    const auto& axis = view.axis;
    if (!axis.valid() || data.timeframeMs <= 0) return 0;
    const auto stride = FlowFooterLayout::stride(axis.cellLogicalPx(data.timeframeMs), labelWidth + 4);
    int emitted = 0;
    for (int i = 0; i < data.count && emitted < kColumns; ++i) {
        const auto time = data.points[i].timeMs;
        if (!data.totals[i].valid || !FlowFooterLayout::selected(time, data.timeframeMs, stride)) continue;
        const double x = axis.x(double(time) + double(data.timeframeMs) * .5);
        const double x0 = x - labelWidth * .5 - 2, x1 = x + labelWidth * .5 + 2;
        if (x0 < view.gutterRight || x1 > axis.right) continue;
        take(FooterSpan{x0, x1, x, true, footerCell(data, axis, footer_cells::floorDiv(time, data.timeframeMs))});
        ++emitted;
    }
    return emitted;
}

inline bool footerContains(const FooterView& view, double x, double y) {
    return view.axis.valid() && x >= view.axis.left && x < view.axis.right &&
           y >= view.top && y < view.top + FlowFooterLayout::height;
}

// The cell under a pointer in the pane. At one device pixel per cell or wider it is the cell
// at the pointer's own time, as in crosshair::place. In Sampled density it is the cell that
// coloured the pointer's pixel: the axis time can then lie outside [startMs, endMs), and the
// rounded [shownFromMs, shownToMs) can omit fractional edge overlaps. Adaptive draws no sampled pixels, so
// there the pointer's own time decides at every zoom.
inline FooterHit footerHit(const FooterData& data, const FooterView& view, double px, double py,
                           FooterMode mode = FooterMode::ExactCells) {
    FooterHit out;
    const auto& axis = view.axis;
    const double y = py - view.top;
    if (!footerContains(view, px, py)) return out;
    out.inside = true;
    // Text sits FlowFooterLayout::padding below each band's top, so bands start at the pane top.
    const int row = int(std::floor(y / FlowFooterLayout::rowHeight));
    if (row < kFooterRows) out.row = row;
    if (px < view.gutterRight) { out.gutter = true; return out; }
    const auto candleTf = int64_t(std::llround(axis.tfMs));
    const bool sampled = mode == FooterMode::ExactCells && data.timeframeMs > 0 && footerSampled(axis, data.timeframeMs);
    const double pixel = sampled ? footer_cells::pixelAt(axis, px) : 0;
    const double at = sampled ? axis.pixelCentre(pixel) : px; // cell and candle share one point
    const auto candle = footer_cells::indexAt(axis, candleTf, at);
    std::optional<FooterCell> cell;
    if (sampled) cell = footerPixelCell(data, axis, pixel);
    else if (const auto index = footer_cells::indexAt(axis, data.timeframeMs, at)) cell = footerCell(data, axis, *index);
    if (!cell || !candle) { out.inside = false; return out; }
    out.cell = *cell;
    out.candleStartMs = *candle * candleTf;
    out.candlesPerCell = data.timeframeMs % candleTf ? 0 : int(data.timeframeMs / candleTf);
    const double device = axis.cellDevicePx(data.timeframeMs);
    out.cellsPerPixel = sampled ? int(std::min<int64_t>(1000000, cell->shownCells))
        : device >= 1           ? 1
                                : int(std::min(1e6, std::ceil(1 / device)));
    return out;
}

// Hover text: up to eight decimals without trailing zeros, instead of the cells' three
// significant digits. `digits` is what the double can still vouch for: 15 for a bar's
// totals (integer / baseScale), 12 for CUM, which is a long floating-point sum. A nonzero
// total never reads as 0; a CUM below the last decimal is rounding residue and does.
inline int footerExactNumber(double value, char (&out)[40], bool signedValue, int digits = 15) {
    out[0] = '\0';
    if (!std::isfinite(value)) return 0;
    const double magnitude = std::abs(value);
    const int whole = magnitude < 1 ? 1 : int(std::floor(std::log10(magnitude))) + 1;
    char body[40];
    if (magnitude >= 1e15) { // beyond exact integers: the cells' own form (">999T")
        char text[24];
        const int length = footerNumber(value, text, signedValue);
        std::copy_n(text, length + 1, out);
        return length;
    }
    auto [end, error] = std::to_chars(body, body + sizeof body, magnitude, std::chars_format::fixed,
                                      std::clamp(digits - whole, 0, 8));
    if (error != std::errc{}) return 0;
    end = footer_cells::trimDecimals(body, end);
    char* pen = out;
    const bool zero = end - body == 1 && body[0] == '0';
    const bool below = zero && value != 0 && digits >= 15;
    if (below) end = std::copy_n("<0.00000001", 11, body);
    if ((!zero || below) && (value < 0 || signedValue)) *pen++ = value < 0 ? '-' : '+';
    pen = std::copy(body, end, pen);
    *pen = '\0';
    return int(pen - out);
}

// One row of the readout. States never share a text: "0, no trades" is proven, "no data" is not.
inline int footerCellText(const FooterCell& cell, int row, char (&out)[40]) {
    const auto put = [&](std::string_view text, int at) {
        *std::copy(text.begin(), text.end(), out + at) = '\0';
        return at + int(text.size());
    };
    if (cell.state == FooterCellState::BeforeView) return put("starts before view", 0);
    if (!cell.known() || row < 0 || row >= kFooterRows) return put("no data", 0);
    const int length = footerExactNumber(cell.value(row), out, row < 2, row == 1 ? 12 : 15);
    return cell.state == FooterCellState::Quiet && row != 1 ? put(", no trades", length) : length;
}

// The disclosure beside a sampled readout: "sample, 1 of 11 buckets". Empty for an exact cell.
// The bucket is [startMs, endMs); the buckets are [shownFromMs, shownToMs).
inline int footerSampleText(const FooterCell& cell, char (&out)[40]) {
    out[0] = '\0';
    if (!cell.sampled()) return 0;
    if (cell.shownCells == 1) {
        std::copy_n("sample", 7, out);
        return 6;
    }
    char* pen = std::copy_n("sample, 1 of ", 13, out);
    pen = std::to_chars(pen, out + 32, cell.shownCells).ptr; // at most 16 digits
    pen = std::copy_n(" buckets", 8, pen);
    *pen = '\0';
    return int(pen - out);
}
} // namespace chart
