#include "models/PriceAxisModel.hpp"
#include "models/PriceUnits.hpp"
#include "render/GridViewState.hpp"

#include <gtest/gtest.h>

#include <cmath>
#include <limits>
#include <vector>

namespace {

std::vector<AxisModel::TickSnapshot> axisTicks(double priceMin, double priceRange,
                                               double cellTick, const QString& symbol = {}) {
    GridViewState view;
    PriceAxisModel axis;
    axis.setProperty("symbol", symbol);
    axis.setViewportSize(1200.0, 900.0);
    axis.setGridViewState(&view);
    axis.setProperty("tickSize", cellTick);
    view.setViewport(1, 2, priceMin, priceMin + priceRange);
    std::vector<AxisModel::TickSnapshot> ticks;
    axis.copyTicks(ticks);
    return ticks;
}

void expectGrid(const std::vector<AxisModel::TickSnapshot>& ticks, double step) {
    ASSERT_GE(ticks.size(), 2u);
    for (size_t i = 0; i < ticks.size(); ++i) {
        EXPECT_NEAR(ticks[i].value / step, std::round(ticks[i].value / step), 1e-8);
        if (i > 0) {
            EXPECT_NEAR(ticks[i].value - ticks[i - 1].value, step, 1e-8);
        }
    }
}

} // namespace

TEST(PriceAxisModel, UsesSharedLadderAcrossViewportRanges) {
    for (const auto [range, step] : {std::pair{100.0, 10.0},
                                     {2000.0, 200.0},
                                     {20000.0, 2000.0},
                                     {200000.0, 20000.0}}) {
        SCOPED_TRACE(range);
        expectGrid(axisTicks(100003.0, range, 2.0), step);
    }
}

TEST(PriceAxisModel, HonorsLadderCellTickWithoutOddSteps) {
    expectGrid(axisTicks(101.0, 60.0, 2.0), 10.0); // A $5 ladder step cannot align to $2 cells.
    expectGrid(axisTicks(101.0, 60.0, 5.0), 5.0);
    expectGrid(axisTicks(101.0, 60.0, 2.5), 5.0);
    expectGrid(axisTicks(101.0, 2000.0, 32.0), 200.0); // Not $160.
}

TEST(PriceAxisModel, IgnoresNonLadderCellAlignment) {
    expectGrid(axisTicks(101.0, 60.0, 3.0), 5.0);  // Not $6.
    expectGrid(axisTicks(101.0, 100.0, 4.0), 10.0); // Not $12.
    expectGrid(axisTicks(101.0, 0.6, 0.03), 0.05);
}

TEST(PriceAxisModel, StartsOnStepGridAfterPan) {
    const auto ticks = axisTicks(103.0, 60.0, 2.0);
    expectGrid(ticks, 10.0);
    EXPECT_DOUBLE_EQ(ticks.front().value, 110.0);
}

// PEPE trades near 0.000005 on a 1e-8 tick. The axis stepped by $1 there (the tick
// counted as 0 price units), so no label fell inside the view: an empty axis.
TEST(PriceAxisModel, LabelsATinyTickView) {
    PriceUnits::instance().clearForTest();
    const auto ticks = axisTicks(0.000005, 0.00000006, 1e-8);
    ASSERT_GE(ticks.size(), 3u);
    for (size_t i = 0; i < ticks.size(); ++i) {
        EXPECT_GE(ticks[i].value, 0.000005 - 1e-8);
        EXPECT_LE(ticks[i].value, 0.00000506 + 1e-8);
        EXPECT_NEAR(ticks[i].value / 1e-8, std::round(ticks[i].value / 1e-8), 1e-6);
        if (i > 0) EXPECT_NEAR(ticks[i].value - ticks[i - 1].value, 1e-8, 1e-12);
    }
}

