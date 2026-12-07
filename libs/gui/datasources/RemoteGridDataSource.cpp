// Declare the selected live candle independently of viewport history readiness.
// Reconnect redeclares it; queued generation/symbol/timeframe guards remain final.
#include "RemoteGridDataSource.hpp"
#include "SentinelLogging.hpp"
#include <QDateTime>
#include "../config/AgentHostMode.hpp"
#include "../config/GuiConfigStore.hpp"

namespace {
// --agent-host: no outbound request may name a symbol outside the allowlist (a subscribe makes the
// recorder subscribe upstream). Startup, the server's default symbol and every reconnect resubscribe
// all end here, so this is the one place that holds the line. Inactive: always true.
bool symbolPermitted(const std::string& symbol, const char* what) {
    const QString q = QString::fromStdString(symbol);
    if (AgentHostMode::symbolAllowed(q)) return true;
    sLog_Warning("agent-host: " << what << " refused: symbol=" << q);
    return false;
}
bool flowPermitted(const QString& symbol) {
    if (AgentHostMode::symbolAllowed(symbol)) return true;
    sLog_Warning("agent-host: flow refused: symbol=" << symbol);
    return false;
}
}  // namespace

RemoteGridDataSource::RemoteGridDataSource(const QString& host, const QString& port,
                                           const QString& caFile, QObject* parent)
    : IGridDataSource(parent)
    , m_client(host.toStdString(), port.toStdString(), caFile.toStdString())
    , m_books(m_client, m_marketHealth, symbolPermitted, [this]() -> const ServerConfig& { return m_serverConfig; })
    , m_candles(m_client, symbolPermitted, AgentHostMode::symbolAllowed, [this] { return candleNow(); }, this)
    , m_flow(m_client, flowPermitted, AgentHostMode::symbolAllowed,
             [this] { return m_connectionActive; }, [this] { return candleNow(); })
    , m_profiles(m_flow.chunkService(), {flowPermitted, [this] { return m_connectionActive; },
        [this](const QString& s) { return subscribeProfileFlowLive(s); },
        [this](quint64 id) { m_client.unsubscribeFlowLive(id); }})
    , m_tpoHistory(m_client, symbolPermitted, [] { return QDateTime::currentMSecsSinceEpoch(); })
{
    qRegisterMetaType<TpoSlice>("TpoSlice");
    qRegisterMetaType<BookDelta>("BookDelta");
    qRegisterMetaType<std::vector<BookDelta>>("BookDeltaVector");
    qRegisterMetaType<trading::OrderUpdate>("trading::OrderUpdate");
    qRegisterMetaType<trading::PositionUpdate>("trading::PositionUpdate");
    qRegisterMetaType<trading::RiskOrderUpdate>("trading::RiskOrderUpdate");
    qRegisterMetaType<trading::AlgoOrderEvent>("trading::AlgoOrderEvent");
    qRegisterMetaType<trading::PnlSnapshot>("trading::PnlSnapshot");
    qRegisterMetaType<trading::TradingSnapshot>("trading::TradingSnapshot");
    connect(&m_books, &OrderBookReplicaManager::liveOrderBookUpdated,
            this, &IGridDataSource::liveOrderBookUpdated);
    connect(&m_books, &OrderBookReplicaManager::bookSnapshotStaleChanged,
            this, &IGridDataSource::bookSnapshotStaleChanged);
    connect(&m_books, &OrderBookReplicaManager::errorOccurred,
            this, &IGridDataSource::errorOccurred);
    connect(&m_client, &SentinelStreamClient::flowSecondsFailed, this,
            [this](quint64 id, const QString& message) { m_flow.failFlowSeconds(id, message); }, Qt::QueuedConnection);
    connect(&m_client, &SentinelStreamClient::flowBarsReceived, this,
            [this](SentinelStreamClient::FlowBatchPtr batch) { m_profiles.onFlowBarsReceived(batch); m_flow.onFlowBarsReceived(std::move(batch)); }, Qt::QueuedConnection);
    connect(&m_client, &SentinelStreamClient::flowLiveFailed, this,
            [this](quint64 sub, const QString& message) { m_profiles.onFlowLiveFailed(sub, message); m_flow.onFlowLiveFailed(sub, message); }, Qt::QueuedConnection);
    connect(&m_client, &SentinelStreamClient::flowLiveDropped, this,
            [this](quint64 sub, const QString& symbol, int64_t tf, int64_t) {
                m_flow.onFlowLiveDropped(sub, symbol, tf); m_profiles.onFlowLiveDropped(sub, symbol, tf);
            }, Qt::QueuedConnection);
    connect(&m_flow, &FlowStreamController::flowBarsReceived, this, &IGridDataSource::flowBarsReceived);
    if (sentinel::logging::probeEnabled("client.mem")) { // no timer at all when the probe is off
        auto* memory = new QTimer(this);
        connect(memory, &QTimer::timeout, this,
                [this] { logClientMemory(m_candles.candleBuffer(), m_flow.flowBuffer(), m_books.replicas()); });
        memory->start(5000);
    }
    connect(&m_client, &SentinelStreamClient::candleHistoryFailed, this,
            [this](const QString& symbol) {
                m_candles.onCandleHistoryFailed(symbol);
            }, Qt::QueuedConnection);
    connect(&m_client, &SentinelStreamClient::tradeReceived,
            this, &IGridDataSource::tradeReceived, Qt::QueuedConnection);
    connect(&m_client, &SentinelStreamClient::tradeHistoryReceived,
            this, &IGridDataSource::tradeHistoryReceived, Qt::QueuedConnection);
    connect(&m_client, &SentinelStreamClient::tradeHistoryFailed,
            this, &IGridDataSource::tradeHistoryFailed, Qt::QueuedConnection);
    connect(&m_client, &SentinelStreamClient::snapshotReceived,
            this, &RemoteGridDataSource::onSnapshotReceived, Qt::QueuedConnection);
    connect(&m_client, &SentinelStreamClient::l2UpdateReceived,
            this, &RemoteGridDataSource::onL2UpdateReceived, Qt::QueuedConnection);
    connect(&m_client, &SentinelStreamClient::tpoSliceReceived,
            this, &RemoteGridDataSource::onTpoSliceReceived, Qt::QueuedConnection);
    // Queued after the chunk's slices, so pacing never outruns their delivery.
    connect(&m_client, &SentinelStreamClient::tpoHistoryChunkReceived,
            &m_tpoHistory, &TpoHistoryController::onChunk, Qt::QueuedConnection);
    connect(&m_client, &SentinelStreamClient::tpoHistoryFailed,
            &m_tpoHistory, &TpoHistoryController::onFailure, Qt::QueuedConnection);
    connect(&m_client, &SentinelStreamClient::volumeProfileSliceReceived,
            this, &RemoteGridDataSource::onVolumeProfileSliceReceived, Qt::QueuedConnection);
    connect(&m_client, &SentinelStreamClient::candleBarUpdateReceived,
            this, &RemoteGridDataSource::onCandleBarUpdateReceived, Qt::QueuedConnection);
    connect(&m_client, &SentinelStreamClient::candleBarClosedReceived,
            this, &RemoteGridDataSource::onCandleBarClosedReceived, Qt::QueuedConnection);
    connect(&m_client, &SentinelStreamClient::candleHistoryReceived,
            this, &RemoteGridDataSource::onCandleHistoryReceived, Qt::QueuedConnection);
    // The server is still rebuilding the window: retry the same request later.
    connect(&m_client, &SentinelStreamClient::candleHistoryWarming, this,
            [this](const QString& symbol, int64_t timeframeMs, int64_t startMs, int64_t endMs) {
                m_candles.onCandleHistoryWarming(symbol, timeframeMs, startMs, endMs);
            },
            Qt::QueuedConnection);
    connect(&m_client, &SentinelStreamClient::serverConfigReceived,
            this, &RemoteGridDataSource::onServerConfigReceived, Qt::QueuedConnection);

    connect(&m_client, &SentinelStreamClient::connected,
            this,
            [this]{
                m_books.onConnected();
                m_candles.onConnected();
                m_marketHealth.setTransport(MarketHealth::Transport::Connected);
                m_connectionActive = true;
                emit connectionStatusChanged(true);
                m_candles.resumeHistory();
            },
            Qt::QueuedConnection);
    connect(&m_client, &SentinelStreamClient::disconnected,
            this,
            [this]{
                m_candles.beginDisconnect();
                m_flow.onDisconnected();
                m_profiles.onDisconnected();
                m_candles.stopHistory();
                m_books.onDisconnected();
                m_candles.finishDisconnect();
                m_marketHealth.setTransport(MarketHealth::Transport::Reconnecting);
                const bool wasConnected = m_connectionActive;
                m_connectionActive = false;
                if (wasConnected) {
                    // Local reset only: the disconnected server session has no jobs to cancel.
                    m_tpoHistory.onDisconnected();
                    emit connectionStatusChanged(false);
                }
            },
            Qt::QueuedConnection);
    connect(&m_client, &SentinelStreamClient::subscriptionRefused,
            this, [this](const QString& symbol, int cap, const QString& reason) {
                m_marketHealth.subscriptionRefused(symbol, reason);
                emit subscriptionRefused(symbol, cap, reason);
            }, Qt::QueuedConnection);
    connect(&m_client, &SentinelStreamClient::subscriptionAcknowledged,
            this, [this](const QString& symbol) {
                m_marketHealth.subscriptionAcknowledged(symbol);
                emit subscriptionAcknowledged(symbol);
            }, Qt::QueuedConnection);
    connect(&m_client, &SentinelStreamClient::errorOccurred,
            this, &IGridDataSource::errorOccurred, Qt::QueuedConnection);
    connect(&m_client, &SentinelStreamClient::terminalFailure,
            this, [this](const QString& reason) {
                m_marketHealth.setTransport(MarketHealth::Transport::Disconnected, reason);
            }, Qt::QueuedConnection);
    connect(&m_client, &SentinelStreamClient::orderUpdated,
            this, &IGridDataSource::orderUpdated, Qt::QueuedConnection);
    connect(&m_client, &SentinelStreamClient::algoOrderEventReceived,
            this, &RemoteGridDataSource::onAlgoOrderEventReceived, Qt::QueuedConnection);
    connect(&m_client, &SentinelStreamClient::pnlSnapshotReceived,
            this, &RemoteGridDataSource::onPnlSnapshotReceived, Qt::QueuedConnection);
    connect(&m_client, &SentinelStreamClient::positionUpdated,
            this, &IGridDataSource::positionUpdated, Qt::QueuedConnection);
    connect(&m_client, &SentinelStreamClient::riskOrderUpdated,
            this, &IGridDataSource::riskOrderUpdated, Qt::QueuedConnection);
    connect(&m_client, &SentinelStreamClient::tradingSnapshotReceived,
            this, &IGridDataSource::tradingSnapshotReceived, Qt::QueuedConnection);
}

