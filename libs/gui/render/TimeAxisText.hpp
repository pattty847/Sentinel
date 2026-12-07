#pragma once
#include "ChartTextRenderer.hpp"
#include <mutex>
#include <vector>

// GUI publishes ticks; the time-axis pane reads this plain state during sync.
struct TimeAxisText {
    struct Tick { double position; QString label; };
    std::mutex mutex;
    std::vector<Tick> ticks;
    float scale = 1;
    std::vector<ChartGlyphInstance> glyphs;
    void submit(ChartTextRenderer&, const ChartTextAtlas&, const QRectF& bounds);
};
