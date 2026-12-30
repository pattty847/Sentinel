#include "chart/core/FlowInk.hpp"
#include "chart/core/FootprintLod.hpp"
#include "chart/core/FootprintStep.hpp"
#include "chart/core/FootprintGrouping.hpp"
#include <gtest/gtest.h>
#include <cstring>
#include <limits>
using chart::FootprintStage;
using chart::footprintLod;
TEST(FootprintStep, ValidatesNativeUnitsAtTheBarsOwnScale) {
    using Step = chart::FootprintStep;
    EXPECT_EQ(Step::fromTick(.000125, 1'000'000), (Step{1, 8000}));
    EXPECT_EQ(Step::fromTick(.000125, 100).units, 0);
    EXPECT_EQ(Step::fromTick(.00125, 1000).units, 0);
    EXPECT_EQ(Step::fromTick(.005, 100).units, 0);
    EXPECT_EQ(Step::fromTick(1, 0).units, 0);
    EXPECT_EQ(Step::fromTick(-1, -1).units, 0);
    for (const double bad : {0., -1., 0x1p63, std::numeric_limits<double>::max(),
                             std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN()})
        EXPECT_EQ(Step::fromTick(bad, 1).units, 0);
    const double large = 0x1p42;
    EXPECT_EQ(Step::fromTick(std::nextafter(large, INFINITY), 1).units, int64_t(large));
    EXPECT_EQ(Step::fromTick(large + .5, 1).units, 0);
}
TEST(FootprintStep, CommonPriceDividesWholeNativeBinsAndChecksOverflow) {
    using Step = chart::FootprintStep;
    const auto a = Step::fromTick(.02, 100), b = Step::fromTick(.075, 1000);
    const auto grid = a.common(b);
    EXPECT_EQ(grid, b.common(a));
    EXPECT_DOUBLE_EQ(grid.price(), .005);
    EXPECT_EQ(a.multipleOf(grid), 4);
    EXPECT_EQ(b.multipleOf(grid), 15);
    EXPECT_EQ(a.multipleOf(b), 0);
    EXPECT_EQ(b.multipleOf(a), 0);
    EXPECT_EQ((Step{1, INT64_MAX}.common({1, 2})), Step{});
    EXPECT_EQ((Step{INT64_MAX, 1}.multipleOf({1, 2})), 0);
}
TEST(FootprintFixed, TheLockMeasuresWholeBinsAtEachPriceScale) {
    using Step = chart::FootprintStep;
    EXPECT_EQ(chart::footprintStep(250, 1000), (Step{1, 4}));
    EXPECT_EQ(chart::footprintStep(-1, 100), Step{});
    EXPECT_EQ(chart::footprintStep(1, 0), Step{});
    EXPECT_EQ(chart::footprintBandStep(1, 4, {2, 1}, 100), (Step{4, 1}));
    EXPECT_EQ(chart::footprintBandStep(.005, 8, {1, 50}, 100), (Step{1, 25}));
    EXPECT_EQ(chart::footprintBandStep(.01, 3, {1, 50}, 100), Step{});
    EXPECT_EQ(chart::footprintBandStep(.005, 3, {1, 100}, 100), Step{});
    EXPECT_EQ(chart::footprintBandStep(0x1p62, 2, {1, 1}, 1), Step{});
    // The native increment is exactly representable, but three such bins
    // exceed the integer precision of a double by one.
    constexpr int64_t native = 3002399751580331LL;
    EXPECT_EQ(chart::footprintBandStep(double(native), 3, {native, 1}, 1), (Step{9007199254740993LL, 1}));
    EXPECT_EQ(chart::footprintBandStep(double(native), 4000, {native, 1}, 1), Step{});
    EXPECT_EQ(chart::footprintNativeBins({10, 1}, {2, 1}, 100), 5);
    EXPECT_EQ(chart::footprintNativeBins({5, 1}, {2, 1}, 100), 0);
    EXPECT_EQ(chart::footprintNativeBins({1, 10}, {1, 100}, 1000), 10);
    EXPECT_EQ(chart::footprintNativeBins({1, 10}, {1, 100}, 0), 0);
    EXPECT_EQ(chart::footprintNativeBins({INT64_MAX, 1}, {1, 1}, 2), 0);
    EXPECT_EQ(chart::footprintNativeBins({INT64_MAX, 1}, {1, 1}, 1), INT64_MAX);
    EXPECT_EQ(chart::footprintRowIndex(INT64_MIN, 3), INT64_MIN / 3 - 1);
    EXPECT_EQ(chart::footprintRowIndex(-6, 3), -2);
    EXPECT_EQ(chart::footprintRowIndex(-1, 3), -1);
    EXPECT_EQ(chart::footprintRowIndex(2, 3), 0);
    EXPECT_EQ(chart::footprintRowIndex(3, 3), 1);
}
TEST(FootprintFixed, InvalidOrMixedDataCannotBecomeAUniformSelection) {
    chart::FootprintGrouping rows;
    EXPECT_FALSE(rows.canLock());
    rows.include({1, 4});
    rows.include(chart::footprintStep(25, 100));
    EXPECT_TRUE(rows.canLock());
    rows.include({1, 2});
    rows.include({1, 4});
    EXPECT_FALSE(rows.canLock());
    EXPECT_EQ(rows.issue, chart::FootprintRowIssue::Mixed);
    rows.include({});
    EXPECT_EQ(rows.issue, chart::FootprintRowIssue::Invalid);
    EXPECT_FALSE(rows.canLock());
    EXPECT_FALSE(rows.paused());
}
TEST(FootprintLod, ThresholdDerivedFromThirteenPixelMagnitudeWidth) {
    const auto width = chart::kFootprintNumbersColumn;
    const auto height = chart::kFootprintNumbersRow;
    EXPECT_EQ(chart::kFootprintTextPx, 13);
    // Two five-glyph labels with the chart text rule's 2 px on each side, the 10 px candle pill,
    // and the 2 px stage hysteresis.
    EXPECT_EQ(width, 2 * (5 * (1229.0 / 2048) * 13 + 4) + 12);
    EXPECT_EQ(height, 17) << "13 px with 2 px above and below";
    EXPECT_EQ(footprintLod(23, 6), FootprintStage::Strip);
    EXPECT_EQ(footprintLod(24, 6), FootprintStage::Cells);
    EXPECT_EQ(footprintLod(width - .1, height), FootprintStage::Cells);
    auto stage = footprintLod(width, height);
    EXPECT_EQ(stage, FootprintStage::Numbers);
    for (double delta : {-1., 0., 1., -2.}) {
        stage = footprintLod(width + delta, height + delta, stage);
        EXPECT_EQ(stage, FootprintStage::Numbers);
    }
    EXPECT_EQ(footprintLod(width - 2.1, height, stage), FootprintStage::Cells);
    EXPECT_EQ(footprintLod(width, 1, stage), FootprintStage::Numbers) << "merged bands reach the numbers height";
    EXPECT_EQ(footprintLod(std::numeric_limits<double>::quiet_NaN(), height), FootprintStage::Hidden);
}
TEST(FootprintLod, StripKeepsFootprintAtEveryDrawableColumn) {
    EXPECT_EQ(chart::kFootprintCellsColumn, 24);
    EXPECT_EQ(footprintLod(1.99, 6), FootprintStage::Strip) << "no zoom floor: thin columns stay Strip";
    EXPECT_EQ(footprintLod(.5, 6), FootprintStage::Strip) << "one device px at dpr 2";
    EXPECT_EQ(footprintLod(1e-6, 6), FootprintStage::Strip);
    EXPECT_EQ(footprintLod(2, 6), FootprintStage::Strip);
    EXPECT_EQ(footprintLod(2, .01), FootprintStage::Strip) << "thin rows merge; they never hide";
    EXPECT_EQ(footprintLod(23.99, 1), FootprintStage::Strip);
    EXPECT_EQ(footprintLod(24, .5), FootprintStage::Cells);
    EXPECT_EQ(footprintLod(chart::kFootprintNumbersColumn, .5), FootprintStage::Numbers);
    EXPECT_EQ(footprintLod(10, 0), FootprintStage::Hidden);
    EXPECT_EQ(footprintLod(0, 6), FootprintStage::Hidden);
    EXPECT_EQ(footprintLod(-1, 6), FootprintStage::Hidden);
    for (auto previous : {FootprintStage::Hidden, FootprintStage::Strip, FootprintStage::Cells, FootprintStage::Numbers})
        for (double row : {.01, 1., 6., 100.})
            for (double column = 1.0 / 64; column < 400; column *= 1.01)
                ASSERT_NE(footprintLod(column, row, previous), FootprintStage::Hidden) << column << ' ' << row;
}
TEST(FootprintLod, HysteresisAtEveryBoundary) {
    const auto numbers = chart::kFootprintNumbersColumn;
    // Strip has no lower boundary, from any previous stage.
    EXPECT_EQ(footprintLod(.3, 6, FootprintStage::Hidden), FootprintStage::Strip);
    EXPECT_EQ(footprintLod(.3, 6, FootprintStage::Cells), FootprintStage::Strip);
    // Cells <-> Strip: enters at 24, held to 22.
    EXPECT_EQ(footprintLod(22.1, 6, FootprintStage::Cells), FootprintStage::Cells);
    EXPECT_EQ(footprintLod(22.1, 6, FootprintStage::Numbers), FootprintStage::Cells);
    EXPECT_EQ(footprintLod(21.9, 6, FootprintStage::Cells), FootprintStage::Strip);
    EXPECT_EQ(footprintLod(23.9, 6, FootprintStage::Strip), FootprintStage::Strip);
    // Numbers <-> Cells: enters at kFootprintNumbersColumn, held 2 px below.
    EXPECT_EQ(footprintLod(numbers - 1.9, 6, FootprintStage::Numbers), FootprintStage::Numbers);
    EXPECT_EQ(footprintLod(numbers - 2.1, 6, FootprintStage::Numbers), FootprintStage::Cells);
    EXPECT_EQ(footprintLod(numbers - .1, 6, FootprintStage::Cells), FootprintStage::Cells);
}
TEST(FootprintLod, BandRowsAreTheSmallestFactorReachingTheStageMinimum) {
    using chart::footprintBandRows;
    EXPECT_EQ(footprintBandRows(6, FootprintStage::Strip), 1);
    EXPECT_EQ(footprintBandRows(5.9, FootprintStage::Strip), 2);
    EXPECT_EQ(footprintBandRows(2, FootprintStage::Cells), 3);
    EXPECT_EQ(footprintBandRows(.5, FootprintStage::Cells), 12);
    EXPECT_EQ(footprintBandRows(chart::kFootprintNumbersRow, FootprintStage::Numbers), 1);
    EXPECT_EQ(footprintBandRows(chart::kFootprintNumbersRow - .1, FootprintStage::Numbers), 2);
    EXPECT_EQ(footprintBandRows(1, FootprintStage::Hidden), 1);
    EXPECT_EQ(footprintBandRows(std::numeric_limits<double>::quiet_NaN(), FootprintStage::Strip), 1);
    for (auto stage : {FootprintStage::Strip, FootprintStage::Cells, FootprintStage::Numbers}) {
        const double minimum = stage == FootprintStage::Numbers ? chart::kFootprintNumbersRow : chart::kFootprintBandMinRow;
        for (double row = .05; row < 40; row *= 1.07) {
            const auto k = footprintBandRows(row, stage);
            EXPECT_GE(k * row, minimum - 1e-9) << row;
            EXPECT_LT((k - 1) * row, minimum) << row;
        }
    }
}
TEST(FootprintLod, BandRowsHoldAcrossZoomUntilTheSmallerBandClearsTheMargin) {
    using chart::footprintBandRows;
    const auto cells = FootprintStage::Cells;
    EXPECT_EQ(footprintBandRows(5.9, cells, 1), 2) << "growing to reach the minimum is immediate";
    EXPECT_EQ(footprintBandRows(6, cells, 2), 2) << "k = 1 reaches 6 px but not 6 + 1";
    EXPECT_EQ(footprintBandRows(6.9, cells, 2), 2);
    EXPECT_EQ(footprintBandRows(7, cells, 2), 1);
    EXPECT_EQ(footprintBandRows(6, cells, 0), 1) << "no history: plain minimum";
    EXPECT_EQ(footprintBandRows(1, cells, 40), 7) << "a held k never exceeds the margin's k";
    // Zoom sweep in and out near a boundary: k changes at most once per direction.
    int64_t k = 0, changes = 0;
    for (double row : {5.8, 5.95, 6.05, 6.3, 6.05, 5.95, 6.3, 6.6, 6.4}) {
        const auto next = footprintBandRows(row, cells, k);
        changes += k && next != k; k = next;
    }
    EXPECT_EQ(changes, 0);
}
TEST(FootprintLod, BudgetBandRowsFitTheWorstCaseVisibleCells) {
    using chart::footprintBudgetBandRows;
    EXPECT_EQ(footprintBudgetBandRows(2049, 1001, 65536), 34);
    EXPECT_EQ(footprintBudgetBandRows(3, 11, 65536), 1);
    EXPECT_EQ(footprintBudgetBandRows(0, 11, 65536), 1);
    for (int64_t bars : {1, 7, 300, 2049})
        for (int64_t rows : {1, 50, 1001, 100000}) {
            const auto k = footprintBudgetBandRows(bars, rows, 65536);
            EXPECT_LE(bars * ((rows + k - 1) / k + 1), 65536) << bars << ' ' << rows;
        }
}
TEST(FootprintLod, BudgetBandRowsHoldAcrossZoomUntilTheSmallerFactorFitsTheMargin) {
    using chart::footprintBudgetBandRows;
    // 2049 bars: 30 bands per bar in 65536 cells, 28 in the 61440 the margin leaves.
    EXPECT_EQ(footprintBudgetBandRows(2049, 271, 65536, 9), 10) << "growing to fit is immediate";
    EXPECT_EQ(footprintBudgetBandRows(2049, 270, 65536, 0), 9) << "no history: plain fit";
    EXPECT_EQ(footprintBudgetBandRows(2049, 270, 65536, 10), 10) << "9 fits, but not with the margin";
    EXPECT_EQ(footprintBudgetBandRows(2049, 252, 65536, 10), 9) << "9 x 28 = 252 rows: clears the margin";
    EXPECT_EQ(footprintBudgetBandRows(2049, 252, 65536, 40), 9) << "a held k never exceeds the margin's k";
    for (int64_t bars : {1, 7, 300, 2049, 8193})
        for (int64_t rows : {1, 50, 271, 1001, 100000})
            for (int64_t previous : {0, 1, 9, 34, 481, 100000}) {
                const auto k = footprintBudgetBandRows(bars, rows, 65536, previous);
                EXPECT_LE(bars * ((rows + k - 1) / k + 1), 65536) << bars << ' ' << rows << ' ' << previous;
                EXPECT_GE(k, chart::footprintBudgetFitRows(bars, rows, 65536));
            }
}
TEST(FootprintLod, SpanCountIsConservativeAndIgnoresRoundingNoise) {
    using chart::footprintSpanCount;
    EXPECT_EQ(footprintSpanCount(2048), 2049);
    EXPECT_EQ(footprintSpanCount(2048 + 1e-12), 2049);
    EXPECT_EQ(footprintSpanCount(2048 - 1e-12), 2049);
    EXPECT_EQ(footprintSpanCount(299.5), 301);
    EXPECT_EQ(footprintSpanCount(0), 1);
    EXPECT_EQ(footprintSpanCount(std::numeric_limits<double>::infinity()), 1);
}
TEST(FootprintLod, BandsAnchorToTheAbsoluteRowGrid) {
    using chart::footprintBandStart;
    EXPECT_EQ(footprintBandStart(-1, 3), -3);
    EXPECT_EQ(footprintBandStart(5, 3), 3);
    EXPECT_EQ(footprintBandStart(6, 3), 6);
    EXPECT_EQ(footprintBandStart(7, 1), 7);
    for (int64_t k = 1; k < 8; ++k)
        for (int64_t row = -50; row < 50; ++row) {
            const auto start = footprintBandStart(row, k);
            EXPECT_EQ(start % k, 0); EXPECT_LE(start, row); EXPECT_GT(start + k, row);
            // Neighbours in one band share its start, whichever row a pan brings on screen first.
            EXPECT_EQ(footprintBandStart(start + k - 1, k), start);
        }
}
// Footprint numbers use the one chart number format (formatChartNumber); the full table
// is in test_chart_text_rule.cpp.
TEST(FootprintLod, FormatsBaseUnitsWithoutZerosOrScientificNotation) {
    struct Case { double value; const char* text; };
    for (const auto& c : {Case{.42,"0.42"}, {2.454,"2.45"}, {18.44,"18.4"}, {184.4,"184"}, {1234,"1.23k"},
                         {34567,"34.6k"}, {3.4e6,"3.4M"}, {1200,"1.2k"}, {9.999,"10"}, {999999,"1M"},
                         {1e300,">999T"}, {-2.454,"-2.45"}}) {
        char out[24]; const int length = chart::formatChartNumber(c.value, out);
        EXPECT_STREQ(out, c.text); EXPECT_EQ(length, std::strlen(out));
        EXPECT_EQ(std::strchr(out, 'e'), nullptr);
        EXPECT_LE(length, chart::kFlowMagnitudeGlyphs + (c.value < 0));
    }
    for (double value = .01; value < 1e20; value *= 1.03) {
        char out[24]; EXPECT_LE(chart::formatChartNumber(value, out), chart::kFlowMagnitudeGlyphs);
        EXPECT_EQ(std::strchr(out, 'e'), nullptr);
    }
    char out[24]; EXPECT_EQ(chart::formatChartNumber(std::numeric_limits<double>::quiet_NaN(), out), 0);
}
TEST(FootprintLod, NotionalAndStrictSingleSideHeavyTiers) {
    using chart::FlowTier; using chart::flowTier;
    EXPECT_EQ(flowTier(0, 1e6, 10, 2500), FlowTier::Empty);
    EXPECT_EQ(flowTier(.004, 1e9, 10, 2500), FlowTier::Dust);
    EXPECT_EQ(flowTier(20, 100, 30, 2500), FlowTier::Dust);
    EXPECT_EQ(flowTier(25, 100, 50, 2500), FlowTier::Normal);
    EXPECT_EQ(flowTier(55, 100, 100, 2500), FlowTier::Normal);
    EXPECT_EQ(flowTier(55.01, 100, 100, 2500), FlowTier::Heavy);
    EXPECT_DOUBLE_EQ(chart::flowTextAlpha(FlowTier::Dust), 0) << "dust cells have no number";
    EXPECT_DOUBLE_EQ(chart::flowTextAlpha(FlowTier::Normal), .6);
    EXPECT_DOUBLE_EQ(chart::flowTextAlpha(FlowTier::Heavy), 1);
}
TEST(FlowInk, FillOpacityRisesWithVolumeFromTheFloor) {
    EXPECT_DOUBLE_EQ(chart::flowFillAlpha(0, 10), chart::kFlowMinFillAlpha);
    EXPECT_DOUBLE_EQ(chart::flowFillAlpha(10, 10), 1);
    EXPECT_DOUBLE_EQ(chart::flowFillAlpha(99, 10), 1);
    EXPECT_LT(chart::flowFillAlpha(2, 10), chart::flowFillAlpha(4, 10));
    EXPECT_DOUBLE_EQ(chart::flowFillAlpha(5, 0), chart::kFlowMinFillAlpha) << "no normaliser, no volume share";
}
TEST(FlowInk, PicksTheInkWithTheHigherContrastAndLightWinsTies) {
    constexpr chart::FlowRgb green{46, 189, 133}, red{246, 70, 93}, bg{15, 17, 20}, light{240, 244, 248}, dark{11, 13, 16};
    EXPECT_FALSE(chart::flowInkIsLight(green, 1, bg, light, dark)) << "full green takes dark ink";
    EXPECT_FALSE(chart::flowInkIsLight(red, 1, bg, light, dark)) << "full red takes dark ink";
    EXPECT_TRUE(chart::flowInkIsLight(green, chart::kFlowMinFillAlpha, bg, light, dark)) << "a faint fill is near the background";
    EXPECT_TRUE(chart::flowInkIsLight(red, chart::kFlowMinFillAlpha, bg, light, dark));
    EXPECT_TRUE(chart::flowInkIsLight(green, 0, bg, light, dark)) << "no fill is the background itself";
    EXPECT_TRUE(chart::flowInkIsLight(green, 1, bg, light, light)) << "equal contrast keeps the light ink";
}
TEST(FootprintLod, NumbersUseTheReclaimedWidthOnlyWithoutASpine) {
    struct Raster { bool valid = true; double dpr = 2, colPxF = 180, rowPxF = 40; } raster;
    chart::FootprintPresentation look;
    look.enabled = true;
    EXPECT_EQ(look.stage(raster), FootprintStage::Cells);
    look.spineCandles = false;
    EXPECT_EQ(look.stage(raster), FootprintStage::Numbers);
    raster.colPxF = 2 * (chart::kFootprintNumbersColumn - 11);
    EXPECT_EQ(look.stage(raster), FootprintStage::Numbers);
    look.spineCandles = true;
    EXPECT_EQ(look.stage(raster), FootprintStage::Cells);
}

