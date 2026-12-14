// Slice T: heatmap tick policy (interaction spec rules 1, 2 and 4).
// Presets respect commonTick(), Manual presets and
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

TEST(HeatmapTickPolicy, TemporaryTickMenusIntersectBuildablePresetsAtTheSymbolScale) {
    const auto all = manualPresetUnits({10}, 20'000);
    EXPECT_EQ(tickMenuPresetUnits("BTC-USD", 100, all),
              (std::vector<int64_t>{100, 200, 500, 1000, 2000, 2500, 5000, 10'000, 20'000}));
    EXPECT_EQ(tickMenuPresetUnits("ETH-USD", 100, all),
              (std::vector<int64_t>{100, 200, 500, 1000, 2000, 2500, 5000, 10'000}));
    EXPECT_EQ(tickMenuPresetUnits("SOL-USD", 100, all), all);
    EXPECT_EQ(tickMenuPresetUnits("ETH-USD", 100, manualPresetUnits({500}, 20'000)),
              (std::vector<int64_t>{500, 1000, 2000, 2500, 5000, 10'000}));
    EXPECT_EQ(tickMenuPresetUnits("BTC-USD", 1000, manualPresetUnits({100}, 200'000)),
              (std::vector<int64_t>{1000, 2000, 5000, 10'000, 20'000, 25'000, 50'000, 100'000, 200'000}));
    const auto coarse = manualPresetUnits({25'000}, 100'000);
    bool fellBack = false;
    EXPECT_EQ(tickMenuPresetUnits("ETH-USD", 100, coarse, &fellBack), coarse);
    EXPECT_TRUE(fellBack) << "an empty allowlist intersection keeps a usable default";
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

// At least 1 logical px per column (logical sizes in). Price spans have
// no tick-derived limit (PriceCameraLimits).
TEST(HeatmapTickPolicy, OneLogicalPixelColumnClampAndClampSpan) {
    EXPECT_DOUBLE_EQ(maxTimeSpanMs(1500, kMinuteMs), 1500.0 * kMinuteMs);
    EXPECT_DOUBLE_EQ(maxTimeSpanMs(1500, kHourMs), 1500.0 * kHourMs);
    EXPECT_DOUBLE_EQ(maxTimeSpanMs(1501, kMinuteMs), 1501.0 * kMinuteMs) << "odd widths keep the last column";
    EXPECT_DOUBLE_EQ(maxTimeSpanMs(1501.5, kMinuteMs), 1501.5 * kMinuteMs) << "fractional logical width";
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

// Buildability only coarsens: when no coarser preset builds (a Manual tick no source
// builds in view), the drawn tick is the plain one-pixel floor,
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
