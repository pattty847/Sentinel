#pragma once
#include "heatmap/HeatmapChartSettings.hpp"
#include "config/ConfigTypes.hpp"
#include <QJsonObject>
#include <QSettings>
#include <QStringList>
#include <optional>

class QThread;
namespace chart { struct FootprintStep; struct PaneValueRange; }

namespace heatmap {
// Shared by the settings schema, header and editor. Includes the saved Custom choice.
const QStringList &paletteNames();
// The settings/picker ids: Local and UTC first, then every available IANA id.
QStringList availableTimeZoneIds();
// Settings change on one thread only (the GUI thread that made the model and
// store); listeners rely on it. Q_ASSERT is compiled out of release builds, so
// this check always runs. False means refuse the change: it is logged as an
// error and the caller must return without touching anything.
bool onOwningThread(const QThread *owner, const char *what);
struct HeatmapBudgets;
HeatmapChartSettings chartDefaults(const ClientHeatmapConfig &config);
void clampSettings(HeatmapChartSettings &settings);
QJsonObject settingsJson(const HeatmapChartSettings &settings);
// Strict types and keys; finite numeric values are clamped to documented limits.
// A bad patch changes nothing. Error is empty on success.
QString applySettingsPatch(HeatmapChartSettings &settings, const QJsonObject &patch);
// Every key applySettingsPatch accepts, read from the same definition table:
// {key: {type, default, persists, description, min/max/outOfRange | values | format}}.
QJsonObject settingsSchema();
// Layouts restore appearance, while the current layer switches remain global.
void keepLayerVisibility(const HeatmapChartSettings &current, HeatmapChartSettings &restored);

// Every write below refuses (and logs) when called off the thread that made the store.
class HeatmapSettingsStore {
public:
    enum class RangeOrigin { Auto, User };
    struct SensitivityRange {
        double min = 0, max = 0;
        RangeOrigin origin = RangeOrigin::User;
        int64_t fittedAtMs = 0;
        double fittedAtPrice = 0;
    };
    HeatmapSettingsStore(); // QSettings("Sentinel", "SentinelTerminal")
    explicit HeatmapSettingsStore(QSettings &settings); // isolated store for tests
    HeatmapChartSettings load(const QString &chartId, const ClientHeatmapConfig &defaults) const;
    void save(const QString &chartId, HeatmapChartSettings value);
    struct HiddenPaneHeights { int cvd = 0, rsi = 0; };
    HiddenPaneHeights hiddenPaneHeights(const QString &chartId) const;
    enum class PaneAxis { Rsi, Volume };
    struct ScaleKey { QString chartId, symbol; qint64 intervalMs; PaneAxis axis; };
    chart::PaneValueRange loadPaneScale(const ScaleKey &key) const;
    void savePaneScale(const ScaleKey &key, chart::PaneValueRange range);
    std::optional<int> loadTimeframe(const QString &chartId) const;
    bool saveTimeframe(const QString &chartId, int64_t ms);
    void removeTimeframe(const QString &chartId);
    enum class SimpleLayer { Candles, Profiles };
    std::optional<bool> loadLayer(const QString &chartId, SimpleLayer layer) const;
    void saveLayer(const QString &chartId, SimpleLayer layer, bool enabled);
    struct PrimaryLayers {
        int primaryField = 0;
        bool heatmap = true, footprint = false;
        bool operator==(const PrimaryLayers &) const = default;
    };
    PrimaryLayers loadPrimaryLayers(const QString &chartId, PrimaryLayers fallback) const;
    void savePrimaryLayers(const QString &chartId, PrimaryLayers value);
    chart::FootprintStep loadFootprintRows(const QString &chartId, const QString &symbol, int64_t tfMs) const;
    bool saveFootprintRows(const QString &chartId, const QString &symbol, int64_t tfMs, chart::FootprintStep);
    void removeLegacySensitivity(const QString &chartId);
    // Patches persist only their own fields, never earlier process-only overrides.
    QString applyChartPatch(const QString &chartId, HeatmapChartSettings &current, const QJsonObject &patch,
                            bool persist, const ClientHeatmapConfig &defaults, const std::string &symbol, int64_t tfMs,
                            std::optional<SensitivityRange> sensitivity = std::nullopt);
    void saveLayout(const QString &name, const QString &chartId, const ClientHeatmapConfig &defaults);
    void restoreLayoutInto(const QString &name, const QString &chartId, HeatmapChartSettings &current,
                           const ClientHeatmapConfig &defaults);
    HeatmapChartSettings restoreLayout(const QString &name, const QString &chartId,
                                      const ClientHeatmapConfig &defaults);
    ManualTickMemory loadManualTicks() const;
    bool saveManualTick(const std::string &symbol, int64_t tfMs, int64_t units);
    void removeManualTick(const std::string &symbol, int64_t tfMs);
    std::optional<SensitivityRange> loadSensitivity(const std::string &symbol) const;
    bool saveSensitivity(const std::string &symbol, SensitivityRange range);
    void removeSensitivity(const std::string &symbol);
    HeatmapBudgets loadBudgets(const ClientHeatmapConfig &defaults) const;
    void saveBudgets(const HeatmapBudgets &budgets);
private:
    bool mayWrite(const char *what) const;
    const QThread *owner_;
    HeatmapChartSettings loadAt(const QString &prefix, HeatmapChartSettings defaults) const;
    void saveAt(const QString &prefix, HeatmapChartSettings value);
    QSettings owned_{QSettings::defaultFormat(), QSettings::UserScope, "Sentinel", "SentinelTerminal"}; // process default format: INI under --agent-host
    QSettings *settings_ = &owned_;
};
} // namespace heatmap
