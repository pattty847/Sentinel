/* Main GUI window; main thread only. Hosts QML GPU chart and dockable widgets. */
#pragma once
#include <QDockWidget>
#include <QList>

#include <QMainWindow>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QToolButton>
#include <QLabel>
#include <QLineEdit>
#include <QGroupBox>
#include <QQuickView>
#include <QSGRendererInterface>
#include <QCloseEvent>
#include <QPointer>
#include <memory>
#include <optional>
#include "mainwindow/AgentApiFacade.hpp"
#include "render/heatmap/HeatmapSettingsModel.hpp"
#include "mainwindow/LayoutOrchestrator.h"
#include "datasources/IGridDataSource.hpp"
#include "datasources/LiveExecutionFeed.hpp"
#include "datasources/EquityFeed.hpp"
#include "mainwindow/SymbolSwitchController.hpp"
#include "../core/trading/TradingTypes.hpp"

// Forward declarations
class ChartModeController;
class UnifiedGridRenderer;
class ChartDock;
class StatusBar;
class SecFilingDock;
class CopenetFeedDock;
class WatchlistDock;
class StockChartDock;
class OrderBookDock;
class PaperTradingDock;
class HeaderStripModel;
class LiveTickChart;
struct ChartInterval;
class ThemeBridge;
class HeatmapSettingsDialog;
class HeatmapTelemetryDock;
class HeatmapChartControls;
class TradeInputManager;

class DockFactory;
class QmlSceneController;
class LayoutOrchestrator;
class MenuBuilder;
class ShortcutBinder;
class OfflineReplayLauncher;
class DockVisibilityController;
class QDoubleSpinBox;
namespace heatmap { class HeatmapDataService; }


class MainWindowGPU : public QMainWindow {
    Q_OBJECT

public:
    // With a replay feed the window is an offline replay: it shows that feed's one instrument,
    // never connects to a server and refuses every other symbol.
    explicit MainWindowGPU(QWidget* parent = nullptr, int symbolSwitchTimeoutMs = 4800,
                           std::unique_ptr<EquityFeed> replayFeed = {});
    ~MainWindowGPU();
    // S6b creates per-chart controllers here, after GUI construction. A view can
    // precede availability: HeatmapSourceController replans on its arrival.
    heatmap::HeatmapDataService *heatmapDataService() const { return m_heatmapDataService.get(); }
    const heatmap::HeatmapChartSettings &heatmapChartSettings() const { return m_heatmapSettings->settings(); }

signals:
    /**
     * Emitted when the active symbol changes.
     * All dock widgets can connect to this for symbol-aware behavior.
     */
    void symbolChanged(const QString& symbol);

private slots:
    void onSubscribe();
    void onConnectionStatusChanged(bool connected);
    void resetLayoutToDefault();
    // Routing slot for watchlist symbol selections.
    void onAssetSymbolSelected(const QString& symbol, const QString& assetType);

protected:
    void closeEvent(QCloseEvent* event) override;
    void showEvent(QShowEvent* event) override;
    void changeEvent(QEvent* event) override;

private:
    friend struct MainWindowSymbolLifecyclePeer;
    // An injected GUI-thread source already owns its connection.
    MainWindowGPU(QWidget* parent, int symbolSwitchTimeoutMs, std::unique_ptr<EquityFeed> replayFeed,
                  std::unique_ptr<IGridDataSource> source, LiveExecutionFeed::Clock clock);
    void setupUI();
    void setupMenuBar();
    void setupShortcuts();
    void toggleSidePanel();
    void setupConnections();
    void connectMarketDataSignals();
    void setWindowProperties();
    void setupAgentApiFacade();
    void startReplay();
    bool subscribeSymbol(const QString& symbol);
    void syncWatchlistChartState();
    void selectInterval(ChartInterval interval);
    bool liveTicksAllowed() const;
    void syncLiveIntervals();
    void selectTimeframe(qint64 ms);
    void propagateSymbolChange(const QString& symbol);
    bool canRequestConfiguredHistoryForSymbol(const QString& symbol) const;
    void requestConfiguredHistoryForSymbol(const QString& symbol);
    void requestCandleHistoryForSymbol(const QString& symbol);
    bool validateComponents();
    LayoutOrchestrator::DockWidgets getDockWidgets() const;

