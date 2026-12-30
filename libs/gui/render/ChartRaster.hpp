// Chart mapping: legacy rungs inside density, continuous time beyond its stored limit.
//
// The continuous camera is what GridViewState stores (exact, never rounded back from
// pixels). The raster camera is what the chart draws: an integer number of device
// pixels per heatmap row (P) and, inside density, per column (C). Subpixel columns and
// a fractional column at a span limit retain their exact scale. The zoom anchor stays
// within half a device pixel and a drag applies whole device pixels. Rows are whole
// pixels only when the stored price span is a
// whole-row view of the tick (wholeRowView); any other stored span (a tick change, a
// resize, an explicit window) rests free on the price axis: exactly the stored window,
// fractional rows drawn with coverage. computeRaster() is pure arithmetic (no allocation, any
// thread): the render thread runs it once per frame, the GUI thread evaluates it for
// the axis models, hit tests and the pan commit with the same inputs.
#pragma once
#include "heatmap/HeatmapResolution.hpp"

#include "TimeAxisMapping.hpp"

#include <QPointF>
#include <algorithm>
#include <cstdint>
#include <functional>
#include <optional>

namespace chart_raster {

// A step to the next integer happens only this far (device px) beyond the
// half-integer: 2 -> 3 at r > 2.6, 3 -> 2 at r < 2.4. Owner default, no setting.
inline constexpr double kStepBandPx = 0.1;
// Larger cells are clamped (a direct viewport may ask for any zoom; the zoom
// floors keep real views far below this).
inline constexpr int kMaxCellPx = 1 << 20;

struct RasterInputs {
    int64_t timeStart = 0, timeEnd = 0; // the committed (continuous) view
    double minPrice = 0, maxPrice = 0;
    QPointF dragLogicalPx;              // an active drag's offset (0 when not dragging)
    double tfMs = 0, tick = 0;          // tick 0: none drawn yet (rows of one device pixel)
    double itemWidthLogical = 0, itemHeightLogical = 0, dpr = 1;
    // The view point that stays put across an integer step: fraction of the width
    // from the left, of the height from the top.
    double anchorFracX = 0.5, anchorFracY = 0.5;
    double maxTimeSpanMs = 0; // optional tighter integration limit; always <= kMaxChartColumns intervals
    double densityLimitMs = 0; // preserve the legacy raster within this stored span; continuous beyond it
    const chart::WeekdayAxis* weekdays = nullptr; // what timeStart and timeEnd count (null: elapsed epoch ms)
};

// Last frame's rest camera (rowPx 0: none yet): its integers, and the price axis's
// class (free or whole rows) at its tick and scale, which a translation keeps.
struct RasterStep {
    int rowPx = 0, colPx = 0;
    bool freePrice = false;
    double tick = 0, storedRowPx = 0; // the stored span's px per row at that tick (not rounded)
    bool operator==(const RasterStep &) const = default;
};

// Times here are the camera's own ms: epoch ms, or weekday ms on a chart that skips weekends
// (`weekdays`). Zoom, pan and glide stay linear in them. Real times convert in the last three helpers.
struct RasterCamera {
    bool valid = false;
    int rowPx = 0, colPx = 0; // P and C: device pixels per row and per column
    double dpr = 1;
    int widthDev = 0, heightDev = 0;
    int64_t topRowIndex = 0;  // n: the top edge is n * tick / P
    int64_t leftColIndex = 0; // m: the left edge is m * tf / C
    double tfMs = 0, tick = 0;
    double maxTimeSpanMs = 0;
    // The drawn window (exactly what is on screen).
    double drawnStartMs = 0, drawnEndMs = 0, drawnMinPrice = 0, drawnMaxPrice = 0;
    // Continuous coordinates, drawn with coverage in linear light. free identifies
    // this representation, not motion: a resting camera may have fractional rows,
    // subpixel columns, or a fractional column at a span limit. ZoomGlideState tracks
    // transitions; step().freePrice classifies the price axis alone. When !free these
    // values equal P, C, n and m. Otherwise the integer fields describe the nearest
    // rest rungs (a glide's target), while these values describe the drawn picture.
    bool free = false;
    double rowPxF = 0, colPxF = 0, topF = 0, leftF = 0;
    // Item-relative device pixels.
    double xDev(double timeMs) const { return timeMs * colPxF / tfMs - leftF; }
    double yDev(double price) const { return topF - price * rowPxF / tick; }
    double timeAtXDev(double x) const { return (x + leftF) * tfMs / colPxF; }
    double priceAtYDev(double y) const { return (topF - y) * tick / rowPxF; }
    double pxPerMs() const { return colPxF / tfMs; }
    double pxPerPrice() const { return rowPxF / tick; }
    // heightDev * tick / stored price span: the rest class's scale (a translation keeps it).
    double storedRowPx = 0;
    // Without a supplied tick, tick is just the price of one device pixel.
    bool tickSupplied = true;
    const chart::WeekdayAxis* weekdays = nullptr;
    double epochToXDev(double epochMs) const { return xDev(chart::axisTime(weekdays, epochMs)); }
    double epochAtXDev(double x) const { return weekdays ? weekdays->fromAxis(timeAtXDev(x)) : timeAtXDev(x); }
    std::pair<double, double> drawnEpochWindow() const { return chart::realWindow(weekdays, drawnStartMs, drawnEndMs); }
    RasterStep step() const {
        return {rowPx, colPx, free && (rowPxF != rowPx || topF != topRowIndex), tick, storedRowPx};
    }
};

// Whole device pixels covered by a logical length (layout sizes are exact, so a
// product a hair under an integer still counts it).
int devicePixels(double logical, double dpr);
// A stored span drawn with whole rows may end this far (device px) from where the
// stored window ends: far below anything visible, far above the rounding of stored
// prices (a $0.025 span at $100,000 is exact to ~1e-9 of itself).
inline constexpr double kWholeRowTolerancePx = 1e-4;
// The coverage loop of heatmap_display.frag reads at most this many cells per axis for
// one pixel (test_ChartRaster ties the two): a pixel footprint of n rows touches up to
// ceil(n) + 1 cells, so the loop covers rows of at least 1/7 device px. A free rest is at
// most 1/1.43 as thick as the whole rows a rest camera would draw for the same stored
// view (stepPixels holds P = 2 down to r = 1.4), so a glide from it needs at most 1.43
// times the footprint of the same glide from whole rows: eight covers that margin.
inline constexpr int kCoverageCellsPerAxis = 8;
// A price axis rests free only with rows of at least one device pixel, as thin as the
// whole rows of a rest camera: a glide from it to a rung one preset away (ratio <= 2.5)
// then draws rows of at least 0.4 px, inside the coverage loop. Finer stored spans rest
// on whole rows of one pixel.
inline constexpr double kMinFreeRowPx = 1.0;
// True when heightDev * tick / priceSpan is a whole number P >= 1 of device pixels per
// row, within tolerancePx over the height: the stored span draws with whole rows.
bool wholeRowView(int heightDev, double tick, double priceSpan, double tolerancePx = kWholeRowTolerancePx);
// The rest rule. At the previous step's tick and scale (a translation: a pan, a drag
// commit, a follow-live step) the class is the previous step's. Otherwise the price axis
// rests free when its rows are at least kMinFreeRowPx and it is no whole-row view.
bool restsFree(int heightDev, double tick, double priceSpan, RasterStep previous);
// The integer step rule: keep `previous` while |r - previous| <= 0.5 + kStepBandPx,
// else round (at least 1, at most kMaxCellPx).
int stepPixels(double r, int previous);
// Columns are at most tf device px (at least one ms per device pixel; at most kMaxCellPx): every
// whole-pixel drag then has an exact whole-ms commit.
int maxColumnPixels(double tfMs);

RasterCamera computeRaster(const RasterInputs &in, RasterStep previous);
// The continuous camera of the stored view (no rounding): free, fractional pixels per
// row and column, the anchor exactly at its fraction; a drag still whole pixels. A
// pinch draws it while the fingers move.
RasterCamera continuousRaster(const RasterInputs &in);
// A zoom glide between two cameras of the same surface and timeframe: the scales
// (px per ms, px per price) interpolate geometrically and the anchor point (world time
// and price) moves linearly from where `from` draws it to where `to` draws it, at
// eased progress e. e >= 1 returns `to` exactly (the landing frame is the rest frame).
// A `from` on another surface (another device pixel ratio) is first put on `to`'s.
RasterCamera glideRaster(const RasterCamera &from, const RasterCamera &to, double anchorTimeMs, double anchorPrice,
                         double e);
// A drawn camera whose rows (device px at its tick) are thinner than minRowPx draws rows of
// minRowPx instead, `anchorPrice` kept where it was drawn (free form).
RasterCamera withMinRows(RasterCamera camera, double minRowPx, double anchorPrice);
// A camera moved by whole device pixels (dx right, dy down), its free form included.
RasterCamera shiftedRaster(RasterCamera camera, double dxDev, double dyDev);
// A camera expressed on another surface (device pixel ratio and device size): the
// logical picture stays, device coordinates scale with the ratio (free form).
RasterCamera onSurface(RasterCamera camera, double dpr, int widthDev, int heightDev);
// The camera a frame draws when the axes move independently: the time axis from
// timeCam and the price axis from priceCam where they are free (a glide or a gesture on
// that axis), the rest camera's whole pixels elsewhere; dimensions, tick and integers
// are the rest camera's (the price scale is kept in world terms at the frame's tick).
RasterCamera composeAxes(const RasterCamera &timeCam, bool timeFree, const RasterCamera &priceCam, bool priceFree,
                         const RasterCamera &rest);
// The same rest camera on one axis: whole pixels, edges and surface (and the tick for
// price).
bool sameTimeAxis(const RasterCamera &a, const RasterCamera &b);
bool samePriceAxis(const RasterCamera &a, const RasterCamera &b);
// The frame's TimeAxisMapping (every layer maps through it): the drawn window over
// the device-integer surface, cellW = C / dpr, cellH = P / dpr.
TimeAxisMapping toMapping(const RasterCamera &camera);

// The committed shifts for a drag that shows `dragLogicalPx`: the camera moved by
// whole device pixels (llround(drag * dpr)) at its P and C. The time shift is whole
// ms, chosen so the drawn columns after the commit are exactly the dragged ones;
// the price shift keeps the drawn rows. False when the camera is invalid or no
// whole-ms shift reproduces the dragged camera (never with maxColumnPixels).
bool panShift(const RasterInputs &committed, RasterStep previous, QPointF dragLogicalPx, int64_t &timeShiftMs,
              double &priceShift);

// ---------------------------------------------------------------- smooth zoom (A2)
// A wheel click moves to the next RUNG: a view with whole device pixels per column and
// per row (at the tick drawn there), reached by a short eased glide. kZoomStepRatio is
// the scale one click aims for; the rung is the whole-pixel size nearest that aim and
// always at least one pixel away from the current one (no dead click). Owner-tunable
// constant (no setting). Rationale: 1.25 is about a third of an octave, so a column of
// 16 px goes 16 -> 20 -> 25 -> 31 and 2 px rows 2 -> 3 -> 4 -> 5 -> 6 -> 8, a clear
// change per click that stays readable at small cells.
inline constexpr double kZoomStepRatio = 1.25;
// The glide to a rung: duration and easing (cubic ease-out: fast start, soft landing).
inline constexpr int kZoomGlideMs = 130;
double easeZoom(double t);
// The column rung `clicks` wheel clicks from `currentPx` (> 0 zooms in): per click, the
// whole px width nearest px * kZoomStepRatio^(+-1), at least one px away above 1 px.
// Below 1 px, steps use the ratio continuously. Both stay inside [minPx, maxPx];
// batched clicks walk the same rungs as single ones, stopping at a limit.
double columnRung(double currentPx, int clicks, double minPx, double maxPx);
// The column rung nearest a continuous width (a pinch's end); subpixel widths stay exact.
double nearestColumnRung(double colPxF, double minPx, double maxPx);
// Extend the unchanged ladder below its limit rung with ratio steps. On return,
// land exactly on that rung before taking the next whole-pixel step.
double extendedColumnRung(double currentPx, int clicks, double minPx, double maxPx, double cameraMinPx);
double nearestExtendedColumnRung(double colPxF, double minPx, double maxPx, double cameraMinPx);
// A price rung: the tick drawn there and whole device px per row (span = heightDev *
// tick / rowPx). tickAt(span) predicts the tick the chart draws a price span with
// (Auto's rule and state, or the Manual tick); a rung is only one where the predicted
// tick is the rung's tick, so it lands on whole rows. minSpan/maxSpan <= 0: no limit;
// a click obeys only the limit in its direction (a zoom-out from below the zoom-in
// floor still moves).
struct RowRung {
    double tick = 0;
    int rowPx = 0;
    bool operator==(const RowRung &) const = default;
};
using TickAt = std::function<double(double priceSpan)>;
RowRung rowRung(RowRung current, int clicks, int heightDev, double minSpan, double maxSpan, const TickAt &tickAt);
RowRung nearestRowRung(double pxPerPrice, int heightDev, double minSpan, double maxSpan, const TickAt &tickAt);

// Follow-live: the shift that brings the view end to `targetMs` (the live bucket one
// padding inside): 0 while the end is within one drawn pixel (tf / colPx ms) of it or
// past it; else whole buckets (multiples of tf), so the drawn phase never changes and a
// live step moves the picture by whole columns. colPx <= 0: the exact shift.
int64_t followShift(int64_t endMs, int64_t targetMs, int64_t tfMs, double colPx);

// Tightest whole-row fit containing both margin edges. The top is clamped to
// a containing pixel phase and rational edges are rounded outward. False leaves
// the inputs unchanged (invalid input or no containing P >= 1 at this tick).
// maxRowPx: rows are at most this many device px (the fit widens to H / maxRowPx rows).
bool fitPriceToRows(double &lo, double &hi, int heightDev, double tick, int maxRowPx = kMaxCellPx);

// The whole-row fit of [lo, hi] at a tick the frame draws over the fitted window:
// predict(units, low, high) is the tick the frame draws over [low, high] with `units`
// published as the fit's tick. From `units`, each candidate tick is fitted from its
// tightest whole rows outwards (a wider window only ever predicts the same or a coarser
// tick): the first window that predicts its own tick wins; a candidate predicted finer at
// its widest, or coarser, moves on to a coarser one. True with lo, hi and units set.
template <class Predict>
bool fitToPredictedTick(double &lo, double &hi, int heightDev, double priceScale, int64_t &units, int maxRowPx,
                        Predict predict) {
    const auto &ladder = heatmap::presetLadderUnits();
    auto next = [&](int64_t u) {
        const auto it = std::upper_bound(ladder.begin(), ladder.end(), u);
        return it == ladder.end() ? int64_t{0} : *it;
    };
    for (size_t step = 0; units > 0 && step < 4 * ladder.size(); ++step) {
        const double tick = heatmap::fromUnits(units, priceScale);
        int cap = maxRowPx;
        int64_t move = 0;
        for (int widen = 0; widen < 64 && !move; ++widen) {
            double low = lo, high = hi;
            if (!fitPriceToRows(low, high, heightDev, tick, cap)) { move = next(units); break; }
            const int64_t drawn = predict(units, low, high);
            if (drawn == units) {
                lo = low, hi = high;
                return true;
            }
            const int P = int(std::llround(double(heightDev) * tick / (high - low)));
            if (drawn > units) move = drawn;
            else if (P <= 1) move = next(units);
            else cap = P - 1;
        }
        units = move ? move : next(units);
    }
    return false;
}

} // namespace chart_raster
