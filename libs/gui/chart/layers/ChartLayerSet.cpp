#include "chart/layers/ChartLayers.hpp"
namespace chart {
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
