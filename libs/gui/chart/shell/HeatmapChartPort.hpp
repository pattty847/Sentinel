#pragma once

#include "chart/core/ChartPorts.hpp"

class UnifiedGridRenderer;

namespace heatmap {
struct SpanSet;
namespace gpu { class HeatmapGpuLayer; }
}

namespace chart {

// The finest row of the symbol's grids a snapshot carries, in price: its columns' native ticks
// and the grids the recorder uses now (0: none known).
double finestNativeTick(const heatmap::SpanSet& snapshot);

class HeatmapChartPort final : public IChartEnvironment, public ITickOracle, public IHeatmapViewSink, public ITickAuthority {
public:
    HeatmapChartPort(UnifiedGridRenderer& item, heatmap::gpu::HeatmapGpuLayer& layer)
        : item_(item), layer_(&layer) {}

    void detach() { layer_ = nullptr; }
    bool attached() const override { return layer_ != nullptr; }

    SurfaceFacts surface() const override;
    bool visible() const override;
    double drawnTick() const override;
    double priceScale() const override;
    bool priceScaleCurrent() const override;
    SpanLimits limits() const override;
    int64_t liveAnchorMs() const override;
    int64_t liveOpenEndMs() const override;
    int64_t openBookEndMs() const override;
    int64_t oldestAvailableMs() const override;
    double recentMidPrice() const override;
    std::optional<heatmap::gpu::ViewWindow> restView() const override;

    int64_t predictTickUnits(const heatmap::gpu::ViewWindow& view) const override;

    void chooseTickForView(const heatmap::gpu::ViewWindow& view) override;
    double tickPrice() const override;
    void noteRaster(int rowPx, int colPx, double rowPxContinuous) override;

    void setView(const heatmap::gpu::ViewWindow& drawn, bool priceKnown) override;
    void setReferencePrice(double price) override;

private:
    UnifiedGridRenderer& item_;
    heatmap::gpu::HeatmapGpuLayer* layer_;
    double nativeTick() const;
    // finestNativeTick of the snapshot it was last read for: limits() is asked every frame.
    mutable const heatmap::SpanSet* nativeOf_ = nullptr;
    mutable uint64_t nativeVersion_ = 0;
    mutable double nativeTick_ = 0;
};

} // namespace chart
