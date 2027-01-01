#pragma once

#include <QPointF>
#include <QRectF>
#include <cstdint>

#include "ChartRaster.hpp"
#include "chart/core/PaneCamera.hpp"
#include "TimeAxisMapping.hpp"
#include "../models/ChartInstrument.hpp"

/// Per-frame viewport snapshot captured from GridViewState.
struct FrameViewportSnapshot {
    bool valid = false;
    qint64 timeStart = 0; // the stored view's camera ms (GridViewState)
    qint64 timeEnd = 0;
    chart::PaneCameraSnapshot price; // the price range and the camera revision
    QPointF panVisualOffset;
    bool dragging = false;
    bool autoScrollEnabled = false;
    // GridViewState::rasterAnchor (the raster camera's fixed point).
    double anchorFracX = 0.5;
    double anchorFracY = 0.5;
};

/// Immutable per-frame snapshot assembled at the start of updatePaintNode.
struct FrameContext {
    uint64_t controlRevision = 0;
    uint64_t selectionEpoch = 0;
    uint64_t viewportVersion = 0; // viewport.price.revision: the camera this frame draws
    uint64_t frameId = 0;
    struct OverlayActivationSet {
        bool heatmap = false;
        bool footprint = false;
        double ladderPx = 0.0; // the book ladder zone's width at the pane's right edge (0: off)
    };
    struct {
        int64_t activeTimeframeMs = 0;
        instrument::PositionAxis axis = instrument::PositionAxis::Time; // what the positions count
    } time;
    QRectF itemBounds; // unsnapped item extent for axis text
    double rightGutterPx = 0.0; // logical px reserved right of the item before the axis (indicator panes)
    QRectF surfaceBounds;
    double surfaceDpr = 1.0;
    qint64 presentationTimeMs = 0; // epoch ms from the frame's wall clock
    FrameViewportSnapshot viewport;
    OverlayActivationSet overlays;
    TimeAxisMapping mapping;
    chart_raster::RasterCamera raster; // what this frame draws (mapping is toMapping(raster))
};
