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
    uint64_t revision = 0;
    template<class Ticks> void publish(const Ticks& next, float nextScale) {
        std::lock_guard lock(mutex);
        bool same = scale == nextScale && ticks.size() == next.size();
        for (size_t i = 0; same && i < ticks.size(); ++i)
            same = ticks[i].position == next[i].position && ticks[i].label == next[i].label;
        if (same) return;
        ticks.clear();
        for (const auto& tick : next) ticks.push_back({tick.position, tick.label});
        scale = nextScale;
        ++revision;
    }
    // The price axis column's measured width (AxisTextService), logical px: the crosshair's
    // price badge stays inside it. Under `mutex`; no revision (the time pane ignores it).
    int priceColumnPx = 0;
    void setPriceColumn(int px) { std::lock_guard lock(mutex); priceColumnPx = px; }
    std::vector<ChartGlyphInstance> glyphs;
    // `covered` is a badge drawn over this row (empty: none). A label whose measured text reaches
    // it is left out whole, so no cut-off digits show at the badge's edges.
    void submit(ChartTextRenderer&, const ChartTextAtlas&, const QRectF& bounds, const QRectF& covered = {});
};
