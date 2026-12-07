#pragma once
#include "IGridDataSource.hpp"
#include "CandleStreamController.hpp"
#include "FlowStreamController.hpp"
#include "ProfileStreamController.hpp"
#include "TpoHistoryController.hpp"
#include "../models/MarketHealth.hpp"
#include <QDateTime>
#include <QTimer>
#include "OrderBookReplicaManager.hpp"
#include "../../core/protocol/SentinelStreamClient.hpp"
#include "../config/GuiConfigStore.hpp"

class RemoteGridDataSource : public IGridDataSource {
    Q_OBJECT
    Q_PROPERTY(QObject* candleBuffer READ candleBuffer CONSTANT)
public:
    explicit RemoteGridDataSource(const QString& host, const QString& port,
                                  const QString& caFile = {}, QObject* parent = nullptr);

    void subscribe(const QString& symbol) override;
    void unsubscribe(const QString& symbol) override;
    ~RemoteGridDataSource() override;
    void setFlowViewport(const QString& symbol, int64_t timeframeMs, int64_t startMs, int64_t endMs, int64_t resetAnchorMs = -1, bool rows = false) override;
    void requestTradeHistory(const QString& symbol, int64_t startMs, int64_t endMs, quint64 req) override;
    void subscribeFlowLive(const QString& symbol, int64_t timeframeMs) override;
    void unsubscribeFlowLive() override;
    const FlowSeriesBuffer& flowBuffer(bool summary = false) const {
        return m_flow.flowBuffer(summary);
    }
    ProfileStreamController& profiles() { return m_profiles; }
    void requestTpoSelection(const QString& symbol, int64_t timeframeMs, int sessionType, int sessions) override;
    void setCandleHistoryViewport(const QString& symbol, int64_t timeframeMs,
                                 qint64 startMs, qint64 endMs) override;
    void sendTradeCommand(const trading::TradeCommand& command) override;
    void sendAlgoCommand(const std::string& algoId, const std::string& action, const std::string& symbol,
                         const trading::AlgoParams& params, const std::string& commandId) override;
    bool isConnectionActive() const override { return m_connectionActive; }

    const LiveOrderBook& getDirectLiveOrderBook(const std::string& productId) const override;
    void connectToServer();
    QObject* candleBuffer() const { return m_candles.candleBuffer(); }
    MarketHealth* marketHealth() { return &m_marketHealth; }
    SentinelStreamClient* streamClient() { return &m_client; }
    Q_INVOKABLE bool isBookSnapshotStale(const QString& symbol) const override;

private slots:
    void onSnapshotReceived(const QString& productId, const std::vector<OrderBookLevel>& bids,
                            const std::vector<OrderBookLevel>& asks, double tickSize,
                            quint64 deliveryGeneration, const QString& status, uint64_t bookVersion);
    void onL2UpdateReceived(const QString& productId, const std::vector<BookLevelUpdate>& updates,
                            double tickSize, quint64 deliveryGeneration, uint64_t bookVersion = 0);
    void onTpoSliceReceived(const TpoSlice& slice);
    void onVolumeProfileSliceReceived(const VolumeProfileSlice& slice);
    void onCandleBarUpdateReceived(const QString &symbol, int64_t timeframeMs, int64_t bucketStartMs, int64_t seq,
                                   const SentinelStreamClient::CandleBar &bar, quint64 deliveryGeneration);
    void onCandleBarClosedReceived(const QString &symbol, int64_t timeframeMs, int64_t bucketStartMs, int64_t seq,
                                   const SentinelStreamClient::CandleBar &bar, quint64 deliveryGeneration);
    void onCandleHistoryReceived(const QString &symbol, int64_t timeframeMs, int64_t startTimeMs, int64_t endTimeMs,
                                 const QVector<SentinelStreamClient::CandleBar> &candles);
    void onServerConfigReceived(const ServerConfig& config);
    void onAlgoOrderEventReceived(const trading::AlgoOrderEvent& event);
    void onPnlSnapshotReceived(const trading::PnlSnapshot& snapshot);

private:
    friend struct CandleDataSourceTest;
    friend struct FlowDataSourceTest;
    quint64 subscribeProfileFlowLive(const QString& symbol);
    void onL2UpdateReceivedAt(const QString& productId, const std::vector<BookLevelUpdate>& updates,
                              double tickSize, quint64 deliveryGeneration, qint64 nowMs,
                              uint64_t bookVersion = 0);
    qint64 candleNow() const { return QDateTime::currentMSecsSinceEpoch() + m_candleClockOffsetMs; }
    MarketHealth m_marketHealth;
    SentinelStreamClient m_client;
    OrderBookReplicaManager m_books; // Destroy replicas before their client and health dependencies.
    CandleStreamController m_candles; // Destroy candles before their client dependency.
    // Destroy/join flow before candles, books, and their shared stream client.
    FlowStreamController m_flow;
    ProfileStreamController m_profiles; // Destroy before the shared chunk service in m_flow.
    TpoHistoryController m_tpoHistory; // Destroy paging/timer before the stream client.
    bool m_connectionActive = false; // GUI-thread mirror of connected/disconnected signals
    qint64 m_candleClockOffsetMs = 0; // tests place the live edge next to their viewport
    ServerConfig m_serverConfig;
};
