#pragma once
#include "chart/core/FootprintGrouping.hpp"
#include "flow/FlowBar.hpp"

namespace chart {
// A bad source must not refine the grid used by the other visible bars.
// Keep both edges within the same exact row range as supplied-tick binning.
struct FlowNativeRows {
    static constexpr int64_t kMaxRow = 9'000'000'000'000'000;
    FootprintStep step;
    int64_t extent = 0;
    bool complete = false;
    bool fits(FootprintStep interval, int64_t priceScale) const {
        return !extent || footprintNativeBins(interval, step, priceScale);
    }

    // Unknown-side trades count towards base volume only. Neither side can
    // borrow volume from the other when establishing an exact grouping.
    static bool matches(const sentinel::flow::FlowBar& bar, int64_t bid, int64_t ask) {
        return bar.sellVol == bid && bar.buyVol == ask && bar.delta == ask - bid &&
            bar.baseVolume >= bid + ask && bar.quoteVolume >= 0 && bar.maxRowVol >= 0 &&
            (!bar.rows.empty() || !bar.baseVolume);
    }

    static FlowNativeRows read(const sentinel::flow::FlowBar& bar) {
        if (bar.baseScale <= 0 || bar.rows.size() > UINT16_MAX ||
            bar.lowRow < -kMaxRow || bar.lowRow >= kMaxRow) return {};
        const auto tick = FootprintStep::fromTick(bar.nativeTick, bar.priceScale);
        if (!tick.units) return {};
        if (bar.rows.empty()) return {tick, 0, matches(bar, 0, 0)};
        int last = -1;
        int64_t total = 0, bid = 0;
        for (const auto& row : bar.rows) {
            if (row.offset <= last || row.offset == UINT16_MAX || row.bidVol < 0 || row.askVol < 0 ||
                row.bidVol > INT64_MAX - total || row.askVol > INT64_MAX - total - row.bidVol) return {};
            total += row.bidVol + row.askVol;
            bid += row.bidVol;
            last = row.offset;
        }
        // The tick fits by construction. Occupied prices must fit on the source scale too.
        const auto tickUnits = tick.units * (bar.priceScale / tick.scale);
        const auto high = bar.lowRow + last;
        if (std::max(-bar.lowRow, high) > INT64_MAX / tickUnits) return {};
        return {tick, std::max(-bar.lowRow, high + 1), matches(bar, bid, total - bid)};
    }

    void include(FlowNativeRows next) {
        if (!next.extent) return; // A withdrawn bar keeps its column but contributes no prices.
        const auto common = step.common(next.step);
        const auto held = step.units ? step.multipleOf(common) : 1;
        const auto added = next.step.multipleOf(common);
        if (!held || !added || extent > kMaxRow / held || next.extent > kMaxRow / added) return;
        extent = std::max(extent * held, next.extent * added);
        step = common;
    }
};
} // namespace chart
