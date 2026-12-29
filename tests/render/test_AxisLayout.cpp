#include <gtest/gtest.h>
#include "../support/TestPaths.hpp"

#include "render/AxisLayout.hpp"
#include "render/AxisTextService.hpp"
#include "render/GridViewState.hpp"
#include "models/PriceAxisModel.hpp"
#include "render/ChartTextLayout.hpp"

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

// A grouped label uses exactly the digits printed on the chart. The corner controls
// can ask for a wider column, and all three badges and the ticks share that width.
TEST(AxisLayout, PriceColumnMeasuresDrawnLabelsAndFollowsTheActualCorner) {
    const ChartTextAtlas atlas = buildAtlas();
    struct Case { double min, range, tick; };
    for (const Case& c : {Case{83000, 1600, 0.01}, Case{84080, 20, 0.01},
                          Case{1'234'000, 2000, 1}, Case{0.01234, .0005, .000001}}) {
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
        EXPECT_FALSE(ticks.front().label.contains('$'));
        EXPECT_EQ(ticks.front().label.contains(','), c.min >= 1000);
        std::vector<QString> drawn;
        for (const auto& tick : ticks) drawn.push_back(tick.label);

        AxisTextService axes(atlas);
        axes.refreshAxisLayout();
        const int initialPx = axes.priceAxisWidthPx();
        const float scale = float(axes.effectiveAxisLabelPx()) / float(atlas.fontPx());
        axes.setPriceAxisSource(&axis);
        const int drawnPx = AxisLayout::measurePriceAxisWidthPx(atlas, scale, drawn, initialPx);
        EXPECT_EQ(axes.priceAxisWidthPx(), drawnPx);
        EXPECT_TRUE(axis.setProperty("minimumColumnWidth", drawnPx + 13));
        EXPECT_EQ(axes.priceAxisWidthPx(), drawnPx + 13);
        EXPECT_EQ(axes.renderPriceAxisWidth(), drawnPx + 13);
        EXPECT_TRUE(axis.setProperty("minimumColumnWidth", 0));
        EXPECT_EQ(axes.priceAxisWidthPx(), drawnPx);
    }
}

TEST(AxisLayout, MeasurePriceAxisWidthPx_TracksLabelMagnitudeWithHysteresis) {
    const ChartTextAtlas atlas = buildAtlas();
    const float axisScale = 13.0f / static_cast<float>(atlas.fontPx());

    const int smallWidth = AxisLayout::measurePriceAxisWidthPx(
        atlas, axisScale, {QStringLiteral("$1.50"), QStringLiteral("$0.00")});
    const int largeWidth = AxisLayout::measurePriceAxisWidthPx(
        atlas, axisScale, {QStringLiteral("$70750.0"), QStringLiteral("$70660.0")});

    EXPECT_GE(smallWidth, AxisLayout::kPriceAxisMinWidthPx);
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
