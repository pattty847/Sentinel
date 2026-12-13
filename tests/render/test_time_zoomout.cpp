#include "TimeZoomOutFixture.hpp"
#include <cmath>

namespace {
TEST_F(ZoomOut, DirectViewportAndOversizedSurfaceRespectTheHardColumnMaximum) {
    for (double width : {1920., 2560., 40000.}) for (double dpr : {1., 1.1, 2.})
        for (int64_t tf : {60000, 3600000}) {
            SCOPED_TRACE(testing::Message() << width << '/' << dpr << '/' << tf);
            EXPECT_LE(heatmap::maxTimeSpanMs(width, tf), 8192.0 * tf);
            env.layerLimit = 1e15;
            reset(width, dpr, tf);
            view.setViewport(0, 2 * heatmap::kMaxChartColumns * tf, 50, 150);
            expectCap();
        }
}
TEST_F(ZoomOut, SubpixelWheelReachesCapAndReturnsWithRapidAndSettledClicks) {
    for (double width : {1920., 2560.}) for (double dpr : {1., 1.1, 2.}) for (bool rapid : {false, true}) {
        SCOPED_TRACE(testing::Message() << width << '/' << dpr << "/rapid=" << rapid);
        reset(width, dpr);
        const double cap = heatmap::kMaxChartColumns * env.tf;
        int subpixelClicks = 0;
        for (int i = 0; i < 80; ++i) {
            const auto before = span();
            const double beforePx = chart_raster::devicePixels(width, dpr) * double(env.tf) / before;
            controller.zoom().zoomTimeWheel(-120, 0, 0, width * .37);
            EXPECT_GE(span(), before);
            if (beforePx < 1 && before < cap) {
                ++subpixelClicks;
                EXPECT_NEAR(double(span()), std::min(cap, before * chart_raster::kZoomStepRatio), 1.0)
                    << "each subpixel click takes one rung, including a clipped final rung";
            }
            if (!rapid) controller.zoomGlide().land();
        }
        EXPECT_GE(subpixelClicks, 2);
        expectCap();
        controller.zoom().zoomTimeWheel(120, 0, 0, width * .37);
        EXPECT_LT(span(), heatmap::kMaxChartColumns * env.tf);
        for (int i = 0; i < 80; ++i) controller.zoom().zoomTimeClicks(1, width * .37);
        EXPECT_GE(span(), 4 * env.tf);
        EXPECT_LE(span(), 4 * env.tf + 1);
    }
}
TEST_F(ZoomOut, SubpixelGestureSettlesAtItsScaleAndCanReturnFromTheCap) {
    for (double width : {1920., 2560.}) for (double dpr : {1., 1.1, 2.}) {
        reset(width, dpr);
        controller.zoom().zoomContinuousFor(.001, width * .37, 200, true, false, 0);
        controller.zoom().endZoomGesture();
        expectCap();
        controller.zoomGlide().land();
        controller.zoom().zoomContinuousFor(1.25, width * .37, 200, true, false, 0);
        const auto before = span();
        ASSERT_LT(controller.camera().intendedCameraNow(false).colPxF, 1);
        controller.zoom().endZoomGesture();
        EXPECT_EQ(span(), before);
        EXPECT_LT(span(), heatmap::kMaxChartColumns * env.tf);
    }
}
TEST_F(ZoomOut, TimeframeSwitchKeeps8192ColumnsInBothDirections) {
    reset(1920, 1.1);
    controller.timeframeSwitch().setHooks([](int) {}, [this](int tf) { env.tf = tf; });
    view.setViewport(0, 8192LL * env.tf, 50, 150);
    for (int tf : {3600000, 60000}) {
        controller.setTimeframe(tf);
        expectCap();
        EXPECT_EQ(view.maxTimeSpanMs(), 8192.0 * tf);
    }
}
TEST_F(ZoomOut, StartupTimeframeSwitchRefreshesTheCapWithoutALayerLimitNotice) {
    reset(0, 1, 100); // attached, but no surface yet and an implicit startup timeframe
    ASSERT_EQ(env.layerLimit, 0);
    ASSERT_EQ(view.maxTimeSpanMs(), 8192.0 * 100);
    controller.timeframeSwitch().setHooks([](int) {}, [this](int tf) { env.tf = tf; });
    controller.setTimeframe(60000); // layer updates its timeframe but emits no limitsChanged
    EXPECT_EQ(view.maxTimeSpanMs(), 8192.0 * 60000);
    view.setViewport(-5340000, 660000, 50, 150);
    EXPECT_EQ(view.getVisibleTimeStart(), -5340000);
    EXPECT_EQ(view.getVisibleTimeEnd(), 660000);
}
TEST_F(ZoomOut, FractionalDprCannotWidenTheExportedHeatmapDensityLimit) {
    for (double width : {1920., 2560.}) {
        env.layerLimit = heatmap::maxTimeSpanMs(width, env.tf);
        reset(width, 1.1);
        view.setViewport(0, int64_t(env.layerLimit), 50, 160); // 440 device px / 110 rows = 4 px/row
        const auto cam = controller.camera().restCameraNow(false);
        ASSERT_TRUE(cam.valid);
        ASSERT_FALSE(cam.step().freePrice); // the time axis alone must enforce the limit
        EXPECT_TRUE(cam.free); // continuous time coordinates can be at rest
        EXPECT_LE(cam.drawnEndMs - cam.drawnStartMs, env.layerLimit + .001);
        EXPECT_LE(chart_raster::toMapping(cam).srcRect.width(), std::floor(width / 2) + 1e-8);
    }
}
TEST(TimeZoomRaster, RestContinuousResizeAndPanKeepTheCapAndSubpixelScale) {
    chart_raster::RasterInputs in{0, 8192LL * 60000, 50, 150, {}, 60000, 1, 1920, 400, 1.1};
    const auto rest = chart_raster::computeRaster(in, {});
    ASSERT_LT(rest.colPxF, 1);
    EXPECT_EQ(chart_raster::followShift(0, 120000, 60000, rest.colPxF), 0);
    EXPECT_GE(chart_raster::followShift(0, 300000, 60000, rest.colPxF), 300000);
    for (const auto& camera : {rest, chart_raster::continuousRaster(in), chart_raster::onSurface(rest, 2, 5120, 800)}) {
        EXPECT_LE(camera.drawnEndMs - camera.drawnStartMs, 8192.0 * 60000 + .001);
        EXPECT_LE(chart_raster::toMapping(camera).gridWidth, heatmap::kMaxChartSurfaceBars);
    }
    int64_t dt = 0; double dp = 0;
    ASSERT_TRUE(chart_raster::panShift(in, rest.step(), {17, 0}, dt, dp));
    in.dragLogicalPx = {17, 0};
    const auto dragged = chart_raster::computeRaster(in, rest.step());
    in.dragLogicalPx = {}; in.timeStart += dt; in.timeEnd += dt;
    const auto after = chart_raster::computeRaster(in, rest.step());
    EXPECT_TRUE(chart_raster::sameTimeAxis(after, dragged));
}
} // namespace
