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
}  // namespace

RemoteGridDataSource::RemoteGridDataSource(const QString& host, const QString& port,
                                           const QString& caFile, QObject* parent)
    : IGridDataSource(parent)
    , m_client(host.toStdString(), port.toStdString(), caFile.toStdString())
    , m_books(m_client, m_marketHealth, symbolPermitted, [this]() -> const ServerConfig& { return m_serverConfig; })
    , m_candles(m_client, symbolPermitted, AgentHostMode::symbolAllowed, [this] { return candleNow(); }, this)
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
    initializeFlow();
    if (sentinel::logging::probeEnabled("client.mem")) { // no timer at all when the probe is off
        auto* memory = new QTimer(this);
        connect(memory, &QTimer::timeout, this,
                [this] { logClientMemory(m_candles.candleBuffer(), m_flowBuffer, m_books.replicas()); });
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
            this, &IGridDataSource::tpoHistoryChunkReceived, Qt::QueuedConnection);
    connect(&m_client, &SentinelStreamClient::tpoHistoryFailed,
            this, &IGridDataSource::tpoHistoryFailed, Qt::QueuedConnection);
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
                m_flowConfigReady = false;
                m_flowSubscription = 0; // The server already discarded this session.
                unsubscribeFlowLive();
                m_flowAvailabilityReady = false;
                m_candles.stopHistory();
                m_books.onDisconnected();
                m_candles.finishDisconnect();
                m_marketHealth.setTransport(MarketHealth::Transport::Reconnecting);
                const bool wasConnected = m_connectionActive;
                m_connectionActive = false;
                if (wasConnected) emit connectionStatusChanged(false);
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
    if (symbol == m_flowSymbol) unsubscribeFlowLive();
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

void RemoteGridDataSource::requestTpoHistory(const QString& symbol,
                                             int64_t timeframeMs,
                                             int sessionType,
                                             int64_t endTimeMs,
                                             int count,
                                             const QString& requestId) {
    if (!symbolPermitted(symbol.toStdString(), "tpo history")) return;
    m_client.requestTpoHistory(symbol.toStdString(), timeframeMs, sessionType, endTimeMs, count,
                               requestId.toStdString());
}

void RemoteGridDataSource::cancelTpoHistory(const QString& symbol, const QString& requestId) {
    m_client.cancelTpoHistory(symbol.toStdString(), requestId.toStdString());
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
    m_flowConfigReady = true;
    startFlowLive();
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