TEST(FootprintFixed, StageAndSpineAlwaysUseTheColdThreshold) {
    struct Raster {
        bool valid = true, tickSupplied = true;
        double dpr = 1, colPxF = 23, rowPxF = 18, tick = 1;
        int64_t tfMs = 1000;
        double drawnMinPrice = 95, drawnMaxPrice = 105;
    } raster;
    chart::FootprintPresentation look;
    look.enabled = true;
    look.coverage.fixed = true;
    look.coverage.tick = 1; look.coverage.timeframeMs = 1000;
    look.coverage.barCount = 1; look.coverage.bars[0] = {0, 1000, 99, 103};
    EXPECT_FALSE(look.spineBar(raster, 0));
    raster.colPxF = 117;
    EXPECT_EQ(look.stage(raster), FootprintStage::Numbers);
    EXPECT_TRUE(look.spineBar(raster, 0));
    raster.colPxF = 97;
    EXPECT_EQ(look.stage(raster), FootprintStage::Cells);
    raster.colPxF = 23;
    EXPECT_FALSE(look.spineBar(raster, 0));
    EXPECT_EQ(look.stage(raster), FootprintStage::Strip);
    raster.colPxF = 117;
    raster.tick = 3;
    EXPECT_TRUE(look.spineBar(raster, 0));
    look.coverage.fixed = false;
    ++look.coverage.scopeGeneration;
    raster.colPxF = 97;
    EXPECT_EQ(look.stage(raster), FootprintStage::Cells);
    raster.colPxF = 117;
    EXPECT_EQ(look.stage(raster), FootprintStage::Numbers);
    raster.colPxF = 97;
    EXPECT_EQ(look.stage(raster), FootprintStage::Numbers) << "Auto still holds its previous stage";
    ++look.coverage.scopeGeneration;
    EXPECT_EQ(look.stage(raster), FootprintStage::Cells);
}

