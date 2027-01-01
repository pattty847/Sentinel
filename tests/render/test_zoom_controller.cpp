#include "chart/core/ChartViewController.hpp"
#include "chart/core/PublishedFrame.hpp"
#include <gtest/gtest.h>
#include <cmath>
#include <limits>
#include <random>

namespace {
struct Environment final : chart::IChartEnvironment, chart::ITickOracle, chart::IHeatmapViewSink {
    chart::SurfaceFacts size{800, 400, 1};
    bool present = true;
    double tick = 1;
    std::function<int64_t(const heatmap::gpu::ViewWindow&)> predict; // empty: always units 1
    bool attached() const override { return present; }
    chart::SurfaceFacts surface() const override { return size; }
    double drawnTick() const override { return tick; }
    double priceScale() const override { return 1; }

    bool priceScaleCurrent() const override { return true; }
    chart::SpanLimits limits() const override { return {}; }
    int64_t liveAnchorMs() const override { return 100000; }
    int64_t liveOpenEndMs() const override { return 100000; }
    int64_t oldestAvailableMs() const override { return 0; }
    double recentMidPrice() const override { return 100; }
    std::optional<heatmap::gpu::ViewWindow> restView() const override { return std::nullopt; }
    int64_t predictTickUnits(const heatmap::gpu::ViewWindow& view) const override { return predict ? predict(view) : 1; }

