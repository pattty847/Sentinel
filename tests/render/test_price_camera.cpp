#include "chart/core/ChartViewController.hpp"
#include "chart/core/PublishedFrame.hpp"
#include <gtest/gtest.h>
#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <random>
#include <utility>

namespace {
struct CameraEnvironment final : chart::IChartEnvironment, chart::ITickOracle, chart::IHeatmapViewSink {
    chart::SurfaceFacts size{800, 400, 1};
    double tick = 1e-8, scale = 1e9, native = 1e-9; // the grid the layer holds, whosever it is
    bool present = true, current = true;            // current: it is this symbol's
    bool attached() const override { return present; }
    chart::SurfaceFacts surface() const override { return size; }
    double drawnTick() const override { return tick; }
    double priceScale() const override { return scale; }
    bool priceScaleCurrent() const override { return current; }
    chart::SpanLimits limits() const override { return {1000, 400000, current ? native : 0, 0, current ? native : 0}; }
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
    bool heatmapPriceKnown = false;
    void setView(const heatmap::gpu::ViewWindow&, bool known) override { heatmapPriceKnown = known; }
};
struct IdleTimer final : chart::IPriceCarryTimer {
    bool isActive() const override { return true; }
    void start(int) override {}
    void stop() override {}
};
struct CameraCandles final : chart::ICandleSource {
    double low = 1e-9, high = 2e-5;
    void visibleBars(const QString&, int64_t tf, int64_t start, int64_t,
                     std::vector<chart::CandleBar>& out) const override {
        chart::CandleBar b;
        b.timeStartMs = start + tf;
        b.timeEndMs = start + 2 * tf;
        b.low = low; b.high = high; b.close = high / 2; b.volume = 1;
        out = {b};
    }
    int64_t oldestTimeMs(const QString&, int64_t) const override { return 1000; }
};
// The price camera over the real pan, zoom, glide, fit and lock policies, at a price near
// 1e-5: prices are signed, nothing happens at zero, and no price bounds a zoom-out.
struct PriceCameraTest : testing::Test {
    static constexpr double kEpsPx = 1e-6; // floating error only, far below a device pixel
    CameraEnvironment env;
    chart::PublishedFrame published;
    chart::ChartViewController c{env, env, env, published};
    GridViewState& v = *c.viewPtr();
    CameraCandles candles;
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
    void reset(double lo = 1e-8, double hi = 1.01e-6) {
        c.zoomGlide().land();
        v.setAutoPriceScale(false);
        v.setViewportSize(env.size.widthLogical, env.size.heightLogical);
        v.setViewport(0, 100000, lo, hi);
        v.enableAutoScroll(false);
        c.applyGpuLimits();
    }
    double span() const { return v.getMaxPrice() - v.getMinPrice(); }
    static double px(const chart_raster::RasterCamera& cam, double pixels) { return pixels / cam.pxPerPrice(); }
    chart_raster::RasterCamera frame() {
        const auto cam = c.camera().rasterCameraNow();
        EXPECT_TRUE(cam.valid);
        EXPECT_TRUE(v.representsPrices(v.getMinPrice(), v.getMaxPrice()));
        EXPECT_TRUE(std::isfinite(cam.drawnMinPrice) && std::isfinite(cam.drawnMaxPrice));
        EXPECT_GT(cam.drawnMaxPrice, cam.drawnMinPrice);
        EXPECT_NEAR(cam.yDev(cam.drawnMinPrice), cam.heightDev, kEpsPx);
        return cam;
    }
    void commitTick() {
        env.tick = heatmap::fromUnits(env.predictTickUnits(
            {double(v.getVisibleTimeStart()), double(v.getVisibleTimeEnd()), v.getMinPrice(), v.getMaxPrice()}),
            env.priceScale());
    }
    void settle() {
        commitTick();
        now += 400;
        c.advanceFrame(now);
    }
    void monotone(const chart_raster::RasterCamera& a, const chart_raster::RasterCamera& b, int low, int high,
                  double slackPx = kEpsPx) {
        EXPECT_GE(low * (b.drawnMinPrice - a.drawnMinPrice), -px(a, slackPx));
        EXPECT_GE(high * (b.drawnMaxPrice - a.drawnMaxPrice), -px(a, slackPx));
    }
    struct Cursor { double y, price; }; // device px and the price drawn there
    Cursor cursorAt(const chart_raster::RasterCamera& cam, double y) const {
        const double dev = y / env.size.heightLogical * cam.heightDev;
        return {dev, cam.priceAtYDev(dev)};
    }
    void glideFrames(int direction, std::optional<Cursor> cursor = std::nullopt) {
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
            // The rung's origin is a whole pixel: an edge beside the cursor may move half of one back.
            monotone(before, after, low, high, 0.5 + kEpsPx);
            EXPECT_LE(std::abs(after.drawnMinPrice - before.drawnMinPrice), budget + px(after, kEpsPx));
            EXPECT_LE(std::abs(after.drawnMaxPrice - before.drawnMaxPrice), budget + px(after, kEpsPx));
            if (cursor) EXPECT_NEAR(after.yDev(cursor->price), cursor->y, 0.5 + kEpsPx);
            before = after;
        }
    }
};

