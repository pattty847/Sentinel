#pragma once
// One chart's heatmap settings: the single source of truth (S6c). The settings
// dialog, the toolbar tick selector, the telemetry dock and the Agent API all
// change settings through apply(); every listener (the chart, the widgets)
// follows changed(). GUI thread only; no per-frame use. Every mutation and every
// persistence entry refuses (logs, changes nothing) when called off the model's
// thread; another thread asks through requestApply(). Reads are unchecked. The
// owning thread is the one that constructed the model (and its store); never
// move the model to another thread.
//
// Persistence goes through HeatmapSettingsStore: heatmap/<chartId>/... per chart,
// layouts/<name>/heatmap/<chartId>/ for named workspaces only (never
// _last_session, INV-088), heatmap/manualTick/<symbol>/<tf> for the Manual tick
// memory (shared by every chart), heatmap/sensitivity/<symbol>/ for each asset's
// base-unit range and its origin/time/price, and heatmap/budgets/... for the
// process budgets.
#include "HeatmapSettingsStore.hpp"
#include "HeatmapSourceController.hpp"
#include <QObject>
#include <QStringList>
#include <QThread>
#include <QTimer>
#include <functional>

namespace heatmap {
class HeatmapSettingsModel final : public QObject {
    Q_OBJECT
public:
    // The symbol and timeframe a Manual tick choice is remembered for.
    struct Context {
        std::string symbol;
        int64_t tfMs = 0;
    };
    HeatmapSettingsModel(HeatmapSettingsStore &store, QString chartId, ClientHeatmapConfig defaults,
                         QObject *parent = nullptr, bool readableAgentHostDefaults = false);

    const HeatmapChartSettings &settings() const { return settings_; }
    HeatmapChartSettings defaultSettings() const { return chartDefaults(defaults_); }
    const ClientHeatmapConfig &configDefaults() const { return defaults_; }
    const QString &chartId() const { return chartId_; }
    HeatmapSettingsStore &store() { return store_; }

    void setContextProvider(std::function<Context()> provider);
    void selectSymbol(const std::string &symbol);
    void notePrice(const std::string &symbol, double price);
    struct VisibleLiquidity { double lo = 0, hi = 0; };
    void noteVisibleLiquidity(const std::string &symbol, double lo, double hi);
    void setVisibleLiquidityProvider(std::function<std::optional<VisibleLiquidity>(const std::string &)> provider);
    void setCurrentPriceProvider(std::function<double()> provider);
    QString resetSensitivityToAuto();
    const std::string &activeSymbol() const { return activeSymbol_; }
    bool manualSensitivity() const { return userEditedRange_; }

    // A partial settings patch (the Agent API schema). persist=false changes this
    // process only. Returns the S6a validation error (nothing changes) or empty.
    QString apply(const QJsonObject &patch, bool persist = true);
    // The only entry any thread may call: queues apply() onto this model's thread.
    void requestApply(const QJsonObject &patch, bool persist = true);
    // Restores the listed keys to their configured defaults (persisted).
    QString resetKeys(const QStringList &keys);
    // Forget this context's choice; its layer resolves the reference default.
    QString resetManualTick();
    // The layer command can include ordinary appearance changes. Commit both
    // before notifying listeners, with no dependency on the heatmap's context.
    QString applyFootprintRows(const QString &symbol, int64_t timeframe, chart::FootprintStep,
                               const QJsonObject &options);

    // Named workspaces (the LayoutOrchestrator hooks); _last_session is ignored.
    void saveLayout(const QString &name);
    void restoreLayout(const QString &name);

    // Process-wide CPU budgets (every chart). The sink applies them to the live
    // service; they are saved only when the sink (if any) accepts them.
    HeatmapBudgets budgets() const { return budgets_; }
    HeatmapBudgets defaultBudgets() const;
    void setBudgetSink(std::function<bool(const HeatmapBudgets &)> sink);
    // Empty on success, else why the budgets were refused (nothing changes).
    QString setBudgets(const HeatmapBudgets &budgets);

    // The Manual tick memory as persisted (shared by every chart).
    ManualTickMemory manualTicks() const { return store_.loadManualTicks(); }

signals:
    // settings() changed. explicitManualTick: the change is an explicit Manual
    // tick choice (HeatmapGpuLayer::setSettings remembers it for the context).
    void changed(bool explicitManualTick);
    void budgetsChanged();
    void manualTickReset();

private:
    bool onOwnerThread(const char *what) const { return onOwningThread(owner_, what); }
    void refreshCurrentPrice();
    const QThread *owner_ = QThread::currentThread();
    HeatmapSettingsStore &store_;
    QString chartId_;
    ClientHeatmapConfig defaults_;
    const bool readableAgentHostDefaults_ = false;
    HeatmapChartSettings settings_;
    HeatmapBudgets budgets_;
    std::function<Context()> context_;
    std::string activeSymbol_;
    double currentPrice_ = 0;
    bool activeRangeSaved_ = false;
    bool userEditedRange_ = false;
    std::function<double()> currentPriceProvider_;
    std::function<std::optional<VisibleLiquidity>(const std::string &)> visibleLiquidity_;
    std::function<bool(const HeatmapBudgets &)> budgetSink_;
    QTimer unsavedRangeWarningTimer_;
};

// Bounds the Budgets tab and setBudgets enforce (HeatmapSettingsStore::loadBudgets).
constexpr uint64_t kMinBudgetBytes = 1ull << 20, kMaxBudgetBytes = 4096ull << 20;
QString validateBudgets(const HeatmapBudgets &budgets);
} // namespace heatmap
