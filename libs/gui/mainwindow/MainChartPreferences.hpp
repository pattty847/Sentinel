#pragma once
// Main-chart preferences are restored before connecting the data source. Only
// explicit selections are saved; server defaults and camera positions are not.
// Restore primary mode before its independent switches: the saved switches win
// even when the selected primary layer was turned off before closing.
#include "ChartModeController.h"
#include "models/ChartInstrument.hpp"
#include "chart/core/ChartViewController.hpp"
#include "chart/shell/LayerVisibility.hpp"
#include "chart/shell/ChartLookSettings.hpp"
#include "render/heatmap/HeatmapSettingsStore.hpp"

namespace mainchart {
inline bool selectTimeframe(heatmap::HeatmapSettingsStore &store, chart::ChartViewController &view, int ms) {
    if (instrument::liveSeries(view.session().symbol) || !store.saveTimeframe("main", ms)) return false;
    view.session().timeframeRemembered = true;
    view.setTimeframe(ms);
    return true;
}

inline void restoreTimeframe(heatmap::HeatmapSettingsStore &store, chart::ChartViewController &view,
                             chart::ChartLookSettings &look) {
    look.forgetUnavailableTimeframe = [&store] { store.removeTimeframe("main"); };
    if (const auto ms = store.loadTimeframe("main")) {
        view.session().timeframeRemembered = true;
        view.setTimeframe(*ms);
    }
}

inline heatmap::HeatmapSettingsStore::PrimaryLayers primaryLayers(
    const ChartModeController &mode, const chart::LayerVisibility &layers) {
    return {mode.primaryField(), layers.heatmapRequested(), layers.footprintRequested()};
}

inline void bindPrimaryLayers(heatmap::HeatmapSettingsStore &store, ChartModeController &mode,
                              chart::LayerVisibility &layers, QObject *lifetime) {
    const auto saved = store.loadPrimaryLayers("main", primaryLayers(mode, layers));
    mode.setPrimaryField(saved.primaryField);
    layers.setPrimaryField(mode.primaryField());
    layers.setHeatmapEnabled(saved.heatmap);
    layers.setFootprintEnabled(saved.footprint);
    // Both objects live on the GUI thread. Apply a mode change before any later
    // switch change, with no queued mode update left to undo the user's choice.
    QObject::connect(&mode, &ChartModeController::primaryFieldChanged, lifetime,
        [&layers](int field) { layers.setPrimaryField(field); });
    QObject::connect(&layers, &chart::LayerVisibility::layerVisibilityChanged, lifetime,
        [&store, &mode, &layers, previous = primaryLayers(mode, layers)]() mutable {
            const auto current = primaryLayers(mode, layers);
            if (previous == current) return;
            previous = current;
            store.savePrimaryLayers("main", current);
        });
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
        [&store, &layers, previous = layers.profilesRequested()]() mutable {
            const bool enabled = layers.profilesRequested();
            if (previous == enabled) return;
            previous = enabled;
            store.saveLayer("main", Layer::Profiles, enabled);
        });
}
} // namespace mainchart
