#pragma once

namespace heatmap {
// The heatmap's density envelope, in logical px. Other layers can draw subpixel columns.
inline constexpr double kMinChartCellLogicalPx = 1;
// The camera's maximum timeframe intervals, independent of surface size and DPR.
inline constexpr int kMaxChartColumns = 8192;
// Every bar of such a view: those columns plus two partially visible edges. Flow
// retention and backfill, the footprint snapshot and the CVD series are sized from it.
inline constexpr int kMaxChartSurfaceBars = kMaxChartColumns + 2;
// A layer that cannot suspend outside its density envelope may still export a tighter
// limit. Remove that integration clamp only when both its requests and drawing can stop.
inline double cameraTimeSpanMs(double tfMs, double layerLimit = 0) {
    const double maximum = tfMs > 0 ? kMaxChartColumns * tfMs : 0;
    return layerLimit > 0 && (maximum <= 0 || layerLimit < maximum) ? layerLimit : maximum;
}
} // namespace heatmap
