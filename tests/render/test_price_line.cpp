#include "chart/core/PriceLine.hpp"
#include <gtest/gtest.h>
#include <cmath>
#include <limits>

namespace pl = chart::price_line;

namespace {
// Rest camera: tick 1, 2 device px per row, price p at yDev = 200 - 2p (dpr 1).
chart_raster::RasterCamera camera(double dpr = 1, int widthDev = 100, int heightDev = 80) {
    chart_raster::RasterCamera cam;
    cam.valid = true;
    cam.dpr = dpr;
    cam.rowPx = 2; cam.colPx = 10;
    cam.rowPxF = 2; cam.colPxF = 10;
    cam.tick = 1; cam.tfMs = 1000;
    cam.topRowIndex = 100; cam.topF = 200;
    cam.widthDev = widthDev; cam.heightDev = heightDev;
    cam.drawnMaxPrice = 100; cam.drawnMinPrice = 100 - heightDev / 2.0;
    return cam;
}
bool whole(double v) { return v == std::floor(v); }
}

TEST(PriceLine, PriceMapsToTheBlockOfWholeDeviceRowsCentredOnItsRow) {
    const pl::Style style;
    // y = 20 exactly: an even diameter sits on the row boundary, rows 19 and 20.
    auto dots = pl::layout(camera(), 90, 80, style, true);
    ASSERT_GT(dots.count, 0);
    EXPECT_EQ(dots.diameterDev, 2);
    EXPECT_DOUBLE_EQ(dots.centreYDev, 20);
    // y = 20.6: the nearest boundary is 21; the block never straddles a half pixel.
    dots = pl::layout(camera(), 89.7, 80, style, true);
    EXPECT_DOUBLE_EQ(dots.centreYDev, 21);
    EXPECT_TRUE(whole(dots.centreYDev - dots.diameterDev * 0.5));
    // An odd diameter covers the row the price is in and one row either side.
    dots = pl::layout(camera(), 89.85, 80, {3, 6, 1}, true); // y = 20.3
    EXPECT_EQ(dots.diameterDev, 3);
    EXPECT_DOUBLE_EQ(dots.centreYDev, 20.5);
    EXPECT_TRUE(whole(dots.centreYDev - 1.5));
}

TEST(PriceLine, HighDensityScreensSnapInDevicePixels) {
    auto cam = camera(2, 200, 160);
    cam.rowPxF = 4; cam.rowPx = 4; cam.topF = 400; // yDev = 400 - 4p
    const auto dots = pl::layout(cam, 89.9, 160, {}, true); // y = 40.4
    EXPECT_EQ(dots.diameterDev, 4);
    EXPECT_EQ(dots.stepDev, 8);
    EXPECT_DOUBLE_EQ(dots.centreYDev, 40);
    EXPECT_TRUE(whole(dots.centreYDev - 2));
}

TEST(PriceLine, AGlidingPriceAxisKeepsTheContinuousRowLikeTheCandles) {
    const auto dots = pl::layout(camera(), 89.7, 80, {}, false);
    ASSERT_GT(dots.count, 0);
    EXPECT_DOUBLE_EQ(dots.centreYDev, 200 - 2 * 89.7);
}

TEST(PriceLine, HiddenOutsideTheVisiblePricesAndThePlot) {
    const pl::Style style;
    EXPECT_EQ(pl::layout(camera(), 100.5, 80, style, true).count, 0); // above the top edge (y < 0)
    EXPECT_GT(pl::layout(camera(), 100, 80, style, true).count, 0);   // on the top edge
    EXPECT_EQ(pl::layout(camera(), 60, 80, style, true).count, 0);    // y = 80: the bottom edge, outside
    EXPECT_GT(pl::layout(camera(), 60.5, 80, style, true).count, 0);  // y = 79
    // The CVD strip and flow footer are not the price plot.
    EXPECT_EQ(pl::layout(camera(), 70, 50, style, true).count, 0);    // y = 60 below a 50 px plot
    EXPECT_GT(pl::layout(camera(), 76, 50, style, true).count, 0);    // y = 48
    // At the edges the block stays inside the plot.
    auto top = pl::layout(camera(), 100, 80, style, true);
    EXPECT_GE(top.centreYDev - top.diameterDev * 0.5, 0);
    auto bottom = pl::layout(camera(), 76, 49, style, true);
    EXPECT_LE(bottom.centreYDev + bottom.diameterDev * 0.5, 49);
}

