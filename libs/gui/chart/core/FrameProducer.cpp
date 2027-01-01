#include "chart/core/FrameProducer.hpp"
#include <tuple>

namespace chart {

void FrameProducer::publishFrameContext(const FrameContext& frame, PublishedFrame& destination) {
    MappingFrameContext published;
    published.surfaceBounds = frame.surfaceBounds;
    published.surfaceDpr = frame.surfaceDpr;
    published.activeTimeframeMs = frame.time.activeTimeframeMs;
    published.axis = frame.time.axis;
    published.viewportValid = frame.viewport.valid;
    std::tie(published.viewportTimeStart, published.viewportTimeEnd) =
        realWindow(frame.raster.weekdays, frame.viewport.timeStart, frame.viewport.timeEnd);
    published.viewportMinPrice = frame.viewport.price.min;
    published.viewportMaxPrice = frame.viewport.price.max;
    published.viewportPanVisualOffset = frame.viewport.panVisualOffset;
    published.viewportDragging = frame.viewport.dragging;
    published.viewportAutoScrollEnabled = frame.viewport.autoScrollEnabled;
    published.mapping = frame.mapping;
    published.raster = frame.raster;
    destination.publish(published);
}

// Publish one raster camera before item synchronization; consumers must not add pan again.
// Commit proposed ticks on the GUI thread only while their policy generation matches.
void FrameProducer::computeGpuFrameMapping(const FrameInputs& inputs, ITickAuthority& ticks, PublishedFrame& published) {
    auto& frame = frame_.context;
    const double tick = ticks.tickPrice();
    auto in = inputs.camera.raster;
    in.tick = tick;
    const chart_raster::RasterStep previous = published.step();
    // The rest camera and the drawn glide/gesture camera. Either may use continuous
    // coordinates (free); coverage applies to fractional rests as well as transitions.
    const chart::Cameras cameras = chart::camerasFor({in, previous, inputs.camera.glide});
    frame_.rest = cameras.rest;
    frame.raster = cameras.drawn;
    frame.mapping = chart_raster::toMapping(frame.raster);
    frame_.coverageGamma = cameras.drawn.valid && cameras.drawn.free ? kCoverageGamma : 0.0f;
    frame_.binView = cameras.binView;
    const auto& cam = cameras.rest;
    if (!cam.valid) return;
    if (cam.step() != previous) published.setStep(cam.step());
    const double priceSpan = in.maxPrice - in.minPrice;
    ticks.noteRaster(cam.rowPx, cam.colPx, priceSpan > 0 ? double(cam.heightDev) * cam.tick / priceSpan : 0.0);
    // Announce rest rungs and the whole/continuous representation, not motion or
    // per-frame fractional scale changes (those travel with the viewport mapping).
    // Cached bars need rebinning even if the tick or timeframe changed at identical pixel rungs.
    const RasterSurface surface{{cam.rowPx, cam.colPx, cam.free}, cam.dpr, cam.tick, cam.tfMs,
                                cam.widthDev, cam.heightDev, cam.tickSupplied};
    if (surface != announced_) {
        announced_ = surface;
        frame_.rasterChanged = true;
    }
}

// Read captured inputs; keep step-read, conditional step-write and publish locks separate.
// Shell notices remain raster then viewport; FrameAck stamps at sync, submits at
// preparation and completes after rendering. The frame's viewportVersion comes with
// its captured viewport (the camera it draws), never from the Agent API control.
const ChartFrame& FrameProducer::produce(const FrameInputs& inputs, ITickAuthority& ticks, PublishedFrame& published) {
    frame_ = {};
    frame_.linePrice = inputs.linePrice;
    auto& frame = frame_.context;
    frame = inputs.context;
    // Choose the tick for the continuous view (committed + an active drag at the
    // continuous scale): Auto decides on the continuous camera.
    const auto& vp = frame.viewport;
    const double timeSpan = double(vp.timeEnd - vp.timeStart), priceSpan = vp.price.max - vp.price.min;
    const QRectF& bounds = frame.surfaceBounds;
    const bool viewValid = vp.valid && inputs.timeframeMs > 0 && timeSpan > 0 && priceSpan > 0 && !bounds.isEmpty();
    frame_.drawHeatmap = frame.overlays.heatmap && viewValid;
    // Every valid view chooses the tick, whatever layers are on: every layer and the
    // axes map through the raster camera at it, and the zoom ladder aims at the tick the
    // chooser predicts. A tick that only some layers keep current stays at the last
    // chooser's zoom: its rows then shrink below a pixel at a zoom out, and a later
    // layer toggle re-ticks the chart.
    if (viewValid) {
        const QPointF drag = vp.dragging ? vp.panVisualOffset : QPointF();
        const double dt = -drag.x() * timeSpan / bounds.width(), dp = drag.y() * priceSpan / bounds.height();
        ticks.chooseTickForView({double(vp.timeStart) + dt, double(vp.timeEnd) + dt, vp.price.min + dp,
                                       vp.price.max + dp});
    }
    // Publish the raster camera and frame mapping at that tick, so rows follow
    // the drawn tick in heatmapTickSize and PriceAxisModel.
    computeGpuFrameMapping(inputs, ticks, published);
    publishFrameContext(frame, published);
    frame_.ready = true;
    return frame_;
}

} // namespace chart
