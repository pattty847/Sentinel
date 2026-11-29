// GUI-thread owner of candle series, selection, delivery generation, backfill and retry timer.
// Lifecycle: selection -> live select + backfill pages; connect -> new generation,
// sequence reset, reselect, refresh; disconnect -> new generation, stop, end coverage.
// The adapter preserves ordering: books connect before onConnected(), and resumeHistory()
// follows connectionStatusChanged(true), whose consumers may run synchronously. Disconnect
// calls beginDisconnect() before flow teardown, stopHistory() after flow teardown, and
// finishDisconnect() after books disconnect. The clock and buffer's QObject parent stay
// on the adapter; permission callbacks keep its agent-host gate at each outbound request.
#pragma once

#include "CandleSeriesBuffer.hpp"
#include "CandleBackfillState.hpp"
#include "../../core/protocol/SentinelStreamClient.hpp"
#include <QObject>
#include <QTimer>
#include <functional>
#include <memory>

class CandleStreamController : public QObject {
    Q_OBJECT
public:
    CandleStreamController(SentinelStreamClient& client,
                           std::function<bool(const std::string&, const char*)> permitted,
                           std::function<bool(const QString&)> reconnectPermitted,
                           std::function<qint64()> clock, QObject* bufferParent);
    CandleSeriesBuffer* candleBuffer() const { return m_candleBuffer.get(); }
    void setCandleHistoryViewport(const QString& symbol, int64_t timeframeMs, qint64 startMs, qint64 endMs);
    void onConnected();
    void resumeHistory();
    void beginDisconnect();
    void stopHistory();
    void finishDisconnect();
    void onCandleBarUpdateReceived(const QString& symbol, int64_t timeframeMs, int64_t bucketStartMs, int64_t seq,
                                  const SentinelStreamClient::CandleBar& bar, quint64 deliveryGeneration);
    void onCandleBarClosedReceived(const QString& symbol, int64_t timeframeMs, int64_t bucketStartMs, int64_t seq,
                                  const SentinelStreamClient::CandleBar& bar, quint64 deliveryGeneration);
    void onCandleHistoryReceived(const QString& symbol, int64_t timeframeMs, int64_t startTimeMs, int64_t endTimeMs,
                                const QVector<SentinelStreamClient::CandleBar>& candles);
    void onCandleHistoryFailed(const QString& symbol);
    void onCandleHistoryWarming(const QString& symbol, int64_t timeframeMs, int64_t startMs, int64_t endMs);

private:
    friend struct CandleDataSourceTest;
    friend struct CandleStreamControllerTest;
    void requestNextCandlePage();
    CandleBackfillState::Loaded candleLoaded() const;
    qint64 candleNow() const { return m_clock(); }
    void advanceCandleDeliveryGeneration();
    SentinelStreamClient& m_client;
    std::function<bool(const std::string&, const char*)> m_permitted;
    std::function<bool(const QString&)> m_reconnectPermitted;
    std::function<qint64()> m_clock;
    std::unique_ptr<CandleSeriesBuffer> m_candleBuffer;
    CandleBackfillState m_candleBackfill;
    QTimer m_candleBackfillTimer;
    QString m_candleSymbol;
    int64_t m_candleTimeframeMs = 0;
    bool m_candleHistoryReady = false;
    quint64 m_candleDeliveryGeneration = 0;
};