// Random pans, clicks, gestures, fits and resizes across zero, with a tick commit after each:
// every step moves with its input, by its distance, about its cursor.
TEST_F(PriceCameraTest, InteractionFuzzFollowsTheInputOnBothSidesOfZero) {
    int below = 0, above = 0;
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
                const auto start = frame();
                auto before = start;
                for (int step = 0; step < 8; ++step) {
                    const int dir = step < 4 ? -1 : 1;
                    y += dir * (1 + pick(500));
                    c.commands().updatePanAt(400 + step, y);
                    const auto after = frame();
                    EXPECT_GT(dir * (after.drawnMinPrice - before.drawnMinPrice), 0);
                    EXPECT_GT(dir * (after.drawnMaxPrice - before.drawnMaxPrice), 0);
                    EXPECT_NEAR(after.yDev(start.drawnMaxPrice), std::llround((y - 200) * env.size.dpr), kEpsPx)
                        << "the picture moves with the pointer";
                    before = after;
                }
                c.commands().endPanAt();
                const auto after = frame();
                EXPECT_NEAR(after.drawnMinPrice, before.drawnMinPrice, px(before, kEpsPx));
                EXPECT_NEAR(after.drawnMaxPrice, before.drawnMaxPrice, px(before, kEpsPx));
            } else if (kind <= 2) {
                const int dir = pick(2) ? 1 : -1;
                const double y = pick(int(env.size.heightLogical) + 1);
                const auto before = frame();
                const auto cursor = cursorAt(before, y);
                if (kind == 1) {
                    c.zoom().zoomPriceClicks(dir, y);
                    commitTick();
                    glideFrames(dir, cursor);
                } else {
                    c.commands().releasePrice("test pinch");
                    c.zoom().zoomContinuousFor(dir > 0 ? 1.25 : .8, 400, y, false, true, 0);
                    const auto after = frame();
                    monotone(before, after, dir, -dir);
                    EXPECT_NEAR(after.yDev(cursor.price), cursor.y, kEpsPx);
                    c.zoom().endZoomGesture();
                    commitTick();
                    glideFrames(0, cursor); // nearest-rung release may settle in either direction
                }
            } else if (kind == 3) {
                candles.high = (1 + pick(20)) * 1e-6;
                ASSERT_TRUE(c.commands().fitView(false, true));
                commitTick();
                frame();
                EXPECT_LT(v.getMinPrice(), 0) << "the margin below the lowest candle";
                EXPECT_GT(v.getMaxPrice(), candles.high);
            } else {
                env.size.heightLogical = 300 + pick(301);
                v.setViewportSize(800, env.size.heightLogical);
                commitTick();
                frame();
            }
            below += v.getMinPrice() < 0;
            above += v.getMinPrice() > 0;
            ASSERT_FALSE(HasFailure());
        }
    }
    EXPECT_GT(below, 0);
    EXPECT_GT(above, 0);
}

TEST_F(PriceCameraTest, ADragCrossesZeroOneToOneAndCommitsThePreview) {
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
            const auto start = frame();
            c.commands().beginPanAt(400, 200);
            c.commands().updatePanAt(400, -2000);
            const auto far = frame();
            EXPECT_LT(far.drawnMaxPrice, 0) << "all the way below zero";
            EXPECT_NEAR(far.yDev(start.drawnMaxPrice), std::llround(-2200 * dpr), kEpsPx);
            c.commands().updatePanAt(400, -1990);
            const auto reversed = frame();
            EXPECT_NEAR(reversed.yDev(start.drawnMaxPrice), std::llround(-2190 * dpr), kEpsPx);
            c.commands().endPanAt();
            const auto released = frame();
            EXPECT_NEAR(released.drawnMinPrice, reversed.drawnMinPrice, px(reversed, kEpsPx));
            EXPECT_NEAR(released.drawnMaxPrice, reversed.drawnMaxPrice, px(reversed, kEpsPx));
            EXPECT_LT(v.getMaxPrice(), 0);
        }
    }
}

