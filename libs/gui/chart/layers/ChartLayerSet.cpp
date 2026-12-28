#include "chart/layers/ChartLayers.hpp"
#include "chart/shell/ChartLookSettings.hpp"
#include "render/heatmap/HeatmapGpuLayer.hpp"
#include <QQuickItem>

namespace chart {
void ChartLayers::setHeatmapSettings(const heatmap::HeatmapChartSettings& settings, bool explicitManualTick,
                                     const ChartLookSettings& look) {
    heatmap.gpu->setSettings(settings, explicitManualTick);
    text.setLabelCandles(settings.showLabels, look);
}

void ChartLayers::bindFlowFeeds(ChartViewController& view, const PublishedFrame& frames, LayerVisibility& visibility,
                                ChartLookSettings& look, CandleBufferSource& candles, QQuickItem& item) {
    const auto syncCandles = [this, &look, &item] {
        if (heatmap.gpu)
            text.setLabelCandles(heatmap.gpu->settings().showLabels, look);
        item.update();
    };
    QObject::connect(&look, &chart::ChartLookSettings::candleStyleChanged, &item, syncCandles);
    QObject::connect(&look, &chart::ChartLookSettings::candleAppearanceChanged, &item, syncCandles);
    syncCandles();
    heatmap.bindView(view);
    profileFeed.bind(view);
    profiles.bind(profileFeed, visibility);
    flowFeed.bind(view, frames, visibility, footprintCells.presentation());
    cvdFeed.bind(view, frames, visibility, look.profiles);
    text.bindCandles(view, candles, visibility);
    rsiFeed.bind(view, visibility, candles);
}

void registerChartLayers(LayerRegistry& registry, ChartLayers& owned) {
    registry.add(owned.heatmap, FrameProfiler::Uploads);
    registry.add(owned.footprintCells, FrameProfiler::Overlays);
    registry.add(owned.profiles, FrameProfiler::Overlays, LayerPlane::Profiles);
    registry.add(owned.drawings, FrameProfiler::Overlays, LayerPlane::Foreground);
    registry.add(owned.priceLine, FrameProfiler::Overlays, LayerPlane::Foreground);
    registry.add(owned.ladder, FrameProfiler::Overlays, LayerPlane::Foreground);
    registry.add(owned.text, FrameProfiler::TextEnd, LayerPlane::Foreground);
    registry.add(owned.crosshair, FrameProfiler::Overlays, LayerPlane::Foreground);
}
} // namespace chart
