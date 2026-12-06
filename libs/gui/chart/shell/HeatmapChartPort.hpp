#pragma once

#include "chart/core/ChartPorts.hpp"
#include "chart/shell/LayerVisibility.hpp"

class UnifiedGridRenderer;

namespace heatmap::gpu {
class HeatmapGpuLayer;
}

namespace chart {

class HeatmapChartPort final : public IChartEnvironment, public ITickOracle, public IHeatmapViewSink, public ITickAuthority {
public:
    HeatmapChartPort(UnifiedGridRenderer& item, heatmap::gpu::HeatmapGpuLayer& layer, const LayerVisibility& layers)
        : item_(item), layer_(&layer), layers_(layers) {}

    void detach() { layer_ = nullptr; }
    bool attached() const override { return layer_ != nullptr; }

    SurfaceFacts surface() const override;
    bool visible() const override;
    double drawnTick() const override;
    double priceScale() const override;
    bool manualTick() const override;
    bool hasCurrentResolution() const override;
    bool priceScaleCurrent() const override;
    SpanLimits limits() const override;
    int64_t liveAnchorMs() const override;
    int64_t liveOpenEndMs() const override;
    int64_t oldestAvailableMs() const override;
    double recentMidPrice() const override;
    std::optional<heatmap::gpu::ViewWindow> restView() const override;
    bool fitsCandles() const override { return layers_.candlesShown() || layers_.footprintEnabled(); }
    double manualTickPrice() const override;
    double textRowLogicalPx() const override;

    int64_t predictTickUnits(const heatmap::gpu::ViewWindow& view) const override;
    bool buildsTick(int64_t units, const heatmap::gpu::ViewWindow& view) const override;
    int64_t autoTickState() const override;
    heatmap::AutoTickParams autoTickParams() const override;
    bool setAutoPriceTick(std::optional<int64_t> units) override;

    void chooseTickForView(const heatmap::gpu::ViewWindow& view) override;
    double tickPrice() const override;
    void noteRaster(int rowPx, int colPx, double rowPxContinuous) override;

    void setView(const heatmap::gpu::ViewWindow& drawn, bool priceKnown) override;

private:
    UnifiedGridRenderer& item_;
    heatmap::gpu::HeatmapGpuLayer* layer_;
    const LayerVisibility& layers_;
};

} // namespace chart
