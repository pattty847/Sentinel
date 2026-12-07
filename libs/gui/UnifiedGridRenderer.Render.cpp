// UnifiedGridRenderer render-thread frame preparation and drawing.
#include "UnifiedGridRenderer.h"

#include "SentinelLogging.hpp"
#include "chart/shell/HeatmapChartPort.hpp"
#include "render/heatmap/HeatmapGpuLayer.hpp"

#include <QQuickWindow>

// Prepare and publish the frame on the render thread with the GUI blocked,
// before any item syncs (beforeSynchronizing): every
// overlay item that reads currentFrameContext() in its own updatePaintNode (candles,
// algo, paper trading) maps through the camera the heatmap draws in this frame, in
// whatever order Qt syncs the items. Qt notifications stay outside the producer.
void UnifiedGridRenderer::prepareSyncFrame() {
    m_frames.producer.frame().ready = false;
    if (width() <= 0 || height() <= 0 || !m_layers.heatmap.gpu) return;
    const bool profile = FrameProfiler::enabled();
    if (profile) m_frameProfiler.beginFrame();
    const auto inputs = m_view->frameInputs(
        boundingRect(), window() ? window()->effectiveDevicePixelRatio() : 1.0,
        m_clock.frame, m_timeAuthority, {m_visibility.heatmapEnabled(), m_visibility.footprintEnabled(), m_visibility.tpoEnabled(), m_visibility.volumeProfileEnabled(), double(m_visibility.ladderWidthPx())});
    if (profile) m_frameProfiler.mark(FrameProfiler::Context);
    const auto& frame = m_frames.producer.produce(inputs, *m_heatmapPort, m_frames.published);
    if (frame.rasterChanged) {
        const auto& cam = frame.rest;
        const auto& in = inputs.camera.raster;
        const double priceSpan = in.maxPrice - in.minPrice;
        sLog_Probe("raster.step", "rowPx=" << cam.rowPx << " colPx=" << cam.colPx << " dpr=" << cam.dpr
                   << " dev=" << cam.widthDev << "x" << cam.heightDev << " tick=" << cam.tick
                   << " rRow=" << (priceSpan > 0 ? double(cam.heightDev) * cam.tick / priceSpan : 0.0)
                   << " rCol=" << double(cam.widthDev) * cam.tfMs / double(in.timeEnd - in.timeStart));
        // The axis models and sibling overlays follow the newly drawn surface.
        QMetaObject::invokeMethod(this, [this] {
            emit rasterChanged();
            emit view()->viewportChanged();
        }, Qt::QueuedConnection);
    }
    if (profile) m_frameProfiler.mark(FrameProfiler::Mapping);
}

QSGNode* UnifiedGridRenderer::updateGpuPaintNode(QSGNode* oldNode, FrameContext& frame, bool profile) {
    auto* root = m_layers.registry.createRoot(oldNode);
    const auto& sync = m_frames.producer.frame();
    m_layers.registry.sync(sync);
    m_layers.registry.updateNodes(sync, {window(), root, m_layers.text.renderer, m_layers.text.atlas,
                                         m_layers.text.atlasBuilt, profile ? &m_frameProfiler : nullptr});
    m_bubbles.publish(frame.mapping, m_layers.footprintCells.drawingNumbers());
    m_layers.panes->mapping = m_frames.published.current();
    m_frames.ack.submitted(frame);
    if (profile) {
        const QString report = m_frameProfiler.endFrame();
        if (!report.isEmpty()) sLog_Render(report);
    }
    return root;
}

QSGNode* UnifiedGridRenderer::updatePaintNode(QSGNode* oldNode, UpdatePaintNodeData* data) {
    Q_UNUSED(data)
    m_bubbles.disableFrame(); // Also covers invalid surfaces.
    if (width() <= 0 || height() <= 0 || !m_layers.heatmap.gpu) {
        m_frames.producer.frame().ready = false;
        return oldNode;
    }
    // This sync's frame from beforeSynchronizing; built here when the window did not
    // announce the sync (an item just added to a window).
    if (!m_frames.producer.frame().ready) prepareSyncFrame();
    m_frames.producer.frame().ready = false;
    FrameContext& frame = m_frames.producer.frame().context;
    m_frames.ack.stamp(frame);
    return updateGpuPaintNode(oldNode, frame, FrameProfiler::enabled()); // the one root path
}
