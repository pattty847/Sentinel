#pragma once
#include "datasources/ProfileSnapshot.hpp"
#include "profile/ProfileTicks.hpp"
#include "render/ChartRaster.hpp"

namespace profile_scene {
namespace p = sentinel::profile;
inline constexpr int64_t Start = 1796083200000LL, Day = 24 * p::HourMs;
enum class Coverage { Complete, Building, Hole, Empty };
inline ProfileResult result(int64_t start = Start, Coverage coverage = Coverage::Complete, uint64_t revision = 1, bool seal = false,
                            int64_t end = 0) {
    if (end <= start) end = start + Day;
    const auto grid = *p::productGrid("BTC-USD");
    std::vector<p::Slab> slabs;
    int64_t lastDataMinuteEndMs = 0;
    for (int period = 0; period < int((end - start) / p::DefaultPeriodLen); ++period) {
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
        auto state = p::MinuteState::Complete;
        if (coverage == Coverage::Hole && period == 12) state = p::MinuteState::Partial;
        if (coverage == Coverage::Building) {
            if (period == 12) state = p::MinuteState::Partial; // holes may coexist with live data
            if (period >= 47) state = p::MinuteState::Live;
        }
        if (coverage == Coverage::Empty) state = p::MinuteState::Live;
        if (seal) state = p::MinuteState::Complete;
        const bool recorded = coverage != Coverage::Empty && (coverage != Coverage::Building || period < 48);
        if (recorded) lastDataMinuteEndMs = t + p::MinuteMs;
        for (int m = 0; m < 15; ++m)
            minutes.push_back({t + m * p::MinuteMs, state, m == 0 && recorded ? &bar : nullptr});
        slabs.push_back(p::buildSlab({grid, t, p::DefaultPeriodLen}, minutes, revision));
    }
    std::vector<const p::Slab*> borrowed;
    for (const auto& slab : slabs) borrowed.push_back(&slab);
    auto profile = std::make_shared<const p::Profile>(p::fold(grid, {start, end, p::DefaultPeriodLen}, borrowed));
    return {profile, p::statistics(*profile, p::Measure::Time), p::statistics(*profile, p::Measure::Volume),
            lastDataMinuteEndMs, profilePeriods(borrowed)};
}
inline ProfileSnapshotPtr snapshot(bool partial = false, bool seal = false) {
    auto snapshot = std::make_shared<ProfileSnapshot>(); snapshot->symbol = "BTC-USD";
    if (partial) {
        snapshot->profiles.push_back(result(Start - Day, Coverage::Hole, 1, seal));
        snapshot->profiles.push_back(result(Start, Coverage::Building, 1, seal));
        snapshot->profiles.push_back(result(Start + Day, Coverage::Empty, 1, seal));
    } else snapshot->profiles.push_back(result());
    return snapshot;
}
// The fixture day split into its trading sessions (winter: Asia from 22:00 UTC the day before,
// London from 08:00, New York from 14:30 to 22:00), titled as the controller titles them.
inline ProfileSnapshotPtr sessionsSnapshot() {
    auto snapshot = std::make_shared<ProfileSnapshot>(); snapshot->symbol = "BTC-USD";
    const int64_t bounds[]{Start - 2 * p::HourMs, Start + 8 * p::HourMs, Start + 14 * p::HourMs + 30 * p::MinuteMs,
                           Start + 22 * p::HourMs};
    const char* names[]{"Asia", "London", "New York"};
    for (int i = 0; i < 3; ++i) {
        snapshot->profiles.push_back(result(bounds[i], Coverage::Complete, 1, false, bounds[i + 1]));
        snapshot->profiles.back().title = names[i];
    }
    return snapshot;
}
inline chart_raster::RasterCamera camera(double width = 640, double height = 240, double dpr = 1,
                                         int days = 1, double priceSpan = 400) {
    return chart_raster::continuousRaster({Start, Start + days * Day, 99960, 99960 + priceSpan,
        {}, double(p::DefaultPeriodLen), 10, width, height, dpr});
}
}
