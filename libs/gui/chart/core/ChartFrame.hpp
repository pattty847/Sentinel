#pragma once

#include "chart/core/ChartCamera.hpp"

namespace chart {

// Fixed-size values captured during sync while the GUI thread is blocked.
struct FrameInputs {
    FrameContext context;
    CameraInputs camera;
    int64_t timeframeMs = 0;
    double linePrice = 0; // ChartSession::linePrice(); 0 until the stream's first candle or trade
};

// Render-owned frame; consumers retain values, never references across syncs.
struct ChartFrame {
    FrameContext context;
    chart_raster::RasterCamera rest;
    bool drawHeatmap = false;
    float coverageGamma = 0.0f;
    std::optional<BinView> binView;
    bool rasterChanged = false;
    bool ready = false;
    double linePrice = 0; // FrameInputs::linePrice
};

} // namespace chart