TEST(PriceAxisModel, ScaledUnitLabelsAndBtcUnchanged) {
    auto& units = PriceUnits::instance();
    units.clearForTest();
    units.observe("PEPE-USD", 0.00000504);
    units.observe("BTC-USD", 101234.5);
    const auto pepe = axisTicks(0.000005, 0.00000006, 1e-8, "PEPE-USD");
    ASSERT_GE(pepe.size(), 3u);
    const std::vector<QString> expected{"5.00", "5.01", "5.02", "5.03", "5.04", "5.05", "5.06"};
    for (const auto& tick : pepe) {
        const auto index = size_t(std::llround((tick.value - 0.000005) / 1e-8));
        ASSERT_LT(index, expected.size());
        EXPECT_EQ(tick.label, expected[index]);
    }
    // BTC and an unscaled axis both use grouped prices without redundant decimals.
    const auto btc = axisTicks(100003.0, 2000.0, 2.0, "BTC-USD");
    const auto plain = axisTicks(100003.0, 2000.0, 2.0);
    ASSERT_EQ(btc.size(), plain.size());
    for (size_t i = 0; i < btc.size(); ++i) EXPECT_EQ(btc[i].label, plain[i].label);
    EXPECT_EQ(btc.front().label, QStringLiteral("100,200"));
    units.clearForTest();
}

