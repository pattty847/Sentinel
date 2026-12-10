#pragma once

#include "FrameContext.hpp"
#include <functional>

class GridViewState;

namespace FrameContextBuilder {

/// The committed viewport, the active drag and the raster anchor (invalid without
/// a time window). The frame and the GUI-thread raster camera read the same fields.
FrameViewportSnapshot viewportSnapshot(const GridViewState* viewState);

/// Assemble an immutable FrameContext from the current state of all data sources.
/// Samples the profile live-mark wall clock once (epoch ms). An empty callback uses
/// QDateTime::currentMSecsSinceEpoch(), including before any market data arrives.
FrameContext build(const QRectF& boundingRect,
                   double dpr,
                   int64_t activeTimeframeMs,
                   const std::function<int64_t()>& clock,
                   const GridViewState* viewState,
                   FrameContext::OverlayActivationSet overlays);

} // namespace FrameContextBuilder
