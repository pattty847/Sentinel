#include "TimeZoomOutFixture.hpp"
#include "render/FrameContextBuilder.hpp"
#include <array>
#include <bit>
#include <cmath>

namespace {
// Fingerprint named fields, not struct padding: exact IEEE bits for the camera
// and every admitted ladder landing. Expected values were captured by compiling
// ChartRaster.cpp/.hpp from 52abb4c89af6ed1d37dc1445d2ada520ae89a9e7,
// supplying min(8192, max(1, logicalWidth)) * tf as its integration limit.
// Regenerate from that frozen implementation, never from the raster under test.
void hashWord(uint64_t& hash, uint64_t value) { hash = (hash ^ value) * 1099511628211ULL; }
void hashCamera(uint64_t& hash, const chart_raster::RasterCamera& c) {
    for (int64_t value : {int64_t(c.valid), int64_t(c.free), int64_t(c.rowPx), int64_t(c.colPx),
                         int64_t(c.widthDev), int64_t(c.heightDev), c.topRowIndex, c.leftColIndex})
        hashWord(hash, uint64_t(value));
    for (double value : {c.dpr, c.tfMs, c.tick, c.maxTimeSpanMs, c.drawnStartMs, c.drawnEndMs,
                         c.drawnMinPrice, c.drawnMaxPrice, c.rowPxF, c.colPxF, c.topF, c.leftF, c.storedRowPx})
        hashWord(hash, std::bit_cast<uint64_t>(value));
}
template<class Raster, class Rung>
uint64_t admittedFingerprint(double width, double dpr, Raster raster, Rung rung) {
    uint64_t hash = 14695981039346656037ULL;
    for (int64_t tf : {60000, 3600000}) {
        chart_raster::RasterInputs in;
        in.tfMs = double(tf); in.tick = 1;
        in.itemWidthLogical = width; in.itemHeightLogical = 400; in.dpr = dpr;
        in.maxTimeSpanMs = heatmap::maxTimeSpanMs(width, tf);
        in.minPrice = 500.25; in.maxPrice = 600.25;
        in.anchorFracX = .37; in.anchorFracY = .63;
        const int64_t limit = int64_t(in.maxTimeSpanMs);
        for (int64_t span : {4 * tf, 17 * tf, limit / 2, limit - 1, limit}) {
            in.timeStart = 1'800'000'000'017; in.timeEnd = in.timeStart + span;
            for (int col : {0, 1, 2, 3, 7}) for (double drag : {0., 7.25}) {
                in.dragLogicalPx = {drag, -drag};
                hashCamera(hash, raster(in, {4, col, false, 1, 4}));
            }
        }
        in.dragLogicalPx = {};
        const double W = chart_raster::devicePixels(width, dpr);
        const double minCol = W * tf / in.maxTimeSpanMs, maxCol = std::floor(W / 4 + 1e-9);
        double col = 16;
        for (int direction : {1, -1}) for (int i = 0; i < (direction > 0 ? 4 : 24); ++i) {
            if (direction < 0 && col == minCol) break; // baseline stopped here
            col = rung(col, direction, minCol, maxCol, W / 8192);
            hashWord(hash, std::bit_cast<uint64_t>(col));
            in.timeEnd = in.timeStart + std::llround(W * tf / col);
            hashCamera(hash, raster(in, {}));
        }
    }
    return hash;
}

TEST(HeatmapDensityRule, AdmittedRasterAndLadderMatchFrozenBitsAtTheOnePixelLimit) {
    struct Case { double width, dpr; uint64_t expected; };
    const Case cases[] = {
        {640, 1, 17610107964026493602ULL},
        {640, 1.1, 14350668993118364662ULL},
        {640, 2, 16205248789996306882ULL},
        {641, 1, 16421063083737020106ULL},
        {641, 1.1, 7715205318774196917ULL},
        {641, 2, 14958933347205941737ULL},
        {1059, 1, 10578093248383088308ULL},
        {1059, 1.1, 1123528690728670170ULL},
        {1059, 2, 7565634433758998431ULL},
        {1920, 1, 2408893737313221260ULL},
        {1920, 1.1, 15809800661166812496ULL},
        {1920, 2, 5345079580423684877ULL},
        {1921, 1, 5840497144271498666ULL},
        {1921, 1.1, 13919161017743773015ULL},
        {1921, 2, 12821332046289321838ULL},
    };
    const auto raster = [](chart_raster::RasterInputs in, chart_raster::RasterStep previous) {
        in.densityLimitMs = in.maxTimeSpanMs;
        in.maxTimeSpanMs = heatmap::cameraTimeSpanMs(in.tfMs);
        return chart_raster::computeRaster(in, previous);
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(testing::Message() << c.width << '/' << c.dpr);
        EXPECT_EQ(admittedFingerprint(c.width, c.dpr, raster, chart_raster::extendedColumnRung), c.expected);
    }
}

TEST(HeatmapDensityRule, LimitUsesOnlyLogicalWidthAndSelectedTimeframe) {
    for (int64_t tf : {60000, 3600000}) {
        EXPECT_EQ(heatmap::maxTimeSpanMs(1059, tf), 1059.0 * tf);
        EXPECT_EQ(heatmap::maxTimeSpanMs(1059.5, tf), 1059.5 * tf);
        EXPECT_EQ(heatmap::maxTimeSpanMs(1920, tf), 1920.0 * tf);
        EXPECT_EQ(heatmap::maxTimeSpanMs(40000, tf), 8192.0 * tf);
        EXPECT_EQ(heatmap::maxTimeSpanMs(1, tf), double(tf));
        EXPECT_EQ(heatmap::maxTimeSpanMs(0, tf), 0);
    }
}
// The legacy environment supplies the former integration cap. The new one
// supplies the same value only to raster/zoom policy, leaving GridViewState free.
struct DensityEnvironment : chart::IChartEnvironment, chart::ITickOracle, chart::IHeatmapViewSink {
    chart::SurfaceFacts size{1920, 400, 1.1};
    int64_t tf = 60000, live = 1'800'000'000'000;
    bool legacy = false;
    heatmap::gpu::ViewWindow sent;
    double limit() const { return heatmap::maxTimeSpanMs(size.widthLogical, tf); }
    bool attached() const override { return true; }
    chart::SurfaceFacts surface() const override { return size; }
    double drawnTick() const override { return 1; }
    double priceScale() const override { return 1; }
    bool priceScaleCurrent() const override { return true; }
    chart::SpanLimits limits() const override { return {4.0 * tf, legacy ? limit() : 0, 1, legacy ? 0 : limit()}; }
    int64_t liveAnchorMs() const override { return live; }
    int64_t liveOpenEndMs() const override { return live; }
    int64_t oldestAvailableMs() const override { return 0; }
    double recentMidPrice() const override { return 100; }
    std::optional<heatmap::gpu::ViewWindow> restView() const override {
        return heatmap::gpu::ViewWindow{0, 2 * limit(), 50, 150};
    }
    int64_t predictTickUnits(const heatmap::gpu::ViewWindow&) const override { return 1; }
    void setView(const heatmap::gpu::ViewWindow& v, bool) override { sent = v; }
};
struct CameraRules : testing::Test {
    DensityEnvironment env;
    chart::PublishedFrame published;
    chart::ChartViewController controller{env, env, env, published};
    GridViewState& view = *controller.viewPtr();
    void reset(double width, double dpr, int64_t tf = 60000) {
        env.size = {width, 400, dpr}; env.tf = tf;
        controller.session().timeframeMs = tf;
        controller.zoomGlide().land();
        view.setViewportSize(width, 400); view.setAutoPriceScale(false); view.enableAutoScroll(false);
        controller.applyGpuLimits();
    }
    void setSpan(int64_t span) { view.setViewport(env.live - span, env.live, 50, 150); }
    int64_t span() const { return view.getVisibleTimeEnd() - view.getVisibleTimeStart(); }
};

void expectSameCamera(const chart_raster::RasterCamera& a, const chart_raster::RasterCamera& b) {
    EXPECT_EQ(a.valid, b.valid); EXPECT_EQ(a.free, b.free); EXPECT_EQ(a.step(), b.step());
    EXPECT_EQ(a.topRowIndex, b.topRowIndex); EXPECT_EQ(a.leftColIndex, b.leftColIndex);
    EXPECT_EQ(a.widthDev, b.widthDev); EXPECT_EQ(a.heightDev, b.heightDev);
    // Exact comparisons: even an invisible changed rest/phase is a regression.
    EXPECT_EQ((std::array{a.dpr, a.tfMs, a.tick, a.maxTimeSpanMs, a.drawnStartMs, a.drawnEndMs,
        a.drawnMinPrice, a.drawnMaxPrice, a.rowPxF, a.colPxF, a.topF, a.leftF, a.storedRowPx}),
        (std::array{b.dpr, b.tfMs, b.tick, b.maxTimeSpanMs, b.drawnStartMs, b.drawnEndMs,
        b.drawnMinPrice, b.drawnMaxPrice, b.rowPxF, b.colPxF, b.topF, b.leftF, b.storedRowPx}));
}

TEST_F(CameraRules, SourceReceivesStoredIntegerSpanEvenWhenRestDisagrees) {
    for (double width : {1059., 1920.}) for (double dpr : {1., 1.1, 2.}) {
        reset(width, dpr);
        for (int delta : {-1, 0, 1}) {
            const int64_t requested = int64_t(env.limit()) + delta;
            setSpan(requested); controller.syncGpuView();
            EXPECT_EQ(span(), requested);
            EXPECT_EQ(env.sent.timeLoMs, double(view.getVisibleTimeStart()));
            EXPECT_EQ(env.sent.timeHiMs, double(view.getVisibleTimeEnd()));
            EXPECT_EQ(env.sent.timeHiMs - env.sent.timeLoMs, double(requested));
        }
    }
}

TEST_F(CameraRules, EveryAdmittedRestAndGestureKeepsTheLegacyCameraExactly) {
    for (double width : {640., 641., 1059., 1920., 2560.}) for (double dpr : {1., 1.1, 1.25, 2.})
        for (int64_t tf : {60000, 3600000}) {
            reset(width, dpr, tf);
            for (double fraction : {.02, .31, .78, .999999, 1.}) {
                const int64_t requested = int64_t(env.limit() * fraction);
                setSpan(requested);
                auto in = controller.camera().rasterInputs(
                    FrameContextBuilder::viewportSnapshot(&view), 1, env.size);
                ASSERT_EQ(in.densityLimitMs, env.limit());
                auto legacy = in; legacy.densityLimitMs = 0; legacy.maxTimeSpanMs = env.limit();
                for (int previous : {0, 1, 2, 3, 4, 7}) {
                    const chart_raster::RasterStep step{4, previous, false, 1, 4};
                    expectSameCamera(chart_raster::computeRaster(in, step), chart_raster::computeRaster(legacy, step));
                }
                expectSameCamera(chart_raster::continuousRaster(in), chart_raster::continuousRaster(legacy));
                in.dragLogicalPx = legacy.dragLogicalPx = {13.25, -7.1};
                expectSameCamera(chart_raster::computeRaster(in, {}), chart_raster::computeRaster(legacy, {}));
            }
        }
}

TEST_F(CameraRules, BeyondStoredLimitIsContinuousWithoutStepHistoryThroughTheCap) {
    for (double width : {1059., 1920., 2560.}) for (double dpr : {1., 1.1, 2.}) {
        reset(width, dpr);
        for (int64_t requested : {int64_t(env.limit()) + 1, int64_t(env.limit()) * 2, 8192 * env.tf}) {
            setSpan(requested);
            const auto in = controller.camera().rasterInputs(FrameContextBuilder::viewportSnapshot(&view), 1, env.size);
            const auto first = chart_raster::computeRaster(in, {4, 1});
            for (int previous : {2, 3, 4, 7}) expectSameCamera(first, chart_raster::computeRaster(in, {4, previous}));
            EXPECT_EQ(span(), requested);
            EXPECT_EQ(first.colPxF, first.widthDev * double(env.tf) / requested);
            EXPECT_NEAR(first.drawnStartMs, double(view.getVisibleTimeStart()), .001);
            EXPECT_NEAR(first.drawnEndMs, double(view.getVisibleTimeEnd()), .001);
        }
        setSpan(9000 * env.tf);
        EXPECT_EQ(span(), 8192 * env.tf);
    }
}

TEST_F(CameraRules, WheelUsesLegacyLadderThenRatiosAndLandsOnItsExactLimitRung) {
    for (double width : {1059., 1920.}) for (double dpr : {1., 1.1, 2.}) {
        reset(width, dpr);
        const double W = chart_raster::devicePixels(width, dpr), minCol = W * env.tf / env.limit();
        const double capCol = W / 8192;
        for (double current : {minCol, 3., 4., 8., 19.}) if (current >= minCol) {
            EXPECT_EQ(chart_raster::extendedColumnRung(current, 1, minCol, 100, capCol),
                      chart_raster::columnRung(current, 1, minCol, 100));
            if (current > minCol) EXPECT_EQ(chart_raster::extendedColumnRung(current, -1, minCol, 100, capCol),
                                           chart_raster::columnRung(current, -1, minCol, 100));
        }
        EXPECT_EQ(chart_raster::extendedColumnRung(minCol, -1, minCol, 100, capCol), minCol / 1.25);
        EXPECT_EQ(chart_raster::extendedColumnRung(minCol * .9, 1, minCol, 100, capCol), minCol);
        EXPECT_EQ(chart_raster::nearestExtendedColumnRung(minCol * .9, minCol, 100, capCol), minCol * .9);
        // Real controller wiring must use the density rung, including 1.1 at DPR 1.1.
        setSpan(int64_t(env.limit()));
        controller.zoom().zoomTimeClicks(-1, width / 2);
        EXPECT_EQ(span(), std::llround(env.limit() * 1.25));
        controller.zoom().zoomTimeClicks(1, width / 2);
        EXPECT_EQ(span(), int64_t(env.limit()));
        for (int i = 0; i < 70; ++i) controller.zoom().zoomTimeClicks(-1, width / 2);
        EXPECT_EQ(span(), 8192 * env.tf);
        for (int i = 0; i < 70 && span() > env.limit(); ++i) controller.zoom().zoomTimeClicks(1, width / 2);
        EXPECT_EQ(span(), int64_t(env.limit()));
    }
}

TEST_F(CameraRules, EveryWheelClickBeyondDensityChangesDrawnZoomToTheCapAndBack) {
    qint64 now = 0;
    controller.zoomGlide().setClock([&] { return now; });
    for (double width : {640., 1059., 1920.}) for (double dpr : {1., 1.1, 2.}) {
        reset(width, dpr);
        const int64_t limit = int64_t(env.limit()), cap = 8192 * env.tf;
        setSpan(limit);
        for (int direction : {-1, 1}) {
            const int64_t stop = direction < 0 ? cap : limit;
            int clicks = 0;
            while (span() != stop && clicks < 32) {
                SCOPED_TRACE(testing::Message() << width << '/' << dpr << " direction=" << direction
                                               << " click=" << clicks++);
                const int64_t beforeSpan = span();
                const auto before = controller.camera().rasterCameraNow(false);
                ASSERT_TRUE(before.valid);
                // The chart wheel's notch route, including the glide to its drawn target.
                controller.zoom().wheelZoom(direction * 120, true, int(Qt::NoScrollPhase), false,
                                            width / 2, 200, true, true, chart::ZoomController::WheelRoute::Chart);
                ASSERT_TRUE(controller.glide().time.active);
                now += 2 * chart_raster::kZoomGlideMs;
                controller.advanceFrame(now);
                ASSERT_FALSE(controller.glide().time.active);
                const auto after = controller.camera().rasterCameraNow(false);
                ASSERT_TRUE(after.valid);
                const int64_t expected = direction < 0
                    ? std::min(cap, int64_t(std::llround(beforeSpan * 1.25)))
                    : std::max(limit, int64_t(std::llround(beforeSpan / 1.25)));
                EXPECT_NEAR(span(), expected, 1); // integer-ms rounding of the ratio
                EXPECT_EQ(direction > 0, after.colPxF > before.colPxF);
                EXPECT_NE(after.colPxF, before.colPxF) << "every notch changes the drawn time scale";
                EXPECT_NEAR(after.drawnEndMs - after.drawnStartMs, double(span()), .001);
                EXPECT_EQ(after.colPxF, after.widthDev * double(env.tf) / span());
            }
            EXPECT_GT(clicks, 0);
            EXPECT_EQ(span(), stop);
        }
        EXPECT_EQ(controller.camera().rasterCameraNow(false).colPxF,
                  chart_raster::devicePixels(width, dpr) * double(env.tf) / limit);
    }
}

TEST_F(CameraRules, ResizeChangesOnlyDensityAndNeverClampsTheStoredCamera) {
    reset(1920, 1.1); setSpan(1920 * env.tf);
    env.size.widthLogical = 1059; view.setViewportSize(1059, 400); controller.applyGpuLimits();
    EXPECT_EQ(span(), 1920 * env.tf);
    const auto camera = controller.camera().restCameraNow(false);
    EXPECT_NEAR(camera.drawnEndMs - camera.drawnStartMs, double(span()), .001);
    EXPECT_EQ(view.maxTimeSpanMs(), 8192.0 * env.tf);
}

TEST_F(CameraRules, GestureReleaseKeepsTheContinuousSideAndTheLegacyLimitRung) {
    for (double dpr : {1., 1.1, 2.}) {
        reset(1920, dpr); setSpan(int64_t(env.limit()));
        controller.zoom().zoomContinuousFor(.9, 960, 200, true, false, 0);
        const auto wide = span();
        ASSERT_GT(wide, env.limit());
        controller.zoom().endZoomGesture();
        EXPECT_EQ(span(), wide);
        controller.zoomGlide().land();
        controller.zoom().zoomContinuousFor(1.12, 960, 200, true, false, 0);
        controller.zoom().endZoomGesture();
        EXPECT_EQ(span(), int64_t(env.limit()));
        EXPECT_EQ(controller.camera().restCameraNow(false).colPxF,
                  chart_raster::devicePixels(1920, dpr) * double(env.tf) / env.limit());
    }
}

TEST_F(CameraRules, AdmittedFollowPaddingAndTimeframeSwitchMatchTheLegacyEnvironment) {
    DensityEnvironment oldEnv; oldEnv.legacy = true;
    chart::PublishedFrame oldPublished;
    chart::ChartViewController old{oldEnv, oldEnv, oldEnv, oldPublished};
    controller.timeframeSwitch().setHooks([](int) {}, [&](int tf) { env.tf = tf; });
    old.timeframeSwitch().setHooks([](int) {}, [&](int tf) { oldEnv.tf = tf; });
    for (double dpr : {1., 1.1, 1.25, 2.}) {
        reset(1920, dpr); oldEnv.size = env.size; oldEnv.tf = env.tf;
        old.session().timeframeMs = env.tf;
        old.applyGpuLimits();
        old.viewPtr()->setViewportSize(1920, 400); old.viewPtr()->setAutoPriceScale(false);
        setSpan(1920 * env.tf);
        old.viewPtr()->setViewport(view.getVisibleTimeStart(), view.getVisibleTimeEnd(), 50, 150);
        view.enableAutoScroll(true); old.viewPtr()->enableAutoScroll(true);
        controller.livePlacement().followGpuLiveTo(env.live + env.tf);
        old.livePlacement().followGpuLiveTo(env.live + env.tf);
        EXPECT_EQ(view.getVisibleTimeStart(), old.viewPtr()->getVisibleTimeStart());
        EXPECT_EQ(view.getVisibleTimeEnd(), old.viewPtr()->getVisibleTimeEnd());
        controller.setTimeframe(3600000); old.setTimeframe(3600000);
        EXPECT_EQ(view.getVisibleTimeStart(), old.viewPtr()->getVisibleTimeStart());
        EXPECT_EQ(view.getVisibleTimeEnd(), old.viewPtr()->getVisibleTimeEnd());
        expectSameCamera(controller.camera().restCameraNow(false), old.camera().restCameraNow(false));
    }
}
} // namespace