void RemoteGridDataSource::connectToServer() {
    if (!m_connectionActive) m_marketHealth.setTransport(MarketHealth::Transport::Reconnecting);
    m_client.connectToServer();
}

void RemoteGridDataSource::subscribe(const QString& symbol) {
    m_books.subscribe(symbol);
}


void RemoteGridDataSource::unsubscribe(const QString& symbol) {
    m_flow.unsubscribe(symbol);
    m_profiles.unsubscribe(symbol);
    m_books.unsubscribe(symbol);
}

bool RemoteGridDataSource::isBookSnapshotStale(const QString& symbol) const {
    return m_books.isBookSnapshotStale(symbol);
}

void RemoteGridDataSource::requestTradeHistory(const QString& symbol, int64_t startMs,
                                                int64_t endMs, quint64 req) {
    if (!symbolPermitted(symbol.toStdString(), "trade history")) return;
    m_client.requestTradeHistory(req, symbol.toStdString(), startMs, endMs);
}

void RemoteGridDataSource::setCandleHistoryViewport(const QString& symbol, int64_t timeframeMs,
                                                    qint64 startMs, qint64 endMs) {
    m_candles.setCandleHistoryViewport(symbol, timeframeMs, startMs, endMs);
}

void RemoteGridDataSource::requestTpoSelection(const QString& symbol, int64_t timeframeMs,
                                               int sessionType, int sessions) {
    m_tpoHistory.requestTpoSelection(symbol, timeframeMs, sessionType, sessions);
}