TEST(PriceAxisModel, DecimalPlacesFollowStepAndPricesUseGrouping) {
    PriceUnits::instance().clearForTest();
    const auto whole = axisTicks(74'000, 1000, 100);
    ASSERT_FALSE(whole.empty());
    EXPECT_EQ(whole.front().label, QStringLiteral("74,000"));
    const auto fractional = axisTicks(1234.12, .6, .01);
    ASSERT_FALSE(fractional.empty());
    EXPECT_TRUE(fractional.front().label.startsWith("1,234."));
    EXPECT_EQ(fractional.front().label.size() - fractional.front().label.indexOf('.') - 1, 2);
    const auto halves = axisTicks(74'002.5, 35, 2.5);
    expectGrid(halves, 2.5);
    EXPECT_EQ(halves.front().label, QStringLiteral("74,002.5"));
    const auto quarters = axisTicks(.25, 3.5, .25);
    expectGrid(quarters, .25);
    EXPECT_EQ(quarters.front().label, QStringLiteral("0.25"));
}

// No tick has arrived (a cold symbol, a stock): the labels come from the visible prices, at
// any magnitude. A fixed coarse fallback put none inside FARTCOIN's range.
TEST(PriceAxisModel, AnAbsentTickLabelsTheVisiblePricesAtEveryMagnitude) {
    PriceUnits::instance().clearForTest();
    struct Case { double lo, hi, step; };
    for (const auto& c : {Case{.0265, .1157, .01}, Case{.0337504, .096495, .005}, Case{.069, .073, .0005},
                          Case{.000005, .00000506, 5e-9}, Case{345, 346, .25}, Case{1150, 2120, 100},
                          Case{100'003, 102'003, 200}}) {
        for (const double absent : {0., -1., std::numeric_limits<double>::quiet_NaN()}) {
            SCOPED_TRACE(testing::Message() << c.lo << " to " << c.hi << " tick " << absent);
            const auto ticks = axisTicks(c.lo, c.hi - c.lo, absent);
            ASSERT_GE(ticks.size(), 4u);
            EXPECT_LE(ticks.size(), 16u);
            for (size_t i = 0; i < ticks.size(); ++i) {
                EXPECT_NEAR(ticks[i].value / c.step, std::round(ticks[i].value / c.step), 1e-6);
                EXPECT_GE(ticks[i].value, c.lo - c.step * 1e-6);
                EXPECT_LE(ticks[i].value, c.hi + c.step * 1e-6);
                if (i > 0) {
                    EXPECT_NEAR(ticks[i].value - ticks[i - 1].value, c.step, c.step * 1e-6);
                    EXPECT_NE(ticks[i].label, ticks[i - 1].label) << "enough decimals to tell two rows apart";
                }
            }
        }
    }
}

// Space below zero is labelled like any other, with one plain zero.
TEST(PriceAxisModel, LabelsAreSignedAcrossZero) {
    PriceUnits::instance().clearForTest();
    const auto across = axisTicks(-.043, .126, .001);
    ASSERT_EQ(across.size(), 13u);
    for (size_t i = 0; i < across.size(); ++i) {
        const int cents = int(i) - 4;
        EXPECT_NEAR(across[i].value, cents / 100.0, 1e-12);
        EXPECT_EQ(across[i].label, QString::number(cents / 100.0, 'f', 2));
        if (i > 0) EXPECT_LT(across[i].position, across[i - 1].position);
    }
    EXPECT_EQ(across[4].label, "0.00");
    EXPECT_EQ(axisTicks(-5300, 4000, 100).front().label, "-5,000");
}

// The axis column is as wide as its widest label, and the plot takes the rest: an auto refit
// that adds or drops a decimal slides the candles sideways under a still pointer.
TEST(PriceAxisModel, AnAbsentTickKeepsTheLabelWidthThroughSmallRefits) {
    PriceUnits::instance().clearForTest();
    const auto widest = [](double lo, double span) {
        qsizetype width = 0;
        for (const auto& tick : axisTicks(lo, span, 0)) width = std::max(width, tick.label.size());
        return width;
    };
    for (const double span : {.8, 1.55, 2.2, 2.7, 3.4}) {
        SCOPED_TRACE(span);
        expectGrid(axisTicks(70'023.66, span, 0), .25);
        EXPECT_EQ(widest(70'023.66, span), 9) << "70,024.25";
    }
    // Below the ordinary resolution, one width per decade of spacing: no 0.025 beside 0.02.
    for (const double span : {.15, .2, .25, .3, .35, .6}) {
        SCOPED_TRACE(span);
        EXPECT_EQ(widest(1.2, span), 4) << "1.24";
    }
}

// A symbol switch clears the heatmap's tick. The axis must forget the old symbol's, then
// take the new one's own when it arrives.
TEST(PriceAxisModel, AClearedTickIsForgottenAndASuppliedOneIsHonoredAgain) {
    PriceUnits::instance().clearForTest();
    GridViewState view;
    PriceAxisModel axis;
    axis.setViewportSize(1200.0, 900.0);
    axis.setGridViewState(&view);
    std::vector<AxisModel::TickSnapshot> ticks;
    const auto expectStep = [&](double step) {
        SCOPED_TRACE(step);
        axis.copyTicks(ticks);
        expectGrid(ticks, step);
    };
    view.setViewport(1, 2, 1150, 2120); // ETH
    axis.setProperty("tickSize", .2);
    expectStep(100);

    axis.setProperty("symbol", "FARTCOIN-USD");
    view.setViewport(1, 2, .0265, .1157);
    axis.copyTicks(ticks);
    EXPECT_TRUE(ticks.empty()) << "the fixture's old tick cannot label this range";
    axis.setProperty("tickSize", 0.0);
    EXPECT_EQ(axis.property("tickSize").toDouble(), 0);
    expectStep(.01);
    ASSERT_FALSE(ticks.empty());
    EXPECT_EQ(ticks.front().label, "0.03");
    view.setViewport(1, 2, .069, .073); // zoom without a tick
    expectStep(.0005);

    axis.setProperty("tickSize", .001); // the symbol's own rows: never finer than they are
    expectStep(.001);
    view.setViewport(1, 2, .0265, .1157);
    expectStep(.01);
    axis.setProperty("tickSize", .0001);
    expectStep(.01);
    view.setViewport(1, 2, .069, .073);
    expectStep(.0005);
    axis.setProperty("tickSize", 0.0);
    expectStep(.0005);
}

// Tick-only changes can round the same free price window differently. Keep the
// current camera's exact positions even when no visible role needs notification.
TEST(PriceAxisModel, TickOnlyChangeKeepsExactCurrentCameraPositions) {
    struct Camera final : chart::IChartCameraSource {
        GridViewState view;
        chart_raster::RasterCamera raster;
        chart_raster::RasterCamera rasterCameraNow(bool = true) const override { return raster; }
        GridViewState* getViewState() const override { return const_cast<GridViewState*>(&view); }
        double chartWidth() const override { return 640; }
        double chartHeight() const override { return 320; }
        void connectCameraChanged(QObject*, std::function<void()>) override {}
    } camera;
    struct Axis final : PriceAxisModel {
        explicit Axis(Camera& camera) {
            m_renderer = &camera;
            setViewportSize(640, 320);
            setGridViewState(&camera.view);
        }
    } axis(camera);
    chart_raster::RasterInputs in{1'000, 2'000, 99'900, 100'317, {}, 100, 10, 640, 320, 1};
    camera.raster = chart_raster::computeRaster(in, {});
    camera.view.setViewport(in.timeStart, in.timeEnd, in.minPrice, in.maxPrice);
    axis.setProperty("tickSize", 1.0);
    std::vector<AxisModel::TickSnapshot> before, after;
    axis.copyTicks(before);
    ASSERT_FALSE(before.empty());
    int notifications = 0;
    QObject::connect(&axis, &QAbstractItemModel::dataChanged, [&] { ++notifications; });
    in.tick = 25;
    camera.raster = chart_raster::computeRaster(in, camera.raster.step());
    ASSERT_TRUE(camera.raster.free);
    axis.recalculateTicks();
    axis.copyTicks(after);
    ASSERT_EQ(after.size(), before.size());
    bool roundingChanged = false;
    for (size_t i = 0; i < after.size(); ++i) {
        EXPECT_EQ(after[i].value, before[i].value);
        EXPECT_EQ(after[i].label, before[i].label);
        const double expected = camera.raster.yDev(after[i].value) / camera.raster.dpr;
        roundingChanged |= expected != before[i].position;
        EXPECT_DOUBLE_EQ(after[i].position, expected);
    }
    EXPECT_TRUE(roundingChanged) << "exercise the tick-dependent rounding of a free camera";
    EXPECT_EQ(notifications, 0) << "subpixel rounding does not churn QML bindings";
}

namespace {
struct ColumnAxis {
    GridViewState view;
    PriceAxisModel axis;
    explicit ColumnAxis(double tick, const QString& symbol = {}) {
        axis.setProperty("symbol", symbol);
        axis.setViewportSize(1200.0, 900.0);
        axis.setGridViewState(&view);
        axis.setProperty("tickSize", tick);
    }
    int chars(double lo, double hi, double close = 0) {
        if (close > 0) axis.setLastPrice(close);
        view.setViewport(1, 2, lo, hi);
        return axis.columnChars();
    }
};
} // namespace

// The column is sized for the prices it can show, at the precision its badges read them.
TEST(PriceAxisModel, ColumnHoldsTheLongestPriceInView) {
    auto& units = PriceUnits::instance();
    units.clearForTest();
    EXPECT_EQ(ColumnAxis(.0002).chars(.0265, .1157), 6) << "0.0265";
    EXPECT_EQ(ColumnAxis(.2).chars(100'061, 100'190), 9) << "100,190.0";
    EXPECT_EQ(ColumnAxis(.001).chars(-.145, .705), 6) << "-0.145";
    EXPECT_EQ(ColumnAxis(100).chars(-5300, -1300), 6) << "-5,300";
    EXPECT_EQ(ColumnAxis(1e-8, "PEPE-USD").chars(.000003, .000007), 10) << "0.00000300";
    units.observe("PEPE-USD", .00000504);
    EXPECT_EQ(ColumnAxis(1e-8, "PEPE-USD").chars(.000003, .000007), 4) << "3.00";
    units.clearForTest();
    // Without a tick: the drawn close's own digits, or the pointer's where a close zoom reads finer.
    EXPECT_EQ(ColumnAxis(0, "EQ:SCHG").chars(30, 36, 34.064), 6) << "34.064";
    EXPECT_EQ(ColumnAxis(0, "EQ:BRK-A").chars(4985, 5884, 5432.1), 8) << "5,432.10";
    EXPECT_EQ(ColumnAxis(0, "EQ:LOW").chars(.113, .134, .12345), 7) << "0.12345";
    EXPECT_EQ(ColumnAxis(0, "EQ:SCHG").chars(345, 345.1, 345.07), 8) << "345.0667";
    for (const char* btc : {"TICK:VOLUME:BTC-USD", "TICK:LIVE:BTC-USD", "TICK:BTC-USD", "BTC-USD"})
        EXPECT_EQ(ColumnAxis(0, btc).chars(100'000, 100'400, 100'123.45), 10) << btc << " 100,123.45";
    EXPECT_EQ(ColumnAxis(0, "FARTCOIN-USD").chars(.0265, .1157, .0715), 8) << "0.071500";
    EXPECT_EQ(ColumnAxis(0, "PEPE-USD").chars(.000003, .000007, .00000504), 12) << "0.0000050400";
}

// Far past the last price's own digits, and past the 1e-9 where a step once read as whole, the
// labels still fit the column. Widening the view gives the room back.
TEST(PriceAxisModel, ColumnHoldsTheLabelsOfTheClosestZoom) {
    PriceUnits::instance().clearForTest();
    for (const QString& symbol : {QString("EQ:PENNY"), QString("FARTCOIN-USD")}) {
        SCOPED_TRACE(symbol.toStdString());
        ColumnAxis penny(0, symbol);
        const int wide = penny.chars(.0715 - .032175, .0715 + .032175, .0715);
        EXPECT_EQ(wide, 8) << "0.071500";
        int previous = 0;
        for (const double r : {7.15e-5, 7.15e-6, 7.15e-7, 7.15e-8, 7.15e-9, 7.15e-10}) {
            SCOPED_TRACE(r);
            const int chars = penny.chars(.0715 - r, .0715 + r);
            std::vector<AxisModel::TickSnapshot> ticks;
            penny.axis.copyTicks(ticks);
            ASSERT_GE(ticks.size(), 2u);
            for (size_t i = 0; i < ticks.size(); ++i) {
                EXPECT_LE(ticks[i].label.size(), chars) << ticks[i].label.toStdString();
                EXPECT_TRUE(ticks[i].label.startsWith("0.071")) << ticks[i].label.toStdString();
                if (i > 0) EXPECT_NE(ticks[i].label, ticks[i - 1].label);
            }
            EXPECT_GT(chars, previous);
            previous = chars;
        }
        EXPECT_EQ(penny.chars(.0715 - .032175, .0715 + .032175), wide);
        // One decimal place of the pixel, back and forth.
        EXPECT_EQ(penny.chars(.0715, .0715 + 9.1e-9), 13);
        for (int i = 0; i < 3; ++i) {
            EXPECT_EQ(penny.chars(.0715, .0715 + 8.9e-9), 14);
            EXPECT_EQ(penny.chars(.0715, .0715 + 9.1e-9), 14);
        }
    }
}

// Before its tick arrives a pair's column holds its last price's own digits, not the fraction a
// pixel covers. Pans and refits keep that width, and the tick narrows it at once.
TEST(PriceAxisModel, ColumnIsSnugAndSteadyBeforeAPairsTickArrives) {
    PriceUnits::instance().clearForTest();
    ColumnAxis pair(0, "FARTCOIN-USD");
    EXPECT_EQ(pair.chars(.0265, .1157, .0715), 8) << "0.071500";
    for (const double shift : {.0003, .0041, -.0072}) EXPECT_EQ(pair.chars(.0265 + shift, .1157 + shift), 8);
    for (const double hi : {.11, .1134, .1171}) EXPECT_EQ(pair.chars(.02, hi), 8) << "a refit";
    EXPECT_EQ(pair.chars(.0265, .1157), 8);
    pair.axis.setProperty("tickSize", .0002);
    EXPECT_EQ(pair.axis.columnChars(), 6) << "0.1157";
    pair.axis.setProperty("tickSize", 0.0);
    EXPECT_EQ(pair.axis.columnChars(), 8);

    ColumnAxis replay(0, "TICK:BTC-USD");
    for (const double shift : {0., 3.3, 17.9, -41.7})
        EXPECT_EQ(replay.chars(100'980.1 + shift, 101'492.4 + shift, 101'234.56), 10) << "101,234.56";
}

// Without a tick the last price itself counts, wherever it lies in the view.
TEST(PriceAxisModel, ColumnFollowsTheLastPricesLengthUntilATickDecides) {
    PriceUnits::instance().clearForTest();
    ColumnAxis penny(0, "EQ:PENNY");
    int changes = 0;
    QObject::connect(&penny.axis, &PriceAxisModel::columnCharsChanged, [&] { ++changes; });
    EXPECT_EQ(penny.chars(-2, 23), 5) << "23.00";
    penny.axis.setLastPrice(.0715);
    EXPECT_EQ(penny.axis.columnChars(), 8) << "0.071500";
    EXPECT_EQ(changes, 1);
    for (const double price : {.0716, .0999, .1001, .0998, .1002}) penny.axis.setLastPrice(price);
    EXPECT_EQ(penny.axis.columnChars(), 8);
    EXPECT_EQ(changes, 1) << "trades across a digit keep the width";
    EXPECT_EQ(penny.chars(-2.3, 22.7), 8) << "a pan";
    penny.axis.setLastPrice(.00645);
    EXPECT_EQ(penny.axis.columnChars(), 9) << "0.0064500";
    penny.axis.setLastPrice(12.34);
    EXPECT_EQ(penny.axis.columnChars(), 6) << "12.340";
    penny.axis.setProperty("tickSize", .01);
    EXPECT_EQ(penny.axis.columnChars(), 5) << "22.70";
    changes = 0;
    penny.axis.setLastPrice(.00645);
    EXPECT_EQ(penny.axis.columnChars(), 5) << "a supplied tick writes it as 0.01";
    EXPECT_EQ(changes, 0);
}

// Trades that swing the view across a digit, a sign or a decimal place must not slide the
// candles back and forth. A view that is clearly shorter gives the room back.
TEST(PriceAxisModel, ColumnHoldsItsWidthAcrossABoundaryAndThenContracts) {
    PriceUnits::instance().clearForTest();
    ColumnAxis digits(.01);
    EXPECT_EQ(digits.chars(95, 99.5), 5);
    for (int i = 0; i < 3; ++i) {
        EXPECT_EQ(digits.chars(95, 100.5), 6);
        EXPECT_EQ(digits.chars(95, 99.5), 6);
    }
    EXPECT_EQ(digits.chars(50, 60), 5);

    ColumnAxis sign(.001);
    EXPECT_EQ(sign.chars(-.01, .1), 6);
    EXPECT_EQ(sign.chars(.001, .111), 6);
    EXPECT_EQ(sign.chars(.05, .15), 5);

    ColumnAxis decimals(0, "EQ:SCHG");
    EXPECT_EQ(decimals.chars(100, 109.1), 6);
    for (int i = 0; i < 3; ++i) {
        EXPECT_EQ(decimals.chars(100, 108.9), 7);
        EXPECT_EQ(decimals.chars(100, 109.1), 7);
    }
    EXPECT_EQ(decimals.chars(100, 130), 6);
}
