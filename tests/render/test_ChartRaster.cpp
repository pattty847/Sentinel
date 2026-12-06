// Whole-pixel chart mapping: the raster camera (render/ChartRaster.hpp) puts column edges,
// and row edges of a whole-row view, on device pixel edges; any other stored price span
// rests free on exactly the stored window. It moves a drag by whole device pixels, steps
// the integer pixels per row/column with a 0.1 px band, keeps the zoom anchor across a
// step, follows the device pixel ratio, never draws 0 px cells, commits a drag exactly as
// drawn (with GridViewState) and fits price on integer pixels per row. Pure CPU.
#include "render/ChartRaster.hpp"
#include "render/GridViewState.hpp"
#include "heatmap/HeatmapSpanPlanner.hpp"
#include "../support/TestPaths.hpp"
#include <QFile>
#include <regex>
#include <iostream>
#include <iomanip>

#include <QCoreApplication>
#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <random>
#include <vector>

namespace {
using namespace chart_raster;
constexpr int64_t kMinute = 60'000;
constexpr int64_t kEpoch = 1'790'000'000'000; // 2026

double fracDistance(double v) { return std::abs(v - std::round(v)); }

// A view of `rowsPx` device px per row and `colsPx` per column over the item.
RasterInputs viewOf(double rowsPx, double colsPx, double tick, double tfMs, double w, double h, double dpr,
                    double topPrice = 100'000.0, int64_t start = kEpoch + 7 * kMinute / 3) {
    RasterInputs in;
    in.tfMs = tfMs;
    in.tick = tick;
    in.itemWidthLogical = w;
    in.itemHeightLogical = h;
    in.dpr = dpr;
    const double heightDev = devicePixels(h, dpr), widthDev = devicePixels(w, dpr);
    in.maxPrice = topPrice;
    in.minPrice = topPrice - heightDev * tick / rowsPx;
    in.timeStart = start;
    in.timeEnd = start + int64_t(std::llround(widthDev * tfMs / colsPx));
    return in;
}

// A1: 2,000 random whole-row views (preset ticks across BTC/ETH/PEPE price scales,
// timeframes, dpr 1 and 2, sizes, anchors, drags, hysteresis states): every row edge and
// every column edge of the camera and of its TimeAxisMapping is on a whole device pixel.
TEST(ChartRaster, A1_RowAndColumnEdgesLandOnDevicePixels) {
    std::mt19937_64 rng(20261008);
    auto uniform = [&](double lo, double hi) { return std::uniform_real_distribution<double>(lo, hi)(rng); };
    const double ladder[] = {1, 2, 2.5, 5};
    const int64_t tfs[] = {1'000, 60'000, 300'000, 3'600'000};
    struct Scale { double price; int lo, hi; } scales[] = {{100'000, -2, 1}, {3'000, -2, 0}, {0.00001, -9, -7}};
    int checked = 0;
    for (int i = 0; i < 2000; ++i) {
        const Scale scale = scales[i % 3];
        const int exponent = scale.lo + int(rng() % uint64_t(scale.hi - scale.lo + 1));
        const double tick = ladder[rng() % 4] * std::pow(10.0, exponent);
        const double tf = double(tfs[rng() % 4]);
        const double dpr = (rng() % 2) ? 2.0 : 1.0;
        const double w = std::round(uniform(200, 2000) * 2) / 2, h = std::round(uniform(100, 1200) * 2) / 2;
        auto in = viewOf(double(1 + rng() % 40), uniform(1.0, 160.0), tick, tf, w, h, dpr,
                         scale.price * uniform(0.9, 1.1), kEpoch + int64_t(uniform(0, 1e9)));
        in.anchorFracX = uniform(0, 1);
        in.anchorFracY = uniform(0, 1);
        in.dragLogicalPx = QPointF(uniform(-50, 50), uniform(-50, 50));
        const RasterStep prev{int(rng() % 4) ? int(rng() % 40) : 0, int(rng() % 4) ? int(rng() % 160) : 0};
        const RasterCamera cam = computeRaster(in, prev);
        ASSERT_TRUE(cam.valid) << "i=" << i;
        ASSERT_FALSE(cam.free) << "i=" << i << " a whole-row view rests on whole rows";
        const TimeAxisMapping map = toMapping(cam);
        ASSERT_TRUE(map.valid);
        SCOPED_TRACE(testing::Message() << "i=" << i << " tick=" << tick << " tf=" << tf << " dpr=" << dpr
                                        << " P=" << cam.rowPx << " C=" << cam.colPx);
        const int64_t b0 = int64_t(std::floor(cam.drawnMinPrice / tick)) - 1;
        const int64_t b1 = int64_t(std::ceil(cam.drawnMaxPrice / tick)) + 1;
        for (int64_t b = b0; b <= b1; b += std::max<int64_t>(1, (b1 - b0) / 37)) {
            const double price = double(b) * tick;
            ASSERT_LT(fracDistance(cam.yDev(price)), 1e-6) << "row edge b=" << b << " y=" << cam.yDev(price);
            ASSERT_LT(fracDistance(map.priceToScreenY(price) * dpr), 1e-6) << "mapping row edge b=" << b;
            ++checked;
        }
        const int64_t k0 = int64_t(std::floor(cam.drawnStartMs / tf)) - 1;
        const int64_t k1 = int64_t(std::ceil(cam.drawnEndMs / tf)) + 1;
        for (int64_t k = k0; k <= k1; k += std::max<int64_t>(1, (k1 - k0) / 37)) {
            const double t = double(k) * tf;
            ASSERT_LT(fracDistance(cam.xDev(t)), 1e-6) << "column edge k=" << k << " x=" << cam.xDev(t);
            ASSERT_LT(fracDistance(map.timeToScreenX(t) * dpr), 1e-6) << "mapping column edge k=" << k;
            ++checked;
        }
        // The drawn window is the device-integer surface (its ms bounds are doubles at
        // epoch scale: ~1e-4 ms of rounding, far below a pixel).
        EXPECT_NEAR(cam.yDev(cam.drawnMaxPrice), 0.0, 1e-6);
        EXPECT_NEAR(cam.yDev(cam.drawnMinPrice), double(cam.heightDev), 1e-6);
        EXPECT_NEAR(cam.xDev(cam.drawnStartMs), 0.0, 1e-4);
        EXPECT_NEAR(cam.xDev(cam.drawnEndMs), double(cam.widthDev), 1e-4);
        EXPECT_DOUBLE_EQ(map.cellH * dpr, double(cam.rowPx));
        EXPECT_DOUBLE_EQ(map.cellW * dpr, double(cam.colPx));
    }
    EXPECT_GT(checked, 100'000);
}

// A2: a drag of 0.07 logical px steps at dpr 2 moves the picture by exactly
// llround(drag * dpr) device pixels in m and n, P and C never change, every row is P tall.
TEST(ChartRaster, A2_ADragMovesByWholeDevicePixels) {
    const RasterInputs base = viewOf(2.0, 16.4, 1.0, double(kMinute), 640, 320, 2.0);
    const RasterCamera still = computeRaster(base, {});
    ASSERT_TRUE(still.valid);
    ASSERT_EQ(still.rowPx, 2);
    ASSERT_EQ(still.colPx, 16);
    RasterStep prev = still.step();
    int moves = 0;
    for (int i = 1; i <= 500; ++i) {
        RasterInputs in = base;
        in.dragLogicalPx = QPointF(0.07 * i, -0.07 * i * 0.6);
        const RasterCamera cam = computeRaster(in, prev);
        ASSERT_TRUE(cam.valid);
        EXPECT_EQ(cam.rowPx, still.rowPx) << "step " << i;
        EXPECT_EQ(cam.colPx, still.colPx) << "step " << i;
        EXPECT_EQ(still.leftColIndex - cam.leftColIndex, std::llround(in.dragLogicalPx.x() * 2.0)) << "step " << i;
        EXPECT_EQ(cam.topRowIndex - still.topRowIndex, std::llround(in.dragLogicalPx.y() * 2.0)) << "step " << i;
        const double b = std::floor(cam.drawnMaxPrice) - 3;
        for (int r = 0; r < 20; ++r)
            EXPECT_DOUBLE_EQ(cam.yDev(b - r - 1) - cam.yDev(b - r), double(cam.rowPx)) << "step " << i;
        moves += cam.leftColIndex != still.leftColIndex;
        prev = cam.step();
    }
    EXPECT_GT(moves, 400);
}

// A3: the integer step band: a slow zoom 2.0 -> 3.0 -> 2.0 steps once each way, at
// 2.6 and 2.4; jitter around 2.5 never flips.
TEST(ChartRaster, A3_TheStepBandHoldsTheIntegerAcrossTheHalf) {
    const double h = 300;
    auto rowsAt = [&](double r, RasterStep prev) {
        return computeRaster(viewOf(r, 16, 1.0, double(kMinute), 640, h, 1.0), prev);
    };
    RasterStep prev{};
    std::vector<std::pair<double, int>> flips; // r at which P changed, new P
    int last = 0;
    auto visit = [&](double r) {
        const RasterCamera cam = rowsAt(r, prev);
        ASSERT_TRUE(cam.valid);
        if (last && cam.rowPx != last) flips.push_back({r, cam.rowPx});
        last = cam.rowPx;
        prev = cam.step();
    };
    for (int i = 0; i <= 100; ++i) visit(2.0 + 0.01 * i);
    for (int i = 100; i >= 0; --i) visit(2.0 + 0.01 * i);
    ASSERT_EQ(flips.size(), 2u);
    EXPECT_EQ(flips[0].second, 3);
    EXPECT_GE(flips[0].first, 2.6 - 1e-9) << "2 -> 3 only beyond 2.5 + 0.1";
    EXPECT_LE(flips[0].first, 2.61 + 1e-9);
    EXPECT_EQ(flips[1].second, 2);
    EXPECT_LE(flips[1].first, 2.4 + 1e-9) << "3 -> 2 only below 2.5 - 0.1";
    EXPECT_GE(flips[1].first, 2.39 - 1e-9);
    // Jitter +-0.05 around 2.5 (both starting states): no flip.
    for (const int start : {2, 3}) {
        prev = {start, 16};
        for (int i = 0; i < 200; ++i) {
            const RasterCamera cam = rowsAt(2.5 + ((i % 2) ? 0.05 : -0.05) * ((i % 7) / 6.0), prev);
            EXPECT_EQ(cam.rowPx, start) << "jitter step " << i;
            prev = cam.step();
        }
    }
    EXPECT_EQ(stepPixels(2.61, 2), 3);
    EXPECT_EQ(stepPixels(2.59, 2), 2);
    EXPECT_EQ(stepPixels(2.39, 3), 2);
    EXPECT_EQ(stepPixels(2.41, 3), 3);
}

// A4: the anchor (30% down) stays within half a device pixel of where the continuous
// camera puts it, before and after P steps 2 -> 3.
TEST(ChartRaster, A4_TheAnchorStaysPutAcrossAnIntegerStep) {
    const double h = 500, tick = 1.0, anchorPrice = 100'000.0 - 123.25;
    RasterStep prev{2, 0}; // drawn at 2 px rows before the zoom
    int seenP[4] = {};
    for (const double r : {2.55, 2.59, 2.61, 2.65}) {
        RasterInputs in;
        in.tfMs = double(kMinute);
        in.tick = tick;
        in.itemWidthLogical = 640;
        in.itemHeightLogical = h;
        in.dpr = 1.0;
        in.timeStart = kEpoch;
        in.timeEnd = kEpoch + 40 * kMinute;
        const double span = h * tick / r;
        in.maxPrice = anchorPrice + 0.3 * span; // zoomed about the anchor
        in.minPrice = in.maxPrice - span;
        in.anchorFracY = 0.3;
        const RasterCamera cam = computeRaster(in, prev);
        ASSERT_TRUE(cam.valid);
        EXPECT_LE(std::abs(cam.yDev(anchorPrice) - 0.3 * h), 0.5) << "r=" << r << " P=" << cam.rowPx;
        ++seenP[std::min(cam.rowPx, 3)];
        prev = cam.step();
    }
    EXPECT_EQ(seenP[2], 2);
    EXPECT_EQ(seenP[3], 2) << "the step happened";
}

// A5: the same logical view at dpr 1 and 2: twice the device pixels per row (+-1),
// the same logical row height within half a logical pixel.
TEST(ChartRaster, A5_TheDevicePixelRatioScalesTheIntegers) {
    for (const double r1 : {1.0, 1.7, 2.4, 3.3, 5.0, 8.6, 13.2}) {
        const RasterInputs one = viewOf(r1, r1 * 4, 1.0, double(kMinute), 640.5, 320.5, 1.0);
        RasterInputs two = one;
        two.dpr = 2.0;
        const RasterCamera a = computeRaster(one, {}), b = computeRaster(two, {});
        ASSERT_TRUE(a.valid && b.valid);
        EXPECT_EQ(a.heightDev, 320);
        EXPECT_EQ(b.heightDev, 641);
        EXPECT_EQ(b.widthDev, 1281);
        EXPECT_LE(std::abs(b.rowPx - 2 * a.rowPx), 1) << "r1=" << r1;
        EXPECT_LE(std::abs(b.colPx - 2 * a.colPx), 1) << "r1=" << r1;
        EXPECT_LE(std::abs(b.rowPx / 2.0 - a.rowPx), 0.5) << "r1=" << r1;
        EXPECT_DOUBLE_EQ(toMapping(b).drawRect.height(), 320.5);
    }
}

// A6: never a 0 px row or column: r in [1, 1.4] from nothing is 1; a (hypothetical)
// 0.4 is 1; from 2 the band holds until 1.4, then 1.
TEST(ChartRaster, A6_CellsAreAtLeastOneDevicePixel) {
    for (double r = 1.0; r <= 1.4 + 1e-9; r += 0.05) {
        const RasterCamera cam = computeRaster(viewOf(r, r, 1.0, double(kMinute), 640, 320, 1.0), {});
        ASSERT_TRUE(cam.valid);
        EXPECT_EQ(cam.colPx, 1) << "rCol=" << r;
        EXPECT_EQ(cam.rowPx, 1) << "rRow=" << r;
    }
    const RasterCamera thin = computeRaster(viewOf(0.4, 0.4, 1.0, double(kMinute), 640, 320, 1.0), {});
    ASSERT_TRUE(thin.valid);
    EXPECT_EQ(thin.rowPx, 1);
    EXPECT_EQ(thin.colPx, 1);
    EXPECT_EQ(stepPixels(0.4, 0), 1);
    EXPECT_EQ(stepPixels(0.4, 1), 1);
    EXPECT_EQ(stepPixels(1.41, 2), 2) << "from 2 the band holds down to 1.4";
    EXPECT_EQ(stepPixels(1.39, 2), 1);
    // Tick 0 (none drawn yet): rows of one device pixel.
    RasterInputs none = viewOf(2.4, 16, 1.0, double(kMinute), 640, 320, 2.0);
    none.tick = 0;
    const RasterCamera unticked = computeRaster(none, {});
    ASSERT_TRUE(unticked.valid);
    EXPECT_EQ(unticked.rowPx, 1);
}

// A7: GridViewState commits a drag through the raster camera's PanShift: the camera
// after the release equals the camera during the drag (same m and n on whole rows, the
// same price at every pixel on a free price axis), for whole and fractional
// device-pixel drags, horizontally and vertically.
struct RasterHost { // what UnifiedGridRenderer feeds the camera
    double tf = double(kMinute), tick = 1.0, w = 640, h = 320, dpr = 2.0;
    RasterStep step;
    RasterInputs inputs(const GridViewState &v, bool withDrag) const {
        RasterInputs in;
        in.timeStart = v.getVisibleTimeStart();
        in.timeEnd = v.getVisibleTimeEnd();
        in.minPrice = v.getMinPrice();
        in.maxPrice = v.getMaxPrice();
        in.dragLogicalPx = withDrag && v.isDragging() ? v.getPanVisualOffset() : QPointF();
        in.tfMs = tf;
        in.tick = tick;
        in.itemWidthLogical = w;
        in.itemHeightLogical = h;
        in.dpr = dpr;
        in.anchorFracX = v.rasterAnchor().fracX;
        in.anchorFracY = v.rasterAnchor().fracY;
        return in;
    }
};
TEST(ChartRaster, A7_AReleaseCommitsExactlyWhatTheDragDrew) {
    for (const double rows : {2.0, 2.4})
    for (const QPointF drag : {QPointF(0, 3.5), QPointF(3.5, 0), QPointF(3.3, -3.3), QPointF(-1.65, 2.2),
                               QPointF(0.3, 0.3), QPointF(11.15, -7.45)}) {
        SCOPED_TRACE(testing::Message() << "rows=" << rows << " drag=" << drag.x() << "," << drag.y());
        RasterHost host;
        GridViewState v;
        v.setViewportSize(host.w, host.h);
        v.enableAutoScroll(false);
        // `rows` device px per row and 16.4 per column (P = 2, C = 16).
        const double heightDev = host.h * host.dpr, widthDev = host.w * host.dpr;
        const qint64 start = kEpoch + 7 * kMinute / 3 + 12'345;
        v.setViewport(start, start + qint64(std::llround(widthDev * host.tf / 16.4)), 100'000 - heightDev / rows + 0.37,
                      100'000.37);
        v.setRasterAnchor(0.37, 0.61);
        v.setPanShift([&](QPointF d, qint64 &timeShift, double &priceShift) {
            int64_t t = 0;
            if (!panShift(host.inputs(v, false), host.step, d, t, priceShift)) return false;
            timeShift = t;
            return true;
        });
        host.step = computeRaster(host.inputs(v, false), {}).step();
        ASSERT_EQ(host.step.rowPx, 2);
        ASSERT_EQ(host.step.colPx, 16);
        ASSERT_EQ(host.step.freePrice, rows != 2.0);
        v.handlePanStart(QPointF(300, 150));
        v.handlePanMove(QPointF(300, 150) + drag);
        const RasterCamera during = computeRaster(host.inputs(v, true), host.step);
        v.handlePanEnd(true);
        ASSERT_FALSE(v.isDragging());
        const RasterCamera after = computeRaster(host.inputs(v, true), during.step());
        EXPECT_EQ(after.free, rows != 2.0);
        EXPECT_EQ(after.leftColIndex, during.leftColIndex);
        if (!during.free) EXPECT_EQ(after.topRowIndex, during.topRowIndex);
        EXPECT_NEAR(after.topF, during.topF, 1e-6);
        EXPECT_NEAR(after.rowPxF, during.rowPxF, 1e-9);
        EXPECT_EQ(after.step(), during.step());
    }
}

// A 1 ms stored window (any direct viewport is accepted) draws at least
// one ms per device pixel (C <= tf), and every whole-pixel drag then has an exact
// whole-ms commit.
TEST(ChartRaster, A7_HighZoomDragsStillCommitExactly) {
    for (const double tf : {1'000.0, double(kMinute), 3'600'000.0}) {
        RasterInputs in = viewOf(2.4, 16.4, 1.0, tf, 640, 320, 2.0);
        in.timeEnd = in.timeStart + 1;
        const RasterCamera cam = computeRaster(in, {});
        ASSERT_TRUE(cam.valid);
        EXPECT_EQ(cam.colPx, maxColumnPixels(tf)) << "tf " << tf;
        EXPECT_LE(double(cam.colPx), tf);
        for (const double drag : {0.5, 1.0, -1.0, 3.3, -7.7, 40.2}) {
            int64_t timeShift = 0;
            double priceShift = 0;
            ASSERT_TRUE(panShift(in, cam.step(), QPointF(drag, 0), timeShift, priceShift)) << "tf " << tf << " drag " << drag;
            RasterInputs dragged = in, committed = in;
            dragged.dragLogicalPx = QPointF(drag, 0);
            committed.timeStart += timeShift;
            committed.timeEnd += timeShift;
            EXPECT_EQ(computeRaster(committed, cam.step()).leftColIndex, computeRaster(dragged, cam.step()).leftColIndex)
                << "tf " << tf << " drag " << drag;
        }
    }
}

// A8: a price fit lands on an integer number of device pixels per row, never narrower
// than the margined span, and the camera then draws exactly the fitted window.
TEST(ChartRaster, A8_PriceFitsAreIntegerPixelSpans) {
    std::mt19937_64 rng(8);
    auto uniform = [&](double lo, double hi) { return std::uniform_real_distribution<double>(lo, hi)(rng); };
    for (int i = 0; i < 500; ++i) {
        const double tick = (i % 3 == 0) ? 0.5 : (i % 3 == 1) ? 5.0 : 0.00000001;
        const double price = (i % 3 == 2) ? 0.00001 : 100'000;
        const int heightDev = 200 + int(rng() % 1200);
        const double span = heightDev * tick / uniform(1.05, 30.0);
        const double centre = price * uniform(0.95, 1.05);
        double lo = centre - span / 2, hi = centre + span / 2;
        ASSERT_TRUE(fitPriceToRows(lo, hi, heightDev, tick));
        const double rows = heightDev * tick / (hi - lo);
        EXPECT_NEAR(rows, std::round(rows), 1e-9) << "i=" << i;
        EXPECT_GE(hi - lo, span * (1 - 1e-12)) << "i=" << i;
        RasterInputs in;
        in.tfMs = double(kMinute);
        in.tick = tick;
        in.itemWidthLogical = 640;
        in.itemHeightLogical = heightDev;
        in.dpr = 1.0;
        in.timeStart = kEpoch;
        in.timeEnd = kEpoch + 40 * kMinute;
        in.minPrice = lo;
        in.maxPrice = hi;
        in.anchorFracY = uniform(0, 1);
        const RasterCamera cam = computeRaster(in, {int(rng() % 8), 0});
        ASSERT_TRUE(cam.valid);
        EXPECT_FALSE(cam.free) << "i=" << i << " a fit rests on whole rows";
        EXPECT_EQ(cam.rowPx, int(std::round(rows)));
        EXPECT_NEAR(cam.drawnMaxPrice, hi, std::abs(hi) * 1e-12 + tick * 1e-9) << "i=" << i;
        EXPECT_NEAR(cam.drawnMinPrice, lo, std::abs(lo) * 1e-12 + tick * 1e-9) << "i=" << i;
    }
    double lo = 1, hi = 2;
    EXPECT_FALSE(fitPriceToRows(lo, hi, 100, 0.0)) << "no tick: unchanged";
    EXPECT_EQ(lo, 1);
    EXPECT_EQ(hi, 2);
}

// ---------------------------------------------------------------- the rest rule
// A whole-row view is heightDev * tick / span = P whole device px per row, to within
// 1e-4 device px over the height.
TEST(ChartRasterRest, WholeRowViewIsAWholeNumberOfRowsOverTheHeight) {
    EXPECT_TRUE(wholeRowView(320, 5.0, 320 * 5.0 / 4));
    EXPECT_TRUE(wholeRowView(320, 5.0, 320 * 5.0 / 4 * (1 + 1e-12))) << "stored-price rounding";
    EXPECT_FALSE(wholeRowView(320, 5.0, 320 * 5.0 / 4 * (1 + 1e-6))) << "3.2e-4 px over the height";
    EXPECT_TRUE(wholeRowView(320, 5.0, 320 * 5.0)) << "one px per row";
    EXPECT_FALSE(wholeRowView(320, 5.0, 320 * 5.0 / 2.4));
    EXPECT_FALSE(wholeRowView(320, 1.0, 640.0)) << "half a px per row is no whole row";
    EXPECT_FALSE(wholeRowView(320, 0.0, 100.0));
    EXPECT_FALSE(wholeRowView(320, 1.0, 0.0));
    EXPECT_FALSE(wholeRowView(0, 1.0, 100.0));
    // $0.01 rows of 40 px on a 100 px chart at $100,000: the stored prices round the
    // span by ~1e-9 of itself, still a whole-row view.
    const double hi = 100'000.0, lo = hi - 100 * 0.01 / 40;
    EXPECT_TRUE(wholeRowView(100, 0.01, hi - lo));
}

// Any stored span that is not a whole-row view rests free on price: the drawn window is
// exactly the stored one, the anchor exactly at its fraction, columns still whole.
TEST(ChartRasterRest, AnOffRowSpanRestsOnExactlyTheStoredWindow) {
    std::mt19937_64 rng(20261205);
    auto uniform = [&](double lo, double hi) { return std::uniform_real_distribution<double>(lo, hi)(rng); };
    const double ticks[] = {0.00000001, 0.01, 0.5, 1, 2.5, 25};
    for (int i = 0; i < 2000; ++i) {
        const double tick = ticks[rng() % 6];
        const double top = tick < 1e-6 ? 0.00001 : 100'000.0;
        const double dpr = (rng() % 2) ? 2.0 : 1.0;
        const double rows = 1.0 + double(rng() % 30) + uniform(0.05, 0.95);
        auto in = viewOf(rows, uniform(1.0, 60.0), tick, double(kMinute), 640.5, uniform(100, 900), dpr,
                         top * uniform(0.9, 1.1));
        in.anchorFracX = uniform(0, 1);
        in.anchorFracY = uniform(0, 1);
        const RasterStep prev{int(rng() % 4) ? int(rng() % 32) : 0, int(rng() % 4) ? int(rng() % 60) : 0};
        const RasterCamera cam = computeRaster(in, prev);
        ASSERT_TRUE(cam.valid) << "i=" << i;
        SCOPED_TRACE(testing::Message() << "i=" << i << " tick=" << tick << " rows=" << rows << " dpr=" << dpr);
        ASSERT_TRUE(cam.free);
        const double span = in.maxPrice - in.minPrice, eps = 1e-9 * span + 4e-16 * std::abs(in.maxPrice);
        EXPECT_NEAR(cam.drawnMaxPrice, in.maxPrice, eps);
        EXPECT_NEAR(cam.drawnMinPrice, in.minPrice, eps);
        EXPECT_NEAR(cam.yDev(in.maxPrice - in.anchorFracY * span), in.anchorFracY * cam.heightDev, 1e-6);
        EXPECT_NEAR(cam.rowPxF, double(cam.heightDev) * tick / span, 1e-9 * cam.rowPxF);
        EXPECT_EQ(cam.rowPx, stepPixels(cam.rowPxF, prev.rowPx)) << "the rest integers still step";
        // The time axis is the whole-pixel rest axis, as on a whole-row view.
        EXPECT_EQ(cam.colPxF, double(cam.colPx));
        EXPECT_EQ(cam.leftF, double(cam.leftColIndex));
        RasterInputs whole = in;
        whole.minPrice = whole.maxPrice - cam.heightDev * tick / std::max(1.0, std::round(cam.rowPxF));
        const RasterCamera rest = computeRaster(whole, prev);
        EXPECT_EQ(cam.leftColIndex, rest.leftColIndex);
        EXPECT_EQ(cam.colPx, rest.colPx);
        EXPECT_NEAR(cam.drawnStartMs, rest.drawnStartMs, 1e-6);
        EXPECT_NEAR(cam.drawnEndMs, rest.drawnEndMs, 1e-6);
        const TimeAxisMapping map = toMapping(cam);
        ASSERT_TRUE(map.valid);
        EXPECT_DOUBLE_EQ(map.cellH * dpr, cam.rowPxF);
        EXPECT_NEAR(map.priceToScreenY(in.maxPrice) * dpr, 0.0, 1e-6);
        EXPECT_NEAR(map.priceToScreenY(in.minPrice) * dpr, double(cam.heightDev), 1e-6);
    }
}

// A tick change never rescales what is drawn: one stored window at every preset tick
// with rows of at least one device px (1.6 px to 160 px) draws within half a device
// pixel of it at both edges. Finer rows rest on whole rows of one pixel
// (AFreeRestHasRowsOfAtLeastOnePixel).
TEST(ChartRasterRest, ATickChangeNeverRescalesTheDrawnWindow) {
    for (const double dpr : {1.0, 2.0}) {
        RasterInputs in = viewOf(4.0, 16, 5.0, double(kMinute), 640, 320, dpr);
        in.maxPrice = 100'037.37;
        in.minPrice = in.maxPrice - 403.3;
        in.anchorFracY = 0.37;
        RasterStep prev{};
        for (const double tick : {2.0, 2.5, 5.0, 10.0, 25.0, 50.0, 100.0, 250.0, 100.0, 5.0, 2.0}) {
            in.tick = tick;
            const RasterCamera cam = computeRaster(in, prev);
            ASSERT_TRUE(cam.valid);
            SCOPED_TRACE(testing::Message() << "dpr=" << dpr << " tick=" << tick << " P=" << cam.rowPx);
            EXPECT_NEAR(cam.yDev(in.maxPrice), 0.0, 0.5);
            EXPECT_NEAR(cam.yDev(in.minPrice), double(cam.heightDev), 0.5);
            EXPECT_NEAR(cam.pxPerPrice(), double(cam.heightDev) / (in.maxPrice - in.minPrice), 1e-9);
            prev = cam.step();
        }
    }
}

// Rungs, pinch settles and fits are whole-row views: the camera then rests on whole rows,
// and a glide landing on such a rung compares equal to the rest camera of its window.
TEST(ChartRasterRest, RungsAndSettlesRestOnWholeRows) {
    const TickAt fixed = [](double) { return 2.5; };
    for (const double dpr : {1.0, 2.0})
        for (const double h : {300.0, 517.5}) {
            RasterInputs in = viewOf(3.0, 16, 2.5, double(kMinute), 640, h, dpr);
            const int H = devicePixels(h, dpr);
            in.anchorFracY = 0.42;
            RowRung row{2.5, 3};
            for (int click : {1, 1, 1, 1, 1, -1, -1, -1, -1, -1, -1, -1}) {
                const RowRung next = rowRung(row, click, H, 0, 0, fixed);
                if (next == row) continue;
                const double anchor = in.maxPrice - in.anchorFracY * (in.maxPrice - in.minPrice);
                const double span = double(H) * next.tick / next.rowPx;
                in.maxPrice = anchor + in.anchorFracY * span;
                in.minPrice = in.maxPrice - span;
                const RasterCamera cam = computeRaster(in, {row.rowPx, 16});
                ASSERT_TRUE(cam.valid);
                EXPECT_FALSE(cam.free) << "dpr=" << dpr << " h=" << h << " P=" << next.rowPx;
                EXPECT_EQ(cam.rowPx, next.rowPx);
                EXPECT_TRUE(samePriceAxis(cam, computeRaster(in, cam.step())));
                row = next;
            }
            for (const double pxPerPrice : {0.37, 1.13, 2.61, 7.9}) {
                const RowRung settle = nearestRowRung(pxPerPrice, H, 0, 0, fixed);
                RasterInputs at = in;
                at.minPrice = at.maxPrice - double(H) * settle.tick / settle.rowPx;
                EXPECT_FALSE(computeRaster(at, {}).free) << "settle " << pxPerPrice;
            }
        }
}

// A price axis rests free only with rows of at least one device pixel. The coverage loop
// reads kCoverageCellsPerAxis cells per axis: a glide between such a rest and a rung one
// preset away (ratio <= 2.5), drawn at either tick, keeps rows of at least 0.4 px. The reviewer's case: a $10 rest at 0.34 px rows, a click to the $5
// one-pixel rung; it used to rest free and glide at 0.17 px rows.
TEST(ChartRasterRest, AFreeRestHasRowsOfAtLeastOnePixel) {
    QFile shader(testpaths::qsource("libs/gui/render/heatmap/shaders/heatmap_display.frag"));
    ASSERT_TRUE(shader.open(QIODevice::ReadOnly));
    const std::string text = shader.readAll().toStdString();
    const std::regex loop(R"(for \(int ([ij]) = 0; \1 < (\d+); \+\+\1\))");
    int loops = 0;
    for (auto it = std::sregex_iterator(text.begin(), text.end(), loop); it != std::sregex_iterator(); ++it) {
        EXPECT_EQ(std::stoi((*it)[2]), kCoverageCellsPerAxis) << "heatmap_display.frag loop " << (*it)[1];
        ++loops;
    }
    EXPECT_EQ(loops, 2) << "the coverage loop over columns and rows";
    // n rows per pixel touch ceil(n) + 1 cells: the loop covers rows of 1/3 px, below 0.4.
    EXPECT_LT(1.0 / double(kCoverageCellsPerAxis - 1), 1.0 / 2.5);
    for (const double rows : {0.05, 0.2, 0.34, 0.5, 0.9, 0.999}) {
        const RasterCamera cam = computeRaster(viewOf(rows, 16, 1.0, double(kMinute), 640, 320, 1.0), {});
        ASSERT_TRUE(cam.valid);
        EXPECT_FALSE(cam.free) << "rows " << rows;
        EXPECT_EQ(cam.rowPx, 1) << "rows " << rows;
    }
    for (const double rows : {1.05, 1.5}) {
        const RasterCamera cam = computeRaster(viewOf(rows, 16, 1.0, double(kMinute), 640, 320, 1.0), {});
        EXPECT_TRUE(cam.free) << "rows " << rows;
    }
    // Glides from a rest (free or whole) to a rung one preset finer or coarser.
    const int H = 320;
    for (const double ratio : {2.0, 2.5})
        for (const bool in : {true, false})
            for (const double rows : {0.34, 1.0, 1.37, 2.4, 3.0}) {
                const double from = 10.0, to = in ? from / ratio : from * ratio;
                RasterInputs a = viewOf(rows, 16, from, double(kMinute), 640, H, 1.0);
                a.anchorFracY = 0.5;
                const RasterCamera start = computeRaster(a, {});
                // The rung: whole rows of the new tick, at least one px, in the click's direction.
                const double startScale = start.pxPerPrice();
                int P = 1;
                while (in ? double(P) / to <= startScale : double(P + 1) / to < startScale) ++P;
                RasterInputs b = a;
                b.tick = to;
                const double centre = (a.minPrice + a.maxPrice) / 2, span = double(H) * to / P;
                b.minPrice = centre - span / 2;
                b.maxPrice = centre + span / 2;
                const RasterCamera end = computeRaster(b, {});
                ASSERT_FALSE(end.free);
                for (double e = 0; e <= 1.0; e += 0.05) {
                    const RasterCamera g = glideRaster(start, end, start.drawnStartMs, centre, e);
                    for (const double tick : {from, to})
                        EXPECT_GE(g.pxPerPrice() * tick, 1.0 / 2.5 - 1e-9)
                            << "ratio " << ratio << (in ? " in" : " out") << " rows " << rows << " e " << e
                            << " drawn at " << tick;
                }
            }
}

// The coverage margin: for the same stored view and previous step, a free rest's rows are
// never thinner than 1 / 1.43 of the whole rows a rest camera would draw (stepPixels
// holds P = 2 down to r = 1.4, never P = 3 at r < 2.4). Rows under one pixel rest whole
// with the same P as such a camera.
TEST(ChartRasterRest, AFreeRestIsAtMostOneAndAHalfTimesThinnerThanWholeRows) {
    const int H = 320;
    double worst = 0;
    for (double r = 0.05; r <= 40.0; r += 0.0005)
        for (int previous = 0; previous <= 42; ++previous) {
            RasterInputs in = viewOf(r, 16, 1.0, double(kMinute), 640, H, 1.0);
            const RasterCamera cam = computeRaster(in, {previous, 16});
            ASSERT_TRUE(cam.valid);
            const int wholeP = stepPixels(cam.storedRowPx, previous); // the rows of a whole-row rest
            const double rows = cam.free ? cam.rowPxF : double(cam.rowPx);
            if (!cam.free) EXPECT_EQ(cam.rowPx, wholeP) << "r " << r << " from " << previous;
            worst = std::max(worst, double(wholeP) / rows);
        }
    EXPECT_LE(worst, 2.0 / 1.4 + 1e-3);
    EXPECT_GT(worst, 1.4) << "the bound is reached near r = 1.4 from P = 2";
    EXPECT_EQ(stepPixels(1.4001, 3), 1) << "P = 3 is not held there";
    EXPECT_EQ(stepPixels(1.4001, 2), 2) << "P = 2 is held just above r = 1.4";
}

// A translation keeps the class (free or whole) of the previous step at its tick and
// scale, whatever the commit's rounding does to the span. Both reviewer cases:
// - dpr 2, H 320, $0.01, [99981.17, 100000.37], a 160 px drag: rows 0.333 px rest whole
//   (under one pixel) before and after; it used to flip free -> whole (3x the scale).
// - previous step free at 4 px rows of $0.01, H 320, dpr 1, [131071.57119997499,
//   131072.3712] (1.0001e-5 px off whole rows), an 80 px drag: the top stays at y = 80.
// - the first-round case 1.00002e-4 px off whole rows starts free and stays free.
// - the mirror: [131071.57119975, 131072.3712] is 0.99996e-4 px off 4 px rows (whole); a
//   5 px drag commits a span 1.0000019e-4 px off, and the class stays whole (the step
//   keeps the stored scale, not the drawn P).
TEST(ChartRasterRest, APanCommitNeverChangesTheClass) {
    struct Case { double dpr, lo, hi, dragLogical; RasterStep previous; bool free; const char *label; };
    const double finding4Rows = 320 * 0.01 / (131072.3712 - 131071.57119997499);
    const Case cases[] = {
        {2.0, 99981.17, 100000.37, 160, {}, false, "0.333 px rows"},
        {1.0, 131071.57119997499, 131072.3712, 80, {4, 16, true, 0.01, finding4Rows}, true, "held free"},
        {1.0, 131071.57119997499, 131072.3712, 80, {}, false, "whole by tolerance"},
        {1.0, 99999.57119974999, 100000.3712, 160, {}, true, "free by tolerance"},
        {1.0, 131071.57119975, 131072.3712, 5, {}, false, "whole by tolerance, 5 px drag"},
    };
    for (const auto &c : cases) {
        SCOPED_TRACE(c.label);
        RasterHost host;
        host.tick = 0.01;
        host.dpr = c.dpr;
        host.h = 320;
        GridViewState v;
        v.setViewportSize(host.w, host.h);
        v.enableAutoScroll(false);
        const qint64 start = kEpoch + 12'345;
        v.setViewport(start, start + 40 * kMinute, c.lo, c.hi);
        v.setRasterAnchor(0.5, 0.5);
        v.setPanShift([&](QPointF d, qint64 &timeShift, double &priceShift) {
            int64_t t = 0;
            if (!panShift(host.inputs(v, false), host.step, d, t, priceShift)) return false;
            timeShift = t;
            return true;
        });
        const RasterCamera before = computeRaster(host.inputs(v, false), c.previous);
        ASSERT_EQ(before.free, c.free);
        host.step = before.step();
        const double top = v.getMaxPrice();
        v.handlePanStart(QPointF(300, 0));
        v.handlePanMove(QPointF(300, c.dragLogical));
        const RasterCamera during = computeRaster(host.inputs(v, true), host.step);
        EXPECT_EQ(during.free, c.free);
        EXPECT_NEAR(std::abs(during.yDev(top) - before.yDev(top)), c.dragLogical * c.dpr, 0.5 + 1e-6);
        v.handlePanEnd(true);
        const RasterCamera after = computeRaster(host.inputs(v, true), during.step());
        EXPECT_EQ(after.free, c.free) << "the class is the previous step's";
        EXPECT_NEAR(after.yDev(top), during.yDev(top), 1e-6) << "no jump at the release";
        EXPECT_NEAR(after.pxPerPrice(), during.pxPerPrice(), 1e-9 * during.pxPerPrice()) << "no scale change";
    }
    // The rule itself: the previous class at its tick and scale; any other scale decides.
    const int H = 320;
    const double off = H * 1.0 / 4 * (1 + 5e-5 / H), rOff = H * 1.0 / off; // 5e-5 px off 4 px rows
    EXPECT_TRUE(restsFree(H, 1.0, off, {4, 16, true, 1.0, rOff}));
    EXPECT_FALSE(restsFree(H, 1.0, off, {4, 16, false, 1.0, rOff}));
    EXPECT_FALSE(restsFree(H, 1.0, off, {}));
    EXPECT_FALSE(restsFree(H, 1.0, off, {4, 16, true, 2.0, rOff})) << "another tick decides";
    EXPECT_FALSE(restsFree(H, 1.0, off, {4, 16, true, 1.0, rOff * 1.001})) << "another scale decides";
    EXPECT_TRUE(restsFree(H, 1.0, H / 2.4, {2, 16, false, 1.0, 2.0})) << "a zoom to 2.4 px decides: free";
}

// The auto price fit returns a fixed point of the frame's rule: publishing its tick, the
// frame's floor over the fitted window draws that tick. The reviewer's case: H 400, price
// scale 100, raw [9680, 10320], Auto state 2.00, drawn 5.00, minRowPx 1, h 0.25 (it used to
// return 2.50 while the frame drew 5.00); and random cases.
TEST(ChartRasterAutoFit, TheFitIsAFixedPointOfTheFramesFloor) {
    const auto all = [](int64_t, double, double) { return true; };
    auto frameDraws = [](const AutoPriceFit& fit, int heightDev, int64_t drawn, double h) {
        return heatmap::flooredTickUnitsIf(fit.tickUnits, drawn, (fit.hi - fit.lo) * 100 / heightDev,
                                           [](int64_t) { return true; }, h);
    };
    const auto fit = solveAutoPriceFit(9680, 10320, 400, 200, 100, {1, 0.25}, all, kMaxCellPx, 500);
    ASSERT_TRUE(fit);
    EXPECT_EQ(frameDraws(*fit, 400, 500, 0.25), fit->tickUnits);
    EXPECT_EQ(fit->tickUnits, 500);
    std::mt19937_64 rng(6);
    auto uniform = [&](double lo, double hi) { return std::uniform_real_distribution<double>(lo, hi)(rng); };
    const int64_t ticks[] = {100, 200, 250, 500, 1000, 2000, 2500};
    for (int i = 0; i < 3000; ++i) {
        const int H = 200 + int(rng() % 1000);
        const double span = uniform(5, 3000), lo = 10000 - span / 2;
        const double minRowPx = uniform(0.5, 8), h = uniform(0, 0.9);
        const int64_t state = ticks[rng() % 7], drawn = ticks[rng() % 7];
        const auto f = solveAutoPriceFit(lo, lo + span, H, state, 100, {minRowPx, h}, all, kMaxCellPx, drawn);
        if (!f) continue;
        EXPECT_EQ(frameDraws(*f, H, drawn, h), f->tickUnits) << "i=" << i;
        EXPECT_GE(f->rowPx, 1);
        EXPECT_LE(f->lo, lo);
        EXPECT_GE(f->hi, lo + span);
    }
}

// With nothing buildable for Auto the fit uses the frame's plain one-pixel floor: whole
// rows of the tick the frame draws (the reviewer's case: candles [100, 120] with the 6%
// margin, H 400, price scale 100, previous tick $0.01: $0.10 rows over [90, 130]), and a
// refit with unchanged extrema from that state returns the same window.
TEST(ChartRasterAutoFit, NothingBuildableFitsTheFramesPlainFloor) {
    const auto none = [](int64_t, double, double) { return false; };
    const auto fit = solveAutoPriceFit(98.8, 121.2, 400, 0, 100, {2, 0.25}, none, kMaxCellPx, 1);
    ASSERT_TRUE(fit);
    EXPECT_EQ(fit->tickUnits, 10);
    EXPECT_NEAR(fit->lo, 90, 1e-9);
    EXPECT_NEAR(fit->hi, 130, 1e-9);
    const int64_t drawn = heatmap::flooredTickUnitsIf(fit->tickUnits, 1, (fit->hi - fit->lo) * 100 / 400,
                                                      [](int64_t) { return false; }, 0.25);
    EXPECT_EQ(drawn, fit->tickUnits) << "the frame draws the fitted tick";
    const auto refit = solveAutoPriceFit(98.8, 121.2, 400, fit->tickUnits, 100, {2, 0.25}, none, kMaxCellPx,
                                         fit->tickUnits);
    ASSERT_TRUE(refit);
    EXPECT_EQ(refit->tickUnits, fit->tickUnits);
    EXPECT_EQ(refit->lo, fit->lo) << "unchanged extrema: no change";
    EXPECT_EQ(refit->hi, fit->hi);
}

// Two cameras share a price axis only if both rest the same way: a free rest axis is
// the same only at the same continuous scale and origin.
TEST(ChartRasterRest, SamePriceAxisSeesAFreeRest) {
    RasterInputs in = viewOf(2.4, 16, 1.0, double(kMinute), 640, 320, 1.0);
    const RasterCamera a = computeRaster(in, {});
    ASSERT_TRUE(a.free);
    EXPECT_TRUE(samePriceAxis(a, computeRaster(in, {})));
    RasterInputs nudged = in;
    nudged.minPrice -= 0.01; // the same rest integers, another continuous scale
    const RasterCamera b = computeRaster(nudged, {});
    ASSERT_EQ(b.rowPx, a.rowPx);
    ASSERT_EQ(b.topRowIndex, a.topRowIndex);
    EXPECT_FALSE(samePriceAxis(a, b));
    RasterInputs whole = in;
    whole.minPrice = whole.maxPrice - 320.0 / 2;
    const RasterCamera c = computeRaster(whole, {});
    ASSERT_FALSE(c.free);
    EXPECT_TRUE(samePriceAxis(c, computeRaster(whole, {})));
    EXPECT_FALSE(samePriceAxis(a, c));
}

// ---------------------------------------------------------------- smooth zoom (A2)
// Every click moves the column rung by at least one device pixel per direction (no
// dead click), toward currentPx * kZoomStepRatio^clicks, and stops at the limits.
TEST(ChartRasterZoom, EveryColumnClickMovesAWholePixelRung) {
    for (int px = 1; px <= 400; ++px) {
        const int in = columnRung(px, 1, 1, 2000), out = columnRung(px, -1, 1, 2000);
        EXPECT_GT(in, px) << px;
        EXPECT_NEAR(in, std::max(px + 1.0, std::round(px * kZoomStepRatio)), 0.0) << px;
        if (px > 1) {
            EXPECT_LT(out, px) << px;
            EXPECT_NEAR(out, std::min(px - 1.0, std::round(px / kZoomStepRatio)), 0.0) << px;
        } else {
            EXPECT_EQ(out, 1) << "one px per column is the floor";
        }
    }
    EXPECT_EQ(columnRung(16, 3, 1, 2000), 31) << "16 -> 20 -> 25 -> 31";
    EXPECT_EQ(columnRung(20, 1, 1, 22), 22) << "the zoom-in limit";
    EXPECT_EQ(columnRung(22, 1, 1, 22), 22) << "at the limit: no step";
    EXPECT_EQ(columnRung(4, -1, 3, 0), 3);
    EXPECT_EQ(columnRung(3, -1, 3, 0), 3);
    EXPECT_EQ(columnRung(2, -1, 3, 0), 2) << "below the floor already: never a step the wrong way";
    EXPECT_EQ(nearestColumnRung(7.49, 1, 0), 7);
    EXPECT_EQ(nearestColumnRung(7.51, 1, 0), 8);
    EXPECT_EQ(nearestColumnRung(0.2, 1, 0), 1);
    EXPECT_EQ(nearestColumnRung(30.0, 1, 12), 12);
}

// Price rungs land on whole px per row at the tick the chart draws there. With one
// tick: P -> next whole P toward x1.25. With an Auto-like tick (finer rows switch the
// tick when rows grow past 2x its minimum), a click across the switch lands on the
// predicted tick (2 px -> 4 px, as TapeSurf's Auto tick shows).
TEST(ChartRasterZoom, PriceClicksLandOnWholeRowsAtThePredictedTick) {
    const int H = 600;
    const TickAt fixed = [](double) { return 5.0; };
    RowRung r{5.0, 2};
    std::vector<int> seen;
    for (int i = 0; i < 8; ++i) {
        const RowRung next = rowRung(r, 1, H, 0, 0, fixed);
        EXPECT_EQ(next.tick, 5.0);
        EXPECT_GT(next.rowPx, r.rowPx) << "every click moves";
        r = next;
        seen.push_back(r.rowPx);
    }
    EXPECT_EQ(seen, (std::vector<int>{3, 4, 5, 6, 8, 10, 13, 16}));
    for (int i = 0; i < 20; ++i) {
        const RowRung next = rowRung(r, -1, H, 0, 0, fixed);
        if (next == r) break;
        EXPECT_LT(next.rowPx, r.rowPx);
        r = next;
    }
    EXPECT_EQ(r.rowPx, 1) << "zoom-out ends at one row per pixel";
    // Auto: $10 rows below 4 px switch to $5 rows... modelled as: span s -> the finest
    // tick in {1, 2, 5, 10} whose rows are at least 2 px.
    const TickAt autoTick = [&](double span) {
        for (const double t : {1.0, 2.0, 5.0, 10.0})
            if (double(H) * t / span >= 2.0 - 1e-9) return t;
        return 10.0;
    };
    RowRung a{10.0, 3}; // $10 rows of 3 px (span $2000)
    const RowRung in = rowRung(a, 1, H, 0, 0, autoTick);
    // x1.25 aims at 3.75 px of $10 = 1.875 px of $5: Auto draws $5 there only from 2 px.
    EXPECT_EQ(in.tick, autoTick(double(H) * in.tick / in.rowPx)) << "the rung is drawn at its tick";
    EXPECT_GT(double(in.rowPx) / in.tick, 3.0 / 10.0) << "zoomed in";
    RowRung b{5.0, 3};
    const RowRung outB = rowRung(b, -1, H, 0, 0, autoTick);
    EXPECT_EQ(outB.tick, autoTick(double(H) * outB.tick / outB.rowPx));
    EXPECT_LT(double(outB.rowPx) / outB.tick, 3.0 / 5.0) << "zoomed out";
    // The limits: a span beyond maxSpan is no rung.
    const RowRung limited = rowRung({5.0, 2}, -1, H, 0, double(H) * 5.0 / 2.0, fixed);
    EXPECT_EQ(limited, (RowRung{5.0, 2})) << "at the zoom-out limit: no step";
    // A gesture's end: the nearest whole row at the predicted tick.
    const RowRung near = nearestRowRung(2.38 / 5.0, H, 0, 0, fixed);
    EXPECT_EQ(near, (RowRung{5.0, 2}));
    EXPECT_EQ(nearestRowRung(2.62 / 5.0, H, 0, 0, fixed), (RowRung{5.0, 3}));
}

// The glide: eased, from `from` (e = 0: its scales and its anchor position) to `to`
// (e >= 1: exactly `to`, the landing frame is the rest frame); the anchor (the content
// under the cursor) moves linearly between where the two cameras draw it, so when both
// draw it at the cursor it never leaves it.
TEST(ChartRasterZoom, AGlideKeepsTheAnchorAndLandsOnTheRestCamera) {
    EXPECT_EQ(easeZoom(0), 0.0);
    EXPECT_EQ(easeZoom(1), 1.0);
    EXPECT_EQ(easeZoom(2), 1.0);
    double last = 0;
    for (int i = 1; i <= 20; ++i) {
        const double e = easeZoom(i / 20.0);
        EXPECT_GT(e, last);
        last = e;
    }
    EXPECT_GT(easeZoom(0.5), 0.8) << "ease-out: most of the way at half time";
    const double tick = 5, tf = double(kMinute);
    auto in = viewOf(2, 16, tick, tf, 640, 320, 1);
    in.anchorFracX = 0.3;
    in.anchorFracY = 0.7;
    const RasterCamera from = computeRaster(in, {});
    ASSERT_TRUE(from.valid);
    const double cursorX = 0.3 * 640, cursorY = 0.7 * 320;
    const double t = from.timeAtXDev(cursorX), p = from.priceAtYDev(cursorY);
    // The target rung about the cursor: 20 px columns, 3 px rows.
    RasterInputs target = in;
    const double span = 640.0 * tf / 20.0, priceSpan = 320.0 * tick / 3.0;
    target.timeStart = std::llround(t - 0.3 * span);
    target.timeEnd = target.timeStart + std::llround(span);
    target.maxPrice = p + 0.7 * priceSpan;
    target.minPrice = target.maxPrice - priceSpan;
    const RasterCamera to = computeRaster(target, from.step());
    ASSERT_TRUE(to.valid);
    ASSERT_EQ(to.colPx, 20);
    ASSERT_EQ(to.rowPx, 3);
    const RasterCamera start = glideRaster(from, to, t, p, 0.0);
    EXPECT_TRUE(start.free);
    EXPECT_NEAR(start.colPxF, 16, 1e-9);
    EXPECT_NEAR(start.rowPxF, 2, 1e-9);
    EXPECT_NEAR(start.drawnStartMs, from.drawnStartMs, 1e-3);
    EXPECT_NEAR(start.drawnMaxPrice, from.drawnMaxPrice, 1e-6);
    double lastCol = 16;
    for (int i = 1; i < 20; ++i) {
        const RasterCamera mid = glideRaster(from, to, t, p, easeZoom(i / 20.0));
        ASSERT_TRUE(mid.valid);
        EXPECT_TRUE(mid.free);
        EXPECT_GT(mid.colPxF, lastCol);
        lastCol = mid.colPxF;
        const double ax = from.xDev(t) + (to.xDev(t) - from.xDev(t)) * easeZoom(i / 20.0);
        EXPECT_NEAR(mid.xDev(t), ax, 1e-6) << "anchor time on its path";
        EXPECT_LE(std::abs(mid.xDev(t) - cursorX), 0.5 + 1e-9) << "within half a device px of the cursor";
        EXPECT_LE(std::abs(mid.yDev(p) - cursorY), 0.5 + 1e-9);
        const auto mapping = toMapping(mid);
        EXPECT_NEAR(mapping.cellW, mid.colPxF, 1e-12);
        EXPECT_NEAR(mapping.timeToScreenX(t), mid.xDev(t), 1e-6) << "the frame mapping is the glide camera";
    }
    const RasterCamera landed = glideRaster(from, to, t, p, 1.0);
    EXPECT_FALSE(landed.free);
    EXPECT_EQ(landed.leftColIndex, to.leftColIndex);
    EXPECT_EQ(landed.topRowIndex, to.topRowIndex);
    EXPECT_EQ(landed.drawnStartMs, to.drawnStartMs);
    EXPECT_EQ(landed.drawnMaxPrice, to.drawnMaxPrice);
    // A drag during a glide moves the free camera by whole device pixels.
    const RasterCamera moved = shiftedRaster(glideRaster(from, to, t, p, 0.5), 7, -3);
    const RasterCamera half = glideRaster(from, to, t, p, 0.5);
    EXPECT_NEAR(moved.xDev(t) - half.xDev(t), 7, 1e-9);
    EXPECT_NEAR(moved.yDev(p) - half.yDev(p), -3, 1e-9);
}

// Batched clicks walk the same rungs as single clicks, in both
// directions, at every small size (the one-pixel rule applies per click).
TEST(ChartRasterZoom, BatchedClicksWalkTheSingleClickLadder) {
    const TickAt fixed = [](double) { return 10.0; };
    for (int px = 1; px <= 60; ++px)
        for (const int clicks : {2, 3, 4, -2, -3, -4}) {
            int single = px;
            RowRung row{10.0, px}, rowSingle = row;
            for (int i = 0; i < std::abs(clicks); ++i) {
                single = columnRung(single, clicks > 0 ? 1 : -1, 1, 2000);
                rowSingle = rowRung(rowSingle, clicks > 0 ? 1 : -1, 600, 0, 0, fixed);
            }
            EXPECT_EQ(columnRung(px, clicks, 1, 2000), single) << px << " px, " << clicks << " clicks";
            EXPECT_EQ(rowRung(row, clicks, 600, 0, 0, fixed), rowSingle) << px << " px rows, " << clicks << " clicks";
        }
    EXPECT_EQ(columnRung(1, 4, 1, 2000), 5) << "1 -> 2 -> 3 -> 4 -> 5";
    EXPECT_EQ(rowRung({10.0, 2}, 2, 600, 0, 0, fixed), (RowRung{10.0, 4})) << "2 -> 3 -> 4";
    EXPECT_EQ(columnRung(3, 4, 1, 5), 5) << "a batch stops at the limit";
}

// A glide whose start was drawn at another device pixel ratio
// (a move to another screen) puts the start on the target's surface: the anchor keeps
// its logical position (it is not interpolated across two device coordinate systems).
TEST(ChartRasterZoom, AGlideAcrossADevicePixelRatioChangeKeepsTheAnchor) {
    const double tick = 5, tf = double(kMinute);
    auto in = viewOf(2, 16, tick, tf, 640, 320, 1);
    in.anchorFracX = 0.5;
    in.anchorFracY = 0.5;
    const RasterCamera from = computeRaster(in, {});
    ASSERT_TRUE(from.valid);
    const double t = from.timeAtXDev(320), p = from.priceAtYDev(160);
    RasterInputs target = in; // the same view at dpr 2 (device px double)
    target.dpr = 2;
    const RasterCamera to = computeRaster(target, {});
    ASSERT_TRUE(to.valid);
    ASSERT_EQ(to.widthDev, 1280);
    // The anchor's logical position moves linearly from where `from` draws it (320, 160)
    // to where `to` draws it (within half a device pixel of each other).
    const double x1 = to.xDev(t) / 2, y1 = to.yDev(p) / 2;
    ASSERT_LE(std::abs(x1 - 320), 0.75);
    for (int i = 0; i <= 10; ++i) {
        const double e = i / 10.0;
        const RasterCamera mid = glideRaster(from, to, t, p, e);
        ASSERT_TRUE(mid.valid);
        EXPECT_EQ(mid.dpr, 2.0);
        EXPECT_NEAR(mid.xDev(t) / mid.dpr, 320 + (x1 - 320) * e, 1e-6) << "e " << e;
        EXPECT_NEAR(mid.yDev(p) / mid.dpr, 160 + (y1 - 160) * e, 1e-6) << "e " << e;
    }
    const RasterCamera moved = onSurface(from, 2, 1280, 640);
    EXPECT_NEAR(moved.xDev(t), 2 * from.xDev(t), 1e-9);
    EXPECT_NEAR(moved.drawnStartMs, from.drawnStartMs, 1e-6) << "the same logical picture";
}

// The continuous camera (a pinch): fractional px per row and column from the stored
// view, the anchor exactly at its fraction.
TEST(ChartRasterZoom, TheContinuousCameraDrawsTheStoredViewExactly) {
    auto in = viewOf(2.37, 13.61, 5, double(kMinute), 640, 320, 2);
    in.anchorFracX = 0.25;
    in.anchorFracY = 0.6;
    const RasterCamera cam = continuousRaster(in);
    ASSERT_TRUE(cam.valid);
    EXPECT_TRUE(cam.free);
    EXPECT_NEAR(cam.rowPxF, 2.37, 1e-9);
    EXPECT_NEAR(cam.colPxF, 1280.0 * kMinute / double(in.timeEnd - in.timeStart), 1e-9);
    EXPECT_NEAR(cam.drawnStartMs, double(in.timeStart), 1e-3);
    EXPECT_NEAR(cam.drawnEndMs, double(in.timeEnd), 1e-3);
    EXPECT_NEAR(cam.drawnMaxPrice, in.maxPrice, 1e-6);
    EXPECT_NEAR(cam.drawnMinPrice, in.minPrice, 1e-6);
}

// Follow-live: no shift within one drawn pixel of the target (or past it), else whole
// buckets.
TEST(ChartRasterZoom, FollowShiftsByWholeBucketsOutsideOneDrawnPixel) {
    const int64_t tf = kMinute;
    EXPECT_EQ(followShift(1'000'000, 1'000'000, tf, 7), 0);
    EXPECT_EQ(followShift(1'000'000, 999'000, tf, 7), 0) << "past the target";
    EXPECT_EQ(followShift(1'000'000, 1'000'000 + 8'572, tf, 7), 0) << "within ceil(tf / C) ms";
    EXPECT_EQ(followShift(1'000'000, 1'000'000 + 8'573, tf, 7), tf) << "one bucket";
    EXPECT_EQ(followShift(1'000'000, 1'000'000 + tf + 1, tf, 7), 2 * tf);
    EXPECT_EQ(followShift(1'000'000, 1'000'000 + 123, tf, 0), 123) << "no camera: exact";
    // Astra's case after the 1m -> 5m switch (C = 7): the end keeps the drawn 49 px of
    // padding (2,100,000 ms), the nominal padding is 2,121,429 ms: inside one drawn
    // pixel (42,858 ms), so follow-live leaves the Now column where it is.
    const int64_t liveEnd = 1'790'000'100'000 / (5 * kMinute) * (5 * kMinute);
    EXPECT_EQ(followShift(liveEnd + 2'100'000, liveEnd + 2'121'429, 5 * kMinute, 7), 0);
}
// A3 feasibility witness: dropping the two coarse outer columns on one zoom-in
// changes Auto's admissible ticks. All candles (including their 8% margin) need
// a price span of 180. The previous, valid fit is 200 at tick 2.5 / P=4.
// For every span in [180, 200], Auto chooses tick 2. Its adjacent whole-row
// spans are 160 (clips) and 213 1/3 (widens): relaxed T2 must choose the latter.
const BuildsPriceWindow allTicksBuild = [](int64_t, double, double) { return true; };

TEST(ChartRasterZoom, A3RawSpanFitSurvivesTheAutoStateCommit) {
    const auto fit = solveAutoPriceFit(99661, 100339, 576, 200, 100, {}, allTicksBuild);
    ASSERT_TRUE(fit);
    EXPECT_EQ(fit->tickUnits, 200);
    EXPECT_EQ(fit->rowPx, 1); // unchanged hysteresis allows P=1
    EXPECT_EQ(fit->lo, 99424);
    EXPECT_EQ(fit->hi, 100576);
    const auto repeated = solveAutoPriceFit(99661, 100339, 576, fit->tickUnits, 100, {}, allTicksBuild);
    ASSERT_TRUE(repeated);
    EXPECT_EQ(repeated->tickUnits, fit->tickUnits);
    EXPECT_EQ(repeated->lo, fit->lo);
    EXPECT_EQ(repeated->hi, fit->hi);
}

TEST(ChartRasterZoom, A3ResolutionBoundaryChoosesTheTightestContainingFit) {
    using namespace heatmap;
    ResolutionSummary summary;
    summary.tfMs = kMinute;
    summary.priceScale = 100;
    for (int i = 0; i < 10; ++i) {
        const int64_t common = i == 0 || i == 9 ? 250 : 1;
        summary.columns.push_back({i * kMinute,
            {{"fixture", BucketState::Present, {common}, common, {{0, 20000000}}}}});
    }
    auto solve = [&](double need, int64_t current, int begin, int end) {
        return solveAutoPriceFit(100000 - need / 2, 100000 + need / 2, 320, current, 100, {},
            [&](int64_t units, double lo, double hi) {
                return buildsInView(summary, units, begin * kMinute, end * kMinute, lo, hi);
            });
    };
    const auto narrow = solve(180, 250, 1, 9);
    ASSERT_TRUE(narrow);
    EXPECT_EQ(narrow->tick, 2);
    EXPECT_EQ(narrow->rowPx, 3);
    EXPECT_NEAR(narrow->hi - narrow->lo, 640.0 / 3, 1e-9);
    GridViewState view;
    int64_t current = 200;
    view.setPriceFit([&](qint64 start, qint64 end, double& lo, double& hi) {
        const auto fit = solve(190, current, int(start / kMinute), int(end / kMinute));
        if (!fit) return false;
        lo = fit->lo;
        hi = fit->hi;
        return true;
    });
    view.setAutoPriceScale(true);
    view.setViewport(kMinute, 9 * kMinute, narrow->lo, narrow->hi);
    ASSERT_NEAR(view.getMaxPrice() - view.getMinPrice(), 640.0 / 3, 1e-9);
    view.setViewport(0, 10 * kMinute, view.getMinPrice(), view.getMaxPrice()); // click out
    ASSERT_EQ(view.getMaxPrice() - view.getMinPrice(), 200); // no previous-span floor
    const auto version = view.getViewportVersion();
    const double lo = view.getMinPrice(), hi = view.getMaxPrice();
    current = 250; // commit, then an interior revision: raw extrema are unchanged
    for (int event = 0; event < 2; ++event) {
        view.setViewport(0, 10 * kMinute, lo, hi);
        EXPECT_EQ(view.getViewportVersion(), version);
        EXPECT_EQ(view.getMinPrice(), lo);
        EXPECT_EQ(view.getMaxPrice(), hi);
    }
}

TEST(ChartRasterZoom, A3BuildabilityIncludesEachCandidatesFittedMargin) {
    using namespace heatmap;
    ResolutionSummary summary;
    summary.tfMs = kMinute;
    summary.priceScale = 100;
    summary.columns.push_back({0, {
        {"fine", BucketState::Present, {1}, 1, {{9995000, 10005000}}},
        {"coarse", BucketState::Present, {100}, 100, {{0, 20000000}}}}});
    constexpr double lo = 99958.9, hi = 100041.1;
    ASSERT_EQ(autoTickUnits(summary, 50, 0, kMinute, lo, hi, 320), 50);
    const auto fit = solveAutoPriceFit(lo, hi, 320, 50, 100, {},
        [&](int64_t units, double low, double high) {
            return buildsInView(summary, units, 0, kMinute, low, high);
        });
    ASSERT_TRUE(fit);
    EXPECT_EQ(fit->tickUnits, 100);
    EXPECT_TRUE(buildsInView(summary, fit->tickUnits, 0, kMinute, fit->lo, fit->hi));
}

TEST(ChartRasterZoom, A3EveryPresetAcrossTwoDecadesIsIdenticalAfterCommit) {
    size_t checked = 0, unavailable = 0;
    for (const int H : {320, 576, 901}) {
        for (const int64_t current : heatmap::presetLadderUnits()) {
            for (int i = 0; i <= 2000; ++i) {
                // 2001 logarithmic points over two decades, relative to each
                // preset: raw row heights 20 down to .2, crossing both thresholds.
                const double span = H * double(current) * .05 * std::pow(100.0, i / 2000.0);
                const double centre = span * 3.00123;
                const double lo = centre - span / 2, hi = centre + span / 2;
                const auto fit = solveAutoPriceFit(lo, hi, H, current, 1, {}, allTicksBuild);
                if (!fit) { ++unavailable; continue; } // beyond the largest offered preset
                const auto repeated = solveAutoPriceFit(lo, hi, H, fit->tickUnits, 1, {}, allTicksBuild);
                ASSERT_TRUE(repeated) << H << " current=" << current << " i=" << i;
                ASSERT_EQ(repeated->tickUnits, fit->tickUnits) << H << " current=" << current << " i=" << i;
                ASSERT_EQ(repeated->lo, fit->lo) << H << " current=" << current << " i=" << i;
                ASSERT_EQ(repeated->hi, fit->hi) << H << " current=" << current << " i=" << i;
                ASSERT_LE(fit->lo, lo);
                ASSERT_GE(fit->hi, hi);
                ++checked;
            }
        }
    }
    EXPECT_GT(checked, 300000u);
    std::cout << "D5 SWEEP identical=" << checked << " unavailable=" << unavailable << "\n";
}

// Nothing buildable: Auto keeps its tick (rows of at least one pixel here), fitted to whole rows.
TEST(ChartRasterZoom, A3NoBuildableFitKeepsAutosTick) {
    int checked = 0;
    const auto fit = solveAutoPriceFit(99950, 100050, 320, 100, 100, {},
        [&](int64_t, double, double) { ++checked; return false; });
    ASSERT_TRUE(fit);
    EXPECT_EQ(fit->tickUnits, 100);
    EXPECT_LE(fit->lo, 99950);
    EXPECT_GE(fit->hi, 100050);
    EXPECT_GT(checked, 0);
}

TEST(ChartRasterZoom, A3FitsContainBothMarginEdgesIncludingThePixelPhase) {
    std::mt19937_64 rng(20261009);
    for (int i = 0; i < 1000; ++i) {
        const double scale = i % 2 ? 100 : 1e10;
        const double centre = i % 2 ? 100000.00123 : .00001000123;
        const int64_t current = heatmap::presetLadderUnits()[4 + rng() % 12];
        const double tick = heatmap::fromUnits(current, scale);
        const double span = tick * (20 + rng() % 500);
        const int H = 320 + int(rng() % 481);
        const auto fit = solveAutoPriceFit(centre - span / 2, centre + span / 2, H, current, scale, {}, allTicksBuild);
        ASSERT_TRUE(fit) << i;
        EXPECT_LE(fit->lo, centre - span / 2);
        EXPECT_GE(fit->hi, centre + span / 2);
        EXPECT_NEAR(H * fit->tick / (fit->hi - fit->lo), fit->rowPx, 1e-5);
    }
}

// Keep the original diagnostic's synthetic 8% margin for comparison. Renderer
// integration uses production kFitPriceMargin (6%), unchanged.
TEST(ChartRasterZoom, A3Trace) {
    constexpr int H = 320;
    int C = 160;
    int64_t tick = 50;
    const auto flags = std::cout.flags();
    const auto precision = std::cout.precision();
    std::cout << std::fixed << std::setprecision(5);
    for (int click = 0; click < 16; ++click) {
        const int direction = click < 8 ? -1 : 1;
        C = columnRung(C, direction, 1, 160);
        double lo = 100000, hi = 100000;
        for (int i = -64; i < 64; ++i) {
            if (i < 320.0 / C && i + 1 > -320.0 / C) {
                const double radius = 8 + 7 * std::max(std::abs(i), std::abs(i + 1));
                lo = std::min(lo, 100000 - radius);
                hi = std::max(hi, 100000 + radius);
            }
        }
        const double margin = (hi - lo) * .08;
        const auto fit = solveAutoPriceFit(lo - margin, hi + margin, H, tick, 100, {}, allTicksBuild);
        ASSERT_TRUE(fit);
        tick = fit->tickUnits;
        const auto repeated = solveAutoPriceFit(lo - margin, hi + margin, H, tick, 100, {}, allTicksBuild);
        ASSERT_TRUE(repeated);
        EXPECT_EQ(repeated->lo, fit->lo);
        EXPECT_EQ(repeated->hi, fit->hi);
        std::cout << "D5 " << (direction < 0 ? "out" : "in") << click % 8 + 1 << " minutes=" << 640.0 / C
                  << " candles=[" << lo << "," << hi << "] final=[" << fit->lo << "," << fit->hi
                  << "] tick=" << fit->tick << " P=" << fit->rowPx << "\n";
    }
    std::cout.flags(flags);
    std::cout.precision(precision);
}
} // namespace

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}

// A window one tick tall: rows of up to H px uncapped; at most maxRowPx with the cap,
// still whole px per row and containing the window.
TEST(ChartRasterAutoFit, CapsRowHeight) {
    const auto builds = [](int64_t, double, double) { return true; };
    const auto free = chart_raster::solveAutoPriceFit(100.0, 101.0, 900, 1, 1.0, {1, .1}, builds);
    ASSERT_TRUE(free);
    EXPECT_GT(free->rowPx, 32);
    const auto capped = chart_raster::solveAutoPriceFit(100.0, 101.0, 900, 1, 1.0, {1, .1}, builds, 32);
    ASSERT_TRUE(capped);
    EXPECT_LE(capped->rowPx, 32);
    EXPECT_DOUBLE_EQ(capped->hi - capped->lo, 900.0 / capped->rowPx);
    EXPECT_LE(capped->lo, 100.0);
    EXPECT_GE(capped->hi, 101.0);
}