TEST(FootprintLod, SpineOnlyForCoveredBarAndMatchingFrame) {
    struct Raster {
        bool valid = true, tickSupplied = true;
        double dpr = 1, colPxF = 100, rowPxF = 18, tick = 1;
        int64_t tfMs = 1000;
        double drawnMinPrice = 95, drawnMaxPrice = 105;
    } raster;
    chart::FootprintPresentation look;
    look.enabled = true;
    look.coverage.tick = 1; look.coverage.timeframeMs = 1000;
    EXPECT_FALSE(look.spine(raster));
    look.coverage.barCount = 1; look.coverage.bars[0] = {0,1000,99,103};
    EXPECT_TRUE(look.spineBar(raster, 0)); EXPECT_FALSE(look.spineBar(raster, 1000));
    raster.tickSupplied = false;
    EXPECT_FALSE(look.spineBar(raster, 0));
    look.coverage.tickSupplied = false;
    EXPECT_TRUE(look.spineBar(raster, 0));
    raster.tick = 2;
    EXPECT_TRUE(look.spineBar(raster, 0)) << "the native rows still cover the same prices after a zoom";
    raster.tfMs = 60000;
    EXPECT_FALSE(look.spineBar(raster, 0));
    raster.tfMs = 1000;
    raster.tickSupplied = true;
    EXPECT_FALSE(look.spineBar(raster, 0));
    look.coverage.tickSupplied = true;
    EXPECT_FALSE(look.spineBar(raster, 0)) << "a different supplied grid needs new coverage";
    raster.tick = 1;
    EXPECT_TRUE(look.spineBar(raster, 0));
    raster.colPxF = 10;
    EXPECT_EQ(look.stage(raster), FootprintStage::Strip);
    EXPECT_FALSE(look.spine(raster)) << "Strip keeps the normal full candle";
    raster.colPxF = 100;
    look.spineCandles = false; EXPECT_FALSE(look.spine(raster));
    look.numbers = false; EXPECT_EQ(look.stage(raster), FootprintStage::Cells);
    look.enabled = false; EXPECT_EQ(look.stage(raster), FootprintStage::Hidden);
}