TEST_F(PriceCameraTest, AZoomKeepsThePriceUnderTheCursorAcrossZero) {
    for (const bool continuous : {false, true}) {
        SCOPED_TRACE(continuous ? "continuous" : "clicks");
        env.tick = 1e-8;
        reset(5e-7, 1.5e-6);
        for (int step = 0; step < 12; ++step) {
            SCOPED_TRACE(step);
            const auto before = frame();
            const auto cursor = cursorAt(before, 200);
            if (continuous) {
                c.zoom().zoomContinuousFor(.8, 400, 200, false, true, 0);
                const auto after = frame();
                monotone(before, after, -1, 1);
                EXPECT_NEAR(after.yDev(cursor.price), cursor.y, kEpsPx);
            } else {
                c.zoom().zoomPriceWheel(-120, 0, 0, 200);
                commitTick();
                glideFrames(-1, cursor);
            }
        }
        EXPECT_LT(frame().drawnMinPrice, 0);
        if (continuous) {
            const auto cursor = cursorAt(frame(), 200);
            c.zoom().endZoomGesture();
            commitTick();
            glideFrames(0, cursor);
        }
    }
}

// No price bounds a zoom-out: only the rows the chart can compute do, thousands of prices
// away, and every window on the way out and back is drawn as stored.
TEST_F(PriceCameraTest, AZoomOutReachesOnlyTheNumericalLimitAndComesBack) {
    for (const bool continuous : {false, true}) {
        SCOPED_TRACE(continuous ? "continuous" : "clicks");
        env.tick = 1e-8;
        reset();
        const double start = span();
        const auto zoom = [&](int direction) { // false once the view no longer moves
            const double before = span();
            if (continuous) c.zoom().zoomContinuousFor(direction > 0 ? 1.25 : .8, 400, 200, false, true, 0);
            else c.zoom().zoomPriceClicks(direction, 200);
            settle();
            const auto cam = frame();
            EXPECT_NEAR((cam.drawnMaxPrice - cam.drawnMinPrice) / span(), 1, 1e-6);
            EXPECT_GE(cam.rowPxF, 1 - 1e-6) << "a tick with rows of at least one pixel";
            if (span() == before) return false;
            EXPECT_GT(direction * (before - span()), 0);
            return true;
        };
        int steps = 0;
        while (steps < 400 && zoom(-1) && !HasFailure()) ++steps;
        ASSERT_FALSE(HasFailure());
        ASSERT_LT(steps, 400) << "the numerical limit stops it";
        EXPECT_GT(span(), 1e-2) << "a thousand times the price";
        EXPECT_LE(std::max(-v.getMinPrice(), v.getMaxPrice()), chart::maxPriceMagnitude(1e-9, env.priceScale()));
        for (steps = 0; steps < 400 && span() > start; ++steps) ASSERT_TRUE(zoom(1)) << steps;
        EXPECT_LE(span(), start);
        c.zoom().endZoomGesture();
        settle();
        EXPECT_EQ(v.getVisibleTimeStart(), 0);
        EXPECT_EQ(v.getVisibleTimeEnd(), 100000);
    }
}

TEST_F(PriceCameraTest, FitAndAutomaticRefitKeepBothMargins) {
    const auto expectMargins = [&](double lo, double hi) {
        const double margin = (candles.high - candles.low) * chart::PriceFitter::kFitPriceMargin;
        EXPECT_LE(lo, candles.low - margin * (1 - 1e-9));
        EXPECT_GE(hi, candles.high + margin * (1 - 1e-9));
        EXPECT_LT(lo, 0);
    };
    const auto fit = c.priceFitter().gpuFitPriceWindow(0, 100000, true);
    ASSERT_TRUE(fit);
    expectMargins(fit->first, fit->second);
    ASSERT_TRUE(c.commands().fitView(false, true));
    commitTick();
    expectMargins(v.getMinPrice(), v.getMaxPrice());
    expectMargins(frame().drawnMinPrice, frame().drawnMaxPrice);
    candles.high *= 1.2;
    c.priceFitter().refitAutoPrice();
    commitTick();
    expectMargins(frame().drawnMinPrice, frame().drawnMaxPrice);
}

