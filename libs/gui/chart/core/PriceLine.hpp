#pragma once
// The live price line's geometry, Qt-free: the device row the last trade price lands on
// under the frame's camera, and the round-dot pattern across the price plot. The dots are
// fixed to the plot (a time pan moves nothing); the row follows the camera like the candles.
#include "render/ChartRaster.hpp"

namespace chart::price_line {

struct Style {
    double dotPx = 2;   // dot diameter, logical px
    double gapPx = 4;   // dot centre spacing, logical px
    double alpha = 0.9; // 0..1
    bool operator==(const Style&) const = default;
};
// The A/B knobs SENTINEL_PRICE_LINE_DOT_PX, SENTINEL_PRICE_LINE_GAP_PX and
// SENTINEL_PRICE_LINE_ALPHA. A missing, malformed, non-finite or out-of-range value keeps
// its default (dot 0.5..16 px, gap 1..64 px, alpha 0..1).
Style parseStyle(const char* dotPx, const char* gapPx, const char* alpha);
Style styleFromEnvironment(); // read once, at layer construction

// Item-relative device pixels. Dot i covers [i * stepDev, i * stepDev + diameterDev).
struct Dots {
    int count = 0;       // 0: nothing to draw
    int diameterDev = 0; // whole device px, at least 1
    int stepDev = 0;     // centre spacing, whole device px, at least diameter + 1
    double centreYDev = 0;
    double centreXDev(int i) const { return double(i) * stepDev + diameterDev * 0.5; }
    bool operator==(const Dots&) const = default;
};

// The pattern across a plot widthDev device px wide (the row is not set).
Dots pattern(int widthDev, double dpr, const Style& style);
// The dots for `price` (the last trade; <= 0 or non-finite: none yet) over the price plot
// [0, plotBottomDev) device px. A price whose row is outside the plot draws nothing.
// snapY (the camera's price axis at rest): the dot row covers whole device pixels, a
// diameter-wide block centred on the price's row; a gliding axis keeps the continuous
// row, as the candles do.
Dots layout(const chart_raster::RasterCamera& camera, double price, double plotBottomDev,
            const Style& style, bool snapY);

} // namespace chart::price_line
