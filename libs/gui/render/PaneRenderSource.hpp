#pragma once
#include "chart/feeds/CvdState.hpp"
#include "chart/feeds/RsiState.hpp"
#include "chart/feeds/StockSessionState.hpp"
#include "chart/feeds/VolumeState.hpp"
#include "chart/core/ChartFrame.hpp"
#include "chart/core/Crosshair.hpp"
#include "ChartTextAtlas.hpp"
#include "TimeAxisText.hpp"

// Retained by each pane root across provider/window replacement. No QObject is
// reachable from here. The shell publishes only when it submits its nodes; panes consume after
// all item syncs, while the GUI is still blocked (the bubbles item's protocol).
struct PaneRenderSource {
    MappingFrameContext mapping;
    std::shared_ptr<chart::CvdState> cvd = std::make_shared<chart::CvdState>();
    std::shared_ptr<chart::VolumeState> volume = std::make_shared<chart::VolumeState>();
    std::shared_ptr<chart::RsiState> rsi = std::make_shared<chart::RsiState>();
    std::shared_ptr<chart::StockSessionState> sessions = std::make_shared<chart::StockSessionState>();
    ChartTextAtlas atlas;
    std::shared_ptr<TimeAxisText> timeText = std::make_shared<TimeAxisText>();
    chart::crosshair::TimeReadout crosshairTime; // the time-axis pane's crosshair badge
};

// Keep the published horizontal camera byte-for-byte, including fractional glide
// columns and pan translation. Only the pane's own vertical extent is replaced.
inline chart::ChartFrame paneFrame(const MappingFrameContext& published, const QRectF& bounds, double gutter = 0) {
    chart::ChartFrame out;
    auto& f = out.context;
    f.itemBounds = bounds;
    f.surfaceBounds = bounds;
    f.surfaceDpr = published.surfaceDpr;
    f.rightGutterPx = gutter;
    f.time.activeTimeframeMs = published.activeTimeframeMs;
    f.viewport.valid = published.viewportValid;
    f.viewport.timeStart = published.viewportTimeStart;
    f.viewport.timeEnd = published.viewportTimeEnd;
    f.raster = published.raster;
    f.raster.heightDev = chart_raster::devicePixels(bounds.height(), published.surfaceDpr);
    f.mapping = published.mapping;
    f.mapping.drawRect = bounds;
    out.ready = f.raster.valid;
    return out;
}
