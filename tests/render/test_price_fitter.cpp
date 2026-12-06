#include "chart/core/PriceFitter.hpp"
#include "chart/core/ChartViewController.hpp"
#include "chart/core/PublishedFrame.hpp"
#include <gtest/gtest.h>
#include <limits>

namespace {
struct Environment final : chart::IChartEnvironment, chart::ITickOracle, chart::IHeatmapViewSink {
    chart::SurfaceFacts size{100, 100, 1};
    double tick = 1, mid = 100;
    bool manual = false, resolution = true, buildable = true;
    int64_t anchor = 10000, oldest = 1000;
    std::optional<int64_t> decision;
    int decisions = 0, updates = 0, syncs = 0;
    bool attached() const override { return true; }
    chart::SurfaceFacts surface() const override { return size; }
    double drawnTick() const override { return tick; }
    double scale = 1;
    heatmap::AutoTickParams autoParams{1, .1};
    double priceScale() const override { return scale; }
    bool manualTick() const override { return manual; }
    bool hasCurrentResolution() const override { return resolution; }
    bool priceScaleCurrent() const override { return true; }
    double finest = 0, textRow = 0;
    bool candlesShown = true;
    std::function<int64_t(const heatmap::gpu::ViewWindow&)> predict; // empty: units 1
    chart::SpanLimits limits() const override { return {0, 0, finest}; }
    bool fitsCandles() const override { return candlesShown; }
    double manualTickPrice() const override { return manual ? tick : 0; }
    double textRowLogicalPx() const override { return textRow; }
    int64_t liveAnchorMs() const override { return anchor; }
    int64_t liveOpenEndMs() const override { return anchor; }
    int64_t oldestAvailableMs() const override { return oldest; }
    double recentMidPrice() const override { return mid; }
    std::optional<heatmap::gpu::ViewWindow> restView() const override { return std::nullopt; }
    int64_t predictTickUnits(const heatmap::gpu::ViewWindow& view) const override { return predict ? predict(view) : 1; }
    bool buildsTick(int64_t, const heatmap::gpu::ViewWindow&) const override { return buildable; }
    int64_t autoTickState() const override { return 1; }
    heatmap::AutoTickParams autoTickParams() const override { return autoParams; }
    bool setAutoPriceTick(std::optional<int64_t> units) override {
        ++decisions;
        const bool changed = decision != units;
        decision = units;
        return changed;
    }
    void setView(const heatmap::gpu::ViewWindow&, bool) override { ++syncs; }
};
struct Candles final : chart::ICandleSource {
    std::vector<chart::CandleBar> bars;
    mutable qint64 from = 0, to = 0;
    mutable int64_t interval = 0, oldestInterval = 0;
    void visibleBars(const QString&, int64_t tf, int64_t start, int64_t end,
                     std::vector<chart::CandleBar>& out) const override {
        from = start; to = end; interval = tf;
        out = bars;
    }
    int64_t oldestTimeMs(const QString&, int64_t tf) const override { oldestInterval = tf; return 1000; }
};
struct PriceFitterTest : testing::Test {
    Environment env;
    chart::PublishedFrame published;
    chart::ChartViewController controller{env, env, env, published};
    chart::PriceFitter& fitter = controller.priceFitter();
    Candles candles;
    GridViewState& view = *controller.viewPtr();
    void SetUp() override {
        controller.session().symbol = "TEST";
        controller.session().timeframeMs = 1000;
        controller.session().lastTradeMs = 9999;
        view.setViewportSize(100, 100);
        view.setViewport(1000, 11000, 90, 110);
        view.setAutoPriceScale(true);
        fitter.setCandleSource(&candles);
        fitter.setRequestUpdate([this] { ++env.updates; });
    }
    void bar(qint64 start, double lo, double hi, double close = 100, double volume = 0) {
        chart::CandleBar b;
        b.timeStartMs = start; b.timeEndMs = start + controller.session().timeframeMs;
        b.low = lo; b.high = hi; b.close = close; b.volume = volume;
        candles.bars.push_back(b);
    }
    void expectFit(double lo, double hi, bool only = true) {
        const auto fit = fitter.gpuFitPriceWindow(1000, 11000, only);
        ASSERT_TRUE(fit);
        EXPECT_EQ(fit->first, lo);
        EXPECT_EQ(fit->second, hi);
    }
};

TEST_F(PriceFitterTest, LiveStepSolvesAutoPriceOnce) {
    bar(4000, 80, 120);
    view.setPriceFit([this](qint64 start, qint64 end, double &lo, double &hi) {
        return fitter.autoPriceFit(start, end, lo, hi);
    });
    view.enableAutoScroll(true);
    env.anchor = 12000;
    controller.session().lastTradeMs = 11999;
    const auto before = fitter.autoPriceSolveCountForTest();
    controller.commands().onHeatmapLive();
    const double lo = view.getMinPrice(), hi = view.getMaxPrice();
    controller.commands().refitAfterHeatmapLive();
    EXPECT_EQ(fitter.autoPriceSolveCountForTest() - before, 1);
    EXPECT_EQ(view.getVisibleTimeEnd(), 13000);
    EXPECT_DOUBLE_EQ(view.getMinPrice(), lo);
    EXPECT_DOUBLE_EQ(view.getMaxPrice(), hi);
    EXPECT_DOUBLE_EQ(lo, 75);
    EXPECT_DOUBLE_EQ(hi, 125);
    // A live revision inside the same bucket still refits changed candle bounds.
    candles.bars.front().low = 70;
    controller.commands().onHeatmapLive();
    controller.commands().refitAfterHeatmapLive();
    EXPECT_EQ(fitter.autoPriceSolveCountForTest() - before, 2);
    EXPECT_LT(view.getMinPrice(), lo);
    view.enableAutoScroll(false);
    controller.commands().onHeatmapLive();
    controller.commands().refitAfterHeatmapLive();
    EXPECT_EQ(fitter.autoPriceSolveCountForTest() - before, 3);
}

TEST_F(PriceFitterTest, AutoVisibleBars) {
    bar(0, 1, 1000); // ends at the drawn left edge
    bar(1000, 90, 110);
    bar(10000, 80, 120);
    bar(11000, 1, 1000); // starts at the drawn right edge
    expectFit(75, 125);
    EXPECT_EQ(candles.from, 1000);
    EXPECT_EQ(candles.to, 11000);
    EXPECT_EQ(candles.interval, 1000);
    EXPECT_EQ(env.decision, 1);
    EXPECT_EQ(env.updates, 1);
}

// The fit sees what the overlay draws: at 100 ms trade-free buckets are not drawn, so
// their carried price neither widens the fit nor makes a quiet window non-empty.
// Whole seconds draw them and keep fitting them.
TEST_F(PriceFitterTest, HundredMsFitIgnoresTradeFreeBuckets) {
    const auto fitWith = [this](int64_t tf, bool carries) {
        controller.session().timeframeMs = tf;
        candles.bars.clear();
        if (carries)
            for (qint64 t = 2000; t < 2500; t += 100) bar(t, 100, 100, 100);
        bar(3000, 108, 112, 110, 1);
        bar(3100, 109, 113, 111, 2);
        return fitter.gpuFitPriceWindow(1000, 11000, true);
    };
    const auto traded = fitWith(100, false);
    ASSERT_TRUE(traded);
    const auto mixed = fitWith(100, true);
    ASSERT_TRUE(mixed);
    EXPECT_EQ(*mixed, *traded) << "100 ms carry bars must not widen the fit";
    const auto wholeSecond = fitWith(1000, true);
    ASSERT_TRUE(wholeSecond);
    EXPECT_LT(wholeSecond->first, 100) << "1 s still fits the drawn trade-free buckets";

    controller.session().timeframeMs = 100;
    candles.bars.clear();
    for (qint64 t = 2000; t < 2500; t += 100) bar(t, 100, 100, 100);
    EXPECT_FALSE(fitter.gpuFitPriceWindow(1000, 11000, true)) << "an all-quiet 100 ms window is empty";
    controller.session().timeframeMs = 1000;
    EXPECT_TRUE(fitter.gpuFitPriceWindow(1000, 11000, true));
}

// A Manual tick fits whole rows of the tick the frame draws: the Manual tick, or the
// finest coarser preset with rows of at least one device pixel. The candles are never
// cropped (7 px tall: $1 rows would be 0.31 px, $5 rows draw).
TEST_F(PriceFitterTest, ManualRowRule) {
    env.manual = true;
    env.predict = [this](const heatmap::gpu::ViewWindow& view) {
        const double unitsPerPx = (view.priceHi - view.priceLo) / (env.size.heightLogical * env.size.dpr);
        return heatmap::flooredTickUnitsIf(1, 0, unitsPerPx, [](int64_t) { return true; }, 0.1);
    };
    bar(1000, 90, 110);
    expectFit(87.5, 112.5);
    env.size.heightLogical = 7;
    const auto fit = fitter.gpuFitPriceWindow(1000, 11000, true);
    ASSERT_TRUE(fit);
    EXPECT_LE(fit->first, 90 - 20 * chart::PriceFitter::kFitPriceMargin);
    EXPECT_GE(fit->second, 110 + 20 * chart::PriceFitter::kFitPriceMargin);
    EXPECT_DOUBLE_EQ(fit->second - fit->first, 35) << "one 7 px row of $5";
    EXPECT_EQ(env.decisions, 0);
}

// The zoom-in floor widens a fit; no maximum span or tick crops it (the drawn tick
// coarsens instead). Rows of $1 on 100 px.
TEST_F(PriceFitterTest, SpanLimitsAndClamps) {
    env.tick = 1; env.manual = true;
    bar(1000, 90, 110, 101);
    view.setMinSpans(0, 40);
    expectFit(75, 125); // 40 at 2.5 px rows: whole 2 px rows
    view.setMaxSpans(0, 10);
    controller.session().bookMid = 103;
    expectFit(75, 125); // no maximum crops, nothing re-centres
    view.setMinSpans(0, 200); view.setMaxSpans(0, 0);
    expectFit(87.5, 112.5); // stale minimum from a different symbol ignored
}

// The heatmap alone (no candles, no footprint): centred on the live price, zoomed until
// the drawn tick's rows are the heatmap text's row height (whole device px).
TEST_F(PriceFitterTest, HeatmapAloneFitZoomsUntilTheTextIsReadable) {
    env.candlesShown = false;
    env.textRow = 17;
    env.finest = 1;
    controller.session().bookMid = 104;
    bar(1000, 90, 110); // candles exist but are not shown
    for (const double dpr : {1.0, 2.0}) {
        env.size.dpr = dpr;
        const auto fit = fitter.gpuFitPriceWindow(1000, 11000, false);
        ASSERT_TRUE(fit);
        EXPECT_DOUBLE_EQ((fit->first + fit->second) / 2, 104);
        EXPECT_NEAR(100 * dpr * 1 / (fit->second - fit->first), 17 * dpr, 1e-9) << "Auto: rows of the finest preset";
    }
    // Auto draws $5 there (the finest preset does not build): text-tall rows of $5.
    env.size.dpr = 1;
    env.predict = [](const heatmap::gpu::ViewWindow&) { return int64_t(5); };
    const auto coarser = fitter.gpuFitPriceWindow(1000, 11000, false);
    ASSERT_TRUE(coarser);
    EXPECT_NEAR(100 * 5 / (coarser->second - coarser->first), 17, 1e-9) << "rows of the tick drawn there";
    env.manual = true;
    env.tick = 5; // the frame draws the Manual $5 there
    env.size.dpr = 1;
    const auto manual = fitter.gpuFitPriceWindow(1000, 11000, false);
    ASSERT_TRUE(manual);
    EXPECT_NEAR(100 * 5 / (manual->second - manual->first), 17, 1e-9) << "Manual: rows of the Manual tick";
    env.textRow = 0;
    EXPECT_FALSE(fitter.gpuFitPriceWindow(1000, 11000, false)) << "no text rule: no fit";
}

TEST_F(PriceFitterTest, SnapToRowsAndFallback) {
    bar(1000, 90, 110);
    env.buildable = false;
    expectFit(87.5, 112.5);
    EXPECT_FALSE(env.decision);
    env.resolution = false;
    expectFit(88.8, 111.2);
    EXPECT_EQ(env.decisions, 1);
}

TEST_F(PriceFitterTest, EmptyAndNaNCases) {
    EXPECT_FALSE(fitter.gpuFitPriceWindow(1000, 11000, true));
    env.tick = 0; env.manual = true;
    expectFit(90, 110, false);
    bar(1000, 0, 100);
    bar(2000, 110, 90);
    bar(3000, 90, std::numeric_limits<double>::quiet_NaN());
    bar(4000, std::numeric_limits<double>::quiet_NaN(), 110);
    EXPECT_FALSE(fitter.gpuFitPriceWindow(1000, 11000, true));
    env.mid = std::numeric_limits<double>::quiet_NaN();
    EXPECT_FALSE(fitter.gpuFitPriceWindow(1000, 11000, false));
    double lo = 3, hi = 4;
    env.decision = 1;
    EXPECT_FALSE(fitter.autoPriceFit(1000, 11000, lo, hi));
    EXPECT_EQ(lo, 3); EXPECT_EQ(hi, 4);
    EXPECT_FALSE(env.decision);
}

TEST_F(PriceFitterTest, OnePriceKeepsSpanAndTick) {
    bar(1000, 109, 109);
    env.decision = 7;
    expectFit(99, 119);
    EXPECT_EQ(env.decision, 7);
    EXPECT_EQ(env.decisions, 0);
}

// One price keeps the span, but a kept span that is no whole-row view (a resize from
// 320 to 321 px under $1 rows of 2 px) widens about its centre to whole rows containing it.
TEST_F(PriceFitterTest, OnePriceFitAfterAResizeLandsOnWholeRows) {
    env.size = {100, 320, 1};
    view.setViewportSize(100, 320);
    view.setViewport(1000, 11000, 20, 180);
    bar(4000, 100, 100, 100, 1);
    env.size.heightLogical = 321;
    view.setViewportSize(100, 321);
    for (int i = 0; i < 2; ++i) {
        const auto fit = fitter.gpuFitPriceWindow(1000, 11000, true);
        ASSERT_TRUE(fit);
        EXPECT_TRUE(chart_raster::wholeRowView(321, 1.0, fit->second - fit->first)) << "fit " << i;
        EXPECT_DOUBLE_EQ(fit->second - fit->first, 321.0 / 2);
        EXPECT_DOUBLE_EQ((fit->first + fit->second) / 2, 100);
        EXPECT_LE(fit->first, 20);
        EXPECT_GE(fit->second, 180);
        view.setViewport(1000, 11000, fit->first, fit->second);
    }
}

// Every fit route (auto rows, manual rows, one price) after a resize returns exactly
// whole rows when its rows are at least one device px; the camera then rests on them.
TEST_F(PriceFitterTest, EveryFitRouteRestsOnWholeRowsAfterAResize) {
    enum Route { Auto, Manual, OnePrice };
    for (const Route route : {Auto, Manual, OnePrice})
        for (const int H : {320, 321, 643}) {
            SCOPED_TRACE(testing::Message() << "route " << int(route) << " H=" << H);
            candles.bars.clear();
            env.manual = route == Manual;
            env.size = {100, 320, 1};
            view.setViewportSize(100, 320);
            view.setViewport(1000, 11000, 20, 180); // 2 px rows of $1
            if (route == OnePrice) bar(4000, 100, 100, 100, 1);
            else bar(4000, 60, 140);
            env.size.heightLogical = H;
            view.setViewportSize(100, H);
            const chart_raster::RasterStep resized{2, 16, H != 320, 1.0, double(H) / 160}; // free after a resize
            const auto fit = fitter.gpuFitPriceWindow(1000, 11000, true);
            ASSERT_TRUE(fit);
            const double tick = route == Auto && env.decision ? double(*env.decision) : env.tick;
            const double span = fit->second - fit->first, rows = double(H) * tick / span;
            ASSERT_GE(rows, 1.0);
            EXPECT_NEAR(rows, std::round(rows), 1e-9 * rows) << "exactly whole rows";
            EXPECT_FALSE(chart_raster::restsFree(H, tick, span, resized));
        }
}

// A one-price fit with rows under one pixel keeps the span: the camera rests on whole
// rows of one pixel (never free), as a fit must leave it.
TEST_F(PriceFitterTest, OnePriceFitUnderOnePixelRestsOnWholeRows) {
    env.size = {100, 640, 1};
    view.setViewportSize(100, 640);
    view.setViewport(1000, 11000, -220, 420); // $640: 1 px rows
    bar(4000, 100, 100, 100, 1);
    env.size.heightLogical = 320;
    view.setViewportSize(100, 320);
    const auto fit = fitter.gpuFitPriceWindow(1000, 11000, true);
    ASSERT_TRUE(fit);
    const double span = fit->second - fit->first;
    EXPECT_DOUBLE_EQ(span, 640);
    EXPECT_FALSE(chart_raster::restsFree(320, 1.0, span, {1, 16, false, 1.0, 1.0}));
    EXPECT_FALSE(chart_raster::restsFree(320, 1.0, span, {}));
}

// A kept span a hair off whole rows (5e-5 px over the height, inside the tolerance)
// becomes exactly whole: the fit never leaves a previously free camera free.
TEST_F(PriceFitterTest, OnePriceFitSetsExactlyWholeRows) {
    env.size = {100, 320, 1};
    view.setViewportSize(100, 320);
    view.setViewport(1000, 11000, 20, 180.000025);
    bar(4000, 100, 100, 100, 1);
    const auto fit = fitter.gpuFitPriceWindow(1000, 11000, true);
    ASSERT_TRUE(fit);
    const double span = fit->second - fit->first;
    EXPECT_NEAR(span, 160, 1e-9);
    EXPECT_FALSE(chart_raster::restsFree(320, 1.0, span, {2, 16, true, 1.0, 320 / 160.000025}));
}

// A Manual tick that builds nowhere in view: the frame draws the plain one-pixel floor,
// so the fit contains the candles on whole rows of it (it used to keep $0.01 rows of
// 0.18 px and return the unsnapped window, which the rest camera then drew narrower).
TEST_F(PriceFitterTest, AManualTickThatBuildsNowhereStillFitsTheCandles) {
    env.manual = true;
    env.scale = 100;
    env.tick = 0.01;
    env.size = {100, 400, 1};
    view.setViewportSize(100, 400);
    env.predict = [this](const heatmap::gpu::ViewWindow& v) {
        const double unitsPerPx = (v.priceHi - v.priceLo) * env.scale / 400;
        return heatmap::flooredTickUnitsIf(1, 1, unitsPerPx, [](int64_t) { return false; }, 0.25);
    };
    bar(4000, 100, 120);
    const auto fit = fitter.gpuFitPriceWindow(1000, 11000, true);
    ASSERT_TRUE(fit);
    EXPECT_LE(fit->first, 100 - 20 * chart::PriceFitter::kFitPriceMargin);
    EXPECT_GE(fit->second, 120 + 20 * chart::PriceFitter::kFitPriceMargin);
    const double tick = heatmap::fromUnits(env.predict({1000, 11000, fit->first, fit->second}), 100);
    const double rows = 400 * tick / (fit->second - fit->first);
    EXPECT_GE(rows, 1.0 - 1e-9);
    EXPECT_NEAR(rows, std::round(rows), 1e-9) << "whole rows of the tick the frame draws";
}

// The Manual fit is a fixed point of the frame's prediction (the reviewer's case: H 400,
// price scale 100, Manual $2 drawn at $5, h 0.25, margined [9680, 10320]; it used to return
// $2.50 rows the frame then drew at $5).
TEST_F(PriceFitterTest, AManualFitIsAFixedPointOfThePrediction) {
    env.manual = true;
    env.scale = 100;
    env.tick = 5;
    env.size = {100, 400, 1};
    view.setViewportSize(100, 400);
    view.setViewport(1000, 11000, 9000, 11000);
    env.predict = [this](const heatmap::gpu::ViewWindow& v) {
        const double unitsPerPx = (v.priceHi - v.priceLo) * env.scale / 400;
        return heatmap::flooredTickUnitsIf(200, 500, unitsPerPx, [](int64_t) { return true; }, 0.25);
    };
    const double half = 320 / (1 + 2 * chart::PriceFitter::kFitPriceMargin);
    bar(4000, 10000 - half, 10000 + half);
    const auto fit = fitter.gpuFitPriceWindow(1000, 11000, true);
    ASSERT_TRUE(fit);
    const int64_t drawn = env.predict({1000, 11000, fit->first, fit->second});
    const double rows = 400 * heatmap::fromUnits(drawn, 100) / (fit->second - fit->first);
    EXPECT_NEAR(rows, std::round(rows), 1e-9) << "whole rows of the tick the frame draws over the fit (" << drawn << ")";
    EXPECT_LE(fit->first, 9680 + 1e-6);
    EXPECT_GE(fit->second, 10320 - 1e-6);
}

// The heatmap-alone fit is one joint choice of tick and row height: rows of
// max(text row, minRowPx * (1 + h)) of the finest tick the frame draws there. The
// reviewer's case: H 400, price scale 100, finest $0.01, Auto minRowPx 32 and h 0.25,
// text row 18: 40 px rows of $0.01 (it used to end at 18 px rows priced for $5, drawn $10).
TEST_F(PriceFitterTest, TheHeatmapAloneFitIsAJointChoiceTheFrameKeeps) {
    env.candlesShown = false;
    env.scale = 100;
    env.finest = 0.01;
    env.textRow = 18;
    env.autoParams = {32, 0.25};
    env.size = {100, 400, 1};
    view.setViewportSize(100, 400);
    controller.session().bookMid = 104;
    env.predict = [this](const heatmap::gpu::ViewWindow& v) {
        const double unitsPerPx = (v.priceHi - v.priceLo) * env.scale / 400;
        const auto all = [](int64_t) { return true; };
        const int64_t pick = heatmap::autoTickUnitsIf(1, unitsPerPx, all, env.autoParams);
        return heatmap::flooredTickUnitsIf(pick, 1, unitsPerPx, all, env.autoParams.hysteresis);
    };
    const auto fit = fitter.gpuFitPriceWindow(1000, 11000, false);
    ASSERT_TRUE(fit);
    EXPECT_DOUBLE_EQ((fit->first + fit->second) / 2, 104);
    EXPECT_EQ(env.predict({1000, 11000, fit->first, fit->second}), 1) << "the frame keeps the finest tick";
    EXPECT_NEAR(400 * 0.01 / (fit->second - fit->first), 40, 1e-9) << "rows of max(18, 32 * 1.25)";
}

TEST_F(PriceFitterTest, CandleDirtyRefitHook) {
    bar(1000, 80, 120);
    view.setPriceFit([this](qint64 a, qint64 b, double& lo, double& hi) {
        return fitter.autoPriceFit(a, b, lo, hi);
    });
    fitter.priceCarry().emplace();
    controller.flags().reseedPrice = true;
    const auto version = view.getViewportVersion();
    fitter.candlesDirty("OTHER", 1000, 1000, 2000);
    fitter.candlesDirty("TEST", 2000, 1000, 2000);
    fitter.candlesDirty("TEST", 1000, 0, 1000);
    fitter.candlesDirty("TEST", 1000, 11000, 12000);
    controller.flags().limitsDeferred = true;
    fitter.candlesDirty("TEST", 1000, 1000, 2000);
    EXPECT_EQ(view.getViewportVersion(), version);
    controller.flags().limitsDeferred = false;
    fitter.candlesDirty("TEST", 1000, 1000, 1000); // fallback end = start + tf
    EXPECT_EQ(view.getViewportVersion(), version + 1);
    EXPECT_EQ(view.getMinPrice(), 75);
    EXPECT_EQ(view.getMaxPrice(), 125);
    EXPECT_TRUE(controller.flags().priceKnown);
    EXPECT_FALSE(controller.flags().reseedPrice);
    EXPECT_FALSE(fitter.priceCarry());
    EXPECT_EQ(env.syncs, 1);
    fitter.candlesDirty("TEST", 1000, 1000, 2000);
    EXPECT_EQ(view.getViewportVersion(), version + 1);
    view.setAutoPriceScale(false);
    bar(2000, 1, 1000);
    fitter.candlesDirty("TEST", 1000, 1000, 2000);
    EXPECT_EQ(view.getViewportVersion(), version + 1);
}

TEST_F(PriceFitterTest, TimeFitPaddingAndLimits) {
    auto fit = fitter.gpuFitTimeWindow();
    ASSERT_TRUE(fit);
    EXPECT_EQ(*fit, (std::pair<qint64, qint64>{1000, 11000}));
    view.setMaxSpans(3000, 0);
    fit = fitter.gpuFitTimeWindow();
    ASSERT_TRUE(fit);
    EXPECT_EQ(fit->second - fit->first, 3000);
    env.oldest = 0;
    EXPECT_EQ(fitter.gpuFitTimeWindow(), fit);
    env.anchor = 0;
    controller.session().lastTradeMs = 0;
    EXPECT_FALSE(fitter.gpuFitTimeWindow());
}
TEST_F(PriceFitterTest, NonWholeSecondIntervalsRemainMilliseconds) {
    view.setPriceFit([this](qint64 start, qint64 end, double& lo, double& hi) {
        return fitter.autoPriceFit(start, end, lo, hi);
    });
    bar(4000, 80, 120, 100, 1); // traded: drawn at every interval
    for (int64_t tf : {100, 1500}) {
        controller.session().timeframeMs = tf;
        ASSERT_TRUE(fitter.gpuFitPriceWindow(1000, 11000, true));
        EXPECT_EQ(candles.interval, tf);
        env.oldest = 0;
        ASSERT_TRUE(fitter.gpuFitTimeWindow());
        EXPECT_EQ(candles.oldestInterval, tf);
        const auto before = fitter.autoPriceSolveCountForTest();
        fitter.candlesDirty("TEST", tf, 4000, 5000);
        EXPECT_EQ(fitter.autoPriceSolveCountForTest(), before + 1);
        fitter.candlesDirty("TEST", tf == 100 ? 1000 : 2000, 4000, 5000);
        EXPECT_EQ(fitter.autoPriceSolveCountForTest(), before + 1);
    }
}
} // namespace

