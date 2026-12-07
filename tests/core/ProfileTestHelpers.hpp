#pragma once
#include "profile/Profile.hpp"
#include <algorithm>
#include <numeric>

namespace profile_test {
using namespace sentinel::profile;
inline constexpr int64_t Base = 100'000'000;
inline Grid grid(int64_t tick = 100) { return {"BTC-USD", tick, 100, Base}; }
struct PrintRow { int64_t row, buy = 0, sell = 0; };
inline sentinel::flow::FlowBar bar(int64_t start, const std::vector<PrintRow>& rows,
                                  int64_t unknown = 0, double tick = 1) {
    sentinel::flow::FlowBar out;
    out.startMs = start;
    out.timeframeMs = MinuteMs;
    out.nativeTick = tick;
    out.priceScale = 100;
    out.baseScale = out.quoteScale = Base;
    out.baseVolume = unknown;
    if (rows.empty()) return out;
    out.lowRow = rows.front().row;
    out.open = out.low = rows.front().row * tick;
    out.close = out.high = rows.back().row * tick;
    for (const auto& row : rows) {
        out.rows.push_back({static_cast<uint16_t>(row.row - out.lowRow), row.sell, row.buy, 0, 0});
        out.buyVol += row.buy;
        out.sellVol += row.sell;
        out.baseVolume += row.buy + row.sell;
        ++out.count;
    }
    out.delta = out.buyVol - out.sellVol;
    return out;
}
inline std::vector<MinuteInput> minutes(int64_t start, int64_t duration = DefaultPeriodLen,
                                        MinuteState state = MinuteState::Complete) {
    std::vector<MinuteInput> out;
    for (int64_t offset = 0; offset < duration; offset += MinuteMs)
        out.push_back({start + offset, state, nullptr});
    return out;
}
inline Slab slab(int64_t start, const std::vector<PrintRow>& rows, int64_t duration = DefaultPeriodLen,
                 int64_t unknown = 0, uint64_t revision = 0, MinuteState state = MinuteState::Complete) {
    const auto source = bar(start, rows, unknown);
    auto input = minutes(start, duration, state);
    if (!rows.empty()) input.front().bar = &source;
    return buildSlab({grid(), start, duration}, input, revision);
}
// Test fixtures own contiguous values; production caches pass borrowed pointers directly.
inline Profile foldValues(const Grid& grid, const ProfileSpec& spec, std::span<const Slab> slabs) {
    std::vector<const Slab*> pointers;
    for (const auto& slab : slabs) pointers.push_back(&slab);
    return sentinel::profile::fold(grid, spec, pointers);
}
inline Profile weighted(const std::vector<int>& weights) {
    std::vector<Slab> slabs;
    for (size_t i = 0; i < weights.size(); ++i)
        for (int n = 0; n < weights[i]; ++n)
            slabs.push_back(slab(static_cast<int64_t>(slabs.size()) * DefaultPeriodLen,
                                 {{100 + static_cast<int64_t>(i), 1, 0}}));
    return foldValues(grid(), {0, static_cast<int64_t>(slabs.size()) * DefaultPeriodLen}, slabs);
}
} // namespace profile_test
