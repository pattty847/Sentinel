#pragma once
#include "chart/core/ChartViewController.hpp"
#include "chart/core/PublishedFrame.hpp"
#include <gtest/gtest.h>

struct ZoomEnvironment final : chart::IChartEnvironment, chart::ITickOracle, chart::IHeatmapViewSink {
    chart::SurfaceFacts size{1920, 400, 1};
    int64_t tf = 60000;
    double layerLimit = 0;
    bool attached() const override { return true; }
    chart::SurfaceFacts surface() const override { return size; }
    double drawnTick() const override { return 1; }
    double priceScale() const override { return 1; }
    bool priceScaleCurrent() const override { return true; }
    chart::SpanLimits limits() const override { return {4.0 * tf, layerLimit, 1}; }
    int64_t liveAnchorMs() const override { return 0; }
    int64_t liveOpenEndMs() const override { return 0; }
    int64_t oldestAvailableMs() const override { return 0; }
    double recentMidPrice() const override { return 100; }
    std::optional<heatmap::gpu::ViewWindow> restView() const override { return std::nullopt; }
    int64_t predictTickUnits(const heatmap::gpu::ViewWindow&) const override { return 1; }
    void setView(const heatmap::gpu::ViewWindow&, bool) override {}
};
struct ZoomOut : testing::Test {
    ZoomEnvironment env;
    chart::PublishedFrame published;
    chart::ChartViewController controller{env, env, env, published};
    GridViewState& view = *controller.viewPtr();
    void reset(double width, double dpr, int64_t tf = 60000) {
        env.size = {width, 400, dpr}; env.tf = tf;
        controller.session().timeframeMs = tf;
        controller.zoomGlide().land();
        view.setViewportSize(width, 400);
        view.setAutoPriceScale(false);
        view.enableAutoScroll(false);
        controller.applyGpuLimits();
        view.setViewport(0, 100 * tf, 50, 150);
    }
    int64_t span() const { return view.getVisibleTimeEnd() - view.getVisibleTimeStart(); }
    void expectCap() {
        EXPECT_EQ(span(), heatmap::kMaxChartColumns * env.tf);
        const auto camera = controller.camera().restCameraNow(false);
        ASSERT_TRUE(camera.valid);
        EXPECT_NEAR(camera.drawnStartMs, double(view.getVisibleTimeStart()), .01);
        EXPECT_NEAR(camera.drawnEndMs - camera.drawnStartMs, double(span()), .01);
        EXPECT_LE(chart_raster::toMapping(camera).gridWidth, heatmap::kMaxChartSurfaceBars);
    }
};