// The producer publishes bars ascending by start. The lookup must answer as a plain walk would.
TEST(FootprintLod, ASpineIsFoundByItsExactStartAmongManyBars) {
    struct Raster {
        bool valid = true, tickSupplied = true;
        double dpr = 1, colPxF = 100, rowPxF = 18, tick = 1;
        int64_t tfMs = 1000;
        double drawnMinPrice = 95, drawnMaxPrice = 105;
    } raster;
    chart::FootprintPresentation look;
    look.enabled = true;
    auto& coverage = look.coverage;
    coverage.tick = 1; coverage.timeframeMs = 1000;
    const auto walk = [&](double start) {
        for (int i = 0; i < coverage.barCount; ++i) {
            const auto& bar = coverage.bars[size_t(i)];
            if (bar.from == start && bar.high > raster.drawnMinPrice && bar.low < raster.drawnMaxPrice) return true;
        }
        return false;
    };
    for (const int count : {1, 2, 3, 64, 65, chart::FootprintCoverage::kMaxBars}) {
        SCOPED_TRACE(count);
        // Every other second trades. Each third bar lies above the view, each seventh below it.
        for (int i = 0; i < count; ++i) {
            const double from = i * 2000.;
            const double low = i % 3 == 1 ? 105 : i % 7 == 5 ? 90 : 99;
            coverage.bars[size_t(i)] = {from, from + 1000, low, low + 5};
        }
        coverage.barCount = count;
        const double last = (count - 1) * 2000.;
        EXPECT_TRUE(look.spineBar(raster, 0)) << "the first";
        for (const double start : {-2000., -1., 0., 1., 1000., 2000., 10000., last - 2000, last - 1000, last - 1, last,
                                   last + 1, last + 1000, last + 2000})
            EXPECT_EQ(look.spineBar(raster, start), walk(start)) << start;
    }
    coverage.barCount = 2;
    coverage.bars[0] = {0, 1000, 99, 103}; coverage.bars[1] = {1000, 2000, 99, 103}; coverage.bars[2] = {2000, 3000, 99, 103};
    EXPECT_TRUE(look.spineBar(raster, 1000)) << "the last";
    EXPECT_FALSE(look.spineBar(raster, 2000)) << "left over from a longer publication";
    EXPECT_FALSE(look.spineBar(raster, 500)) << "inside a bar is not its start";
}