TEST(PriceLine, HiddenWithNoPriceOrNoCamera) {
    const pl::Style style;
    EXPECT_EQ(pl::layout(camera(), 0, 80, style, true).count, 0); // no trade yet (a new symbol)
    EXPECT_EQ(pl::layout(camera(), -5, 80, style, true).count, 0);
    EXPECT_EQ(pl::layout(camera(), std::numeric_limits<double>::quiet_NaN(), 80, style, true).count, 0);
    EXPECT_EQ(pl::layout(camera(), std::numeric_limits<double>::infinity(), 80, style, true).count, 0);
    auto invalid = camera();
    invalid.valid = false;
    EXPECT_EQ(pl::layout(invalid, 90, 80, style, true).count, 0);
}

TEST(PriceLine, DotPatternFillsThePlotWidthWithRoundDotsInsideIt) {
    auto dots = pl::pattern(100, 1, {});
    EXPECT_EQ(dots.diameterDev, 2);
    EXPECT_EQ(dots.stepDev, 4);
    EXPECT_EQ(dots.count, 25);
    EXPECT_DOUBLE_EQ(dots.centreXDev(0), 1);
    EXPECT_DOUBLE_EQ(dots.centreXDev(1) - dots.centreXDev(0), 4);
    EXPECT_LE(dots.centreXDev(dots.count - 1) + dots.diameterDev * 0.5, 100);
    EXPECT_GT(dots.centreXDev(dots.count - 1) + dots.stepDev, 100 - dots.diameterDev * 0.5); // no room for one more
    // Logical sizes scale with the device pixel ratio.
    dots = pl::pattern(200, 2, {});
    EXPECT_EQ(dots.diameterDev, 4);
    EXPECT_EQ(dots.stepDev, 8);
    EXPECT_EQ(dots.count, 25);
    // Dots never touch: a spacing at or below the diameter keeps one pixel between them.
    dots = pl::pattern(100, 1, {3, 2, 1});
    EXPECT_EQ(dots.stepDev, 4);
    EXPECT_EQ(pl::pattern(1, 1, {}).count, 0); // narrower than one dot
    EXPECT_EQ(pl::pattern(2, 1, {}).count, 1);
}

TEST(PriceLine, EnvironmentKnobsFallBackToDefaultsWhenInvalid) {
    const pl::Style d;
    EXPECT_EQ(pl::parseStyle(nullptr, nullptr, nullptr), d);
    EXPECT_EQ(pl::parseStyle("", "", ""), d);
    EXPECT_EQ(pl::parseStyle("3", "6", "0.5"), (pl::Style{3, 6, 0.5}));
    EXPECT_EQ(pl::parseStyle("2.5x", "nan", "1.5"), d);
    EXPECT_EQ(pl::parseStyle("0", "-4", "inf"), d);
    EXPECT_EQ(pl::parseStyle("100", "1000", "-0.1"), d);
}

TEST(PriceLine, FractionalDensityScreensStillCoverWholeDevicePixels) {
    for (const double dpr : {1.25, 1.5}) {
        auto cam = camera(dpr, 125, 100);
        for (const double price : {89.85, 89.7, 89.55, 95.123}) {
            SCOPED_TRACE(testing::Message() << "dpr=" << dpr << " price=" << price);
            const auto dots = pl::layout(cam, price, 100, {}, true);
            ASSERT_GT(dots.count, 0);
            EXPECT_EQ(dots.diameterDev, 3); // 2 logical px: 2.5 and 3 device px round to 3
            const double top = dots.centreYDev - dots.diameterDev * 0.5;
            EXPECT_TRUE(whole(top));
            const double y = cam.yDev(price);
            EXPECT_LE(top, y);
            EXPECT_GT(top + dots.diameterDev, y); // the price's row is inside the block
            EXPECT_TRUE(whole(dots.centreXDev(1) - dots.diameterDev * 0.5));
        }
    }
}
