// Mapping provider contract for render-frame time/price transforms.
#pragma once

#include "ChartRaster.hpp"
#include "TimeAxisMapping.hpp"
#include "../models/ChartInstrument.hpp"
#include <QPointF>
#include <QRectF>
#include <QtPlugin>
#include <cstdint>
#include <memory>
struct PaneRenderSource;

struct MappingFrameContext {
    QRectF surfaceBounds;
    double surfaceDpr = 1.0;
    qint64 activeTimeframeMs = 0;
    instrument::PositionAxis axis = instrument::PositionAxis::Time; // of the chart this frame drew

    bool viewportValid = false;
    qint64 viewportTimeStart = 0; // epoch ms on every axis
    qint64 viewportTimeEnd = 0;
    double viewportMinPrice = 0.0;
    double viewportMaxPrice = 0.0;
    QPointF viewportPanVisualOffset;
    bool viewportDragging = false;
    bool viewportAutoScrollEnabled = false;

    TimeAxisMapping mapping;
    // The frame's raster camera (whole-pixel mapping): the drawn window, P and C.
    chart_raster::RasterCamera raster;
};

namespace chart { struct FootprintPresentation; }
class ITimeAxisMappingProvider {
public:
    virtual ~ITimeAxisMappingProvider() = default;
    virtual chart::FootprintPresentation* footprintPresentation() { return nullptr; }
    virtual std::shared_ptr<PaneRenderSource> paneRenderSource() const { return {}; }
    // GUI thread: the pointer over a pane that shares this chart's time axis (ChartInputRouter::paneCursor).
    virtual void setPaneCursor(const void* /*pane*/, double /*x*/, bool /*inside*/) {}
    virtual QObject* footprintNotifications() { return nullptr; }
    virtual QObject* viewNotifications() = 0;
    virtual MappingFrameContext currentFrameContext() const = 0;
    virtual TimeAxisMapping currentTimeAxisMapping() const = 0;
};

#define SENTINEL_ITIMEAXISMAPPINGPROVIDER_IID "io.sentinel.ITimeAxisMappingProvider/1.0"
Q_DECLARE_INTERFACE(ITimeAxisMappingProvider, SENTINEL_ITIMEAXISMAPPINGPROVIDER_IID)
