#pragma once
#include "datasources/ProfileSnapshot.hpp"
#include "profile/ProfileTicks.hpp"
#include "render/ChartRaster.hpp"

namespace profile_scene {
namespace p = sentinel::profile;
inline constexpr int64_t Start = 1796083200000LL, Day = 24 * p::HourMs;
inline ProfileResult result(int64_t start = Start, bool partial = false, uint64_t revision = 1) {
    const auto grid = *p::productGrid("BTC-USD");
    std::vector<p::Slab> slabs;
    for (int period = 0; period < 96; ++period) {
        const auto t = start + period * p::DefaultPeriodLen;
        sentinel::flow::FlowBar bar;
        bar.startMs = t; bar.timeframeMs = p::MinuteMs;
        bar.nativeTick = 10; bar.priceScale = grid.priceScale; bar.baseScale = grid.baseScale;
        const int low = period % 9, high = 31 - period % 13;
        bar.lowRow = 10000 + low; bar.low = double(bar.lowRow) * 10; bar.high = (10000 + high) * 10.;
        bar.count = 2;
        for (int row = low; row <= high; ++row) {
            const int64_t v = row == 11 ? 500 : 1 + (row * 7 + period) % 20;
            bar.rows.push_back({uint16_t(row - low), v, v * 2, 1, 1});
            bar.sellVol += v; bar.buyVol += v * 2;
        }
        bar.baseVolume = bar.sellVol + bar.buyVol;
        std::vector<p::MinuteInput> minutes;
        for (int m = 0; m < 15; ++m)
            minutes.push_back({t + m * p::MinuteMs,
                partial && period == 95 ? p::MinuteState::Live : p::MinuteState::Complete, m == 0 ? &bar : nullptr});
        slabs.push_back(p::buildSlab({grid, t, p::DefaultPeriodLen}, minutes, revision));
    }
    std::vector<const p::Slab*> borrowed;
    for (const auto& slab : slabs) borrowed.push_back(&slab);
    auto profile = std::make_shared<const p::Profile>(p::fold(grid, {start, start + Day, p::DefaultPeriodLen}, borrowed));
    return {profile, p::statistics(*profile, p::Measure::Time), p::statistics(*profile, p::Measure::Volume)};
}
inline ProfileSnapshotPtr snapshot(bool partial = false) {
    auto snapshot = std::make_shared<ProfileSnapshot>(); snapshot->symbol = "BTC-USD";
    snapshot->profiles.push_back(result(Start, partial));
    return snapshot;
}
inline chart_raster::RasterCamera camera(double width = 640, double height = 240, double dpr = 1,
                                         int days = 1, double priceSpan = 400) {
    return chart_raster::continuousRaster({Start, Start + days * Day, 99960, 99960 + priceSpan,
        {}, double(p::DefaultPeriodLen), 10, width, height, dpr});
}
}
