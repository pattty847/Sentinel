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
// price (0 = unknown), which PriceCameraLimits reads.
struct SpanLimits {
    double minTimeMs = 0;
    double maxTimeMs = 0;
    double finestTick = 0;
    double densityTimeMs = 0; // legacy raster/zoom limit; never clamps the stored camera
    double finestNativeTick = 0; // the finest recorded row the heatmap may bin, in price (0: none)
};

class IChartEnvironment {
public:
    virtual ~IChartEnvironment() = default;
    virtual bool attached() const = 0;
    virtual SurfaceFacts surface() const = 0;
    virtual bool visible() const { return true; }
    virtual double drawnTick() const = 0;
    virtual double priceScale() const = 0;
    virtual bool priceScaleCurrent() const = 0;
    virtual SpanLimits limits() const = 0;
    virtual int64_t liveAnchorMs() const = 0;
    virtual int64_t liveOpenEndMs() const = 0;
    // Below 1m: the end of the open bucket the live book is drawn in (0: no book, or 1m and up).
    virtual int64_t openBookEndMs() const { return 0; }
    virtual int64_t oldestAvailableMs() const = 0;
    virtual double recentMidPrice() const = 0;
    virtual std::optional<heatmap::gpu::ViewWindow> restView() const = 0;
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
};

class IHeatmapViewSink {
public:
    virtual ~IHeatmapViewSink() = default;
    virtual void setView(const heatmap::gpu::ViewWindow& drawn, bool priceKnown) = 0;
    // The chart's reference price (PriceCameraLimits referencePrice; 0 = unknown): the
    // heatmap latches its reference tick per symbol from the first positive one.
    virtual void setReferencePrice(double) {}
};

using CandleBar = CandleSeriesBuffer::CandleBar;

class ICandleSource {
public:
    virtual ~ICandleSource() = default;
    virtual bool available() const { return true; }
    virtual void visibleBars(const QString& symbol, int64_t tfMs, int64_t start, int64_t end,
                             std::vector<CandleBar>& out) const = 0;
    virtual int64_t oldestTimeMs(const QString& symbol, int64_t tfMs) const = 0;
    // The series' newest bar (the one drawn as forming); false when the series is empty.
    virtual bool newestBar(const QString&, int64_t, CandleBar&) const { return false; }
    // A live BTC series' newest trustworthy close (CandleSeriesBuffer::liveClose).
    virtual std::optional<double> liveClose(const QString&, int64_t) const { return std::nullopt; }
    virtual CandleSeriesBuffer::TickIssue tickIssue(int64_t, int64_t) const {
        return CandleSeriesBuffer::TickIssue::Unknown;
    }
    virtual std::optional<uint64_t> nearestObservedId(int64_t, CandleSeriesBuffer::IdRange) const {
        return std::nullopt;
    }
    virtual const CandleSeriesBuffer::TickWindow* tickWindow(int64_t) const { return nullptr; }
    // The live 1 BTC series: groups, slots and gaps of one revision. Null on every other chart.
    virtual const LiveVolumeMap* volumeMap() const { return nullptr; }
    // A finite page (including empty pages) proves a quiet interval. A live
    // run is open-ended and cannot, by itself, prove the future was quiet.
    enum class Coverage { Unknown, History, Live };
    virtual Coverage coverageAt(const QString&, int64_t, int64_t) const { return Coverage::Unknown; }
    // The live stream of this series is open (not ended by a disconnect or another selection).
    virtual bool live(const QString&, int64_t) const { return false; }
};

} // namespace chart
