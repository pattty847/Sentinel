// Declare the selected live candle independently of viewport history readiness.
// Reconnect redeclares it; queued generation/symbol/timeframe guards remain final.
#include "RemoteGridDataSource.hpp"
#include "SentinelLogging.hpp"
#include <QDateTime>
#include "../config/AgentHostMode.hpp"
#include "../config/GuiConfigStore.hpp"

namespace {
bool symbolPermitted(const std::string& symbol, const char* what);
}

RemoteGridDataSource::RemoteGridDataSource(const QString& host, const QString& port,
                                           const QString& caFile, QObject* parent)
    : IGridDataSource(parent)
    , m_client(host.toStdString(), port.toStdString(), caFile.toStdString())
    , m_books(m_client, m_marketHealth, symbolPermitted, [this]() -> const ServerConfig& { return m_serverConfig; })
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
    m_candleBuffer = std::make_unique<CandleSeriesBuffer>(this);
    if (sentinel::logging::probeEnabled("client.mem")) { // no timer at all when the probe is off
        auto* memory = new QTimer(this);
        connect(memory, &QTimer::timeout, this,
                [this] { logClientMemory(m_candleBuffer.get(), m_flowBuffer, m_books.replicas()); });
        memory->start(5000);
    }
    m_candleBackfillTimer.setSingleShot(true);
    m_candleBackfillTimer.setInterval(100);
    connect(&m_candleBackfillTimer, &QTimer::timeout, this, &RemoteGridDataSource::requestNextCandlePage);
    connect(&m_client, &SentinelStreamClient::candleHistoryFailed, this,
            [this](const QString& symbol) {
                if (m_candleBackfill.fail(symbol, candleNow()))
                    requestNextCandlePage();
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
                if (m_candleBackfill.warming(symbol, timeframeMs, startMs, endMs, candleNow()))
                    requestNextCandlePage();
            },
            Qt::QueuedConnection);
    connect(&m_client, &SentinelStreamClient::serverConfigReceived,
            this, &RemoteGridDataSource::onServerConfigReceived, Qt::QueuedConnection);

    connect(&m_client, &SentinelStreamClient::connected,
            this,
            [this]{
                m_books.onConnected();
                // Candle seq numbers restart with every server session.
                advanceCandleDeliveryGeneration();
                if (m_candleBuffer) m_candleBuffer->resetSequences();
                if (!m_candleSymbol.isEmpty() && AgentHostMode::symbolAllowed(m_candleSymbol))
                    m_client.selectLiveCandle(m_candleSymbol.toStdString(), m_candleTimeframeMs);
                m_candleBackfill.requestRefresh();
                m_marketHealth.setTransport(MarketHealth::Transport::Connected);
                m_connectionActive = true;
                emit connectionStatusChanged(true);
                requestNextCandlePage();
            },
            Qt::QueuedConnection);
    connect(&m_client, &SentinelStreamClient::disconnected,
            this,
            [this]{
                advanceCandleDeliveryGeneration();
                m_flowConfigReady = false;
                m_flowSubscription = 0; // The server already discarded this session.
                unsubscribeFlowLive();
                m_flowAvailabilityReady = false;
                m_candleHistoryReady = false;
                m_candleBackfillTimer.stop();
                m_books.onDisconnected();
                m_candleBackfill.disconnect();
                if (m_candleBuffer) m_candleBuffer->endLiveCoverage();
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
    const bool selectionChanged = symbol != m_candleSymbol || timeframeMs != m_candleTimeframeMs;
    if (selectionChanged) {
        advanceCandleDeliveryGeneration();
        // The old series stops receiving live bars here.
        m_candleBuffer->endLiveCoverage(m_candleSymbol, m_candleTimeframeMs);
    }
    const bool refresh = selectionChanged && !m_candleSymbol.isEmpty() &&
        m_candleBuffer->oldestTimeMs(symbol, timeframeMs) > 0;
    if (refresh)
        m_candleBuffer->resetSeriesForSelection(symbol, timeframeMs);
    m_candleSymbol = symbol;
    m_candleTimeframeMs = timeframeMs;
    if (selectionChanged) {
        const bool permitted = symbol.isEmpty() || symbolPermitted(symbol.toStdString(), "candle selection");
        m_client.selectLiveCandle(permitted ? symbol.toStdString() : std::string{}, timeframeMs);
    }
    m_candleHistoryReady = timeframeMs > 0 && endMs > startMs && startMs > 0;
    if (!m_candleHistoryReady) m_candleBackfillTimer.stop();
    const bool viewportChanged = m_candleBackfill.setViewport(symbol, timeframeMs, startMs, endMs);
    if (refresh) m_candleBackfill.requestRefresh();
    if (viewportChanged || refresh) {
        if (m_candleHistoryReady) requestNextCandlePage();
    }
}

void RemoteGridDataSource::advanceCandleDeliveryGeneration() {
    m_client.setCandleDeliveryGeneration(++m_candleDeliveryGeneration);
}

CandleBackfillState::Loaded RemoteGridDataSource::candleLoaded() const {
    static const CandleCoverage kNoCoverage;
    const CandleCoverage* coverage = m_candleBuffer->coverage(m_candleSymbol, m_candleTimeframeMs);
    return {coverage ? *coverage : kNoCoverage, m_candleBuffer->oldestTimeMs(m_candleSymbol, m_candleTimeframeMs),
            m_candleBuffer->historyCapacityReached(m_candleSymbol, m_candleTimeframeMs)};
}

void RemoteGridDataSource::requestNextCandlePage() {
    if (!m_candleHistoryReady) return;
    const qint64 now = candleNow();
    const CandleBackfillState::Loaded loaded = candleLoaded();
    if (!m_candleBackfill.needsHistory(loaded, now)) {
        m_candleBackfillTimer.stop();
        return;
    }
    if (const auto delay = m_candleBackfill.retryDelayMs(loaded, now); delay > 0) {
        // Keep the earliest trailing deadline while movement continues.
        if (!m_candleBackfillTimer.isActive() || m_candleBackfillTimer.remainingTime() > delay)
            m_candleBackfillTimer.start(static_cast<int>(delay));
        return;
    }
    const auto request = m_candleBackfill.next(loaded, now);
    if (!request) return;
    m_candleBackfillTimer.stop();
    if (!symbolPermitted(request->symbol.toStdString(), "candle history")) return;
    m_client.requestCandleHistory(request->symbol.toStdString(), request->timeframeMs, request->endMs, request->limit);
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

void RemoteGridDataSource::onCandleBarUpdateReceived(const QString &symbol, int64_t timeframeMs, int64_t, int64_t seq,
                                                     const SentinelStreamClient::CandleBar &bar,
                                                     quint64 deliveryGeneration) {
    if (timeframeMs <= 0) return;
    if (!m_candleBuffer || deliveryGeneration != m_candleDeliveryGeneration || symbol != m_candleSymbol ||
        timeframeMs != m_candleTimeframeMs) {
        return;
    }
    CandleSeriesBuffer::CandleBar out;
    out.timeStartMs = bar.timeStartMs;
    out.timeEndMs = bar.timeEndMs;
    out.open = bar.open;
    out.high = bar.high;
    out.low = bar.low;
    out.close = bar.close;
    out.volume = bar.volume;
    out.isClosed = bar.isClosed;
    out.seq = seq;
    m_candleBuffer->applyUpdate(symbol, timeframeMs, out, seq, false);
}

void RemoteGridDataSource::onCandleBarClosedReceived(const QString &symbol, int64_t timeframeMs, int64_t, int64_t seq,
                                                     const SentinelStreamClient::CandleBar &bar,
                                                     quint64 deliveryGeneration) {
    if (timeframeMs <= 0) return;
    if (!m_candleBuffer || deliveryGeneration != m_candleDeliveryGeneration || symbol != m_candleSymbol ||
        timeframeMs != m_candleTimeframeMs) {
        return;
    }
    CandleSeriesBuffer::CandleBar out;
    out.timeStartMs = bar.timeStartMs;
    out.timeEndMs = bar.timeEndMs;
    out.open = bar.open;
    out.high = bar.high;
    out.low = bar.low;
    out.close = bar.close;
    out.volume = bar.volume;
    out.isClosed = true;
    out.seq = seq;
    m_candleBuffer->applyUpdate(symbol, timeframeMs, out, seq, true);
}

void RemoteGridDataSource::onCandleHistoryReceived(const QString &symbol, int64_t timeframeMs, int64_t startTimeMs,
                                                   int64_t endTimeMs,
                                                   const QVector<SentinelStreamClient::CandleBar> &candles) {
    if (timeframeMs <= 0) return;
    if (!m_candleBuffer) {
        return;
    }
    qint64 oldestReplyMs = 0;
    for (const auto& bar : candles) {
        if ((chart::candleHistoryFromMemory(timeframeMs) || bar.timeStartMs >= startTimeMs) && bar.timeStartMs > 0 &&
            bar.timeStartMs <= endTimeMs && (oldestReplyMs == 0 || bar.timeStartMs < oldestReplyMs))
            oldestReplyMs = bar.timeStartMs;
    }
    const bool accepted = m_candleBackfill.accept(symbol, timeframeMs, startTimeMs, endTimeMs, oldestReplyMs,
                                                  candleNow());
    if (!accepted) {
        sLog_Probe("candles.history", "stale reply symbol=" << symbol << " tfMs=" << timeframeMs);
        requestNextCandlePage(); // resume the latest selection after the stale flight
        return;
    }
    if (m_candleBackfill.scanPaused()) {
        sLog_Data("Candle history scan paused: symbol=" << symbol << " tfMs=" << timeframeMs << " endMs=" << endTimeMs);
    }
    // History is merged by time and never touches the live seq stream.
    std::vector<CandleSeriesBuffer::CandleBar> bars;
    bars.reserve(static_cast<size_t>(candles.size()));
    for (const auto& bar : candles) {
        if (bar.timeStartMs <= 0 || bar.timeStartMs > endTimeMs ||
            (!chart::candleHistoryFromMemory(timeframeMs) && bar.timeStartMs < startTimeMs))
            continue;
        CandleSeriesBuffer::CandleBar out;
        out.timeStartMs = bar.timeStartMs;
        out.timeEndMs = bar.timeEndMs;
        out.open = bar.open;
        out.high = bar.high;
        out.low = bar.low;
        out.close = bar.close;
        out.volume = bar.volume;
        out.isClosed = bar.isClosed;
        bars.push_back(out);
    }
    qint64 coverStartMs = 0, coverEndMs = 0;
    if (!m_candleBackfill.acceptedCoverage(oldestReplyMs, coverStartMs, coverEndMs))
        coverStartMs = coverEndMs = 0;
    m_candleBuffer->applyHistory(symbol, timeframeMs, bars, coverStartMs, coverEndMs);
    if (const qint64 liveFromMs = m_candleBackfill.acceptedLiveFromMs())
        m_candleBuffer->openLiveCoverage(symbol, timeframeMs, liveFromMs);
    sLog_Probe("candles.history", "applied symbol=" << symbol << " tfMs=" << timeframeMs << " t=[" << startTimeMs
                                                    << ".." << endTimeMs << "]"
                                                    << " count=" << candles.size() << " covered=[" << coverStartMs << ".." << coverEndMs << ")");
    requestNextCandlePage(); // merge first so the next page sees the new coverage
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
