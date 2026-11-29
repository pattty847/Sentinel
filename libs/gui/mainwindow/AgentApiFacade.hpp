// GUI-thread owner of Agent API snapshots/controls, session/selection epoch, receive
// timestamps, trade tape, synthetic input, server configuration and GuiApiServer.
// Context reads current window facts through getters (including replaceable renderer
// and data source), chart settings/service, subscription state and screenshot widgets.
// Window actions are named callbacks; no MainWindowGPU access or friendship is used.
// Construct before connecting consumers; setupGuiApiServer runs before connectToServer.
// Call selectionChanged before assigning a changed symbol in propagateSymbolChange;
// connectionChanged before assigning connected in onConnectionStatusChanged; and
// timeframeChanged in the renderer timeframe signal (only candles reset there).
// Data-arrival callbacks call *Received after their existing active-symbol/nonempty
// filters; tradeReceived owns its symbol filter and tape append. Symbol-switch sinks
// call supersede/complete/fail. No receive path adds render work or allocations beyond
// the existing trade-row/tape work; getters are installed once during construction.
// Teardown: MainWindow stops/destroys the server first, before detaching the chart,
// deleting controls or resetting SymbolSwitchController. stopServer destroys sockets
// and their wait timers; asynchronous walls use GuiApiServer's guarded QPointer.
// The facade occupies the former server member position, before context dependencies
// are destroyed in reverse member order; QWidget children are destroyed last.
#pragma once

#include "AgentApiInput.hpp"
#include "ChartAgentPort.hpp"
#include <QList>
#include <functional>
#include <memory>

class GuiApiServer;
class UnifiedGridRenderer;
class IGridDataSource;
class SymbolSwitchController;
class QWidget;
class QDockWidget;
class ChartDock;
class StockChartDock;
class StatusBar;
class HeatmapTelemetryDock;
class HeatmapChartControls;
class HeatmapSettingsDialog;
struct Trade;
namespace heatmap { class HeatmapSettingsModel; class HeatmapDataService; }

class AgentApiFacade {
public:
    struct Context {
        // QWidget is used only as the screenshot surface and HTTP QObject parent.
        QWidget* window = nullptr;
        std::function<UnifiedGridRenderer*()> renderer;
        std::function<IGridDataSource*()> dataSource;
        std::function<QString()> currentSymbol;
        std::function<bool()> connected, serverConfigReady;
        std::function<SymbolSwitchController*()> symbolSwitch;
        std::function<heatmap::HeatmapSettingsModel*()> heatmapSettings;
        std::function<heatmap::HeatmapDataService*()> heatmapDataService;
        std::function<HeatmapChartControls*()> heatmapControls;
        std::function<ChartDock*()> heatmapDock;
        std::function<StockChartDock*()> stockChartDock;
        std::function<StatusBar*()> statusBar;
        std::function<HeatmapTelemetryDock*()> heatmapTelemetryDock;
        std::function<QWidget*()> qmlContainer;
        std::function<QQuickView*()> qquickView;
        std::function<QList<QPair<QString, QDockWidget*>>()> docks;
        std::function<QJsonObject()> docksSnapshot;
        std::function<QJsonObject(const QJsonObject&, const QString&, bool)> applyDocks;
        std::function<HeatmapSettingsDialog*()> openSettingsDialog;
        std::function<bool(const QString&)> selectSymbol;
        std::function<void(int)> selectTimeframe;
        std::function<void(const QString&)> requestTpoHistory;
        std::function<std::optional<bool>()> candlesEnabled;
        std::function<void(bool)> setCandlesEnabled;
        std::function<void(const QString&, bool)> setLayerEnabled;
    };
    explicit AgentApiFacade(Context context);
    ~AgentApiFacade();

    struct ServerConfig { bool disabled; int port; QString screenshotDir; };
    static ServerConfig resolveServerConfig();
    void setupGuiApiServer();
    void stopServer();
    quint16 port() const;
    void supersede();
    void complete(const QString& symbol);
    void fail(const QString& symbol, const QString& code, const QString& message);
    void selectionChanged();
    void connectionChanged(bool connected);
    void timeframeChanged();
    void candlesReceived();
    void bookReceived();
    void tpoReceived();
    void volumeProfileReceived();
    void tradeReceived(const Trade& trade);

    AgentApi::ControlApply agentApiApplyControl(const QString& kind, const AgentApi::ControlBody& body);
    QJsonObject agentApiHeatmapSnapshot() const;
    AgentApi::Metadata agentApiMetadata() const;
    AgentApi::StateSnapshot agentApiStateSnapshot() const;
    ChartAgentPort chartAgentPort() const;
    std::optional<AgentApi::CandleSnapshot> agentApiCandlesSnapshot(const AgentApi::ValidationResult& query) const;
    AgentApi::BookSnapshot agentApiBookSnapshot(int levels) const;
    AgentApi::TradesSnapshot agentApiTradesSnapshot(qint64 windowMs, int limit) const;

private:
    void resetReceivedAt();
    Context m_context;
    QString m_agentApiSessionId;
    quint64 m_agentApiSelectionEpoch = 1;
    std::optional<qint64> m_candlesReceivedAtMs, m_bookReceivedAtMs, m_tradesReceivedAtMs;
    std::optional<qint64> m_tpoReceivedAtMs, m_volumeProfileReceivedAtMs;
    AgentApi::TradeTape m_agentApiTradeTape;
    AgentApi::InputDispatcher m_agentInput;
    std::unique_ptr<GuiApiServer> m_guiApiServer;
};
