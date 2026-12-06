#pragma once

#include "datasources/CandleSeriesBuffer.hpp"
#include "heatmap/HeatmapResolution.hpp"
#include "render/heatmap/ViewWindow.hpp"

#include <cstdint>
#include <optional>
#include <vector>

namespace chart {

struct SurfaceFacts {
    double widthLogical = 0;
    double heightLogical = 0;
    double dpr = 1;
};

// The data's facts behind the zoom limits: time spans, and the finest offered preset in
// price (0 = unknown). The price limits are PriceCameraLimits'.
struct SpanLimits {
    double minTimeMs = 0;
    double maxTimeMs = 0;
    double finestTick = 0;
};

class IChartEnvironment {
public:
    virtual ~IChartEnvironment() = default;
    virtual bool attached() const = 0;
    virtual SurfaceFacts surface() const = 0;
    virtual bool visible() const { return true; }
    virtual double drawnTick() const = 0;
    virtual double priceScale() const = 0;
    virtual bool manualTick() const = 0;
    virtual bool hasCurrentResolution() const = 0;
    virtual bool priceScaleCurrent() const = 0;
    virtual SpanLimits limits() const = 0;
    virtual int64_t liveAnchorMs() const = 0;
    virtual int64_t liveOpenEndMs() const = 0;
    virtual int64_t oldestAvailableMs() const = 0;
    virtual double recentMidPrice() const = 0;
    virtual std::optional<heatmap::gpu::ViewWindow> restView() const = 0;
    // What a price fit contains: the candles' extent when candles or the footprint are
    // shown; else (the heatmap alone) rows readable as heatmap text.
    virtual bool fitsCandles() const { return true; }
    // The Manual tick (0 in Auto) and the heatmap text's row height (logical px; 0 none).
    virtual double manualTickPrice() const { return 0; }
    virtual double textRowLogicalPx() const { return 0; }
};

class ITickAuthority {
public:
    virtual ~ITickAuthority() = default;
    virtual void chooseTickForView(const heatmap::gpu::ViewWindow& view) = 0;
    virtual double tickPrice() const = 0;
    virtual void noteRaster(int rowPx, int colPx, double rowPxContinuous) = 0;
};

class ITickOracle {
public:
    virtual ~ITickOracle() = default;
    virtual int64_t predictTickUnits(const heatmap::gpu::ViewWindow&) const = 0;
    virtual bool buildsTick(int64_t units, const heatmap::gpu::ViewWindow&) const = 0;
    virtual int64_t autoTickState() const = 0;
    virtual heatmap::AutoTickParams autoTickParams() const = 0;
    virtual bool setAutoPriceTick(std::optional<int64_t> units) = 0;
};

class IHeatmapViewSink {
public:
    virtual ~IHeatmapViewSink() = default;
    virtual void setView(const heatmap::gpu::ViewWindow& drawn, bool priceKnown) = 0;
};

using CandleBar = CandleSeriesBuffer::CandleBar;

class ICandleSource {
public:
    virtual ~ICandleSource() = default;
    virtual bool available() const { return true; }
    virtual void visibleBars(const QString& symbol, int64_t tfMs, int64_t start, int64_t end,
                             std::vector<CandleBar>& out) const = 0;
    virtual int64_t oldestTimeMs(const QString& symbol, int64_t tfMs) const = 0;
};

} // namespace chart