// Candles one tick tall (PEPE at its 1e-8 tick) fitted to rows of 89 px in a 100 px
// chart. The auto price scale caps rows at kMaxAutoRowPx and widens the window instead.
TEST_F(PriceFitterTest, AutoFitCapsRowHeight) {
    bar(4000, 100, 101);
    const auto fit = fitter.gpuFitPriceWindow(1000, 11000, true);
    ASSERT_TRUE(fit);
    const double rowPx = env.size.heightLogical * env.tick / (fit->second - fit->first);
    EXPECT_LE(rowPx, chart::PriceFitter::kMaxAutoRowPx + 1e-9);
    EXPECT_NEAR(rowPx, std::round(rowPx), 1e-9); // still whole pixels per row
    EXPECT_LE(fit->first, 100);
    EXPECT_GE(fit->second, 101);
    // Twice the device pixels: the cap is in logical px.
    env.size.dpr = 2;
    const auto hiDpi = fitter.gpuFitPriceWindow(1000, 11000, true);
    ASSERT_TRUE(hiDpi);
    EXPECT_LE(env.size.heightLogical * env.tick / (hiDpi->second - hiDpi->first),
              chart::PriceFitter::kMaxAutoRowPx + 1e-9);
}

// A window many rows tall is not touched by the cap.
TEST_F(PriceFitterTest, AutoFitCapLeavesTallWindows) {
    bar(4000, 80, 120);
    expectFit(75, 125);
}

// All visible candles at one price keep the current span: a span from a taller zoom
// (2 rows of 50 px here) must still widen to the row cap.
TEST_F(PriceFitterTest, OnePriceFitCapsRowHeight) {
    view.setViewport(1000, 11000, 99, 101); // 2 rows of tick 1 in 100 px
    bar(4000, 100, 100, 100, 1);
    bar(5000, 100, 100, 100, 1);
    const auto fit = fitter.gpuFitPriceWindow(1000, 11000, true);
    ASSERT_TRUE(fit);
    EXPECT_LE(100.0 * env.tick / (fit->second - fit->first), chart::PriceFitter::kMaxAutoRowPx + 1e-9);
    EXPECT_LE(fit->first, 100);
    EXPECT_GE(fit->second, 100);
}
