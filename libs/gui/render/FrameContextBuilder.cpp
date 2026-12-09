#include "FrameContextBuilder.hpp"

#include "ChartRaster.hpp"
#include "GridViewState.hpp"

#include <QDateTime>

namespace FrameContextBuilder {

FrameViewportSnapshot viewportSnapshot(const GridViewState* viewState) {
    FrameViewportSnapshot viewport;
    if (!viewState || !viewState->isTimeWindowValid()) return viewport;
    viewport.valid = true;
    viewport.timeStart = viewState->getVisibleTimeStart();
    viewport.timeEnd = viewState->getVisibleTimeEnd();
    viewport.price = {viewState->getMinPrice(), viewState->getMaxPrice(), viewState->getViewportVersion()};
    viewport.panVisualOffset = viewState->getPanVisualOffset();
    viewport.dragging = viewState->isDragging();
    viewport.autoScrollEnabled = viewState->isAutoScrollEnabled();
    viewport.anchorFracX = viewState->rasterAnchor().fracX;
    viewport.anchorFracY = viewState->rasterAnchor().fracY;
    return viewport;
}

FrameContext build(const QRectF& boundingRect,
                   double dpr,
                   int64_t activeTimeframeMs,
                   const std::function<int64_t()>& clock,
                   const GridViewState* viewState,
                   FrameContext::OverlayActivationSet overlays) {
    FrameContext frame;
    frame.itemBounds = boundingRect;
    frame.surfaceDpr = dpr;
    // The whole device pixels of the item (the raster camera's surface): every layer
    // that interpolates the view over surfaceBounds stays on the camera's slopes.
    const double surfaceDpr = frame.surfaceDpr > 0 ? frame.surfaceDpr : 1.0;
    frame.surfaceBounds = QRectF(boundingRect.topLeft(),
                                 QSizeF(chart_raster::devicePixels(boundingRect.width(), surfaceDpr) / surfaceDpr,
                                        chart_raster::devicePixels(boundingRect.height(), surfaceDpr) / surfaceDpr));
    frame.presentationTimeMs = clock ? clock() : QDateTime::currentMSecsSinceEpoch();
    frame.time.activeTimeframeMs = activeTimeframeMs;
    if (activeTimeframeMs > 0) {
        const int64_t now = frame.presentationTimeMs;
        // Integer division truncates toward zero; boundaries floor, also before epoch.
        frame.time.boundarySequence = now / activeTimeframeMs - (now % activeTimeframeMs < 0);
        frame.time.currentBoundaryStartMs = frame.time.boundarySequence * activeTimeframeMs;
    }
    frame.overlays = overlays;
    frame.viewport = viewportSnapshot(viewState);
    frame.viewportVersion = frame.viewport.price.revision;
    return frame;
}

} // namespace FrameContextBuilder