TEST_F(PriceCameraTest, ExplicitBoundsAndKeyboardStepsAreSigned) {
    // The explicit viewport ingress also accepts previously saved/manual bounds.
    c.commands().setViewport(0, 100000, -2e-7, 8e-7);
    EXPECT_DOUBLE_EQ(v.getMinPrice(), -2e-7);
    EXPECT_DOUBLE_EQ(v.getMaxPrice(), 8e-7);
    EXPECT_LT(frame().drawnMinPrice, 0.0);
    c.commands().panDown();
    EXPECT_NEAR(v.getMinPrice(), -3e-7, 1e-20);
    EXPECT_NEAR(v.getMaxPrice(), 7e-7, 1e-20);
    c.commands().panUp();
    EXPECT_NEAR(v.getMinPrice(), -2e-7, 1e-20);
    c.flags().markPriceKnown();
    EXPECT_TRUE(c.commands().panDevicePixels(0, -40));
    EXPECT_NEAR(v.getMinPrice(), -3e-7, 1e-20) << "a tenth of the height";
    c.commands().setViewport(0, 100000, -1e-6, -5e-7);
    EXPECT_DOUBLE_EQ(v.getMinPrice(), -1e-6);
    EXPECT_DOUBLE_EQ(v.getMaxPrice(), -5e-7);
    EXPECT_LT(frame().drawnMaxPrice, 0.0);
    // Before the first tick/valid camera, the zoom uses the stored bounds directly.
    c.zoom().zoomStoredView(.5, 400, 360, false, true);
    EXPECT_NEAR(v.getMinPrice(), -1.05e-6, 1e-20);
    EXPECT_NEAR(v.getMaxPrice(), -5e-8, 1e-20);
}

TEST_F(PriceCameraTest, ARequestThatIsNoPriceWindowLeavesAChartThatStillWorks) {
    constexpr double nan = std::numeric_limits<double>::quiet_NaN(), inf = std::numeric_limits<double>::infinity();
    for (const auto& [lo, hi] : {std::pair{nan, 1.0}, {0.0, nan}, {-inf, inf}, {0.0, inf}, {2e-6, 1e-6}, {1e-6, 1e-6},
                                 {-1e300, 1e300}, {1e-5, std::nextafter(1e-5, 1.0)}}) {
        SCOPED_TRACE(testing::Message() << lo << " to " << hi);
        for (int route = 0; route < 3; ++route) {
            SCOPED_TRACE(route);
            env.tick = 1e-8;
            reset(-2e-7, 8e-7);
            v.enableAutoScroll(true);
            if (route == 0) v.setViewport(0, 200000, lo, hi);
            if (route == 1) c.commands().setViewport(0, 200000, lo, hi);
            if (route == 2) {
                chart::ViewportRequest request;
                request.priceMin = lo;
                request.priceMax = hi;
                EXPECT_TRUE(c.applyViewportRequest(request).isEmpty());
            }
            EXPECT_DOUBLE_EQ(v.getMinPrice(), -2e-7);
            EXPECT_DOUBLE_EQ(v.getMaxPrice(), 8e-7);
            EXPECT_TRUE(v.isAutoScrollEnabled()) << "nothing took the price over";
            if (route < 2) EXPECT_EQ(v.getVisibleTimeEnd(), 200000) << "the time of the request applies";
            const double before = span();
            c.zoom().zoomPriceClicks(-1, 200);
            settle();
            EXPECT_GT(span(), before);
            frame();
        }
    }
}

// An interval change keeps a window far wider than the price; a symbol switch carries it at
// the new price, empty space below zero included.
TEST_F(PriceCameraTest, AWideSignedWindowSurvivesIntervalAndSymbolChanges) {
    reset(-2e-4, 3e-4);
    c.flags().markPriceKnown();
    c.setTimeframe(2000);
    EXPECT_DOUBLE_EQ(v.getMinPrice(), -2e-4);
    EXPECT_DOUBLE_EQ(v.getMaxPrice(), 3e-4);
    settle();
    frame();
    c.priceCarry().capture();
    ASSERT_TRUE(c.priceFitter().priceCarry());
    c.session().bookMid = 2e-4; // twenty times the price
    ASSERT_TRUE(c.priceCarry().apply(2e-4));
    EXPECT_NEAR(v.getMinPrice(), -4e-3, 1e-12);
    EXPECT_NEAR(v.getMaxPrice(), 6e-3, 1e-12);
    // Until the tick for the carried window commits, the frame draws one-pixel rows of the old
    // one: a small part of what is stored. A click steps from that picture, so it has no rung
    // outside the stored window yet, and never narrows it.
    const double lo = v.getMinPrice(), hi = v.getMaxPrice();
    ASSERT_LT(frame().drawnMaxPrice - frame().drawnMinPrice, 0.1 * span());
    for (int click = 0; click < 3; ++click) c.zoom().zoomPriceClicks(-1, 200);
    EXPECT_EQ(v.getMinPrice(), lo);
    EXPECT_EQ(v.getMaxPrice(), hi);
    settle(); // the tick arrives
    EXPECT_NEAR(frame().drawnMinPrice, lo, px(frame(), 1));
    EXPECT_NEAR(frame().drawnMaxPrice, hi, px(frame(), 1));
    c.zoom().zoomPriceClicks(-1, 200);
    settle();
    EXPECT_GT(span(), 1.1e-2);
    EXPECT_LT(frame().drawnMinPrice, lo);
    EXPECT_GT(frame().drawnMaxPrice, hi);
}

