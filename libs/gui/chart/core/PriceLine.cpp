#include "chart/core/PriceLine.hpp"
#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace chart::price_line {
namespace {
double parse(const char* text, double lo, double hi, double fallback) {
    if (!text || !*text) return fallback;
    char* end = nullptr;
    const double value = std::strtod(text, &end);
    if (end == text || *end != '\0' || !std::isfinite(value) || value < lo || value > hi) return fallback;
    return value;
}
bool mappable(const chart_raster::RasterCamera& camera, double price) {
    return camera.valid && camera.tick > 0 && camera.rowPxF > 0 && std::isfinite(price) && price > 0;
}
}

Style parseStyle(const char* dotPx, const char* gapPx, const char* alpha) {
    const Style d;
    return {parse(dotPx, 0.5, 16, d.dotPx), parse(gapPx, 1, 64, d.gapPx), parse(alpha, 0, 1, d.alpha)};
}

Style styleFromEnvironment() {
    return parseStyle(std::getenv("SENTINEL_PRICE_LINE_DOT_PX"), std::getenv("SENTINEL_PRICE_LINE_GAP_PX"),
                      std::getenv("SENTINEL_PRICE_LINE_ALPHA"));
}

Dots pattern(int widthDev, double dpr, const Style& style) {
    const double scale = std::isfinite(dpr) && dpr > 0 ? dpr : 1.0;
    Dots dots;
    dots.diameterDev = std::max(1, int(std::lround(style.dotPx * scale)));
    dots.stepDev = std::max(dots.diameterDev + 1, int(std::lround(style.gapPx * scale)));
    // Every dot lies wholly inside the plot: the last one ends at or before its right edge.
    dots.count = widthDev >= dots.diameterDev ? (widthDev - dots.diameterDev) / dots.stepDev + 1 : 0;
    return dots;
}

Dots layout(const chart_raster::RasterCamera& camera, double price, double plotBottomDev,
            const Style& style, bool snapY) {
    if (!mappable(camera, price)) return {};
    const double y = camera.yDev(price);
    if (!(y >= 0 && y < plotBottomDev)) return {}; // also NaN
    Dots dots = pattern(camera.widthDev, camera.dpr, style);
    const double d = dots.diameterDev;
    if (dots.count == 0 || plotBottomDev < d) return {};
    // A block of whole device rows centred on y (an odd diameter: the row y is in; even:
    // the nearest row boundary), kept inside the plot at its edges.
    const double top = snapY ? std::floor(y - d * 0.5 + 0.5) : y - d * 0.5;
    dots.centreYDev = std::clamp(top, 0.0, snapY ? std::floor(plotBottomDev) - d : plotBottomDev - d) + d * 0.5;
    return dots;
}

} // namespace chart::price_line
