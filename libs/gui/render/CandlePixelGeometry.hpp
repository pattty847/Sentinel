#pragma once
// Screen-space candle strokes. Vertices lie on device-pixel boundaries; the
// centre of an odd-width stroke lies on a device-pixel centre.
#include <algorithm>
#include <cmath>
#include <vector>
#include <QSGGeometry>
#include "ChartRaster.hpp"
#include "chart/core/FootprintLod.hpp"

namespace candle_pixels {
inline constexpr double kCandleBodyFraction = 0.85;
inline constexpr double kCandleMaxBodyLogicalPx = 71.0;
struct Span { float lo, hi; };
// A partially visible edge bar belongs to the edge pixel. Interior bars are assigned
// once by their centre; grouping never drops a bar or paints neighbouring pixels twice.
inline int columnPixel(double startMs, const TimeAxisMapping& mapping, double dpr) {
    const double centre = mapping.timeToScreenX(startMs + mapping.appendMs * 0.5) * dpr;
    const int first = int(std::floor(mapping.drawRect.left() * dpr));
    const int last = std::max(first, int(std::ceil(mapping.drawRect.right() * dpr)) - 1);
    return std::clamp(int(std::floor(centre)), first, last);
}
// Input is chronological and already clipped/validated. Reuse the output allocation
// across frames; OHLC and volume include every input bar, including covered quiet bars.
template<class Bar>
void aggregateColumns(const std::vector<Bar>& bars, const TimeAxisMapping& mapping, double dpr,
                      std::vector<Bar>& output) {
    output.clear();
    output.reserve(std::min(bars.size(), size_t(std::max(1.0, std::ceil(mapping.drawRect.width() * dpr)))));
    int previous = 0;
    for (const auto& bar : bars) {
        const int column = columnPixel(double(bar.timeStartMs), mapping, dpr);
        if (output.empty() || column != previous) {
            output.push_back(bar);
            previous = column;
        } else {
            auto& merged = output.back();
            merged.high = std::max(merged.high, bar.high);
            merged.low = std::min(merged.low, bar.low);
            merged.close = bar.close;
            merged.timeEndMs = bar.timeEndMs;
            merged.volume += bar.volume;
        }
    }
}
// The profile owns the rest of the cell. Leave one logical pixel on each
// side of the spine, with integer device edges when the camera is at rest.
inline Span footprintSpine(double columnLeft, double dpr, bool snap) {
    const double left = columnLeft + 1, right = columnLeft + chart::kFootprintCandleSpace - 1;
    if (!snap || !(dpr > 0)) return {float(left), float(right)};
    return {float(std::round(left * dpr) / dpr), float(std::round(right * dpr) / dpr)};
}
inline double snappedBodyWidth(double columns, double scale, double fraction, double maxBodyLogicalPx) {
    const double gap = columns >= 3 ? 1.0 : 0.0;
    const double fractionWidth = std::max(double(std::lround(fraction * columns)), std::min(columns, 2.0));
    return std::max(1.0, std::min({columns - 2.0 * gap, fractionWidth,
                                   double(std::lround(maxBodyLogicalPx * scale))}));
}
inline int capacityFor(int current, int required) {
    int capacity = std::max(6, current);
    while (capacity < required) capacity *= 2;
    return capacity;
}
inline void setGeometryCount(QSGGeometry& geometry, int& capacity, int count) {
    if (count > capacity) {
        capacity = capacityFor(capacity, count);
        geometry.allocate(capacity);
    }
    geometry.setVertexCount(count);
}
inline unsigned char bodyAlpha(double opacity) {
    return static_cast<unsigned char>(std::lround(std::clamp(opacity, 0.0, 1.0) * 255.0));
}
inline Span stroke(double centreLogical, int widthDevicePx, double dpr) {
    const double scale = std::isfinite(dpr) && dpr > 0 ? dpr : 1.0;
    const int width = std::clamp(widthDevicePx, 1, 3);
    const double left = std::floor(centreLogical * scale - width * 0.5 + 0.5);
    return {float(left / scale), float((left + width) / scale)};
}
inline Span wick(Span body, int widthDevicePx, double dpr, bool snap) {
    const double middle = (double(body.lo) + body.hi) / 2;
    if (snap) return stroke(middle, widthDevicePx, dpr);
    const double half = widthDevicePx * .5 / dpr;
    return {float(middle - half), float(middle + half)};
}
// The one device column a guide on the wick is drawn in: the one that holds the wick's centre.
// A snapped wick covers whole pixels, so its left edge rounds back to its integer. An even one
// is centred on a pixel edge and takes the column right of it, where a one-pixel wick on that
// edge is drawn. On a continuous camera, moving or at rest, the centre is a real fraction and is
// never rounded up: just left of a pixel, or of the plot, it stays there.
inline int wickColumn(Span body, int widthDevicePx, double dpr, bool snap) {
    const auto span = wick(body, widthDevicePx, dpr, snap);
    if (snap) return int(std::lround(double(span.lo) * dpr)) + std::clamp(widthDevicePx, 1, 3) / 2;
    return int(std::floor((double(span.lo) + span.hi) / 2 * dpr));
}
inline Span doji(double yLogical, double dpr) {
    const double scale = std::isfinite(dpr) && dpr > 0 ? dpr : 1.0;
    const double top = std::floor(yLogical * scale);
    return {float(top / scale), float((top + 1.0) / scale)};
}
// A2 composes time and price independently. A free camera can still have one
// exact rest axis (or both while holding its end), so classify each axis from
// its continuous form and the corresponding whole-pixel origin/scale.
struct AxisSnap {
    bool x = true, y = true;
    bool operator==(const AxisSnap&) const = default;
};
inline AxisSnap axisSnap(const chart_raster::RasterCamera& camera) {
    return {camera.colPxF == camera.colPx && camera.leftF == camera.leftColIndex,
            camera.rowPxF == camera.rowPx && camera.topF == camera.topRowIndex};
}
struct Body { Span x, y; };
// Logical coordinates from the frame mapping. Snap only an axis that matches
// its whole-pixel camera; the moving axis keeps continuous edges.
inline Body body(double columnLeft, double columnRight, double openY, double closeY,
                 double dpr, bool snapX = true, bool snapY = true,
                 double fraction = kCandleBodyFraction, double maxBodyLogicalPx = kCandleMaxBodyLogicalPx) {
    const double scale = std::isfinite(dpr) && dpr > 0 ? dpr : 1.0;
    fraction = std::isfinite(fraction) ? std::clamp(fraction, 0.3, 1.0) : kCandleBodyFraction;
    maxBodyLogicalPx = std::isfinite(maxBodyLogicalPx) ? std::clamp(maxBodyLogicalPx, 5.0, 120.0) : kCandleMaxBodyLogicalPx;
    double left = columnLeft * scale, right = columnRight * scale;
    double top = std::min(openY, closeY) * scale;
    double bottom = std::max(openY, closeY) * scale;
    if (!snapX) {
        const double columns = right - left;
        // Fade the gap between C2 (no gap) and C3 (one pixel per side)
        // while the moving axis retains continuous edges.
        const double gapF = std::clamp(columns - 2.0, 0.0, 1.0);
        const double fractionWidth = std::max(fraction * columns, std::min(columns, 2.0));
        const double width = std::max(1.0, std::min({columns - 2.0 * gapF, fractionWidth,
                                                     maxBodyLogicalPx * scale}));
        const double mid = (left + right) * 0.5;
        left = mid - width * 0.5;
        right = mid + width * 0.5;
    } else {
        left = std::round(left);
        right = std::round(right);
        const double columns = std::max(1.0, right - left);
        const double width = snappedBodyWidth(columns, scale, fraction, maxBodyLogicalPx);
        // Opposite column/body parity has two equally close whole-pixel
        // positions. Choose the left one while keeping the requested width.
        left += std::floor((columns - width) * 0.5);
        right = left + width;
    }
    if (!snapY) {
        const double minHeight = openY == closeY ? 1.0 : std::max(1.0, 1.5 * scale);
        if (bottom - top < minHeight) {
            const double midY = (top + bottom) * 0.5;
            top = midY - minHeight * 0.5;
            bottom = midY + minHeight * 0.5;
        }
    } else if (openY == closeY) {
        const auto span = doji(openY, scale);
        top = span.lo * scale;
        bottom = span.hi * scale;
    } else {
        // Mapping arithmetic can put an exact bin edge a few ulps either
        // side of its integer. Preserve that edge before floor/ceil.
        const auto exactEdge = [](double v) {
            return std::abs(v - std::round(v)) < 1e-7 ? std::round(v) : v;
        };
        top = std::floor(exactEdge(top));
        bottom = std::ceil(exactEdge(bottom));
        const double minHeight = std::max(1L, std::lround(1.5 * scale));
        if (bottom - top < minHeight) {
            top = std::floor((top + bottom - minHeight) * 0.5);
            bottom = top + minHeight;
        }
    }
    return {{float(left / scale), float(right / scale)},
            {float(top / scale), float(bottom / scale)}};
}
} // namespace candle_pixels