// A pinch or axis drag in that same moment widens the stored window too: joining from the
// small picture would throw most of it away on a zoom-out.
TEST_F(PriceCameraTest, AContinuousZoomOutBeforeTheTickArrivesWidensTheStoredWindow) {
    for (const double y : {80.0, 200.0, 360.0}) {
        SCOPED_TRACE(y);
        c.zoom().endZoomGesture();
        env.tick = 1e-8;
        reset(-4e-3, 6e-3);
        const auto before = frame();
        ASSERT_LT(before.drawnMaxPrice - before.drawnMinPrice, 1e-3);
        const auto cursor = cursorAt(before, y);
        c.zoom().zoomContinuousFor(.8, 400, y, false, true, 0);
        EXPECT_NEAR(span(), 1e-2 / .8, 1e-12);
        const auto after = frame();
        EXPECT_NEAR(after.yDev(cursor.price), cursor.y, kEpsPx);
        monotone(before, after, -1, 1);
        c.zoom().zoomContinuousFor(.8, 400, y, false, true, 0);
        EXPECT_NEAR(span(), 1e-2 / .64, 1e-12);
        commitTick();
        EXPECT_NEAR(frame().yDev(cursor.price), cursor.y, kEpsPx);
        EXPECT_NEAR(frame().drawnMaxPrice - frame().drawnMinPrice, span(), px(frame(), kEpsPx));
    }
}

