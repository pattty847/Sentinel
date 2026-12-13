#pragma once
// Main-chart preferences are restored before connecting the data source. Only
// explicit selections are saved; server defaults and camera positions are not.
// Heatmap/footprint and primary-mode restoration need a separate owner decision.
#include "ChartModeController.h"
#include "chart/core/ChartViewController.hpp"
#include "chart/shell/LayerVisibility.hpp"
#include "render/heatmap/HeatmapSettingsStore.hpp"

namespace mainchart {
inline bool selectTimeframe(heatmap::HeatmapSettingsStore &store, chart::ChartViewController &view, int ms) {
    if (!store.saveTimeframe("main", ms)) return false;
    view.session().timeframeRemembered = true;
    view.setTimeframe(ms);
    return true;
}

inline void restoreTimeframe(heatmap::HeatmapSettingsStore &store, chart::ChartViewController &view) {
    if (const auto ms = store.loadTimeframe("main")) {
        view.session().timeframeRemembered = true;
        view.setTimeframe(*ms);
    }
}

inline void bindSimpleLayers(heatmap::HeatmapSettingsStore &store, ChartModeController &mode,
                             chart::LayerVisibility &layers, QObject *lifetime) {
    using Layer = heatmap::HeatmapSettingsStore::SimpleLayer;
    if (const auto enabled = store.loadLayer("main", Layer::Candles)) mode.setCandlesEnabled(*enabled);
    if (const auto enabled = store.loadLayer("main", Layer::Profiles)) layers.setProfilesEnabled(*enabled);
    QObject::connect(&mode, &ChartModeController::candlesEnabledChanged, lifetime, [&store](bool enabled) {
        store.saveLayer("main", Layer::Candles, enabled);
    });
    QObject::connect(&layers, &chart::LayerVisibility::layerVisibilityChanged, lifetime,
        [&store, &layers, previous = layers.profilesEnabled()]() mutable {
            const bool enabled = layers.profilesEnabled();
            if (previous == enabled) return;
            previous = enabled;
            store.saveLayer("main", Layer::Profiles, enabled);
        });
}
} // namespace mainchart
