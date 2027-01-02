#include <gtest/gtest.h>
#include "../support/TestPaths.hpp"

#include "chart/core/Crosshair.hpp"
#include "chart/layers/CrosshairBadge.hpp"
#include "render/AxisLayout.hpp"
#include "render/AxisTextService.hpp"
#include "render/GridViewState.hpp"
#include "models/PriceAxisModel.hpp"
#include "models/PriceUnits.hpp"
#include "render/ChartTextLayout.hpp"
#include <algorithm>
#include <cmath>
#include <string_view>

namespace {

ChartTextAtlas buildAtlas() {
    ChartTextAtlas atlas;
    ChartTextAtlas::BuildParams params;
    params.fontPath =
        testpaths::qsource() +
        QStringLiteral("/resources/fonts/RobotoMono/RobotoMono-Regular.ttf");
    params.charset = QStringLiteral(
        " 0123456789.+-,:/$ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz");
    params.fontPx = 48;
    params.pxRange = 4.0f;
    EXPECT_TRUE(atlas.build(params));
    return atlas;
}

TEST(AxisLayout, ResolveEffectiveAxisLabelPx_PrefersEnvThenConfigThenAuto) {
    EXPECT_EQ(AxisLayout::resolveEffectiveAxisLabelPx(110.0, 0, 0), 15);
    EXPECT_EQ(AxisLayout::resolveEffectiveAxisLabelPx(96.0, 14, 0), 14);
    EXPECT_EQ(AxisLayout::resolveEffectiveAxisLabelPx(96.0, 12, 15), 15);
    EXPECT_EQ(AxisLayout::resolveEffectiveAxisLabelPx(96.0, 30, 0), 15);
}

TEST(AxisLayout, AxisInkUsesSecondaryTextColour) {
    EXPECT_EQ(AxisTextService::textColor(), QColor("#B6C2CF"));
}

// The column holds every label whole and is no wider than its longest price needs. The unit
// tag can ask for more, and a source that goes away leaves the width where it was.
TEST(AxisLayout, PriceColumnFitsTheLongestPriceAndKeepsItsWidthWithoutASource) {
    const ChartTextAtlas atlas = buildAtlas();
    struct Case { double min, range, tick; };
    int shortest = 1000, longest = 0;
    for (const Case& c : {Case{83000, 1600, 0.01}, Case{84080, 20, 0.01}, Case{1'234'000, 2000, 1},
                          Case{0.01234, .0005, .000001}, Case{.0265, .0892, .0002}, Case{-5300, 4000, 100},
                          Case{.0715 - 7.15e-9, 1.43e-8, 0}}) {
        SCOPED_TRACE(c.min);
        GridViewState view;
        PriceAxisModel axis;
        axis.setViewportSize(1200.0, 900.0);
        axis.setGridViewState(&view);
        axis.setProperty("tickSize", c.tick);
        view.setViewport(1, 2, c.min, c.min + c.range);
        std::vector<AxisModel::TickSnapshot> ticks;
        axis.copyTicks(ticks);
        ASSERT_GE(ticks.size(), 2u);

        AxisTextService axes(atlas);
        axes.setPriceAxisSource(&axis);
        const float scale = float(axes.effectiveAxisLabelPx()) / float(atlas.fontPx());
        const int column = axes.priceAxisWidthPx();
        EXPECT_EQ(column, AxisLayout::measurePriceAxisWidthPx(atlas, scale, {QString(axis.columnChars(), u'0')}));
        EXPECT_EQ(axes.renderPriceAxisWidth(), column);
        const QRectF safe = AxisLayout::priceLabelRect(400, 900, 0, column);
        for (const auto& tick : ticks) {
            EXPECT_LE(tick.label.size(), axis.columnChars()) << tick.label.toStdString();
            ChartTextRun run;
            run.text = tick.label;
            run.anchor = {safe.right() - 1, 450};
            run.scale = scale;
            run.hAlign = ChartTextRun::HorizontalAlign::Right;
            run.vAlign = ChartTextRun::VerticalAlign::Center;
            run.useStableMetrics = run.pixelSnap = true;
            EXPECT_TRUE(AxisLayout::runFitsRect(atlas, run, safe)) << tick.label.toStdString();
        }
        shortest = std::min(shortest, column);
        longest = std::max(longest, column);

        EXPECT_TRUE(axis.setProperty("minimumColumnWidth", column + 13));
        EXPECT_EQ(axes.priceAxisWidthPx(), column + 13);
        EXPECT_EQ(axes.renderPriceAxisWidth(), column + 13);
        EXPECT_TRUE(axis.setProperty("minimumColumnWidth", 0));
        EXPECT_EQ(axes.priceAxisWidthPx(), column);
        axes.setPriceAxisSource(nullptr);
        EXPECT_EQ(axes.priceAxisWidthPx(), column);
    }
    EXPECT_LT(shortest, 69) << "narrower than the P/L/M buttons";
    EXPECT_GT(longest, shortest + 15);
}

// A short price costs its own text and the inset, nothing held for marks that are off.
TEST(AxisLayout, ShortPricesTakeOnlyTheirOwnWidth) {
    const ChartTextAtlas atlas = buildAtlas();
    std::vector<int> widths;
    struct Case { double min, range, tick; const char* text; };
    for (const Case& c : {Case{110, 50, 1, "000"}, Case{11, 5, .1, "00.0"}, Case{1200, 500, 1, "0,000"},
                          Case{.0265, .0892, .0002, "0.0000"}}) {
        SCOPED_TRACE(c.text);
        GridViewState view;
        PriceAxisModel axis;
        axis.setViewportSize(1200.0, 900.0);
        axis.setGridViewState(&view);
        axis.setProperty("tickSize", c.tick);
        view.setViewport(1, 2, c.min, c.min + c.range);
        AxisTextService axes(atlas);
        axes.setPriceAxisSource(&axis);
        ChartTextRun run;
        run.text = c.text;
        run.scale = float(axes.effectiveAxisLabelPx()) / float(atlas.fontPx());
        run.useStableMetrics = true;
        QRectF text;
        ASSERT_TRUE(ChartTextLayout::measureRunRect(atlas, run, text));
        const int column = axes.priceAxisWidthPx();
        EXPECT_NEAR(column, text.width() + 12, 1.01);
        if (!widths.empty()) EXPECT_GT(column, widths.back());
        widths.push_back(column);

        axis.setCountdownChars(7); // "12:34:56" at its smaller size
        EXPECT_GE(axes.priceAxisWidthPx(), widths.front() + 24);
        axis.setCountdownChars(0);
        EXPECT_EQ(axes.priceAxisWidthPx(), column);
    }
    EXPECT_LT(widths.front(), 45) << "three digits";
}

// A finer tick can leave every label as it was. The pointer's price still grows by a digit.
TEST(AxisLayout, PriceColumnFollowsATickThatChangesNoLabel) {
    const ChartTextAtlas atlas = buildAtlas();
    GridViewState view;
    PriceAxisModel axis;
    axis.setViewportSize(1200.0, 900.0);
    axis.setGridViewState(&view);
    axis.setProperty("tickSize", .0002);
    view.setViewport(1, 2, .0265, .1157);
    AxisTextService axes(atlas);
    axes.setPriceAxisSource(&axis);
    const int coarse = axes.priceAxisWidthPx();
    int labelChanges = 0;
    QObject::connect(&axis, &QAbstractItemModel::dataChanged, [&] { ++labelChanges; });
    axis.setProperty("tickSize", .00001);
    EXPECT_GT(axes.priceAxisWidthPx(), coarse);
    axis.setProperty("tickSize", .0002);
    EXPECT_EQ(axes.priceAxisWidthPx(), coarse) << "and gives the room back";
    EXPECT_EQ(labelChanges, 0);
}

// The pointer's price fits beside the plot at every label size, down to the closest zoom.
TEST(AxisLayout, PriceColumnHoldsThePointersFinestPrice) {
    const ChartTextAtlas atlas = buildAtlas();
    chart::CrosshairBadge badge;
    for (const int px : {AxisLayout::kAutoAxisLabelMinPx, AxisLayout::kAutoAxisLabelBasePx, AxisLayout::kAutoAxisLabelMaxPx}) {
        GridViewState view;
        PriceAxisModel axis;
        axis.setProperty("symbol", "EQ:PENNY");
        axis.setViewportSize(1200.0, 900.0);
        axis.setGridViewState(&view);
        AxisTextService axes(atlas);
        axes.setAxisLabelPxOverride(px);
        axes.setPriceAxisSource(&axis);
        const float scale = float(px) / float(atlas.fontPx());
        int wide = 0, previous = 0;
        for (const double r : {3.2e-2, 7.15e-7, 7.15e-8, 7.15e-9, 7.15e-10, 3.2e-2}) {
            SCOPED_TRACE(testing::Message() << px << " px, " << r);
            view.setViewport(1, 2, .0715 - r, .0715 + r);
            char text[chart::crosshair::kTextCap];
            const double step = std::pow(10.0, std::floor(std::log10(2 * r / 900)));
            const int n = chart::crosshair::formatPrice(.0715 - r / 2, step, {}, text);
            const auto size = badge.measure(atlas, {text, size_t(n)}, scale);
            ASSERT_FALSE(size.isEmpty());
            EXPECT_LE(size.width(), axes.priceAxisWidthPx() - 1) << text;
            if (!wide) wide = axes.priceAxisWidthPx();
            else if (r < 1e-2) EXPECT_GT(axes.priceAxisWidthPx(), previous);
            previous = axes.priceAxisWidthPx();
        }
        EXPECT_EQ(previous, wide);
    }
}

// The plot resizes while a new width is announced and can need another one. The second is
// announced after the first, never inside it: nested, QML reports a binding loop.
TEST(AxisLayout, AWidthThatChangesAnotherWidthIsAnnouncedAfterIt) {
    const ChartTextAtlas atlas = buildAtlas();
    GridViewState view;
    PriceAxisModel axis;
    axis.setViewportSize(1200.0, 900.0);
    axis.setGridViewState(&view);
    axis.setProperty("tickSize", .01);
    view.setViewport(1, 2, 50, 60);
    AxisTextService axes(atlas);
    axes.setPriceAxisSource(&axis);
    int depth = 0, deepest = 0, announced = 0;
    QObject::connect(&axes, &AxisTextService::layoutChanged, [&] {
        deepest = std::max(deepest, ++depth);
        if (++announced == 1) view.setViewport(1, 2, 1'000'000, 1'000'010);
        --depth;
    });
    view.setViewport(1, 2, 10'000, 10'010);
    EXPECT_EQ(announced, 2);
    EXPECT_EQ(deepest, 1);
    const float scale = float(axes.effectiveAxisLabelPx()) / float(atlas.fontPx());
    EXPECT_EQ(axes.priceAxisWidthPx(),
              AxisLayout::measurePriceAxisWidthPx(atlas, scale, {QString(axis.columnChars(), u'0')}));
    EXPECT_EQ(axis.columnChars(), 12) << "1,000,010.00";
}

// The unit tag asks for its own column as QML does. A switch to or from a scaled symbol is one
// change of width, not a passage through a narrower column.
TEST(AxisLayout, AScaledSymbolTradesItsTagForLabelsInOneStep) {
    const ChartTextAtlas atlas = buildAtlas();
    auto& units = PriceUnits::instance();
    units.clearForTest();
    units.observe("PEPE-USD", .00000504);
    GridViewState view;
    PriceAxisModel axis;
    axis.setProperty("symbol", "PEPE-USD");
    axis.setViewportSize(1200.0, 900.0);
    axis.setGridViewState(&view);
    axis.setProperty("tickSize", 1e-8);
    view.setViewport(1, 2, .000003, .000007);
    constexpr int tag = 70;
    axis.setProperty("minimumColumnWidth", tag);
    QObject::connect(&axis, &PriceAxisModel::unitChanged, [&] {
        axis.setProperty("minimumColumnWidth", axis.property("unitLabel").toString().isEmpty() ? 0 : tag);
    });
    AxisTextService axes(atlas);
    axes.setPriceAxisSource(&axis);
    ASSERT_EQ(axes.priceAxisWidthPx(), tag);
    std::vector<int> widths;
    QObject::connect(&axes, &AxisTextService::layoutChanged, [&] { widths.push_back(axes.priceAxisWidthPx()); });
    axis.setProperty("symbol", "BTC-USD");
    ASSERT_EQ(widths.size(), 1u);
    EXPECT_GT(widths.front(), tag);
    axis.setProperty("symbol", "PEPE-USD");
    ASSERT_EQ(widths.size(), 2u);
    EXPECT_EQ(widths.back(), tag);
    units.clearForTest();
}

TEST(AxisLayout, MeasurePriceAxisWidthPx_TracksLabelMagnitudeWithHysteresis) {
    const ChartTextAtlas atlas = buildAtlas();
    const float axisScale = 13.0f / static_cast<float>(atlas.fontPx());

    const int smallWidth = AxisLayout::measurePriceAxisWidthPx(
        atlas, axisScale, {QStringLiteral("$1.50"), QStringLiteral("$0.00")});
    const int largeWidth = AxisLayout::measurePriceAxisWidthPx(
        atlas, axisScale, {QStringLiteral("$70750.0"), QStringLiteral("$70660.0")});

    EXPECT_GT(smallWidth, 12) << "more than the inset";
    EXPECT_LT(smallWidth, largeWidth);
    EXPECT_EQ(AxisLayout::applyDimensionHysteresis(largeWidth, largeWidth - 3),
              largeWidth);
    EXPECT_EQ(AxisLayout::applyDimensionHysteresis(largeWidth, largeWidth - 4),
              largeWidth - 4);
}

TEST(AxisLayout, MeasureTimeAxisHeightPx_UsesLineHeightAndClamp) {
    const ChartTextAtlas atlas = buildAtlas();
    const float axisScale = 13.0f / static_cast<float>(atlas.fontPx());

    const int timeHeight = AxisLayout::measureTimeAxisHeightPx(atlas, axisScale);
    EXPECT_GE(timeHeight, AxisLayout::kTimeAxisMinHeightPx);
    EXPECT_LE(timeHeight, AxisLayout::kTimeAxisMaxHeightPx);
}

TEST(AxisLayout, RunFitsRect_RejectsCornerOverlapForTimeAndPrice) {
    const ChartTextAtlas atlas = buildAtlas();
    const float axisScale = 13.0f / static_cast<float>(atlas.fontPx());

    ChartTextRun priceRun;
    priceRun.text = QStringLiteral("$70750.0");
    priceRun.anchor = QPointF(204.0, 12.0);
    priceRun.scale = axisScale;
    priceRun.hAlign = ChartTextRun::HorizontalAlign::Left;
    priceRun.vAlign = ChartTextRun::VerticalAlign::Center;
    priceRun.useStableMetrics = true;
    priceRun.pixelSnap = true;

    QRectF priceBounds;
    ASSERT_TRUE(ChartTextLayout::measureRunRect(atlas, priceRun, priceBounds));
    const QRectF priceRect = priceBounds.adjusted(-1.0, -1.0, 1.0, 1.0);
    EXPECT_TRUE(AxisLayout::runFitsRect(atlas, priceRun, priceRect));

    priceRun.anchor.setY(2.0);
    EXPECT_FALSE(AxisLayout::runFitsRect(atlas, priceRun, priceRect));

    ChartTextRun timeRun;
    timeRun.text = QStringLiteral("HH:mm");
    timeRun.anchor = QPointF(200.0, 194.0);
    timeRun.scale = axisScale;
    timeRun.hAlign = ChartTextRun::HorizontalAlign::Center;
    timeRun.vAlign = ChartTextRun::VerticalAlign::Center;
    timeRun.useStableMetrics = true;
    timeRun.pixelSnap = true;

    QRectF timeBounds;
    ASSERT_TRUE(ChartTextLayout::measureRunRect(atlas, timeRun, timeBounds));
    const QRectF timeRect = timeBounds.adjusted(-1.0, -1.0, 1.0, 1.0);
    EXPECT_TRUE(AxisLayout::runFitsRect(atlas, timeRun, timeRect));

    timeRun.anchor.setX(198.0);
    EXPECT_FALSE(AxisLayout::runFitsRect(atlas, timeRun, timeRect));
}

} // namespace