// Switches between representative grids (docs/ROLLER.md), in the shell's order, with the new
// symbol's price before or after its grid: the carried window arrives exactly, whatever rows
// the previous symbol had, and zooms on from there.
TEST_F(PriceCameraTest, ASymbolSwitchIsNeverBoundedByThePreviousSymbolsRows) {
    struct Product { const char* symbol; double price, scale, native; };
    const Product products[] = {{"PEPE-USD", 1e-5, 1e8, 1e-8}, {"FARTCOIN-USD", 1, 1e5, 1e-4},
                                {"BTC-USD", 100'000, 100, 1}};
    c.priceCarry().setTimerFactoryForTest([](std::function<void()>) { return std::make_unique<IdleTimer>(); });
    int unheld = 0;
    const auto hold = [&](const Product& p) {
        env.scale = p.scale;
        env.native = p.native;
        env.tick = p.native;
        env.current = true;
    };
    for (const auto& from : products) for (const auto& to : products) for (const bool priceFirst : {true, false}) {
        if (from.symbol == to.symbol) continue;
        SCOPED_TRACE(testing::Message() << from.symbol << " to " << to.symbol << " priceFirst=" << priceFirst);
        hold(from);
        c.session().setSymbol(from.symbol);
        c.session().bookMid = from.price;
        c.flags().markPriceKnown();
        c.applyGpuLimits();
        reset(-2 * from.price, 6 * from.price);
        ASSERT_DOUBLE_EQ(v.getMaxPrice(), 6 * from.price);
        // UnifiedGridRenderer::setActiveSymbol: the layer still holds the previous grid.
        c.leaveSymbol();
        c.priceCarry().capture();
        c.session().setSymbol(to.symbol);
        c.priceCarry().stop();
        c.flags().reseedPrice = true;
        env.current = false;
        env.tick = 0;
        c.symbolSwitched();
        const auto grid = [&] {
            hold(to);
            c.commands().onHeatmapLimits();
        };
        const auto expectCarried = [&] {
            EXPECT_NEAR(v.getMinPrice(), -2 * to.price, 1e-6 * to.price);
            EXPECT_NEAR(v.getMaxPrice(), 6 * to.price, 1e-6 * to.price);
        };
        const auto version = v.getViewportVersion();
        if (!priceFirst) {
            grid();
            EXPECT_EQ(v.getViewportVersion(), version) << "the old window waits for the price";
            EXPECT_DOUBLE_EQ(v.getMaxPrice(), 6 * from.price);
            EXPECT_EQ(env.heatmapPriceKnown, v.representsPrices(v.getMinPrice(), v.getMaxPrice()))
                << "the heatmap never bins a window past the new rows";
            unheld += !env.heatmapPriceKnown;
        }
        c.livePlacement().setLiveBookTop(to.price * .9999, to.price * 1.0001);
        expectCarried();
        EXPECT_EQ(v.getViewportVersion(), version + 1) << "one change, to the carried window";
        EXPECT_TRUE(env.heatmapPriceKnown);
        if (priceFirst) grid();
        expectCarried();
        EXPECT_FALSE(c.priceFitter().priceCarry()) << "consumed";
        settle();
        const double before = span();
        for (int click = 0; click < 12; ++click) {
            c.zoom().zoomPriceClicks(-1, 200);
            settle();
        }
        EXPECT_GT(span(), 10 * before);
        frame();
    }
    EXPECT_GT(unheld, 0) << "a switch to much finer rows is among them";
}

// The first price of a symbol always replaces the previous symbol's window (or the startup
// placeholder), also when the default band or the carried window passes what its rows hold.
TEST_F(PriceCameraTest, AFirstPriceAlwaysPlacesTheView) {
    struct Product { const char* symbol; double price, scale, native; };
    const Product pepe{"PEPE-USD", 1e-5, 1e8, 1e-8}, btc{"BTC-USD", 100'000, 100, 1};
    c.priceCarry().setTimerFactoryForTest([](std::function<void()>) { return std::make_unique<IdleTimer>(); });
    const auto hold = [&](const Product& p) {
        env.scale = p.scale;
        env.native = p.native;
        env.tick = p.native;
        env.current = true;
    };
    // As the shell: every viewport change reaches the heatmap.
    QObject::connect(&v, &GridViewState::viewportChanged, &c, [this] { c.syncGpuView(); });
    const auto placed = [&](const GridViewState& view, double price) {
        EXPECT_TRUE(view.representsPrices(view.getMinPrice(), view.getMaxPrice()));
        EXPECT_LE(view.getMinPrice(), price);
        EXPECT_GE(view.getMaxPrice(), price);
        EXPECT_TRUE(env.heatmapPriceKnown);
    };
    enum Mode { Manual, Auto, CancelledCarry };
    struct Case { const Product &from, &to; double lo, hi; Mode mode; };
    const Case cases[] = {
        {btc, pepe, 97'500, 102'500, Auto},
        {btc, pepe, 97'500, 102'500, CancelledCarry},
        {pepe, btc, -.12, .12, Manual},  // 12,000 prices each way
        {pepe, btc, .03, .3, Manual},    // the price off screen, the carried window partly past the rows
        {pepe, btc, .1, .3, Manual},     // and wholly past them
    };
    for (const auto& test : cases) for (const bool priceFirst : {true, false}) for (const bool withCandles : {false, true}) {
        if (withCandles && test.mode != Auto) continue;
        SCOPED_TRACE(testing::Message() << test.from.symbol << " [" << test.lo << ", " << test.hi << "] mode=" << test.mode
                                        << " priceFirst=" << priceFirst << " candles=" << withCandles);
        c.priceFitter().setCandleSource(nullptr);
        hold(test.from);
        c.session().setSymbol(test.from.symbol);
        c.session().bookMid = test.from.price;
        c.flags().markPriceKnown();
        c.applyGpuLimits();
        reset(test.lo, test.hi);
        ASSERT_DOUBLE_EQ(v.getMaxPrice(), test.hi);
        v.setAutoPriceScale(test.mode == Auto);
        c.leaveSymbol();
        c.priceCarry().capture();
        c.session().setSymbol(test.to.symbol);
        c.priceCarry().stop();
        c.flags().reseedPrice = true;
        env.current = false;
        env.tick = 0;
        c.symbolSwitched();
        if (withCandles) c.priceFitter().setCandleSource(&candles);
        const auto grid = [&] {
            hold(test.to);
            c.commands().onHeatmapLimits();
        };
        if (!priceFirst) grid();
        if (test.mode == CancelledCarry) c.priceCarry().priceInteracted();
        c.livePlacement().setLiveBookTop(test.to.price * .9999, test.to.price * 1.0001);
        if (priceFirst) grid(); // until then no row bounds the exact carry
        placed(v, test.to.price);
        if (withCandles) EXPECT_LT(v.getMaxPrice(), 2 * candles.high) << "the candles are fitted, not the band";
        settle();
        const double before = span();
        c.zoom().zoomPriceClicks(1, 200);
        EXPECT_LT(span(), before) << "the view works from here";
        if (&test.to != &pepe) continue;
        env.scale = 1e10; // finer rows than the placed band fits
        env.native = 1e-10;
        c.applyGpuLimits();
        placed(v, test.to.price);
    }
    // A cold start on a tiny symbol, its grid known before its price.
    hold(pepe);
    env.heatmapPriceKnown = false;
    chart::ChartViewController cold{env, env, env, published};
    cold.session().setSymbol(pepe.symbol);
    cold.session().timeframeMs = 1000;
    cold.session().lastTradeMs = 99999;
    cold.commands().onHeatmapLimits();
    cold.livePlacement().setLiveBookTop(pepe.price * .9999, pepe.price * 1.0001);
    EXPECT_TRUE(cold.viewPtr()->isTimeWindowValid());
    placed(*cold.viewPtr(), pepe.price);
    c.priceFitter().setCandleSource(&candles);
}

TEST_F(PriceCameraTest, DelayedTickInteractionFuzzBoundsEachStepAcrossZero) {
    int clampedSteps = 0;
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
            const auto cursor = cursorAt(before, y);
            c.zoom().zoomContinuousFor(direction > 0 ? 1.25 : .8, 400, y, false, true, 0);
            const auto after = frame();
            const auto intended = c.camera().intendedCameraNow(false);
            clampedSteps += after.pxPerPrice() > intended.pxPerPrice() * (1 + 1e-9);
            monotone(before, after, direction, -direction);
            EXPECT_NEAR(after.yDev(cursor.price), cursor.y, kEpsPx) << "a clamped frame keeps the cursor too";
            EXPECT_LE(std::abs(after.drawnMinPrice - before.drawnMinPrice), .25 * oldSpan + px(before, kEpsPx));
            EXPECT_LE(std::abs(after.drawnMaxPrice - before.drawnMaxPrice), .25 * oldSpan + px(before, kEpsPx));
            if (step % 13 == 12) {
                // A tick commit exposes the zoom span held back by coverage, nothing else.
                commitTick();
                const auto committed = frame();
                EXPECT_NEAR(committed.drawnMinPrice, intended.drawnMinPrice, px(intended, kEpsPx));
                EXPECT_NEAR(committed.drawnMaxPrice, intended.drawnMaxPrice, px(intended, kEpsPx));
            }
            ASSERT_FALSE(HasFailure());
        }
        c.zoom().endZoomGesture();
        commitTick();
        glideFrames(0); // nearest-rung settle: bounded toward that rung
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
            const double budget = px(before, std::abs(delta) * env.size.dpr + 1);
            EXPECT_LE(std::abs(after.drawnMinPrice - before.drawnMinPrice), budget);
            EXPECT_LE(std::abs(after.drawnMaxPrice - before.drawnMaxPrice), budget);
            before = after;
        }
        c.commands().endPanAt();
        EXPECT_NEAR(frame().drawnMinPrice, before.drawnMinPrice, px(before, kEpsPx));
        EXPECT_NEAR(frame().drawnMaxPrice, before.drawnMaxPrice, px(before, kEpsPx));
        commitTick();
        glideFrames(0);
        ASSERT_FALSE(HasFailure());
    }
    EXPECT_GT(clampedSteps, 0) << "the coverage clamp is exercised";
}

