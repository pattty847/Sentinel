#include "chart/shell/HeatmapChartPort.hpp"

#include "render/heatmap/HeatmapGpuLayer.hpp"
#include <algorithm>

namespace chart {

double HeatmapChartPort::drawnTick() const { return layer_ ? layer_->tickPrice() : 0.0; }
double HeatmapChartPort::priceScale() const { return layer_ ? layer_->priceScale() : 0.0; }
bool HeatmapChartPort::priceScaleCurrent() const { return layer_ && layer_->priceScaleCurrent(); }
SpanLimits HeatmapChartPort::limits() const {
    if (!layer_) return {};
    return {layer_->minTimeSpanMs(), 0, layer_->finestOfferedTick(), layer_->maxTimeSpanMs(), nativeTick()};
}
double finestNativeTick(const heatmap::SpanSet& snapshot) {
    int64_t finest = 0;
    for (const auto& column : snapshot.resolution.columns)
        for (const auto& source : column.sources)
            if (!source.nativeTicks.empty()) // ascending
                finest = finest ? std::min(finest, source.nativeTicks.front()) : source.nativeTicks.front();
    const double held = heatmap::fromUnits(finest, snapshot.resolution.priceScale), now = snapshot.finestAvailableTick;
    return held > 0 && now > 0 ? std::min(held, now) : std::max(held, now);
}
double HeatmapChartPort::nativeTick() const {
    const auto snapshot = layer_->snapshot();
    if (!snapshot || !layer_->priceScaleCurrent()) return 0;
    if (snapshot.get() != nativeOf_ || snapshot->version != nativeVersion_) {
        nativeOf_ = snapshot.get();
        nativeVersion_ = snapshot->version;
        nativeTick_ = finestNativeTick(*snapshot);
    }
    return nativeTick_;
}
int64_t HeatmapChartPort::liveAnchorMs() const { return layer_ ? layer_->liveAnchorMs() : 0; }
int64_t HeatmapChartPort::liveOpenEndMs() const { return layer_ ? layer_->liveOpenEndMs() : 0; }
int64_t HeatmapChartPort::openBookEndMs() const { return layer_ ? layer_->openBookEndMs() : 0; }
int64_t HeatmapChartPort::oldestAvailableMs() const { return layer_ ? layer_->oldestAvailableMs() : 0; }
double HeatmapChartPort::recentMidPrice() const { return layer_ ? layer_->recentMidPrice() : 0.0; }

int64_t HeatmapChartPort::predictTickUnits(const heatmap::gpu::ViewWindow& view) const {
    return layer_ ? layer_->predictTickUnits(view) : 0;
}
void HeatmapChartPort::setView(const heatmap::gpu::ViewWindow& drawn, bool priceKnown) {
    if (layer_) layer_->setView(drawn, priceKnown);
}
void HeatmapChartPort::setReferencePrice(double price) {
    if (layer_) layer_->setReferencePrice(price);
}

void HeatmapChartPort::chooseTickForView(const heatmap::gpu::ViewWindow& view) {
    if (layer_) layer_->chooseTickForView(view);
}
double HeatmapChartPort::tickPrice() const { return layer_ ? layer_->tickPrice() : 0.0; }
void HeatmapChartPort::noteRaster(int rowPx, int colPx, double rowPxContinuous) {
    if (layer_) layer_->noteRaster(rowPx, colPx, rowPxContinuous);
}

} // namespace chart
