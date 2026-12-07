// Mapping provider contract for render-frame time/price transforms.
#pragma once

#include "ChartRaster.hpp"
#include "TimeAxisMapping.hpp"
#include <QPointF>
#include <QRectF>
#include <QtPlugin>
#include <cstdint>
#include <memory>
struct PaneRenderSource;

struct MappingFrameContext {
    QRectF surfaceBounds;
    double surfaceDpr = 1.0;
    qint64 presentationTimeMs = 0;
    qint64 activeTimeframeMs = 0;
    qint64 nowEventTimeMs = 0;
    qint64 currentBoundaryStartMs = 0;
    qint64 nextBoundaryStartMs = 0;
    qint64 boundarySequence = 0;
    bool hasEventTime = false;

    bool viewportValid = false;
    qint64 viewportTimeStart = 0;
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
    virtual QObject* footprintNotifications() { return nullptr; }
    virtual QObject* viewNotifications() = 0;
    virtual MappingFrameContext currentFrameContext() const = 0;
    virtual TimeAxisMapping currentTimeAxisMapping() const = 0;
};

#define SENTINEL_ITIMEAXISMAPPINGPROVIDER_IID "io.sentinel.ITimeAxisMappingProvider/1.0"
Q_DECLARE_INTERFACE(ITimeAxisMappingProvider, SENTINEL_ITIMEAXISMAPPINGPROVIDER_IID)