// Coverage holds the scale of a zoom-out while its coarser tick is pending. The window that
// zoom means crosses zero meanwhile: the frame keeps the price under the cursor, without a
// step at zero, and opens about it when the tick commits.
TEST_F(PriceCameraTest, TheCoverageClampHoldsTheCursorWhileAZoomCrossesZero) {
    for (double dpr : {1.0, 2.0}) {
        for (double fracY : {.2, .5, .8}) {
            for (double targetRatio : {1.25, 1.5, 2.0}) {
                SCOPED_TRACE(testing::Message() << "dpr=" << dpr << " fracY=" << fracY << " rho=" << targetRatio);
                env.size.dpr = dpr;
                env.tick = 1e-9;
                const double H = env.size.heightLogical * dpr, initialSpan = H * env.tick;
                const double clampedSpan = 7 * initialSpan;
                const double anchor = (1 - fracY) * 1.15 * clampedSpan; // crosses zero at 1.15 times the clamp
                const double y = fracY * env.size.heightLogical;
                reset(anchor - (1 - fracY) * initialSpan, anchor + fracY * initialSpan);
                const auto cursor = cursorAt(frame(), y);
                c.zoom().zoomContinuousFor(1.0 / 7, 400, y, false, true, 0);
                c.zoom().zoomContinuousFor(1.0 / 1.1, 400, y, false, true, 0);
                const auto before = frame();
                ASSERT_GT(c.camera().intendedCameraNow(false).drawnMinPrice, 0);
                ASSERT_NEAR(before.drawnMaxPrice - before.drawnMinPrice, clampedSpan, px(before, kEpsPx));

                c.zoom().zoomContinuousFor(1.1 / targetRatio, 400, y, false, true, 0);
                const auto intended = c.camera().intendedCameraNow(false);
                ASSERT_LT(intended.drawnMinPrice, 0);
                const auto after = frame();
                EXPECT_NEAR(after.drawnMinPrice, before.drawnMinPrice, px(before, kEpsPx));
                EXPECT_NEAR(after.drawnMaxPrice, before.drawnMaxPrice, px(before, kEpsPx));
                commitTick();
                const auto committed = frame();
                EXPECT_NEAR(committed.yDev(cursor.price), cursor.y, kEpsPx);
                EXPECT_NEAR(committed.drawnMinPrice, intended.drawnMinPrice, px(intended, kEpsPx));
                EXPECT_NEAR(committed.drawnMaxPrice, intended.drawnMaxPrice, px(intended, kEpsPx));
                c.zoom().endZoomGesture();
                commitTick();
                glideFrames(0, cursor);
                EXPECT_FALSE(c.glide().price.active);
            }
        }
    }
}

