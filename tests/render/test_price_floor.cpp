#include "chart/core/ChartViewController.hpp"
#include "chart/core/PublishedFrame.hpp"
#include <gtest/gtest.h>
#include <algorithm>
#include <cmath>
#include <random>
#include <utility>

namespace {
struct FloorEnvironment final : chart::IChartEnvironment, chart::ITickOracle, chart::IHeatmapViewSink {
    chart::SurfaceFacts size{800, 400, 1};
    double tick = 1e-8;
    bool present = true;
    bool attached() const override { return present; }
    chart::SurfaceFacts surface() const override { return size; }
    double drawnTick() const override { return tick; }
    double priceScale() const override { return 1e9; }
    bool priceScaleCurrent() const override { return true; }
    chart::SpanLimits limits() const override { return {1000, 400000, 1e-9}; }
    int64_t liveAnchorMs() const override { return 100000; }
    int64_t liveOpenEndMs() const override { return 100000; }
    int64_t oldestAvailableMs() const override { return 1000; }
    double recentMidPrice() const override { return 1e-5; }
    std::optional<heatmap::gpu::ViewWindow> restView() const override { return std::nullopt; }
    int64_t predictTickUnits(const heatmap::gpu::ViewWindow& v) const override {
        return heatmap::flooredTickUnitsIf(10, std::llround(tick * priceScale()),
            (v.priceHi - v.priceLo) * priceScale() / (size.heightLogical * size.dpr),
            [](int64_t) { return true; }, .25);
    }
    void setView(const heatmap::gpu::ViewWindow&, bool) override {}
};
struct FloorCandles final : chart::ICandleSource {
    double high = 2e-5;
    void visibleBars(const QString&, int64_t tf, int64_t start, int64_t,
                     std::vector<chart::CandleBar>& out) const override {
        chart::CandleBar b;
        b.timeStartMs = start + tf;
        b.timeEndMs = start + 2 * tf;
        b.low = 1e-9; b.high = high; b.close = high / 2; b.volume = 1;
        out = {b};
    }
    int64_t oldestTimeMs(const QString&, int64_t) const override { return 1000; }
};
struct PriceFloorTest : testing::Test {
    FloorEnvironment env;
    chart::PublishedFrame published;
    chart::ChartViewController c{env, env, env, published};
    GridViewState& v = *c.viewPtr();
    FloorCandles candles;
    qint64 now = 0;
    void SetUp() override {
        c.session().symbol = "PEPE";
        c.session().timeframeMs = 1000;
        c.session().bookMid = 1e-5;
        c.session().lastTradeMs = 99999;
        c.zoomGlide().setClock([this] { return now; });
        c.priceFitter().setCandleSource(&candles);
        v.setPanShift([this](QPointF p, qint64& t, double& price) { return c.camera().panShift(p, t, price); });
        v.setPriceFit([this](qint64 a, qint64 b, double& lo, double& hi) {
            return c.priceFitter().autoPriceFit(a, b, lo, hi);
        });
        reset();
    }
    void reset() {
        c.zoomGlide().land();
        v.setAutoPriceScale(false);
        v.setViewportSize(env.size.widthLogical, env.size.heightLogical);
        v.setViewport(0, 100000, 1e-8, 1.01e-6);
        v.enableAutoScroll(false);
        c.applyGpuLimits();
    }
    chart_raster::RasterCamera frame() {
        const auto cam = c.camera().rasterCameraNow();
        EXPECT_TRUE(cam.valid);
        EXPECT_GE(v.getMinPrice(), 0.0);
        EXPECT_GE(cam.drawnMinPrice, 0.0);
        EXPECT_GE(cam.priceAtYDev(cam.heightDev), 0.0);
        EXPECT_GT(cam.drawnMaxPrice, cam.drawnMinPrice);
        return cam;
    }
    void commitTick() {
        env.tick = heatmap::fromUnits(env.predictTickUnits(
            {double(v.getVisibleTimeStart()), double(v.getVisibleTimeEnd()), v.getMinPrice(), v.getMaxPrice()}),
            env.priceScale());
    }
    void monotone(const chart_raster::RasterCamera& a, const chart_raster::RasterCamera& b, int low, int high) {
        constexpr double eps = 1e-17; // floating error only, much less than a device pixel
        EXPECT_GE(low * (b.drawnMinPrice - a.drawnMinPrice), -eps);
        EXPECT_GE(high * (b.drawnMaxPrice - a.drawnMaxPrice), -eps);
    }
    void glideFrames(int direction) {
        auto before = frame();
        const auto end = c.camera().intendedEndNow();
        const int low = direction ? direction : end.drawnMinPrice >= before.drawnMinPrice ? 1 : -1;
        const int high = direction ? -direction : end.drawnMaxPrice >= before.drawnMaxPrice ? 1 : -1;
        const double startSpan = before.drawnMaxPrice - before.drawnMinPrice;
        const double endSpan = end.drawnMaxPrice - end.drawnMinPrice;
        const double move = std::max(std::abs(end.drawnMinPrice - before.drawnMinPrice),
                                     std::abs(end.drawnMaxPrice - before.drawnMaxPrice));
        const qint64 remainingMs = std::max<qint64>(1, c.glide().price.deadlineMs - now);
        const qint64 began = now;
        const auto remaining = [remainingMs, began](qint64 time) {
            const double t = std::clamp(1.0 - double(time - began) / remainingMs, 0.0, 1.0);
            return t * t * t;
        };
        // Bound geometric scale plus anchor translation by this step's remaining
        // cubic easing. The budget tends to zero at landing, catching a same-direction jump.
        const double slope = std::max(startSpan, endSpan) * std::abs(std::log(endSpan / startSpan)) + move;
        SCOPED_TRACE(testing::Message() << "glide dir=" << direction << " from=[" << before.drawnMinPrice << ','
            << before.drawnMaxPrice << "] target=[" << v.getMinPrice() << ',' << v.getMaxPrice() << ']');
        for (int i = 0; i < 40; ++i) {
            const double budget = (remaining(now) - remaining(now + 5)) * slope;
            now += 5;
            c.advanceFrame(now);
            const auto after = frame();
            SCOPED_TRACE(testing::Message() << "frame=" << i << " active=" << c.glide().price.active
                << " progress=" << c.glide().price.progress << " before=[" << before.drawnMinPrice << ','
                << before.drawnMaxPrice << "] after=[" << after.drawnMinPrice << ',' << after.drawnMaxPrice << ']');
            monotone(before, after, low, high);
            EXPECT_LE(std::abs(after.drawnMinPrice - before.drawnMinPrice), budget + 1e-17);
            EXPECT_LE(std::abs(after.drawnMaxPrice - before.drawnMaxPrice), budget + 1e-17);
            before = after;
        }
    }
    void delayedAboveFloor(std::mt19937& rng, bool wheel) {
        SCOPED_TRACE(wheel ? "four-click wheel glides above zero" : "gesture above zero");
        reset();
        env.tick = 1e-9;
        const double H = env.size.heightLogical * env.size.dpr;
        const double minimumSpan = 7 * H * env.tick;
        const double fracY = .2 + (rng() % 61) / 100.0;
        const double bottom = .8 * (1 - fracY) * minimumSpan;
        const double anchor = bottom + (1 - fracY) * minimumSpan;
        v.setViewport(0, 100000, anchor - (1 - fracY) * H * env.tick, anchor + fracY * H * env.tick);
        bool clampedAbove = false, flooredWhileClamped = false;
        auto before = frame();
        double heldBottom = before.priceAtYDev(fracY * H) - (1 - fracY) * minimumSpan;
        bool sawClamp = false;
        auto check = [&](int direction = -1) {
            const auto after = frame();
            const auto intended = c.camera().intendedCameraNow(false);
            monotone(before, after, direction, -direction);
            const double budget = .5 * (before.drawnMaxPrice - before.drawnMinPrice);
            EXPECT_LE(std::abs(after.drawnMinPrice - before.drawnMinPrice), budget + 1e-17);
            EXPECT_LE(std::abs(after.drawnMaxPrice - before.drawnMaxPrice), budget + 1e-17);
            const bool clamped = after.pxPerPrice() > intended.pxPerPrice() * (1 + 1e-12);
            clampedAbove |= clamped && intended.drawnMinPrice > 0;
            flooredWhileClamped |= clampedAbove && clamped && intended.drawnMinPrice == 0;
            if (clamped) {
                if (wheel && !sawClamp) heldBottom = after.drawnMinPrice; // whole-row landing rounding before engagement
                sawClamp = true;
                EXPECT_GT(heldBottom, 0);
                EXPECT_NEAR(after.drawnMinPrice, heldBottom, 1e-17);
                EXPECT_NEAR(after.drawnMaxPrice, heldBottom + minimumSpan, 1e-17);
            }
            before = after;
        };
        for (int input = 0; input < (wheel ? 4 : 10); ++input) {
            SCOPED_TRACE(testing::Message() << "input=" << input);
            const double y = fracY * env.size.heightLogical;
            if (wheel) {
                c.zoom().zoomPriceWheel(-480, 0, 0, y);
                check();
                for (int step = 0; step < 25; ++step) {
                    now += 5;
                    c.advanceFrame(now);
                    check();
                }
            } else {
                c.zoom().zoomContinuousFor(1 / 1.5, 400, y, false, true, 0);
                check();
            }
            ASSERT_FALSE(HasFailure());
        }
        EXPECT_TRUE(clampedAbove);
        EXPECT_TRUE(flooredWhileClamped);
        if (wheel) {
            for (int step = 0; step < 40; ++step) {
                now += 5; // keep the fine tick pending beyond the usual glide cap
                c.advanceFrame(now);
                check();
            }
            EXPECT_TRUE(c.glide().price.active);
            EXPECT_FALSE(c.framePending()) << "a held picture must not poll for a pending tick";
        }
        for (int input = 0; input < (wheel ? 4 : 8); ++input) {
            SCOPED_TRACE(testing::Message() << "reverse=" << input);
            const double y = fracY * env.size.heightLogical;
            if (wheel) {
                c.zoom().zoomPriceWheel(480, 0, 0, y);
                check(1);
                for (int step = 0; step < 25; ++step) {
                    now += 5;
                    c.advanceFrame(now);
                    check(1);
                }
            } else {
                c.zoom().zoomContinuousFor(1.5, 400, y, false, true, 0);
                check(1);
            }
            ASSERT_FALSE(HasFailure());
        }
        commitTick();
        monotone(before, frame(), 1, -1);
        if (wheel) {
            c.advanceFrame(now += 5);
            EXPECT_FALSE(c.glide().price.active);
        }
    }
};

// Written before the floor implementation: real pan/zoom/fit policies with fixed-point
// tick prediction, random cursor anchors, DPRs, resizes and per-frame glide checks.
TEST_F(PriceFloorTest, InteractionFuzzNeverCrossesZeroOrReversesInput) {
    for (uint32_t seed = 0; seed < 64; ++seed) {
        std::mt19937 rng(seed + 407);
        auto pick = [&](int n) { return int(rng() % uint32_t(n)); };
        env.size = {800, 400, seed % 3 == 0 ? 1.25 : seed % 3 == 1 ? 1.0 : 2.0};
        env.tick = 1e-8;
        reset();
        for (int event = 0; event < 60; ++event) {
            SCOPED_TRACE(testing::Message() << "seed=" << seed << " event=" << event);
            const int kind = pick(5);
            SCOPED_TRACE(testing::Message() << "kind=" << kind);
            if (kind == 0) {
                c.commands().releasePrice("test pan");
                c.commands().beginPanAt(400, 200);
                double y = 200;
                auto before = frame();
                for (int step = 0; step < 8; ++step) {
                    const int dir = step < 4 ? -1 : 1;
                    y += dir * (1 + pick(500));
                    c.commands().updatePanAt(400 + step, y);
                    const auto after = frame();
                    monotone(before, after, dir, dir);
                    if (dir > 0) EXPECT_GT(after.drawnMinPrice, before.drawnMinPrice);
                    before = after;
                }
                c.commands().endPanAt();
                const auto after = frame();
                EXPECT_NEAR(after.drawnMinPrice, before.drawnMinPrice, 1e-17);
                EXPECT_NEAR(after.drawnMaxPrice, before.drawnMaxPrice, 1e-17);
            } else if (kind <= 2) {
                const int dir = pick(2) ? 1 : -1;
                const double y = pick(int(env.size.heightLogical) + 1);
                const auto before = frame();
                if (kind == 1) {
                    c.zoom().zoomPriceClicks(dir, y);
                    commitTick();
                    glideFrames(dir);
                } else {
                    c.commands().releasePrice("test pinch");
                    c.zoom().zoomContinuousFor(dir > 0 ? 1.25 : .8, 400, y, false, true, 0);
                    const auto after = frame();
                    monotone(before, after, dir, -dir);
                    c.zoom().endZoomGesture();
                    commitTick();
                    glideFrames(0); // nearest-rung release may settle in either direction
                }
            } else if (kind == 3) {
                candles.high = (1 + pick(20)) * 1e-6;
                ASSERT_TRUE(c.commands().fitView(false, true));
                commitTick();
                frame();
            } else {
                env.size.heightLogical = 300 + pick(301);
                v.setViewportSize(800, env.size.heightLogical);
                commitTick();
                frame();
            }
            ASSERT_FALSE(HasFailure());
        }
    }
}

TEST_F(PriceFloorTest, PanConsumesOvershootAndReversesImmediately) {
    for (const bool gliding : {false, true}) {
        for (double dpr : {1.0, 1.25, 2.0}) {
            SCOPED_TRACE(testing::Message() << "dpr=" << dpr << " gliding=" << gliding);
            env.size.dpr = dpr;
            reset();
            if (gliding) {
                c.zoom().zoomPriceClicks(-1, 360);
                now += 20;
                c.advanceFrame(now);
            }
            c.commands().beginPanAt(400, 200);
            c.commands().updatePanAt(400, -2000);
            const auto floor = frame();
            EXPECT_DOUBLE_EQ(floor.drawnMinPrice, 0.0);
            EXPECT_DOUBLE_EQ(floor.priceAtYDev(floor.heightDev), 0.0);
            c.commands().updatePanAt(400, -4000);
            EXPECT_DOUBLE_EQ(frame().drawnMaxPrice, floor.drawnMaxPrice);
            c.commands().updatePanAt(400, -3990);
            const auto reversed = frame();
            EXPECT_GT(reversed.drawnMinPrice, 0);
            EXPECT_NEAR(reversed.drawnMinPrice, std::round(10 * dpr) / floor.pxPerPrice(), 1.0 / floor.pxPerPrice());
            c.commands().endPanAt();
            EXPECT_NEAR(frame().drawnMinPrice, reversed.drawnMinPrice, 1e-17);
            c.commands().beginPanAt(400, 200);
            c.commands().updatePanAt(400, -4000);
            const auto beforeRelease = frame();
            EXPECT_DOUBLE_EQ(beforeRelease.drawnMinPrice, 0.0);
            c.commands().endPanAt();
            EXPECT_DOUBLE_EQ(frame().drawnMinPrice, 0.0);
            EXPECT_NEAR(frame().drawnMaxPrice, beforeRelease.drawnMaxPrice, 1e-17);
        }
    }
}

TEST_F(PriceFloorTest, CursorZoomYieldsAtFloorAndGrowsOnlyUpward) {
    v.setViewport(0, 100000, 5e-7, 1.5e-6);
    for (int step = 0; step < 8; ++step) {
        const auto before = frame();
        const double anchor = before.priceAtYDev(200);
        c.zoom().zoomContinuousFor(.8, 400, 200, false, true, 0);
        const auto after = frame();
        monotone(before, after, -1, 1);
        if (after.drawnMinPrice > 0) EXPECT_NEAR(after.yDev(anchor), 200, 1e-9);
        else EXPECT_DOUBLE_EQ(after.priceAtYDev(after.heightDev), 0.0);
    }
    EXPECT_DOUBLE_EQ(frame().drawnMinPrice, 0.0);
    for (const bool continuous : {false, true}) {
        reset();
        for (int step = 0; step < 8; ++step) {
            const auto before = frame();
            if (continuous) {
                c.zoom().zoomContinuousFor(.8, 400, 360, false, true, 0);
                monotone(before, frame(), -1, 1);
            } else {
                c.zoom().zoomPriceWheel(-120, 0, 0, 360);
                commitTick();
                glideFrames(-1);
            }
            EXPECT_DOUBLE_EQ(frame().drawnMinPrice, 0.0);
            EXPECT_GT(frame().drawnMaxPrice, before.drawnMaxPrice);
        }
        if (continuous) {
            c.zoom().endZoomGesture();
            commitTick();
            glideFrames(0);
        }
    }
}

TEST_F(PriceFloorTest, FitAndAutomaticRefitKeepCandlesAboveExactZero) {
    const auto fit = c.priceFitter().gpuFitPriceWindow(0, 100000, true);
    ASSERT_TRUE(fit);
    EXPECT_DOUBLE_EQ(fit->first, 0.0);
    ASSERT_TRUE(c.commands().fitView(false, true));
    commitTick();
    EXPECT_DOUBLE_EQ(v.getMinPrice(), 0.0);
    EXPECT_DOUBLE_EQ(frame().drawnMinPrice, 0.0);
    EXPECT_GE(frame().drawnMaxPrice, candles.high);
    candles.high *= 1.2;
    c.priceFitter().refitAutoPrice();
    commitTick();
    EXPECT_DOUBLE_EQ(v.getMinPrice(), 0.0);
    EXPECT_DOUBLE_EQ(frame().drawnMinPrice, 0.0);
    EXPECT_GE(frame().drawnMaxPrice, candles.high);
}

TEST_F(PriceFloorTest, RestoredBoundsAndKeyboardStepsPreserveSpanAtZero) {
    // The explicit viewport ingress also accepts previously saved/manual bounds.
    c.commands().setViewport(0, 100000, -2e-7, 8e-7);
    EXPECT_DOUBLE_EQ(v.getMinPrice(), 0.0);
    EXPECT_NEAR(v.getMaxPrice(), 1e-6, 1e-21);
    EXPECT_DOUBLE_EQ(frame().drawnMinPrice, 0.0);
    c.commands().panDown();
    EXPECT_DOUBLE_EQ(v.getMinPrice(), 0.0);
    EXPECT_NEAR(v.getMaxPrice(), 1e-6, 1e-21);
    c.commands().panUp();
    EXPECT_GT(frame().drawnMinPrice, 0.0);
    c.commands().setViewport(0, 100000, -1e-6, -5e-7);
    EXPECT_DOUBLE_EQ(v.getMinPrice(), 0.0);
    EXPECT_DOUBLE_EQ(v.getMaxPrice(), 5e-7);
    // Before the first tick/valid camera, the zoom uses the stored bounds directly.
    c.zoom().zoomStoredView(.5, 400, 360, false, true);
    EXPECT_DOUBLE_EQ(v.getMinPrice(), 0.0);
    EXPECT_DOUBLE_EQ(v.getMaxPrice(), 1e-6);
}

TEST_F(PriceFloorTest, DelayedTickInteractionFuzzKeepsTheFloorAndBoundsEachStep) {
    for (uint32_t seed = 0; seed < 32; ++seed) {
        SCOPED_TRACE(testing::Message() << "seed=" << seed);
        std::mt19937 rng(40700 + seed);
        env.size = {800, 300.0 + rng() % 201, seed % 2 ? 2.0 : 1.0};
        reset();
        env.tick = 1e-9; // deliberately keep a fine tick pending for several inputs
        v.setViewport(0, 100000, 0, env.size.heightLogical * env.size.dpr * env.tick);
        for (int step = 0; step < 64; ++step) {
            SCOPED_TRACE(testing::Message() << "step=" << step);
            const int direction = (step / 16) % 2 ? 1 : -1;
            const auto before = frame();
            const double oldSpan = before.drawnMaxPrice - before.drawnMinPrice;
            const double y = env.size.heightLogical * (.2 + (rng() % 61) / 100.0);
            c.zoom().zoomContinuousFor(direction > 0 ? 1.25 : .8, 400, y, false, true, 0);
            const auto after = frame();
            const auto intended = c.camera().intendedCameraNow(false);
            monotone(before, after, direction, -direction);
            EXPECT_LE(std::abs(after.drawnMinPrice - before.drawnMinPrice), .25 * oldSpan + 1e-17);
            EXPECT_LE(std::abs(after.drawnMaxPrice - before.drawnMaxPrice), .25 * oldSpan + 1e-17);
            if (intended.drawnMinPrice == 0) EXPECT_DOUBLE_EQ(after.drawnMinPrice, 0.0);
            if (step % 13 == 12) {
                commitTick();
                const auto committed = frame();
                // A tick commit can expose the outstanding zoom span held by coverage,
                // but cannot translate zero or overshoot that intended window.
                if (intended.drawnMinPrice == 0) EXPECT_DOUBLE_EQ(committed.drawnMinPrice, 0.0);
                const double pending = std::abs(intended.drawnMaxPrice - after.drawnMaxPrice);
                EXPECT_LE(std::abs(committed.drawnMaxPrice - after.drawnMaxPrice), pending + 1e-17);
            }
            ASSERT_FALSE(HasFailure());
        }
        c.zoom().endZoomGesture();
        commitTick();
        glideFrames(0); // nearest-rung settle: monotone and bounded toward that rung
        c.zoom().zoomPriceClicks(-1, env.size.heightLogical / 2);
        now += 5 + rng() % 20;
        c.advanceFrame(now);
        ASSERT_TRUE(c.glide().price.active);
        c.commands().beginPanAt(400, 200);
        auto before = frame();
        double y = 200;
        for (int step = 0; step < 8; ++step) {
            const int direction = step < 4 ? -1 : 1;
            const double delta = direction * double(20 + rng() % 100);
            y += delta;
            c.commands().updatePanAt(400, y);
            const auto after = frame();
            monotone(before, after, direction, direction);
            const double budget = (std::abs(delta) * env.size.dpr + 1) / before.pxPerPrice();
            EXPECT_LE(std::abs(after.drawnMinPrice - before.drawnMinPrice), budget);
            EXPECT_LE(std::abs(after.drawnMaxPrice - before.drawnMaxPrice), budget);
            before = after;
        }
        c.commands().endPanAt();
        EXPECT_NEAR(frame().drawnMinPrice, before.drawnMinPrice, 1e-17);
        EXPECT_NEAR(frame().drawnMaxPrice, before.drawnMaxPrice, 1e-17);
        commitTick();
        glideFrames(0);
        ASSERT_FALSE(HasFailure());
        delayedAboveFloor(rng, false);
        ASSERT_FALSE(HasFailure());
        delayedAboveFloor(rng, true);
        ASSERT_FALSE(HasFailure());
    }
}

TEST_F(PriceFloorTest, CoverageClampDoesNotDrop160PixelsWhenIntendedWindowReachesZero) {
    env.tick = 1e-9;
    constexpr double minimumSpan = 2.8e-6, bottom = .4 * minimumSpan;
    constexpr double anchor = 1.2 * minimumSpan; // cursor at 20% of H=400
    v.setViewport(0, 100000, anchor - .8 * 4e-7, anchor + .2 * 4e-7);
    c.zoom().zoomContinuousFor(1.0 / 7, 400, 80, false, true, 0);
    c.zoom().zoomContinuousFor(.9, 400, 80, false, true, 0);
    const auto before = frame();
    ASSERT_GT(c.camera().intendedCameraNow(false).drawnMinPrice, 0);
    ASSERT_NEAR(before.drawnMinPrice, bottom, 1e-17);
    ASSERT_NEAR(before.pxPerPrice() * bottom, 160, 1e-9);
    // rho=1.5 (plus floating-point slack): the intended bottom reaches zero.
    c.zoom().zoomContinuousFor(1 / (1.5 * .9 + 1e-10), 400, 80, false, true, 0);
    ASSERT_DOUBLE_EQ(c.camera().intendedCameraNow(false).drawnMinPrice, 0);
    const auto after = frame();
    monotone(before, after, -1, 1);
    EXPECT_NEAR(after.drawnMinPrice, before.drawnMinPrice, 1e-17);
    EXPECT_NEAR(after.drawnMaxPrice, before.drawnMaxPrice, 1e-17);
}

TEST_F(PriceFloorTest, GlideCoverageCapturesTheShownPointAtEngagement) {
    env.tick = 1e-9;
    v.setViewport(0, 100000, 9.1234e-6, 9.5234e-6);
    auto& g = c.glide().price;
    bool crosses = false;
    for (int input = 0; input < 6 && !crosses; ++input) {
        c.zoom().zoomPriceWheel(-480, 0, 0, 149.2);
        crosses = g.from.pxPerPrice() * env.tick > 1.0 / 7 && g.end.pxPerPrice() * env.tick < 1.0 / 7;
        if (!crosses) c.advanceFrame(now += 100);
    }
    ASSERT_TRUE(crosses);
    // Sample the exact threshold, including the glide's ordinary subpixel anchor
    // interpolation. The held picture must meet it continuously and stay there.
    const double entry = std::log((1.0 / 7) / (g.from.pxPerPrice() * env.tick)) /
                         std::log(g.end.pxPerPrice() / g.from.pxPerPrice());
    g.progress = entry;
    const auto boundary = frame();
    ASSERT_GT(boundary.drawnMinPrice, 0);
    for (double progress : {entry + 1e-8, (entry + 1) / 2, 1.0}) {
        g.progress = progress;
        const auto held = frame();
        EXPECT_NEAR(held.drawnMinPrice, boundary.drawnMinPrice, 1e-17);
        EXPECT_NEAR(held.drawnMaxPrice, boundary.drawnMaxPrice, 1e-17);
    }
}

TEST_F(PriceFloorTest, DelayedGlideTickKeepsZeroAtTheBottom) {
    env.tick = 1e-9;
    v.setViewport(0, 100000, 0, 4e-7);
    c.zoom().zoomPriceClicks(-4, 200);
    c.zoom().zoomPriceClicks(-4, 200);
    int clampedFrames = 0;
    auto before = frame();
    for (int step = 0; step < 60; ++step) {
        now += 5;
        c.advanceFrame(now);
        const auto intended = c.camera().intendedCameraNow(false);
        const auto shown = frame();
        EXPECT_DOUBLE_EQ(intended.drawnMinPrice, 0.0);
        EXPECT_DOUBLE_EQ(shown.drawnMinPrice, 0.0);
        monotone(before, shown, -1, 1);
        EXPECT_LE(shown.drawnMaxPrice - before.drawnMaxPrice, .5 * before.drawnMaxPrice + 1e-17);
        clampedFrames += shown.pxPerPrice() > intended.pxPerPrice() * (1 + 1e-12);
        before = shown;
    }
    EXPECT_GT(clampedFrames, 0);
    EXPECT_TRUE(c.glide().price.active);
    EXPECT_FALSE(c.framePending());
    c.flags().markPriceKnown();
    c.session().bookMidValid = true;
    c.session().bookMid = 2 * v.getMaxPrice();
    c.midLock().setEnabled(true);
    EXPECT_FALSE(c.framePending()) << "a deferred mid spring must not poll the held picture either";
    c.midLock().setEnabled(false);
    commitTick();
    EXPECT_DOUBLE_EQ(frame().drawnMinPrice, 0.0);
    glideFrames(0);
}

TEST_F(PriceFloorTest, FloorReleaseUsesNearestRungAndForgetsEarlierFloorContact) {
    for (bool leaveFloor : {false, true}) {
        reset();
        v.setViewport(0, 100000, 0, 1e-6); // four pixels per row
        c.zoom().zoomContinuousFor(.99, 400, 200, false, true, 0);
        if (leaveFloor) c.zoom().zoomContinuousFor(1.1, 400, 200, false, true, 0);
        const auto before = frame();
        const double fracY = leaveFloor ? .5 : 1.0;
        const double anchor = before.priceAtYDev(fracY * before.heightDev);
        const auto rung = chart_raster::nearestRowRung(before.pxPerPrice(), before.heightDev,
            v.minPriceSpan(), v.maxPriceSpan(), c.camera().tickPredictor(0, 100000, anchor, fracY));
        c.zoom().endZoomGesture();
        EXPECT_NEAR(v.getMaxPrice() - v.getMinPrice(), before.heightDev * rung.tick / rung.rowPx, 1e-17);
        if (leaveFloor) EXPECT_GT(v.getMinPrice(), 0.0);
        else EXPECT_DOUBLE_EQ(v.getMinPrice(), 0.0);
        glideFrames(0);
        if (!leaveFloor) EXPECT_DOUBLE_EQ(frame().drawnMinPrice, 0.0);
    }
}

TEST_F(PriceFloorTest, DragReleaseAcrossDprChangeKeepsTheComposedGlide) {
    for (const auto [fromDpr, floorBound] : {std::pair{1.0, false}, {2.0, false}, {1.0, true}, {2.0, true}}) {
        SCOPED_TRACE(testing::Message() << "fromDpr=" << fromDpr << " floor=" << floorBound);
        env.size.dpr = fromDpr;
        reset();
        v.setViewport(0, 100000, floorBound ? 0 : 9e-6, floorBound ? 1e-6 : 1e-5);
        c.zoom().zoomClicks(-1, 400, 200, true, true);
        now += 10;
        c.advanceFrame(now);
        env.size.dpr = fromDpr == 1 ? 2 : 1;
        now += 5;
        c.advanceFrame(now); // the rebased end and its from now have different DPRs
        c.commands().beginPanAt(400, 200);
        const auto start = frame();
        const double anchor = start.priceAtYDev(start.heightDev / 2.0);
        c.commands().updatePanAt(407, 211);
        const auto dragged = frame();
        EXPECT_NEAR(dragged.yDev(anchor) - start.yDev(anchor), 11 * env.size.dpr, 1e-8);
        c.commands().endPanAt();
        const auto released = frame();
        EXPECT_NEAR(released.drawnMinPrice, dragged.drawnMinPrice, 1e-17);
        EXPECT_NEAR(released.drawnMaxPrice, dragged.drawnMaxPrice, 1e-17);
        EXPECT_NEAR(released.drawnStartMs, dragged.drawnStartMs, 1e-8);
        EXPECT_NEAR(released.drawnEndMs, dragged.drawnEndMs, 1e-8);
    }
}

TEST_F(PriceFloorTest, InvalidCameraAllowsDownwardPanUsingStoredScale) {
    env.present = false;
    v.setViewport(0, 100000, 9e-6, 1e-5);
    c.commands().beginPanAt(400, 200);
    c.commands().updatePanAt(400, 190);
    EXPECT_DOUBLE_EQ(v.getPanVisualOffset().y(), -10);
    c.commands().endPanAt();
    EXPECT_NEAR(v.getMinPrice(), 9e-6 - 10 * 1e-6 / 400, 1e-17);
}

TEST_F(PriceFloorTest, MidUpdatesBelowFloorDoNotWakeTheSpring) {
    v.setViewport(0, 100000, 0, 1e-6);
    c.flags().markPriceKnown();
    c.session().bookMidValid = true;
    c.session().bookMid = 2e-7;
    int wakes = 0;
    QObject::connect(&c.midLock(), &chart::MidLock::polishRequested, &c, [&] { ++wakes; });
    c.midLock().setEnabled(true);
    EXPECT_FALSE(c.midLock().moving());
    for (double mid : {1e-7, 3e-7, 4e-7, 2e-7}) {
        c.session().bookMid = mid;
        c.midLock().targetChanged();
        EXPECT_FALSE(c.midLock().moving());
    }
    EXPECT_EQ(wakes, 0);
    c.session().bookMid = 8e-7;
    c.midLock().targetChanged();
    EXPECT_TRUE(c.midLock().moving());
    EXPECT_EQ(wakes, 1);
    for (int i = 0; i < 100 && c.midLock().moving(); ++i) c.midLock().advance(now += 16);
    ASSERT_FALSE(c.midLock().moving());
    ASSERT_GT(v.getMinPrice(), 0);
    c.session().bookMid = 2e-7;
    c.midLock().targetChanged();
    for (int i = 0; i < 100 && c.midLock().moving(); ++i) {
        c.midLock().advance(now += 16);
        if (v.getMinPrice() == 0) EXPECT_FALSE(c.midLock().moving()) << "stop on the first floored window";
    }
    EXPECT_FALSE(c.midLock().moving());
    EXPECT_DOUBLE_EQ(v.getMinPrice(), 0);
    const int settledWakes = wakes;
    c.session().bookMid = 3e-7;
    c.midLock().targetChanged();
    EXPECT_EQ(wakes, settledWakes);
}
} // namespace
