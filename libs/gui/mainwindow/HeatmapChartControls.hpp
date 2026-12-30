#pragma once
// Binds one chart's HeatmapSettingsModel (the single source of truth) to its
// chart and UI (S6c, GUI thread):
// - model changed -> UnifiedGridRenderer (settings), the header strip's
//   tick selector, the settings dialog and the telemetry dock visibility;
// - header tick selector -> model (a Manual preset is
//   remembered per symbol and timeframe);
// - chart tick/preset changes -> header and dialog at once; view and
//   data changes refresh the veil indicator at most every kIndicatorMs;
// - the telemetry dock's 4 Hz provider (the layer's metrics + frame stats) and
//   its showTelemetry visibility (View menu, close button, setting).
// - the header's mode (which controls the active layers show,
//   chartheader::controlVisibility), the liquidity range (S7b: per-symbol
//   sensitivityMin/Max) and the layer menus' saved options: the candle style
//   (candleStyle), the heatmap's Extend and palette, the footprint options and the
//   profile (MP) choices;
// - the timeZoneId setting -> DisplayTime, the zone of every chart time label;
// - the chart menu (the header gear): the settings and their sections, the order flow
//   panes, the overlays with their parameters, then workspace, utilities and diagnostics.
//   Its form is every header menu's (HeaderStripModel.hpp). The host supplies the actions
//   it owns (hooks).
// Nothing here runs per frame.
#include "render/heatmap/HeatmapSettingsModel.hpp"
#include "chart/feeds/FootprintSelection.hpp"
#include "models/ChartHeaderRules.hpp"
#include <QJsonObject>
#include <QObject>
#include <QPointer>
#include <QString>
#include <functional>
#include <optional>
#include <string>
#include <utility>

class UnifiedGridRenderer;
class HeatmapSettingsDialog;
class HeaderStripModel;
class HeatmapTelemetryDock;
class QAction;
class QMenu;
class QTimer;

class HeatmapChartControls final : public QObject {
    Q_OBJECT
public:
    static constexpr int kIndicatorMs = 250;
    explicit HeatmapChartControls(heatmap::HeatmapSettingsModel *model, QObject *parent = nullptr);

    heatmap::HeatmapSettingsModel *model() const { return m_model; }
    void setRenderer(UnifiedGridRenderer *renderer);
    void setHeader(HeaderStripModel *header);
    void setDialog(HeatmapSettingsDialog *dialog);
    void setTelemetryDock(HeatmapTelemetryDock *dock);

    // Actions of the chart menu the host owns (empty: the entry is disabled).
    struct MenuHooks {
        // The settings dialog at a section: Chart, Candles, Volume, Heatmap, Footprint, Order Flow,
        // Trades, TPO, Tick or Advanced.
        std::function<void(const QString &section)> openSettings;
        std::function<void()> screenshot;                     // save a chart screenshot
        std::function<void()> saveLayout, restoreLayout, resetLayout;
        std::function<void()> fontSettings;
    };
    void setMenuHooks(MenuHooks hooks);
    // Refreshes the chart menu's marks and current values from the model and renderer (also
    // on every aboutToShow).
    void refreshChartMenu();
    // The header mode the chart implies now.
    chartheader::ModeState modeState() const;
    // Header actions (the header's signals call these).
    void requestLiquidityRange(double low, double high, bool persist);
    void requestLabels(bool show);
    void requestLabelCurrency(bool usd);
    void requestLabelSize(double minPx, double maxPx);
    // 0 Candle, 1 Hollow, 2 Line: saved (candleStyle) and drawn.
    void requestCandleStyle(int style);

    // The tick selector state the chart implies now (also what the API reports).
    chartheader::TickSelectorState tickSelectorState() const;
    // Header actions (the header's signals call these).
    void requestTickPreset(int64_t units);
    // Shows/hides the telemetry dock as the user asked (persisted showTelemetry).
    void requestTelemetryVisible(bool visible);
    // The UI fields of GET /api/v1/heatmap/state.
    QJsonObject uiState() const;
    // Applies the model to every bound piece now (also the coalesced path).
    void syncNow();

signals:
    // The tick the selector shows (the locked Manual preset) as
    // integer price units at priceScale, 0 without a chart; emitted when it changes (the
    // DOM's Link grouping tests whole multiples on these integers).
    void heatmapTickShown(qint64 units, double priceScale);

private:
    enum class RowSync { Controls, MenuOpening, FrameReady, LoadingExpired };
    struct RowDisplay {
        uint64_t generation;
        double tick, columnPixels, rowPixels, start, low;
        bool supplied;
    };
    std::optional<RowDisplay> m_rowDisplay;
    QTimer *m_rowLoadingTimer = nullptr;
    bool deferRowLoading(const chart::FootprintSelection &current, RowSync source);
    void syncFootprintRows(RowSync source = RowSync::Controls);
    void readWaitingRowsAfterSync();
    bool m_waitingForRows = false;
    QMetaObject::Connection m_rowsAfterSync;
    QMetaObject::Connection m_rowsAfterMenu;
    std::optional<chart::FootprintSelection> m_menuRows;
    void onModelChanged(bool explicitManualTick);
    void scheduleSync();
    void scheduleIndicator();
    void updateSensitivityContext();
    double currentSymbolPrice() const;
    void fitVisibleLiquidity(double lo, double hi);
    void syncTelemetryVisibility();
    void applyTimeZone();
    // The persisted ladder toggle and width reach the layers only when they change, so a
    // process-only Agent API layer patch survives unrelated settings changes.
    void applyLadderSettings();
    // The saved market profile squares, session and naked levels -> the chart's profile settings.
    void applyProfileSettings();
    void requestLadder(bool on);
    void requestLadderWidth(int px);
    // Turning the radar on also turns the ladder on (one click shows the walls).
    void requestWallRadar(bool on);
    void requestWallMultiple(double multiple);
    void buildChartMenu();
    QAction *addMenuEntry(QMenu *menu, const QString &text, const char *name, std::function<void()> run);
    QAction *addSettingsEntry(QMenu *menu, const QString &text, const char *name, const QString &section);
    void addOrderFlowMenu(QMenu *menu);
    void addOverlayGroups(QMenu *menu);
    void addWorkspaceMenus(QMenu *menu);
    void refreshOrderFlowMenu(QMenu *flow);
    void openSettings(const QString &section);
    bool orderFlowAvailable() const;
    bool liveTicks() const;

    heatmap::HeatmapSettingsModel *m_model = nullptr;
    QPointer<UnifiedGridRenderer> m_renderer;
    QPointer<HeaderStripModel> m_header;
    QPointer<HeatmapSettingsDialog> m_dialog;
    QPointer<HeatmapTelemetryDock> m_dock;
    QTimer *m_syncTimer = nullptr;      // 0 ms: coalesces bursts of tick/preset signals
    QTimer *m_indicatorTimer = nullptr; // kIndicatorMs: view/data-driven refresh, throttled
    MenuHooks m_hooks;
    qint64 m_shownUnits = -1;
    double m_shownScale = 0;
    bool m_sensitivityContextUpdating = false;
    // The layer's symbol as a QString for PriceUnits (tickSelectorState runs on view changes).
    mutable std::string m_unitSymbol;
    mutable QString m_unitSymbolText;
    struct AppliedLadder {
        bool showLadder = false;
        int ladderWidthPx = 0;
        bool showWallRadar = false;
        double wallMultiple = 0;
        bool operator==(const AppliedLadder &) const = default;
    };
    std::optional<AppliedLadder> m_appliedLadder; // the ladder settings last applied to the layers
};