TEST_F(PriceCameraTest, AReleaseSettlesOnTheNearestRungAboutTheCursor) {
    for (double y : {100.0, 200.0, 360.0}) {
        SCOPED_TRACE(y);
        env.tick = 1e-8;
        reset(0, 1e-6); // four pixels per row
        c.zoom().zoomContinuousFor(.99, 400, y, false, true, 0);
        const auto before = frame();
        ASSERT_LT(before.drawnMinPrice, 0);
        const auto cursor = cursorAt(before, y);
        const double fracY = y / 400;
        const auto rung = chart_raster::nearestRowRung(before.pxPerPrice(), before.heightDev,
            v.minPriceSpan(), 0, c.camera().tickPredictor(0, 100000, cursor.price, fracY));
        c.zoom().endZoomGesture();
        EXPECT_NEAR(span(), before.heightDev * rung.tick / rung.rowPx, 1e-17);
        EXPECT_NEAR(v.getMaxPrice() - fracY * span(), cursor.price, px(before, kEpsPx));
        glideFrames(0, cursor);
    }
}

TEST_F(PriceCameraTest, DragReleaseAcrossDprChangeKeepsTheComposedGlide) {
    for (const auto [fromDpr, acrossZero] : {std::pair{1.0, false}, {2.0, false}, {1.0, true}, {2.0, true}}) {
        SCOPED_TRACE(testing::Message() << "fromDpr=" << fromDpr << " acrossZero=" << acrossZero);
        env.size.dpr = fromDpr;
        reset(acrossZero ? -2e-7 : 9e-6, acrossZero ? 8e-7 : 1e-5);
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
        EXPECT_NEAR(released.drawnMinPrice, dragged.drawnMinPrice, px(dragged, kEpsPx));
        EXPECT_NEAR(released.drawnMaxPrice, dragged.drawnMaxPrice, px(dragged, kEpsPx));
        EXPECT_NEAR(released.drawnStartMs, dragged.drawnStartMs, 1e-8);
        EXPECT_NEAR(released.drawnEndMs, dragged.drawnEndMs, 1e-8);
    }
}

TEST_F(PriceCameraTest, WithoutACameraADragUsesTheStoredScale) {
    env.present = false;
    v.setViewport(0, 100000, 0, 1e-6);
    c.commands().beginPanAt(400, 200);
    c.commands().updatePanAt(400, 190);
    EXPECT_DOUBLE_EQ(v.getPanVisualOffset().y(), -10);
    c.commands().endPanAt();
    EXPECT_NEAR(v.getMinPrice(), -10 * 1e-6 / 400, 1e-20);
}

TEST_F(PriceCameraTest, TheLockCentresAMidLowerThanHalfTheSpan) {
    v.setViewport(0, 100000, 0, 1e-6);
    c.flags().markPriceKnown();
    c.session().bookMidValid = true;
    c.session().bookMid = 2e-7;
    c.midLock().setEnabled(true);
    const auto settleOn = [&](double mid) {
        SCOPED_TRACE(mid);
        EXPECT_TRUE(c.midLock().moving());
        for (int i = 0; i < 200 && c.midLock().moving(); ++i) c.midLock().advance(now += 16);
        EXPECT_FALSE(c.midLock().moving());
        EXPECT_NEAR((v.getMinPrice() + v.getMaxPrice()) / 2, mid, 1e-18);
        EXPECT_NEAR(span(), 1e-6, 1e-18);
        frame();
    };
    settleOn(2e-7);
    EXPECT_LT(v.getMinPrice(), 0);
    for (double mid : {8e-7, 1e-7, 3e-7}) {
        c.session().bookMid = mid;
        c.midLock().targetChanged();
        settleOn(mid);
    }
}
} // namespace