TEST(FootprintLod, ACoveredBarNeedsRowsInsideTheDrawnPrices) {
    struct Raster {
        bool valid = true, tickSupplied = true;
        double dpr = 1, colPxF = 100, rowPxF = 18, tick = 1;
        int64_t tfMs = 1000;
        double drawnMinPrice = 95, drawnMaxPrice = 105;
    } raster;
    chart::FootprintPresentation look;
    look.enabled = true;
    auto& coverage = look.coverage;
    coverage.tick = 1; coverage.timeframeMs = 1000; coverage.barCount = 3;
    coverage.bars[0] = {0, 1000, 99, 103}; coverage.bars[2] = {2000, 3000, 99, 103};
    struct Case { double low, high; bool drawn; };
    for (const auto& c : {Case{90, 95, false}, Case{90, 95.5, true}, Case{105, 110, false}, Case{104.5, 110, true},
                          Case{90, 110, true}, Case{99, 103, true}}) {
        coverage.bars[1] = {1000, 2000, c.low, c.high};
        EXPECT_EQ(look.spineBar(raster, 1000), c.drawn) << c.low << ".." << c.high;
        EXPECT_TRUE(look.spineBar(raster, 0));
        EXPECT_TRUE(look.spineBar(raster, 2000));
    }
    // Two entries of one start: the one with rows in view decides, whichever comes first.
    for (const bool first : {true, false}) {
        coverage.bars[0] = {1000, 2000, first ? 99. : 110., first ? 103. : 115.};
        coverage.bars[1] = {1000, 2000, first ? 110. : 99., first ? 115. : 103.};
        EXPECT_TRUE(look.spineBar(raster, 1000)) << first;
        EXPECT_TRUE(look.spineBar(raster, 2000)) << first;
        EXPECT_FALSE(look.spineBar(raster, 0)) << first;
    }
}

