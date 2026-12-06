// Slice T: heatmap tick policy (interaction spec rules 1, 2 and 4).
// Auto hysteresis never twitches, presets respect commonTick(), Manual presets and
// per-(symbol, timeframe) memory, and the one column / one row per pixel clamps.
#include "heatmap/HeatmapResolution.hpp"
#include <gtest/gtest.h>
#include <cmath>
#include <random>
#include <vector>

namespace {
using namespace heatmap;
constexpr double kScale = 100; // BTC-USD: price units are cents
constexpr int64_t kDollar = 100;

// Price units per physical pixel so that one row of `units` is `rowPx` tall.
double uppFor(int64_t units, double rowPx) { return double(units) / rowPx; }

TEST(HeatmapTickPolicy, LadderIsOneTwoTwoPointFiveFiveInWholeUnits) {
    const auto &ladder = presetLadderUnits();
    const std::vector<int64_t> head{1, 2, 5, 10, 20, 25, 50, 100, 200, 250, 500, 1000, 2000, 2500, 5000};
    ASSERT_GE(ladder.size(), head.size());
    for (size_t i = 0; i < head.size(); ++i) EXPECT_EQ(ladder[i], head[i]) << i;
    EXPECT_TRUE(std::is_sorted(ladder.begin(), ladder.end()));
    EXPECT_TRUE(isPresetUnits(250));   // $2.50
    EXPECT_FALSE(isPresetUnits(300));  // $3 is not a preset
    EXPECT_FALSE(isPresetUnits(750));  // $7.50 either
    EXPECT_EQ(toUnits(2.5, kScale), 250);
    EXPECT_EQ(toUnits(-1, kScale), 0);
    EXPECT_EQ(toUnits(NAN, kScale), 0);
    EXPECT_DOUBLE_EQ(fromUnits(2500, kScale), 25.0);
}

TEST(HeatmapTickPolicy, PresetsAreMultiplesOfTheCommonTick) {
    EXPECT_EQ(presetAtLeast(150, kDollar), 200);
    EXPECT_EQ(presetAtLeast(201, kDollar), 500) << "$2.50 is not a multiple of $1";
    EXPECT_EQ(presetAtLeast(1, 10 * kDollar), 1000) << "$10 history offers $10 at the finest";
    EXPECT_EQ(presetAtLeast(2001, 10 * kDollar), 5000) << "$25 is not a multiple of $10";
    EXPECT_EQ(presetAtLeast(2001, 5 * kDollar), 2500) << "$25 is a multiple of $5";
    EXPECT_EQ(presetAtLeast(1, 0), 0);
    EXPECT_EQ(presetAtLeast(1, 3), 0) << "no ladder tick is a multiple of 3 units";
    // Auto output over a wide zoom sweep is always a preset built by the common tick.
    for (const int64_t common : {kDollar, 5 * kDollar, 10 * kDollar, int64_t(1)})
        for (double upp = 0.01; upp < 1e6; upp *= 1.07) {
            const int64_t t = autoTickUnits(0, common, upp, {2, 0.25});
            ASSERT_GT(t, 0);
            EXPECT_TRUE(isPresetUnits(t));
            EXPECT_TRUE(buildsOn(t, common)) << t << " on " << common;
            EXPECT_GE(double(t) / upp, 2.0 - 1e-9) << "fresh Auto rows are at least minRowPx";
        }
}

TEST(HeatmapTickPolicy, ZeroHysteresisIsTheIdealTick) {
    for (double span = 50; span < 200'000; span *= 1.13) {
        const double heightPx = 880;
        const double ideal = idealTick(80'000, 80'000 + span, heightPx, 2, 1, kScale);
        const double upp = span * kScale / heightPx;
        for (const int64_t current : {int64_t(0), kDollar, 10 * kDollar, 500 * kDollar})
            EXPECT_EQ(autoTickUnits(current, kDollar, upp, {2, 0}), toUnits(ideal, kScale)) << span;
    }
}

TEST(HeatmapTickPolicy, HysteresisThresholdsAreExact) {
    const AutoTickParams p{2, 0.25};
    // Coarser only below 2 * 0.75 = 1.5 px, then to the plain target.
    EXPECT_EQ(autoTickUnits(kDollar, kDollar, uppFor(kDollar, 1.51), p), kDollar);
    EXPECT_EQ(autoTickUnits(kDollar, kDollar, uppFor(kDollar, 1.49), p), 2 * kDollar);
    // Finer only when the finer preset reaches 2 * 1.25 = 2.5 px.
    EXPECT_EQ(autoTickUnits(2 * kDollar, kDollar, uppFor(kDollar, 2.49), p), 2 * kDollar);
    EXPECT_EQ(autoTickUnits(2 * kDollar, kDollar, uppFor(kDollar, 2.51), p), kDollar);
    // A big zoom-in jump goes straight to the finest preset that qualifies.
    EXPECT_EQ(autoTickUnits(1000 * kDollar, kDollar, uppFor(kDollar, 3), p), kDollar);
    // h is clamped to [0, 0.9]: h = 5 behaves as 0.9, not as "never coarsen".
    EXPECT_EQ(autoTickUnits(kDollar, kDollar, uppFor(kDollar, 0.19), {2, 5}), 20 * kDollar);
}

TEST(HeatmapTickPolicy, AutoIsAFixedPointAndSkipsTicksTheViewCannotBuild) {
    std::mt19937_64 rng(7);
    std::uniform_real_distribution<double> logUpp(-2, 6);
    std::uniform_int_distribution<size_t> pick(0, 30);
    for (const double h : {0.0, 0.15, 0.25, 0.4})
        for (int i = 0; i < 20'000; ++i) {
            const double upp = std::pow(10.0, logUpp(rng));
            const int64_t current = presetLadderUnits()[pick(rng)];
            const int64_t next = autoTickUnits(current, kDollar, upp, {2, h});
            ASSERT_GT(next, 0);
            EXPECT_EQ(autoTickUnits(next, kDollar, upp, {2, h}), next) << "h=" << h << " upp=" << upp;
        }
    // $1 current tick after panning into $10-grid history: replaced at once.
    const double upp = uppFor(kDollar, 40); // $1 rows 40 px
    EXPECT_EQ(autoTickUnits(kDollar, 10 * kDollar, upp, {2, 0.25}), 10 * kDollar);
    EXPECT_EQ(autoTickUnits(250, kDollar, uppFor(kDollar, 1.8), {2, 0.25}), 2 * kDollar)
        << "$2.50 on a $1 grid is not buildable: evaluate fresh";
}

// Zoom through many thresholds with small wheel steps, then jitter one step
// around every point where the tick changed. With h > 0 a jitter smaller than
// the band never flips the tick; with h = 0 it flips every time (the twitch
// the hysteresis exists to remove).
struct Sweep { int inChanges = 0, outChanges = 0, jitterFlips = 0; bool monotonic = true; };
Sweep sweep(double h, double step) {
    const AutoTickParams p{2, h};
    Sweep s;
    int64_t tick = 0;
    std::vector<double> changePoints;
    // $1 rows from 0.001 px ($2500 ticks) to 100 px, then back out past the start
    // (the hysteresis delays the last coarser steps by up to (1 + h) / (1 - h)).
    double upp = uppFor(kDollar, 0.001);
    tick = autoTickUnits(0, kDollar, upp, p);
    for (; upp > uppFor(kDollar, 100); upp /= step) { // zoom in: rows grow
        const int64_t next = autoTickUnits(tick, kDollar, upp, p);
        if (next != tick) { ++s.inChanges; s.monotonic &= next < tick; changePoints.push_back(upp); tick = next; }
    }
    for (; upp < uppFor(kDollar, 0.0003); upp *= step) { // zoom out
        const int64_t next = autoTickUnits(tick, kDollar, upp, p);
        if (next != tick) { ++s.outChanges; s.monotonic &= next > tick; tick = next; }
    }
    for (const double point : changePoints) {
        int64_t t = autoTickUnits(0, kDollar, point, p);
        for (int i = 0; i < 10; ++i)
            for (const double u : {point * step, point, point / step, point}) {
                const int64_t next = autoTickUnits(t, kDollar, u, p);
                s.jitterFlips += next != t;
                t = next;
            }
    }
    return s;
}

TEST(HeatmapTickPolicy, HysteresisNeverTwitchesUnderSmallZoomJitter) {
    const double step = 1.02; // 2 % per wheel/trackpad step
    for (const double h : {0.15, 0.25, 0.4}) {
        const Sweep s = sweep(h, step);
        EXPECT_TRUE(s.monotonic) << "h=" << h;
        EXPECT_GE(s.inChanges, 10) << "sweep crosses many thresholds";
        EXPECT_GE(s.outChanges, 10) << "h=" << h;
        EXPECT_EQ(s.jitterFlips, 0) << "h=" << h;
    }
    const Sweep none = sweep(0, step);
    EXPECT_TRUE(none.monotonic);
    EXPECT_GT(none.jitterFlips, 0) << "without hysteresis a jitter at a threshold flips the tick";
}

TEST(HeatmapTickPolicy, ManualOffersPresetsForAnyPartOfTheLoadedData) {
    // Deep history: older $10 grid, recent $5 grid. $5 and $25 build only on the
    // recent part; they are still offered (the older part draws the veil).
    const auto deep = manualPresetUnits({5 * kDollar, 10 * kDollar}, 1000 * kDollar);
    const std::vector<int64_t> want{500, 1000, 2000, 2500, 5000, 10'000, 20'000, 25'000, 50'000, 100'000};
    EXPECT_EQ(deep, want);
    // Near on $1 plus a $10 part: $1 is offered although the $10 part cannot build it.
    const auto mixed = manualPresetUnits({kDollar, 10 * kDollar}, 10 * kDollar);
    EXPECT_EQ(mixed, (std::vector<int64_t>{100, 200, 500, 1000}));
    EXPECT_FALSE(buildsOn(kDollar, 10 * kDollar)) << "$1 over $10 history is the veil case";
    EXPECT_TRUE(manualPresetUnits({}, 1000).empty());
}

TEST(HeatmapTickPolicy, ManualTickIsRememberedPerSymbolAndTimeframe) {
    ManualTickMemory memory;
    const int64_t minute = kMinuteMs, hour = kHourMs;
    EXPECT_FALSE(memory.get("BTC-USD", minute));
    EXPECT_TRUE(memory.set("BTC-USD", minute, kDollar));
    EXPECT_TRUE(memory.set("BTC-USD", hour, 25 * kDollar));
    EXPECT_TRUE(memory.set("ETH-USD", minute, 10));
    EXPECT_FALSE(memory.set("BTC-USD", 5 * minute, 3 * kDollar)) << "$3 is not a preset";
    EXPECT_FALSE(memory.set("", minute, kDollar));
    EXPECT_EQ(memory.get("BTC-USD", minute), kDollar);
    EXPECT_EQ(memory.get("BTC-USD", hour), 25 * kDollar);
    EXPECT_EQ(memory.get("ETH-USD", minute), 10);
    EXPECT_FALSE(memory.get("BTC-USD", 5 * minute));
    EXPECT_TRUE(memory.set("BTC-USD", minute, 10 * kDollar));
    EXPECT_EQ(memory.get("BTC-USD", minute), 10 * kDollar);
    EXPECT_EQ(memory.get("BTC-USD", hour), 25 * kDollar) << "other timeframes keep their tick";
    memory.erase("BTC-USD", hour);
    EXPECT_FALSE(memory.get("BTC-USD", hour));
    EXPECT_EQ(memory.entries().size(), 2u);
}

// Owner 2026-11-10: at least 2 logical px per column (logical sizes in). Price spans have
// no tick-derived limit (PriceCameraLimits).
TEST(HeatmapTickPolicy, TwoLogicalPixelColumnClampAndClampSpan) {
    EXPECT_DOUBLE_EQ(maxTimeSpanMs(1500, kMinuteMs), 750.0 * kMinuteMs);
    EXPECT_DOUBLE_EQ(maxTimeSpanMs(1500, kHourMs), 750.0 * kHourMs);
    EXPECT_DOUBLE_EQ(maxTimeSpanMs(1501, kMinuteMs), 750.0 * kMinuteMs) << "whole columns";
    EXPECT_EQ(maxTimeSpanMs(0, kMinuteMs), 0);
    EXPECT_DOUBLE_EQ(maxTimeSpanMs(1, kMinuteMs), 1.0 * kMinuteMs) << "at least one column";
    double lo = 0, hi = 3000;
    clampSpan(lo, hi, 1000);
    EXPECT_DOUBLE_EQ(lo, 1000);
    EXPECT_DOUBLE_EQ(hi, 2000);
    clampSpan(lo, hi, 5000); // already inside
    EXPECT_DOUBLE_EQ(hi - lo, 1000);
    clampSpan(lo, hi, 0);    // no limit
    EXPECT_DOUBLE_EQ(hi - lo, 1000);
}
// The one-device-pixel floor (flooredTickUnitsIf). A requested tick with rows of at
// least 1 px is drawn as it is; finer rows draw the finest coarser preset that builds
// with rows of at least 1 px, from the whole ladder; a coarser drawn tick returns to a
// finer one only at rows of 1 + h; re-evaluating is a fixed point.
TEST(HeatmapTickPolicy, TheFloorDrawsRowsOfAtLeastOnePixel) {
    const auto any = [](int64_t) { return true; };
    EXPECT_EQ(flooredTickUnitsIf(kDollar, 0, uppFor(kDollar, 1.0), any, 0.25), kDollar) << "exactly one pixel";
    EXPECT_EQ(flooredTickUnitsIf(kDollar, 0, uppFor(kDollar, 3.0), any, 0.25), kDollar);
    EXPECT_EQ(flooredTickUnitsIf(kDollar, 0, uppFor(kDollar, 0.9), any, 0.25), 2 * kDollar) << "$2 rows of 1.8 px";
    EXPECT_EQ(flooredTickUnitsIf(kDollar, 0, uppFor(kDollar, 0.45), any, 0.25), 250) << "$2.50 rows of 1.125 px";
    EXPECT_EQ(flooredTickUnitsIf(kDollar, 0, uppFor(kDollar, 0.3), any, 0.25), 5 * kDollar);
    // Far past the menu's cap (1000 x the finest): the whole ladder, 1e12 units.
    const int64_t huge = flooredTickUnitsIf(1, 0, 3e11, any, 0.25);
    EXPECT_GE(double(huge) / 3e11, 1.0);
    EXPECT_LT(double(huge) / 3e11, 2.5 + 1e-9);
    // Buildability: only multiples of $2.50 build.
    const auto grid = [](int64_t p) { return p % 250 == 0; };
    EXPECT_EQ(flooredTickUnitsIf(kDollar, 0, uppFor(kDollar, 0.9), grid, 0.25), 250);
    // Not a preset: unchanged.
    EXPECT_EQ(flooredTickUnitsIf(300, 0, 1000, any, 0.25), 300);
}

TEST(HeatmapTickPolicy, TheFloorHysteresisIsAFixedPoint) {
    const auto any = [](int64_t) { return true; };
    const double h = 0.25;
    // Zoomed out: $1 rows of 0.8 px draw $2 (1.6 px). Zooming in, $2 stays until $1 rows
    // reach 1.25 px; then $1 returns. Zooming out again, $1 stays down to 1 px.
    int64_t drawn = 0;
    std::vector<std::pair<double, int64_t>> steps;
    for (double rows = 0.8; rows <= 1.6; rows += 0.01) {
        const int64_t next = flooredTickUnitsIf(kDollar, drawn, uppFor(kDollar, rows), any, h);
        EXPECT_EQ(flooredTickUnitsIf(kDollar, next, uppFor(kDollar, rows), any, h), next) << "fixed point at " << rows;
        if (next != drawn) steps.push_back({rows, next});
        drawn = next;
    }
    for (double rows = 1.6; rows >= 0.8; rows -= 0.01) {
        const int64_t next = flooredTickUnitsIf(kDollar, drawn, uppFor(kDollar, rows), any, h);
        EXPECT_EQ(flooredTickUnitsIf(kDollar, next, uppFor(kDollar, rows), any, h), next) << "fixed point at " << rows;
        if (next != drawn) steps.push_back({rows, next});
        drawn = next;
    }
    ASSERT_EQ(steps.size(), 3u);
    EXPECT_EQ(steps[0].second, 2 * kDollar);
    EXPECT_EQ(steps[1].second, kDollar);
    EXPECT_GE(steps[1].first, 1 + h - 1e-9) << "back to $1 only at 1.25 px";
    EXPECT_EQ(steps[2].second, 2 * kDollar);
    EXPECT_LT(steps[2].first, 1.0) << "coarser only under one pixel";
    EXPECT_GE(steps[2].first, 1.0 - 0.01 - 1e-9);
    // A coarser drawn tick that no longer builds is replaced.
    EXPECT_EQ(flooredTickUnitsIf(kDollar, 2 * kDollar, uppFor(kDollar, 0.9), [](int64_t p) { return p != 200; }, h),
              250);
}

// Auto keeps its own rule (minRowPx 0.5, hysteresis 0.9 here) and the floor follows it:
// over a slow zoom out and in, the drawn rows are never under one device pixel.
TEST(HeatmapTickPolicy, AutoWithHalfPixelRowsNeverDrawsUnderOnePixel) {
    const auto builds = [](int64_t p) { return buildsOn(p, 1); };
    const AutoTickParams params{0.5, 0.9};
    int64_t autoUnits = 0, drawn = 0;
    int below = 0, checked = 0;
    for (int k = 0; k <= 2000; ++k) {
        const double upp = 0.01 * std::pow(1.01, k < 1000 ? k : 2000 - k); // out, then back in
        autoUnits = autoTickUnitsIf(autoUnits, upp, builds, params);
        drawn = flooredTickUnitsIf(autoUnits, drawn, upp, builds, params.hysteresis);
        ++checked;
        below += double(drawn) / upp < 1.0;
        EXPECT_GE(drawn, autoUnits) << "never finer than Auto's pick";
    }
    EXPECT_EQ(below, 0) << "of " << checked;
}

// Buildability only coarsens: when no coarser preset builds (a Manual tick no source
// builds in view, Auto with nothing built), the drawn tick is the plain one-pixel floor,
// never rows under one pixel; it is a fixed point too.
TEST(HeatmapTickPolicy, NothingBuildingNeverLeavesRowsUnderOnePixel) {
    const auto none = [](int64_t) { return false; };
    for (double rows = 0.05; rows < 1.0; rows += 0.01) {
        const double upp = uppFor(kDollar, rows);
        const int64_t drawn = flooredTickUnitsIf(kDollar, 0, upp, none, 0.25);
        EXPECT_GE(double(drawn) / upp, 1.0 - 1e-9) << "rows " << rows;
        EXPECT_EQ(flooredTickUnitsIf(kDollar, drawn, upp, none, 0.25), drawn) << "fixed point at " << rows;
    }
}

} // namespace