    void setView(const heatmap::gpu::ViewWindow&, bool) override {}
};
struct Timer {
    bool active = false;
    int starts = 0, stops = 0;
    qint64 now = 0, deadline = 0;
    std::function<void()> fire;
    void advance(int ms) { now += ms; if (active && now >= deadline) { active = false; fire(); } }
};
struct TimerHandle final : chart::IZoomTimer {
    Timer& t;
    explicit TimerHandle(Timer& timer) : t(timer) {}
    bool isActive() const override { return t.active; }
    void start(int ms) override { t.active = true; t.deadline = t.now + ms; ++t.starts; }
    void stop() override { t.active = false; ++t.stops; }
};
struct ZoomTest : testing::Test {
    Environment env;
    chart::PublishedFrame published;
    chart::ChartViewController c{env, env, env, published};
    GridViewState& v = *c.viewPtr();
    chart::ZoomController& z = c.zoom();
    Timer timer;
    std::vector<std::string> events;
    void SetUp() override {
        c.session().timeframeMs = 1000;
        v.setViewportSize(800, 400);
        v.setAutoPriceScale(false);
        v.setViewport(0, 100000, 50, 150);
        v.enableAutoScroll(false);
        v.setRasterAnchor(.5, .5);
        c.zoomGlide().setClock([this] { return timer.now; });
        z.setTimerFactoryForTest([this](std::function<void()> fire) {
            timer.fire = std::move(fire);
            return std::make_unique<TimerHandle>(timer);
        });
        QObject::connect(&v, &GridViewState::viewportChanged, &c, [this] { events.push_back("view"); });
        QObject::connect(&v, &GridViewState::priceInteracted, &c, [this] { events.push_back("price"); });
        QObject::connect(&v, &GridViewState::autoScrollEnabledChanged, &c, [this] { events.push_back("follow"); });
        QObject::connect(&z, &chart::ZoomController::updateRequested, &c, [this] { events.push_back("update"); });
        QObject::connect(&c.zoomGlide(), &chart::ZoomGlide::rasterChanged, &c, [this] { events.push_back("raster"); });
        QObject::connect(&c.zoomGlide(), &chart::ZoomGlide::viewportChanged, &c, [this] { events.push_back("glide-view"); });
        QObject::connect(&c.zoomGlide(), &chart::ZoomGlide::polishRequested, &c, [this] { events.push_back("polish"); });
        QObject::connect(&c.zoomGlide(), &chart::ZoomGlide::updateRequested, &c, [this] { events.push_back("update"); });
    }
    void bounds(qint64 start, qint64 end, double lo, double hi) {
        EXPECT_EQ(v.getVisibleTimeStart(), start);
        EXPECT_EQ(v.getVisibleTimeEnd(), end);
        EXPECT_DOUBLE_EQ(v.getMinPrice(), lo);
        EXPECT_DOUBLE_EQ(v.getMaxPrice(), hi);
    }
    void wheel(int angle, bool null = true, int phase = 0, bool precise = false,
               bool time = true, bool price = false, chart::ZoomController::WheelRoute route = chart::ZoomController::WheelRoute::Chart) {
        z.wheelZoom(angle, null, Qt::ScrollPhase(phase), precise, 400, 200, time, price, route);
    }
};
// The stored minutes differ from the rounded drawn columns. A fixed Manual tick
// must still be predicted over the window the price-only operation will commit.
TEST_F(ZoomTest, PriceOnlyPredictionUsesStoredTime) {
    env.size = {640, 320, 1};
    env.tick = 1;
    c.session().timeframeMs = 60'000;
    v.setViewportSize(640, 320);
    const qint64 start = 120 * 60'000, end = 149 * 60'000;
    for (const bool gesture : {false, true}) {
        SCOPED_TRACE(gesture ? "price axis drag" : "price axis click");
        c.zoomGlide().endZoomGlide();
        v.setRasterAnchor(1.0, 0.5);
        v.setViewport(start, end, 100'080.5, 100'080.5 + 320.0 / 35);
        const auto before = c.camera().rasterCameraNow(false);
        ASSERT_EQ(before.colPx, 22);
        ASSERT_LT(before.drawnStartMs, double(start));
        int predictions = 0;
        env.predict = [&](const heatmap::gpu::ViewWindow& window) {
            ++predictions;
            EXPECT_EQ(window.timeLoMs, double(start));
            EXPECT_EQ(window.timeHiMs, double(end));
            return int64_t(1);
        };
        if (gesture) {
            z.zoomPriceDrag(240, 160);
            z.endZoomGesture();
        } else {
            z.zoomPriceClicks(1, 160);
        }
        EXPECT_GT(predictions, 0);
        EXPECT_EQ(v.getVisibleTimeStart(), start);
        EXPECT_EQ(v.getVisibleTimeEnd(), end);
        EXPECT_LT(v.getMaxPrice() - v.getMinPrice(), 320.0 / 35);
        env.predict = {};
    }
}

// Batched clicks: device H 320, $5 drawn, Manual $1 and its one-pixel floor
// predicting every rung's tick, price resting free at 1.400001 px rows where whole rows
// would hold P = 2. Two batched zoom-in clicks walk {$2, P 1} to {$1, P 1}; every glide
// frame, drawn at the old tick or the committed one, keeps a pixel footprint the
// coverage loop covers (ceil(rows per px) + 1 cells <= kCoverageCellsPerAxis).
// A fine Manual tick does not stop a zoom-out, and neither does the price: clicks walk
// whole-row rungs of the drawn tick (the Manual $1, then coarser presets with rows of at least
// one device px), far past the former bound of twice the price rounded up to a power of two
// ($2048 at $1000), and back. Every glide frame stays inside the coverage loop.
TEST_F(ZoomTest, AFineManualTickZoomsOutFarPastThePriceAndBack) {
    const double H = 400;
    env.tick = 1;
    env.predict = [&](const heatmap::gpu::ViewWindow& view) {
        const double unitsPerPx = (view.priceHi - view.priceLo) / H;
        return heatmap::flooredTickUnitsIf(1, int64_t(std::llround(env.tick)), unitsPerPx,
                                           [](int64_t) { return true; }, 0.25);
    };
    c.session().bookMid = 1000;
    v.setViewport(0, 100000, 950, 1050);
    c.applyGpuLimits();
    const auto span = [&] { return v.getMaxPrice() - v.getMinPrice(); };
    int coarser = 0;
    for (int click = 0; click < 30; ++click) {
        SCOPED_TRACE(testing::Message() << "click " << click);
        const double from = env.tick, before = span();
        timer.now = 0;
        z.zoomPriceClicks(-1, 200);
        ASSERT_GT(span(), before);
        const double to = c.glide().price.active ? c.glide().row.tick : from;
        env.tick = to; // the frame commits the predicted tick
        for (qint64 ms = 0; ms <= chart_raster::kZoomGlideMs; ms += 5) { // every glide frame, at either tick
            timer.now = ms;
            c.advanceFrame(ms);
            const auto cam = c.camera().rasterCameraNow(false);
            ASSERT_TRUE(cam.valid);
            for (const double drawnTick : {from, to})
                EXPECT_LE(std::ceil(1.0 / (cam.pxPerPrice() * drawnTick) - 1e-9) + 1, chart_raster::kCoverageCellsPerAxis)
                    << "at " << ms << " ms";
        }
        c.zoomGlide().endZoomGlide();
        const double rows = H * env.tick / span();
        EXPECT_GE(rows, 1.0 - 1e-9);
        EXPECT_NEAR(rows, std::round(rows), 1e-9 * rows) << "a whole-row rung";
        EXPECT_EQ(env.predict({0, 100000, v.getMinPrice(), v.getMaxPrice()}), int64_t(env.tick))
            << "the frame draws the rung's tick";
        coarser += env.tick > 1;
    }
    EXPECT_GT(coarser, 0) << "rows of $1 under one pixel drew a coarser tick";
    EXPECT_GT(span(), 100'000) << "far past the former bound";
    EXPECT_LT(v.getMinPrice(), 0);
    for (int click = 0; click < 200 && span() > 100; ++click) {
        const double before = span();
        z.zoomPriceClicks(1, 200);
        ASSERT_LT(span(), before) << "click " << click << " back in";
        if (c.glide().price.active) env.tick = c.glide().row.tick;
        c.zoomGlide().endZoomGlide();
    }
    EXPECT_LE(span(), 100);
}

// Continuous and stored-view zoom have no maximum either, and return to where they began.
TEST_F(ZoomTest, ContinuousZoomPassesZeroAndThePriceAndComesBack) {
    for (const bool stored : {true, false}) {
        SCOPED_TRACE(stored ? "stored view" : "continuous");
        c.session().bookMid = 1000;
        v.setViewport(0, 100000, 800, 1200);
        c.applyGpuLimits();
        auto zoom = [&](double factor) {
            if (stored) z.zoomStoredView(factor, 400, 200, false, true);
            else z.zoomContinuous(factor, 400, 200, false, true);
        };
        for (int i = 1; i <= 12; ++i) {
            zoom(0.5);
            EXPECT_NEAR(v.getMaxPrice() - v.getMinPrice(), 400 * std::ldexp(1.0, i), 1e-6) << i;
            EXPECT_NEAR((v.getMaxPrice() + v.getMinPrice()) / 2, 1000, 1e-6) << "about the cursor";
        }
        EXPECT_LT(v.getMinPrice(), -800'000);
        for (int i = 0; i < 12; ++i) zoom(2);
        EXPECT_NEAR(v.getMinPrice(), 800, 1e-6);
        EXPECT_NEAR(v.getMaxPrice(), 1200, 1e-6);
        z.endZoomGesture();
        c.zoomGlide().endZoomGlide();
    }
}

// An accumulated Manual zoom-out (the reviewer's case: H 400, Manual $1 rows of one pixel,
// price $100,000; eleven clicks at once, or eleven before any frame, target $500 rows):
// until the coarser tick commits, a frame drawn at $1 would need 9 cells per pixel. The
// frame waits at the coverage loop's scale instead, then the glide lands on its end.
TEST_F(ZoomTest, AnAccumulatedZoomOutNeverDrawsRowsTheCoverageLoopSkips) {
    for (const bool batched : {false, true}) {
        SCOPED_TRACE(batched ? "eleven calls before a frame" : "one call of eleven clicks");
        env.tick = 1;
        env.predict = [&](const heatmap::gpu::ViewWindow& view) {
            return heatmap::flooredTickUnitsIf(1, int64_t(std::llround(env.tick)), (view.priceHi - view.priceLo) / 400,
                                               [](int64_t) { return true; }, 0.25);
        };
        c.session().bookMid = 100'000;
        c.zoomGlide().endZoomGlide();
        v.setViewport(0, 100000, 99'800, 100'200);
        c.applyGpuLimits();
        timer.now = 0;
        if (batched) for (int i = 0; i < 11; ++i) z.zoomPriceClicks(-1, 200);
        else z.zoomPriceClicks(-11, 200);
        ASSERT_TRUE(c.glide().price.active);
        const auto end = c.glide().row;
        EXPECT_GE(end.tick, 100) << "a coarse target tick";
        int widest = 0;
        for (qint64 ms = 0; ms <= 4 * chart_raster::kZoomGlideMs; ms += 4) {
            if (ms == 32) env.tick = end.tick; // the coarser tick commits two frames in
            timer.now = ms;
            c.advanceFrame(ms);
            const auto cam = c.camera().rasterCameraNow(false);
            ASSERT_TRUE(cam.valid);
            const int cells = int(std::ceil(1.0 / (cam.pxPerPrice() * env.tick) - 1e-9)) + 1;
            widest = std::max(widest, cells);
            EXPECT_LE(cells, chart_raster::kCoverageCellsPerAxis) << ms << " ms at $" << env.tick;
        }
        EXPECT_FALSE(c.zoomGlide().gliding()) << "the glide landed";
        EXPECT_NEAR(v.getMaxPrice() - v.getMinPrice(), 400 * end.tick / end.rowPx, 1e-6) << "on its end";
    }
}

// Clicks step on from a glide's committed target: Manual $2 over a $400 view, in and out
// before and between glide frames (+1, +1, -1 first, then a seeded walk).
TEST_F(ZoomTest, ClicksMidGlideNeverMoveAgainstTheirDirection) {
    const double H = 400;
    env.tick = 2;
    env.predict = [&](const heatmap::gpu::ViewWindow& view) {
        const double upp = (view.priceHi - view.priceLo) / H;
        const auto all = [](int64_t) { return true; };
        const int64_t pick = 2; // locked Manual tick
        return heatmap::flooredTickUnitsIf(pick, int64_t(std::llround(env.tick)), upp, all, .25);
    };
    v.setViewport(0, 100000, 800, 1200);
    std::mt19937 rng(20261206);
    std::vector<int> clicks{1, 1, -1};
    for (int i = 0; i < 60; ++i) clicks.push_back(rng() % 2 ? 1 : -1);
    timer.now = 0;
    for (size_t i = 0; i < clicks.size(); ++i) {
        SCOPED_TRACE(testing::Message() << "click " << i << " (" << clicks[i] << ")");
        const double before = v.getMaxPrice() - v.getMinPrice();
        z.zoomPriceClicks(clicks[i], 100);
        const double after = v.getMaxPrice() - v.getMinPrice();
        EXPECT_GE(clicks[i] * (before - after), -1e-12 * before);
        if (i >= 3 && rng() % 3 == 0) { // some glide frames in between, and a commit
            timer.now += 24;
            c.advanceFrame(timer.now);
            if (c.glide().price.active) env.tick = c.glide().row.tick;
        }
    }
}

// A continuous gesture that grabs a price glide in flight continues from the drawn window,
// not from the glide's committed target: $2 over a $400 view, two inward clicks commit $200
// while the frame still draws $400. An outward step widens the $400 about the cursor.
TEST_F(ZoomTest, AGestureGrabbingAGlideContinuesFromTheDrawnWindow) {
    env.tick = 2;
    env.predict = [](const heatmap::gpu::ViewWindow&) { return int64_t(2); };
    v.setViewport(0, 100000, 800, 1200);
    timer.now = 0;
    z.zoomPriceClicks(1, 100);
    z.zoomPriceClicks(1, 100);
    ASSERT_TRUE(c.glide().price.active);
    ASSERT_LT(v.getMaxPrice() - v.getMinPrice(), 300) << "the clicks committed a narrower target";
    const auto before = c.camera().rasterCameraNow(false);
    ASSERT_NEAR(before.heightDev / before.pxPerPrice(), 400, 1e-6) << "the frame still draws the $400 window";
    const double price = before.priceAtYDev(100);
    z.zoomContinuous(0.99, 400, 100, false, true);
    EXPECT_NEAR(v.getMaxPrice() - v.getMinPrice(), 400 / 0.99, 1e-6);
    EXPECT_NEAR(c.camera().rasterCameraNow(false).yDev(price), 100, 0.5) << "the price under the cursor stays";
    z.zoomContinuous(1.01, 400, 100, false, true);
    EXPECT_NEAR(v.getMaxPrice() - v.getMinPrice(), 400 / 0.99 / 1.01, 1e-6);
}

// A click that ends a gesture never moves price against its direction: $1 rows, H 400, a
// gesture out to $278. Settling the gesture first ($1 rows of 2 px, $200) and stepping from
// there would let a zoom-out click narrow the view; both clicks step from the gesture's view.
TEST_F(ZoomTest, AClickEndingAGestureNeverMovesAgainstItsDirection) {
    env.tick = 1;
    v.setViewport(0, 100000, 875, 1125);
    z.zoomContinuous(0.9, 400, 200, false, true);
    ASSERT_TRUE(c.glide().gesture);
    const double outward = v.getMaxPrice() - v.getMinPrice();
    ASSERT_NEAR(outward, 250 / 0.9, 1e-9);
    z.zoomPriceClicks(-1, 200);
    EXPECT_FALSE(c.glide().gesture);
    c.zoomGlide().endZoomGlide();
    EXPECT_GT(v.getMaxPrice() - v.getMinPrice(), outward) << "a zoom-out click steps outward of the gesture's view";
    z.zoomContinuous(1.2, 400, 200, false, true);
    const double gesture = v.getMaxPrice() - v.getMinPrice();
    z.zoomPriceClicks(1, 200);
    c.zoomGlide().endZoomGlide();
    EXPECT_LT(v.getMaxPrice() - v.getMinPrice(), gesture) << "a zoom-in click steps inward of the gesture's view";
}

// A gesture on both axes ended by a price click: time settles on its nearest column rung
// about the gesture's point, price takes the click's rung stepped from the gesture's view,
// and the time and price under the cursor stay on every glide frame.
TEST_F(ZoomTest, APriceClickEndingABothAxisGestureSettlesTimeAndStepsPrice) {
    env.tick = 1;
    timer.now = 0;
    z.zoomContinuous(1.1, 400, 200, true, true);
    ASSERT_TRUE(c.glide().gesture);
    const double gesture = v.getMaxPrice() - v.getMinPrice();
    const auto before = c.camera().rasterCameraNow(false);
    const double price = before.priceAtYDev(200), time = before.timeAtXDev(400);
    z.zoomPriceClicks(1, 200);
    EXPECT_FALSE(c.glide().gesture);
    EXPECT_LT(v.getMaxPrice() - v.getMinPrice(), gesture) << "price stepped inward of the gesture's view";
    ASSERT_TRUE(c.glide().time.active) << "time settles";
    ASSERT_GT(c.glide().colPx, 0);
    EXPECT_EQ(v.getVisibleTimeEnd() - v.getVisibleTimeStart(), std::llround(800.0 * 1000 / c.glide().colPx))
        << "on a whole-column rung";
    for (qint64 ms = 0; ms <= 2 * chart_raster::kZoomGlideMs; ms += 5) {
        timer.now = ms;
        c.advanceFrame(ms);
        const auto cam = c.camera().rasterCameraNow(false);
        EXPECT_NEAR(cam.yDev(price), 200, 0.5) << ms << " ms";
        EXPECT_NEAR(cam.xDev(time), 400, 0.5) << ms << " ms";
    }
    EXPECT_FALSE(c.zoomGlide().gliding());
}

// A gesture's release reads its intended scale, not the frame the coverage clamp holds
// back before a coarser tick commits: Manual $1 (h 0.25) over $400, four outward steps
// of 0.6 (stored $3086.42; the clamp holds the frame at $2800 while $1 is drawn). The
// release lands on the same rung whether or not the coarser tick committed first, and
// never inward of the gesture.
TEST_F(ZoomTest, AGestureReleaseDoesNotDependOnTheTickCommit) {
    const double H = 400;
    env.predict = [&](const heatmap::gpu::ViewWindow& view) {
        return heatmap::flooredTickUnitsIf(1, int64_t(std::llround(env.tick)), (view.priceHi - view.priceLo) / H,
                                           [](int64_t) { return true; }, 0.25);
    };
    double landed[2] = {0, 0};
    for (const bool committed : {false, true}) {
        SCOPED_TRACE(committed ? "the coarser tick committed first" : "released before the commit");
        c.zoomGlide().endZoomGlide();
        env.tick = 1;
        v.setViewport(0, 100000, 99'800, 100'200);
        for (int i = 0; i < 4; ++i) z.zoomContinuous(0.6, 400, 200, false, true);
        const double stored = v.getMaxPrice() - v.getMinPrice();
        EXPECT_NEAR(stored, 400 / std::pow(0.6, 4), 1e-6);
        if (committed)
            env.tick = double(env.predict({0, 100000, v.getMinPrice(), v.getMaxPrice()}));
        z.endZoomGesture();
        c.zoomGlide().endZoomGlide();
        landed[committed] = v.getMaxPrice() - v.getMinPrice();
        EXPECT_GE(landed[committed], stored / chart_raster::kZoomStepRatio) << "not reversed inward";
    }
    EXPECT_DOUBLE_EQ(landed[0], landed[1]);
}

// Interaction fuzz over the real policies (ZoomController, ZoomGlide, ChartCamera,
// GridViewState, ViewCommands): 200 seeded sequences of 60 events (two Manual
// presets alternate; device pixel ratio 1 and 2 alternate in pairs) drawn from price
// clicks in and out (single and batched), continuous gestures with a moving cursor and their
// release, axis-drag style held gestures, glide frames of random dt, tick commits at random
// delays, reference price changes, pan drags
// Manual preset changes and resizes. Every fourth seed (Manual $1 at 100,000) leans outward and commits the tick
// late, so the coverage clamp holds frames back. After every event:
//  (i) the stored window is finite, ordered and representable, and only a zoom changes its span;
//  (ii) a reference price change alone keeps the stored bounds;
//  (iii) across a zoom event (a click, a continuous step, a gesture's release) the price
//      drawn under the cursor moves at most 0.5 device px in the drawn frame, clamped frames
//      included, on either side of zero;
//  (iv) every drawn frame's rows are inside the coverage loop, and at rest right after a tick
//      commit the committed tick over the stored span gives rows of at least one device px;
//  (vi) a zoom-out never narrows the stored span and a zoom-in never widens it.
// A gesture release's independence from the tick commit order is
// AGestureReleaseDoesNotDependOnTheTickCommit; the rest rule's class stability under
// translation is not checked here.
TEST_F(ZoomTest, InteractionFuzzKeepsTheLandingsInvariants) {
    for (int seed = 0; seed < 200; ++seed) {
        std::mt19937 rng(uint32_t(seed) * 2654435761u + 17);
        auto uni = [&](double a, double b) { return std::uniform_real_distribution<double>(a, b)(rng); };
        auto pick = [&](int n) { return int(rng() % uint32_t(n)); };
        int64_t requested = seed % 2 ? 1 : 2;
        const double dpr = (seed / 2) % 2 ? 2 : 1;
        c.zoomGlide().endZoomGlide();
        if (c.glide().gesture) z.endZoomGesture();
        c.zoomGlide().endZoomGlide();
        env.size = {800, 400, dpr};
        v.setViewportSize(800, 400);
        env.tick = double(requested);
        env.predict = [&](const heatmap::gpu::ViewWindow& view) {
            const double upp = (view.priceHi - view.priceLo) / (env.size.heightLogical * env.size.dpr); // per device px
            const auto all = [](int64_t) { return true; };
            const int64_t current = int64_t(std::llround(env.tick));
            return heatmap::flooredTickUnitsIf(requested, current, upp, all, .25);
        };
        // Every fourth seed (Manual $1) sits at 100,000, where an outward run outpaces the tick
        // commit and the coverage clamp holds frames back.
        const bool outward = seed % 4 == 3; // these seeds lean outward
        const double centre = outward ? 100'000 : 1000;
        c.session().bookMid = centre;
        v.setViewport(0, 100000, centre - 200, centre + 200);
        c.applyGpuLimits();
        timer.now = 0;
        double x = 400, y = 200;
        for (int event = 0; event < 60; ++event) {
            SCOPED_TRACE(testing::Message() << "seed " << seed << " event " << event);
            const double before = v.getMaxPrice() - v.getMinPrice();
            const double loBefore = v.getMinPrice(), hiBefore = v.getMaxPrice();
            const auto shownBefore = c.camera().rasterCameraNow(false);
            const auto intendedBefore = c.camera().intendedCameraNow(false);
            // A continuous step joining price continues from the drawn window (a glide frame may
            // be wider than its target): it is the span the step is judged against.
            const bool joins = !(c.glide().gesture && c.glide().gesturePrice);
            const bool releases = c.glide().gesture; // a release keeps the last gesture point's price
            double from = before;
            int direction = 0; // +1 zoom-in, -1 zoom-out, 0 not a zoom
            bool limitOnly = false, committed = false;
            const int kind = pick(11);
            if (kind <= 1) { // clicks, single or batched
                const int n = 1 + (pick(3) == 0 ? pick(3) : 0);
                direction = pick(outward ? 3 : 2) == 1 ? 1 : -1;
                y = uni(20, env.size.heightLogical - 20);
                z.zoomPriceClicks(direction * n, y);
            } else if (kind <= 3) { // a continuous gesture step at a moving cursor
                y = std::clamp(y + uni(-40, 40), 10.0, env.size.heightLogical - 10); // the cursor stays on the chart
                const double factor = outward ? uni(0.5, 1.1) : uni(0.55, 1.25);
                direction = factor > 1 ? 1 : -1;
                if (joins && intendedBefore.valid) from = intendedBefore.heightDev / intendedBefore.pxPerPrice();
                if (pick(3) == 0) z.zoomContinuousFor(factor, x, y, false, true, 0); // a held axis drag
                else z.zoomContinuous(factor, x, y, false, true);
            } else if (kind == 4) {
                z.endZoomGesture();
            } else if (kind == 5) { // glide frames
                timer.now += qint64(uni(1, 60));
                c.advanceFrame(timer.now);
            } else if (kind == 6) { // the tick the frame chose commits (late on the outward seeds)
                if (outward && pick(4) != 0) continue;
                env.tick = double(env.predict({0, 100000, v.getMinPrice(), v.getMaxPrice()}));
                committed = !c.glide().gesture && !c.zoomGlide().gliding();
            } else if (kind == 7) { // the reference price changes
                static const double prices[] = {100, 128, 128.01, 256, 256.5, 700, 1000, 3000, 65'536, 100'000};
                c.session().bookMid = outward ? prices[8 + pick(2)] : prices[pick(10)];
                c.applyGpuLimits();
                limitOnly = true;
            } else if (kind == 8) { // a pan drag
                if (c.glide().gesture) z.endZoomGesture();
                c.commands().beginPanAt(400, 200);
                c.commands().updatePanAt(400 + uni(-50, 50), 200 + uni(-80, 80));
                c.commands().endPanAt();
            } else if (kind == 10) { // a new locked Manual preset, committed by a later frame
                static const int64_t presets[] = {1, 2, 5, 10};
                requested = presets[pick(4)];
            } else { // a resize
                const double h = std::round(uni(300, 500));
                env.size.heightLogical = h;
                v.setViewportSize(800, h);
            }
            const double after = v.getMaxPrice() - v.getMinPrice();
            ASSERT_TRUE(v.representsPrices(v.getMinPrice(), v.getMaxPrice())) << "(i)";
            if (direction == 0 && kind != 4 && kind != 8) ASSERT_EQ(after, before) << "(i) only a zoom changes the span";
            if (limitOnly) {
                ASSERT_EQ(v.getMinPrice(), loBefore) << "(ii) a reference price change moved the view";
                ASSERT_EQ(v.getMaxPrice(), hiBefore);
            }
            if (direction > 0) ASSERT_LE(after, from * (1 + 1e-12)) << "(vi) a zoom-in widened the view (kind " << kind << ")";
            if (direction < 0) ASSERT_GE(after, from * (1 - 1e-12)) << "(vi) a zoom-out narrowed the view (kind " << kind << ", gesture " << c.glide().gesture << ")";
            const auto shown = c.camera().rasterCameraNow(false), intended = c.camera().intendedCameraNow(false);
            if (!shown.valid) continue;
            const auto clamped = [](const chart_raster::RasterCamera& a, const chart_raster::RasterCamera& b) {
                return std::abs(a.pxPerPrice() - b.pxPerPrice()) > 1e-9 * a.pxPerPrice();
            };
            if ((direction != 0 || (kind == 4 && releases)) && shownBefore.valid) {
                const double price = shownBefore.priceAtYDev(y * env.size.dpr);
                ASSERT_NEAR(shown.yDev(price), y * env.size.dpr, 0.5 + 1e-6) << "(iii) the price under the cursor moved (event kind " << kind << ", gesture " << c.glide().gesture
                    << ", gliding " << c.zoomGlide().gliding() << ", span " << before << " -> " << after << ", clamped "
                    << clamped(shownBefore, intendedBefore) << clamped(shown, intended) << ")";
            }
            ASSERT_LE(std::ceil(1.0 / (shown.pxPerPrice() * env.tick) - 1e-9) + 1, chart_raster::kCoverageCellsPerAxis)
                << "(iv) rows the coverage loop skips";
            if (committed) // the committed tick over the stored span, not the rasterised camera (its P = 1 fallback)
                ASSERT_GE(env.size.heightLogical * dpr * env.tick / after, 1.0 - 1e-9) << "(iv) resting rows under one device px";
        }
    }
}

// The price under the cursor is read from the drawn picture, the scale from the intended
// camera (the reviewer's replay): Manual $1 (h 0.25) over $400 at 100,000, four outward steps
// of 0.6 at y 200 with the coarser tick pending (stored $3086.42, the clamp draws $2800).
// A 0.99 step at y 100 keeps the price drawn there under the cursor (reading it from the
// intended camera moved it 10.2 px while the frame stayed clamped).
TEST_F(ZoomTest, AContinuousStepInAClampedFrameAnchorsOnTheDrawnPicture) {
    const double H = 400;
    env.tick = 1;
    env.predict = [&](const heatmap::gpu::ViewWindow& view) {
        return heatmap::flooredTickUnitsIf(1, int64_t(std::llround(env.tick)), (view.priceHi - view.priceLo) / H,
                                           [](int64_t) { return true; }, 0.25);
    };
    v.setViewport(0, 100000, 99'800, 100'200);
    for (int i = 0; i < 4; ++i) z.zoomContinuous(0.6, 400, 200, false, true);
    const auto before = c.camera().rasterCameraNow(false), intended = c.camera().intendedCameraNow(false);
    ASSERT_GT(before.pxPerPrice(), intended.pxPerPrice() * 1.05) << "the frame is clamped";
    const double price = before.priceAtYDev(100);
    z.zoomContinuous(0.99, 400, 100, false, true);
    const auto after = c.camera().rasterCameraNow(false);
    EXPECT_GT(after.pxPerPrice(), c.camera().intendedCameraNow(false).pxPerPrice() * 1.05) << "still clamped";
    EXPECT_NEAR(after.yDev(price), 100, 0.5) << "the drawn price under the cursor stays";
}

// A click in a coverage-clamped frame glides from the intended scale placed on the drawn
// picture (the reviewer's replay): the continuous fixture's four 0.6 steps, released with
// the coarser tick pending (stored $4000, the glide at progress zero, $1 drawn), then a
// zoom-out click at y 100 (target $8000). The price drawn under the cursor stays within
// half a device pixel on every frame (it used to jump 9.28 px on the first, starting the
// glide from the intended camera's own origin), and after the coarser tick commits.
TEST_F(ZoomTest, AClickInAClampedFrameKeepsTheDrawnPriceUnderTheCursor) {
    const double H = 400;
    env.tick = 1;
    env.predict = [&](const heatmap::gpu::ViewWindow& view) {
        return heatmap::flooredTickUnitsIf(1, int64_t(std::llround(env.tick)), (view.priceHi - view.priceLo) / H,
                                           [](int64_t) { return true; }, 0.25);
    };
    v.setViewport(0, 100000, 99'800, 100'200);
    timer.now = 0;
    for (int i = 0; i < 4; ++i) z.zoomContinuous(0.6, 400, 200, false, true);
    z.endZoomGesture();
    ASSERT_NEAR(v.getMaxPrice() - v.getMinPrice(), 4000, 1e-6);
    const auto before = c.camera().rasterCameraNow(false);
    const double price = before.priceAtYDev(100);
    ASSERT_NEAR(price, 100700, 1e-6);
    z.zoomPriceClicks(-1, 100);
    ASSERT_NEAR(v.getMaxPrice() - v.getMinPrice(), 8000, 1e-6);
    ASSERT_TRUE(c.glide().price.active);
    for (qint64 ms = 0; ms <= 2 * chart_raster::kZoomGlideMs + 10; ms += 5) {
        timer.now = ms;
        c.advanceFrame(ms);
        EXPECT_NEAR(c.camera().rasterCameraNow(false).yDev(price), 100, 0.5) << ms << " ms";
    }
    env.tick = double(env.predict({0, 100000, v.getMinPrice(), v.getMaxPrice()}));
    c.advanceFrame(timer.now += 16);
    EXPECT_NEAR(c.camera().rasterCameraNow(false).yDev(price), 100, 0.5) << "after the coarser tick commits";
}

TEST_F(ZoomTest, BatchedPriceClicksKeepEveryGlideFrameInsideTheCoverageLoop) {
    const int H = 320;
    env.size = {800, double(H), 1};
    v.setViewportSize(800, H);
    env.tick = 5;
    env.predict = [&](const heatmap::gpu::ViewWindow& view) {
        const double unitsPerPx = (view.priceHi - view.priceLo) / double(H);
        return heatmap::flooredTickUnitsIf(1, int64_t(std::llround(env.tick)), unitsPerPx,
                                          [](int64_t) { return true; }, .25);
    };
    const double span = double(H) * 5 / 1.400001;
    v.setViewport(0, 100000, 1000 - span / 2, 1000 + span / 2);
    published.setStep({2, 8, false, 5, 2});
    const auto rest = c.camera().restCameraNow(false);
    ASSERT_TRUE(rest.free);
    ASSERT_NEAR(rest.rowPxF, 1.400001, 1e-9);
    published.setStep(rest.step());
    z.zoomPriceClicks(3, 160);
    ASSERT_TRUE(c.glide().price.active);
    ASSERT_EQ(c.glide().row, (chart_raster::RowRung{1.0, 2})) << "three clicks return to the Manual $1 preset at two pixels";
    const double from = 5, to = c.glide().row.tick;
    int widest = 0;
    for (qint64 ms = 0; ms <= 2 * chart_raster::kZoomGlideMs; ++ms) {
        if (ms == 4) env.tick = to; // the frame commits the predicted tick
        timer.now = ms;
        c.advanceFrame(ms);
        const auto cam = c.camera().rasterCameraNow(false);
        ASSERT_TRUE(cam.valid);
        for (const double drawnTick : {from, to}) { // the world scale drawn at either tick
            const double rowsPerPx = 1.0 / (cam.pxPerPrice() * drawnTick);
            const int cells = int(std::ceil(rowsPerPx - 1e-9)) + 1;
            widest = std::max(widest, cells);
            EXPECT_LE(cells, chart_raster::kCoverageCellsPerAxis) << ms << " ms at $" << drawnTick;
        }
    }
    EXPECT_FALSE(c.zoomGlide().gliding()) << "the glide landed";
    EXPECT_GT(widest, 4) << "the scenario does reach past the former four-cell loop";
}

TEST(WheelInterpreterTest, EveryClassificationCombination) {
    using K = chart::WheelInterpreter::Kind;
    // Explicit truth table: columns are null/non-null pixels crossed with plain/precise.
    for (int angle : {-240, -120, -60, 0, 60, 120, 240}) {
        const bool multiple = angle == -240 || angle == -120 || angle == 120 || angle == 240;
        for (int phase : {0, 1, 2, 3, 4}) {
            for (bool null : {false, true}) for (bool precise : {false, true}) {
                K expected = angle == 0 ? K::Ignore : K::Continuous;
                if (phase == 3) expected = K::End;
                if (phase == 0 && !precise && (null || multiple)) expected = K::Notch;
                EXPECT_EQ(chart::WheelInterpreter::classify(angle, null, phase, precise), expected)
                    << angle << "," << null << "," << phase << "," << precise;
            }
        }
    }
}
TEST_F(ZoomTest, SetRungChangesOnlySelectedAxes) {
    const auto drawn = c.camera().rasterCameraNow(false);
    ASSERT_TRUE(z.setZoomRung(drawn, .25, .75, true, 16, false, {}));
    bounds(12500, 62500, 50, 150);
    EXPECT_DOUBLE_EQ(v.rasterAnchor().fracX, .25);
    EXPECT_DOUBLE_EQ(v.rasterAnchor().fracY, .5);
    ASSERT_TRUE(z.setZoomRung(drawn, .25, .75, false, 0, true, {1, 8}));
    bounds(12500, 62500, 62.5, 112.5);
    ASSERT_TRUE(z.setZoomRung(drawn, .25, .75, false, 0, true, {-80, 0}));
    bounds(12500, 62500, 55, 135);
    EXPECT_FALSE(z.setZoomRung({}, .5, .5, true, 16, true, {1,8}));
    bounds(12500, 62500, 55, 135);
}
TEST_F(ZoomTest, StoredViewClampsAndPreservesSignalOrder) {
    v.setMinSpans(60000, 60);
    v.setMaxTimeSpan(120000);
    v.enableAutoScroll(true);
    events.clear();
    z.zoomStoredView(2, 200, 300, true, true);
    bounds(10000, 70000, 60, 120);
    EXPECT_EQ(events, (std::vector<std::string>{"view", "price", "follow", "update"}));
    events.clear();
    z.zoomStoredView(2, 200, 300, true, true);
    EXPECT_TRUE(events.empty());
    z.zoomStoredView(.1, -10, 900, true, true);
    bounds(10000, 130000, 60, 660); // time at its maximum, price has none
    EXPECT_DOUBLE_EQ(v.rasterAnchor().fracX, 0);
    EXPECT_DOUBLE_EQ(v.rasterAnchor().fracY, 1);
}
TEST_F(ZoomTest, StoredViewZeroSurfaceUsesCenter) {
    env.size = {0,0,1};
    z.zoomStoredView(2, 200, 300, true, true);
    bounds(25000, 75000, 75, 125);
}
TEST_F(ZoomTest, ClicksRejectZeroDraggingAndUnselectedAxes) {
    z.zoomClicks(0,400,200);
    z.zoomClicks(1,400,200,false,false);
    v.handlePanStart({0,0});
    events.clear();
    z.zoomClicks(1,400,200);
    bounds(0,100000,50,150);
    EXPECT_TRUE(events.empty());
}
TEST_F(ZoomTest, ClicksUseStoredFallbackWithoutCamera) {
    env.size.widthLogical = 0;
    z.zoomClicks(1,400,200);
    bounds(10000,90000,60,140);
    EXPECT_FALSE(c.zoomGlide().gliding());
    EXPECT_EQ(events, (std::vector<std::string>{"view","price","update"}));
}
TEST_F(ZoomTest, ClicksAccumulateFromTargetAndKeepAutoPrice) {
    v.setAutoPriceScale(true);
    events.clear();
    z.zoomClicks(1,400,200);
    bounds(10000,90000,50,150);
    EXPECT_EQ(c.glide().colPx, 10);
    EXPECT_TRUE(c.glide().time.active);
    EXPECT_FALSE(c.glide().price.active);
    z.zoomClicks(1,400,200);
    bounds(19231,80769,50,150);
    EXPECT_EQ(c.glide().colPx, 13);
    EXPECT_EQ(events, (std::vector<std::string>{"view","raster","glide-view","polish","update",
                                             "view","raster","glide-view","polish","update"}));
}
TEST_F(ZoomTest, ClicksPriceRungAndDirectionalFallback) {
    z.zoomClicks(1,200,300,false,true);
    bounds(0,100000,55,135);
    EXPECT_EQ(c.glide().row.rowPx,5);
    c.zoomGlide().endZoomGlide();
    env.tick = 0;
    // A valid time camera with no rows falls back to the directional price ratio.
    v.setMinSpans(0,100);
    z.zoomClicks(-1,400,200,false,true);
    bounds(0,100000,45,145);
}
TEST_F(ZoomTest, ClicksAtLimitsLeaveViewAndSignalsAlone) {
    v.setMinSpans(100000,100);
    v.setMaxTimeSpan(100000);
    events.clear();
    z.zoomClicks(1,400,200);
    bounds(0,100000,50,150);
    EXPECT_TRUE(events.empty());
    z.zoomClicks(-1,400,200,true,false);
    EXPECT_TRUE(events.empty());
    z.zoomClicks(-1,400,200);
    EXPECT_EQ(v.getVisibleTimeEnd() - v.getVisibleTimeStart(), 100000);
    EXPECT_NEAR(v.getMaxPrice() - v.getMinPrice(), 400./3, 1e-9) << "price has no maximum: 3 px rows";
}
TEST_F(ZoomTest, ContinuousTimerRestartsAndSettles) {
    z.zoomContinuous(2,400,200,true,false);
    bounds(25000,75000,50,150);
    EXPECT_TRUE(c.glide().gestureTime);
    EXPECT_FALSE(c.glide().gesturePrice);
    ASSERT_TRUE(z.gestureSettlePending());
    EXPECT_EQ(timer.deadline,160);
    timer.advance(159);
    EXPECT_TRUE(c.glide().gesture);
    z.zoomContinuousFor(2,400,200,true,false,1000);
    EXPECT_EQ(timer.deadline,1159);
    bounds(37500,62500,50,150);
    timer.advance(999);
    EXPECT_TRUE(c.glide().gesture);
    timer.advance(1);
    EXPECT_FALSE(c.glide().gesture);
    EXPECT_FALSE(z.gestureSettlePending());
    EXPECT_EQ(timer.starts,2);
    EXPECT_EQ(timer.stops,1);
}
TEST_F(ZoomTest, ContinuousAxesJoinAndClamp) {
    v.setMinSpans(60000,60);
    v.setMaxTimeSpan(120000);
    v.enableAutoScroll(true);
    events.clear();
    z.zoomContinuous(2,200,300,true,false);
    bounds(10000,70000,50,150);
    z.zoomContinuous(2,200,300,false,true);
    bounds(10000,70000,60,120);
    EXPECT_TRUE(c.glide().gestureTime && c.glide().gesturePrice);
    EXPECT_EQ(events, (std::vector<std::string>{"view","follow","update","view","price","update"}));
    z.zoomContinuous(.1,200,300,true,true);
    bounds(-5000,115000,-75,525);
}
TEST_F(ZoomTest, ContinuousRejectsInvalidAndFallsBackBeforeGesture) {
    for (double f : {0.,-1.,1.,std::numeric_limits<double>::infinity(),std::numeric_limits<double>::quiet_NaN()})
        z.zoomContinuous(f,400,200);
    z.zoomContinuous(2,400,200,false,false);
    EXPECT_TRUE(events.empty());
    env.size.widthLogical=0;
    z.zoomContinuous(2,400,200,true,true);
    bounds(25000,75000,75,125);
    EXPECT_FALSE(c.glide().gesture);
    c.glide().gesture=true;
    events.clear();
    z.zoomContinuous(2,400,200);
    EXPECT_TRUE(events.empty());
}
TEST_F(ZoomTest, EndGestureSettlesAndClickEndsGestureFirst) {
    z.zoomContinuous(1.1,200,300,true,true);
    events.clear();
    z.endZoomGesture();
    EXPECT_FALSE(c.glide().gesture);
    EXPECT_FALSE(z.gestureSettlePending());
    EXPECT_EQ(c.glide().colPx,9);
    EXPECT_EQ(c.glide().row.rowPx,4);
    EXPECT_EQ(events, (std::vector<std::string>{"view","raster","glide-view","polish","update"}));
    z.zoomContinuous(1.1,200,300,true,false);
    z.zoomClicks(1,200,300,true,false);
    EXPECT_FALSE(c.glide().gesture);
    EXPECT_FALSE(z.gestureSettlePending());
}
TEST_F(ZoomTest, EndGestureNoOpAndInvalidCamera) {
    z.endZoomGesture();
    EXPECT_TRUE(events.empty());
    z.zoomContinuous(2,400,200);
    env.size.widthLogical=0;
    events.clear();
    z.endZoomGesture();
    EXPECT_EQ(events,(std::vector<std::string>{"update"}));
    EXPECT_FALSE(c.glide().gesture);
}
TEST_F(ZoomTest, WheelCarriesPartialOnlyAndDropsRouteAxesReversal) {
    wheel(60);
    bounds(0,100000,50,150);
    wheel(60);
    EXPECT_EQ(c.glide().colPx,10);
    wheel(60);
    wheel(-60);
    EXPECT_EQ(c.glide().colPx,10);
    wheel(-60);
    EXPECT_EQ(c.glide().colPx,8);
    wheel(60);
    wheel(60,true,0,false,true,false,chart::ZoomController::WheelRoute::TimeAxis);
    EXPECT_EQ(c.glide().colPx,8);
    wheel(60,true,0,false,false,true,chart::ZoomController::WheelRoute::TimeAxis);
    EXPECT_EQ(c.glide().colPx,8);
    wheel(1200);
    EXPECT_EQ(c.glide().colPx,20);
    wheel(-120);
    EXPECT_EQ(c.glide().colPx,16);
}
TEST_F(ZoomTest, WheelPixelNotchesPrecisePhasesAndEnd) {
    wheel(120,false);
    EXPECT_EQ(c.glide().colPx,10);
    wheel(30,false,2,true);
    EXPECT_TRUE(c.glide().gesture);
    EXPECT_EQ(timer.deadline,160);
    wheel(0,false,3,true);
    EXPECT_FALSE(c.glide().gesture);
    events.clear();
    wheel(0,false,0,true);
    EXPECT_TRUE(events.empty());
}
TEST_F(ZoomTest, PriceAxisDragStaysContinuousUntilRelease) {
    // Press records the pointer in QML; the first move enters the policy gesture.
    double lastY = 200;
    double expectedSpan = 100;
    for (double y : {198., 195., 193., 196.}) {
        const auto before = c.camera().rasterCameraNow(false);
        const double anchorPrice = before.priceAtYDev(y);
        const double delta = -(y - lastY) * 24.0;
        lastY = y;
        expectedSpan /= 1.0 + delta * .0005;
        z.zoomPriceDrag(delta, y);
        ASSERT_TRUE(c.glide().gesture);
        EXPECT_FALSE(c.glide().price.active);
        const auto moved = c.camera().rasterCameraNow(false);
        EXPECT_NEAR(moved.drawnMaxPrice - moved.drawnMinPrice, expectedSpan, 1e-10);
        EXPECT_NEAR(moved.priceAtYDev(y), anchorPrice, 1e-10);
        EXPECT_DOUBLE_EQ(moved.drawnStartMs, before.drawnStartMs);
        EXPECT_DOUBLE_EQ(moved.drawnEndMs, before.drawnEndMs);
        // Hold the button stationary beyond the old safety timeout, then render.
        for (int elapsed : {1000, 90, 1500}) {
            timer.advance(elapsed);
            c.zoomGlide().advanceZoomGlide(timer.now);
            EXPECT_TRUE(c.glide().gesture);
            EXPECT_FALSE(c.glide().price.active);
            const auto held = c.camera().rasterCameraNow(false);
            EXPECT_DOUBLE_EQ(held.drawnMinPrice, moved.drawnMinPrice);
            EXPECT_DOUBLE_EQ(held.drawnMaxPrice, moved.drawnMaxPrice);
        }
    }
    const auto released = c.camera().rasterCameraNow(false);
    ASSERT_NE(released.rowPxF, std::round(released.rowPxF));
    z.endZoomGesture();
    EXPECT_FALSE(c.glide().gesture);
    ASSERT_TRUE(c.glide().price.active);
    EXPECT_EQ(c.glide().row.rowPx, 4);
    const auto start = c.camera().rasterCameraNow(false);
    EXPECT_DOUBLE_EQ(start.drawnMinPrice, released.drawnMinPrice);
    EXPECT_DOUBLE_EQ(start.drawnMaxPrice, released.drawnMaxPrice);
    timer.advance(2 * chart_raster::kZoomGlideMs);
    c.zoomGlide().advanceZoomGlide(timer.now);
    EXPECT_FALSE(c.glide().price.active);
    const auto landed = c.camera().rasterCameraNow(false);
    EXPECT_DOUBLE_EQ(landed.rowPxF, 4);
}
TEST_F(ZoomTest, AxisDragCancelsPendingWheelSettle) {
    for (double delta : {0., 48.}) {
        z.zoomContinuous(1.01, 400, 200, false, true);
        ASSERT_TRUE(z.gestureSettlePending());
        z.zoomPriceDrag(delta, 198);
        EXPECT_FALSE(z.gestureSettlePending());
        timer.advance(2000);
        EXPECT_TRUE(c.glide().gesture);
        EXPECT_FALSE(c.glide().price.active);
        z.endZoomGesture();
        EXPECT_FALSE(c.glide().gesture);
    }
}
TEST_F(ZoomTest, WheelSettleNeverEndsAHeldAxisDrag) {
    // A trackpad scroll (and a pinch's safety timeout) while an axis drag is held must
    // not settle the drag's gesture; only the release does.
    z.zoomPriceDrag(48, 198);
    ASSERT_TRUE(c.glide().gesture);
    wheel(30, false, 2, true); // continuous scroll on the chart during the drag
    EXPECT_FALSE(z.gestureSettlePending());
    timer.advance(2000);
    EXPECT_TRUE(c.glide().gesture);
    EXPECT_FALSE(c.glide().price.active);
    EXPECT_FALSE(c.glide().time.active);
    z.zoomContinuousFor(1.1, 400, 200, true, false, chart::ZoomController::kGestureSafetyMs);
    timer.advance(2000);
    EXPECT_TRUE(c.glide().gesture);
    wheel(0, false, 3, true); // the scroll's own end phase
    EXPECT_TRUE(c.glide().gesture);
    z.endWheelGesture();        // the pinch's native end
    EXPECT_TRUE(c.glide().gesture);
    EXPECT_FALSE(z.gestureSettlePending());
    z.zoomPriceDrag(24, 197);   // the drag moves on inside the same gesture
    EXPECT_TRUE(c.glide().gesture);
    z.endZoomGesture();         // release
    EXPECT_FALSE(c.glide().gesture);
    EXPECT_TRUE(c.glide().price.active || c.glide().time.active);
    // After the release a scroll settles on its own again.
    c.zoomGlide().endZoomGlide();
    wheel(30, false, 2, true);
    EXPECT_TRUE(z.gestureSettlePending());
    timer.advance(chart::ZoomController::kGestureSettleMs);
    EXPECT_FALSE(c.glide().gesture);
    // With no drag held, a wheel or pinch completion settles at once.
    z.zoomContinuousFor(1.1, 400, 200, true, false, chart::ZoomController::kGestureSafetyMs);
    z.endWheelGesture();
    EXPECT_FALSE(c.glide().gesture);
}
TEST_F(ZoomTest, AxisWrappersPreserveOwnershipAndExplicitRelease) {
    v.setAutoPriceScale(true);
    z.zoomPriceWheel(0,0,0,200);
    EXPECT_TRUE(v.autoPriceScale());
    z.zoomPriceWheel(120,1,0,200);
    EXPECT_FALSE(v.autoPriceScale());
    EXPECT_EQ(c.glide().row.rowPx,5);
    z.zoomTimeWheel(120,1,0,400);
    EXPECT_EQ(c.glide().colPx,10);
    z.zoomTimeDrag(100,400);
    EXPECT_FALSE(z.gestureSettlePending());
    timer.advance(2000);
    EXPECT_TRUE(c.glide().gesture);
    EXPECT_FALSE(c.glide().time.active);
    z.endZoomGesture();
    v.setAutoPriceScale(true);
    z.zoomPriceDrag(100,200);
    EXPECT_FALSE(v.autoPriceScale());
    EXPECT_FALSE(z.gestureSettlePending());
    timer.advance(1000);
    EXPECT_TRUE(c.glide().gesture);
    z.endZoomGesture();
    EXPECT_FALSE(c.glide().gesture);
    v.setAutoPriceScale(true);
    z.zoomPriceClicks(1,200);
    EXPECT_FALSE(v.autoPriceScale());
    const int col=c.glide().colPx;
    z.zoomTimeClicks(1,400);
    EXPECT_GT(c.glide().colPx,col);
}
} // namespace