void RemoteGridDataSource::sendTradeCommand(const trading::TradeCommand& command) {
    // --agent-host: the one place every TradeCommand passes (dock buttons, shortcuts, the chart's
    // TP/SL controls that /api/v1/input can reach). An agent-run GUI never trades.
    if (!AgentHostMode::tradingAllowed()) {
        sLog_Warning("agent-host: trade command dropped: action=" << static_cast<int>(command.action)
                     << " symbol=" << command.symbol);
        return;
    }
    m_client.sendTradeCommand(command);
}
const LiveOrderBook& RemoteGridDataSource::getDirectLiveOrderBook(const std::string& productId) const {
    return m_books.getDirectLiveOrderBook(productId);
}

void RemoteGridDataSource::onSnapshotReceived(const QString& productId, const std::vector<OrderBookLevel>& bids,
                                               const std::vector<OrderBookLevel>& asks, double tickSize,
                                               quint64 deliveryGeneration, const QString& status,
                                               uint64_t bookVersion) {
    m_books.onSnapshotReceived(productId, bids, asks, tickSize, deliveryGeneration, status, bookVersion);
}

void RemoteGridDataSource::onServerConfigReceived(const ServerConfig& config) {
    m_serverConfig = config;
    m_flow.onServerConfigReceived();
    m_profiles.onServerConfigReceived();
    GuiConfigStore::instance().setServerConfig(config);
}