namespace {
// Independent decimal oracle for values of at least 1: round a string to three significant
// digits by carrying through its digits, place the decimal point and suffix, drop trailing
// zeros. No floating arithmetic or production helpers.
std::string referenceFlow(std::string input) {
    const auto point = input.find('.');
    int whole = point == std::string::npos ? int(input.size()) : int(point);
    if (point != std::string::npos) input.erase(point, 1);
    const bool up = input.size() > 3 && input[3] >= '5';
    input.resize(3, '0');
    if (up) {
        int at = 2;
        while (at >= 0 && input[size_t(at)] == '9') input[size_t(at--)] = '0';
        if (at < 0) { input = "100"; ++whole; }
        else ++input[size_t(at)];
    }
    const int unit = (whole - 1) / 3;
    int decimal = whole - unit * 3;
    if (decimal < 3) input.insert(size_t(decimal), ".");
    while (input.back() == '0' && input.find('.') != std::string::npos) input.pop_back();
    if (input.back() == '.') input.pop_back();
    if (unit) input += "kMB"[unit - 1];
    return input;
}
}
TEST(ChartNumberFormat, EveryIntegerThrough999999MatchesIndependentDecimalOracle) {
    char out[24];
    for (int value = 1; value <= 999999; ++value) {
        const auto expected = referenceFlow(std::to_string(value));
        chart::formatChartNumber(value, out);
        ASSERT_EQ(out, expected) << value;
        chart::formatChartNumber(-value, out);
        ASSERT_EQ(out, "-" + expected) << -value;
    }
    for (const auto* decimal : {"2300000", "4100000000"}) {
        chart::formatChartNumber(std::stod(decimal), out);
        EXPECT_EQ(out, referenceFlow(decimal));
    }
}
TEST(ChartNumberFormat, DecimalHalfUpCarries) {
    for (const auto* decimal : {"1.005", "9.996", "99.96", "999.6", "999950",
                              "34567", "2300", "2010", "1150", "4100", "2300000", "4100000000"}) {
        char out[24]; const double value = std::stod(decimal);
        chart::formatChartNumber(value, out); EXPECT_EQ(out, referenceFlow(decimal)) << decimal;
        chart::formatChartNumber(-value, out); EXPECT_EQ(out, "-" + referenceFlow(decimal)) << decimal;
    }
}