    // Callbacks for modular components
    void onSaveLayout();
    void onRestoreLayout();
    void onResetLayout();
    void onOpenSecFilingViewer();
    void onOpenFontSettings();
    HeatmapSettingsDialog* openHeatmapSettingsDialog();
    enum class ScreenshotTarget { File, FileAndClipboard };
    QString saveChartScreenshot(ScreenshotTarget target = ScreenshotTarget::File);

    const bool m_replay;
    std::unique_ptr<IGridDataSource> m_dataSource;
    std::unique_ptr<EquitySelection> m_equities;
    // Declared after the source: the adapter/data thread dies before the client.
    std::unique_ptr<heatmap::HeatmapDataService> m_heatmapDataService;
    heatmap::HeatmapSettingsStore m_heatmapSettingsStore;
    // The main chart's settings: the single source of truth for the chart, the
    // settings dialog, the header tick selector, the telemetry dock and the API.
    std::unique_ptr<heatmap::HeatmapSettingsModel> m_heatmapSettings;
    HeatmapChartControls* m_heatmapControls = nullptr;
    HeatmapTelemetryDock* m_heatmapTelemetryDock = nullptr;
    ChartDock* m_heatmapDock = nullptr;
    bool m_wasMaximizedBeforeFullscreen = false;
    StatusBar* m_statusBar = nullptr;
    SecFilingDock* m_secDock = nullptr;
    CopenetFeedDock* m_copenetDock = nullptr;
    QDockWidget* m_portfolioDock = nullptr;
    WatchlistDock* m_watchlistDock = nullptr;
    StockChartDock* m_stockChartDock = nullptr;
    OrderBookDock* m_orderBookDock = nullptr;
    PaperTradingDock* m_paperTradingDock = nullptr;
    QList<QPointer<QDockWidget>> m_sidePanelHidden;

    // UI Controls (accessed through ChartDock)
    HeaderStripModel* m_header = nullptr; // the chart's header strip (owned by its dock)
    bool m_switchingChart = false;
    QString m_currentSymbol;
    bool m_connected = false;
    bool m_serverConfigReady = false;
    QQuickView* m_qquickView = nullptr;
    QWidget* m_qmlContainer = nullptr;

    // Controllers
    ChartModeController* m_modeController = nullptr;
    ThemeBridge* m_themeBridge = nullptr;
    std::unique_ptr<QmlSceneController> m_qmlController;
    std::unique_ptr<LayoutOrchestrator> m_layoutOrchestrator;
    std::unique_ptr<DockVisibilityController> m_dockVisibility;
    std::unique_ptr<MenuBuilder> m_menuBuilder;
    std::unique_ptr<ShortcutBinder> m_shortcutBinder;
    std::unique_ptr<OfflineReplayLauncher> m_offlineReplay; // null in a replay window
    std::unique_ptr<AgentApiFacade> m_agentApi;
    QPointer<class FontSettingsDialog> m_fontDialog;
    QPointer<HeatmapSettingsDialog> m_heatmapSettingsDialog;
    std::unique_ptr<TradeInputManager> m_tradeInputManager;
    QLabel* m_positionOverlayLabel = nullptr;
    QDoubleSpinBox* m_orderQtyInput = nullptr;

    bool m_firstShow = true;
    std::unique_ptr<LiveTickChart> m_liveTicks;
    // Last member: dies before every callback dependency, including QObject child docks.
    std::unique_ptr<SymbolSwitchController> m_symbolSwitch;
};