void RemoteGridDataSource::onL2UpdateReceived(const QString& productId, const std::vector<BookLevelUpdate>& updates,
                                               double tickSize, quint64 deliveryGeneration,
                                               uint64_t bookVersion) {
    onL2UpdateReceivedAt(productId, updates, tickSize, deliveryGeneration,
                         QDateTime::currentMSecsSinceEpoch(), bookVersion);
}

void RemoteGridDataSource::onL2UpdateReceivedAt(const QString& productId,
                                                const std::vector<BookLevelUpdate>& updates,
                                                double tickSize, quint64 deliveryGeneration, qint64 nowMs,
                                                uint64_t bookVersion) {
    m_books.onL2UpdateReceivedAt(productId, updates, tickSize, deliveryGeneration, nowMs, bookVersion);
}

void RemoteGridDataSource::onTpoSliceReceived(const TpoSlice& slice) {
    emit tpoSliceReceived(slice);
}

void RemoteGridDataSource::onVolumeProfileSliceReceived(const VolumeProfileSlice& slice) {
    emit volumeProfileSliceReceived(slice);
}

void RemoteGridDataSource::onCandleBarUpdateReceived(const QString &symbol, int64_t timeframeMs, int64_t bucketStartMs, int64_t seq,
                                                     const SentinelStreamClient::CandleBar &bar,
                                                     quint64 deliveryGeneration) {
    m_candles.onCandleBarUpdateReceived(symbol, timeframeMs, bucketStartMs, seq, bar, deliveryGeneration);
}

void RemoteGridDataSource::onCandleBarClosedReceived(const QString &symbol, int64_t timeframeMs, int64_t bucketStartMs, int64_t seq,
                                                     const SentinelStreamClient::CandleBar &bar,
                                                     quint64 deliveryGeneration) {
    m_candles.onCandleBarClosedReceived(symbol, timeframeMs, bucketStartMs, seq, bar, deliveryGeneration);
}

void RemoteGridDataSource::onCandleHistoryReceived(const QString &symbol, int64_t timeframeMs, int64_t startTimeMs,
                                                   int64_t endTimeMs,
                                                   const QVector<SentinelStreamClient::CandleBar> &candles) {
    m_candles.onCandleHistoryReceived(symbol, timeframeMs, startTimeMs, endTimeMs, candles);
}

void RemoteGridDataSource::sendAlgoCommand(const std::string& algoId,
                                            const std::string& action,
                                            const std::string& symbol,
                                            const trading::AlgoParams& params,
                                            const std::string& commandId) {
    // --agent-host: the dock's Start/Stop buttons reach the server's algo runner; an agent-run GUI never does.
    if (!AgentHostMode::tradingAllowed()) {
        sLog_Warning("agent-host: algo command dropped: algo=" << algoId << " action=" << action << " symbol=" << symbol);
        return;
    }
    m_client.sendAlgoCommand(algoId, action, symbol, params, commandId);
}

void RemoteGridDataSource::onAlgoOrderEventReceived(const trading::AlgoOrderEvent& event) {
    emit algoOrderEventReceived(event);
}

void RemoteGridDataSource::onPnlSnapshotReceived(const trading::PnlSnapshot& snapshot) {
    emit pnlSnapshotReceived(snapshot);
}

RemoteGridDataSource::~RemoteGridDataSource() = default;

quint64 RemoteGridDataSource::subscribeProfileFlowLive(const QString& symbol) {
    if (!flowPermitted(symbol)) return 0;
    return m_client.subscribeFlowLive(symbol.toStdString(), 60'000);
}

void RemoteGridDataSource::subscribeFlowLive(const QString& symbol, int64_t timeframeMs) {
    m_flow.subscribeFlowLive(symbol, timeframeMs);
}
void RemoteGridDataSource::unsubscribeFlowLive() {
    m_flow.unsubscribeFlowLive();
}
void RemoteGridDataSource::setFlowViewport(const QString& symbol, int64_t timeframeMs,
                                           int64_t from, int64_t to, int64_t anchor, bool rows) {
    m_flow.setFlowViewport(symbol, timeframeMs, from, to, anchor, rows);
}
