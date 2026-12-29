// GUI-thread owner of flow selection, buffers, probe, timers, seconds flights and chunk work.
// Lifecycle: selection -> availability/config gates -> live replay + viewport composition;
// disconnect clears readiness/subscription and stops live. Selection retains only retirement metadata.
// Destroy/join the chunk service before the client or anything its workers touch can die.
// Service publications target this QObject with queued, generation-fenced delivery; no worker reads GUI state.
// The adapter calls onDisconnected() between candles.beginDisconnect() and candles.stopHistory(),
// unsubscribe(symbol) before books.unsubscribe(), and config readiness before publishing server config.
#pragma once
#include "FlowSeriesBuffer.hpp"
#include "FlowTimingProbe.hpp"
#include "flow/FlowChunkClient.hpp"
#include "flow/FlowSecondHistory.hpp"
#include <QElapsedTimer>
#include <QTimer>
#include <functional>

class FlowStreamController : public QObject {
    Q_OBJECT
public:
    FlowStreamController(SentinelStreamClient& client, std::function<bool(const QString&)> permitted,
                         std::function<bool(const QString&)> secondsPermitted,
                         std::function<bool()> connected, std::function<qint64()> clock);
    ~FlowStreamController() override;
    void subscribeFlowLive(const QString& symbol, int64_t timeframeMs);
    void unsubscribeFlowLive();
    void unsubscribe(const QString& symbol);
    void setFlowViewport(const QString& symbol, int64_t timeframeMs, int64_t from, int64_t to,
                         int64_t anchor = -1, bool rows = false);
    // [from,to) is already bucket aligned. An empty range releases the
    // drawing's interest without changing the chart or CVD viewport.
    void setVwapWindow(const QString& symbol, int64_t timeframeMs, int64_t from, int64_t to,
                       int64_t detailFrom = 0, std::vector<int64_t> anchors = {});
    const FlowSeriesBuffer* vwapBuffer() const {
        // A retry allocates its new subscription before the worker has
        // reset and republished the minute summary. Never expose old live
        // values during that interval. The second buffer resets synchronously.
        if (m_flowWork && (!m_flowSubscription ||
            (m_flowTimeframeMs != 1000 && m_vwapSubscription != m_flowSubscription))) return nullptr;
        return m_vwapBuffer.symbol().isEmpty() ? &flowBuffer(true) : &m_vwapBuffer;
    }
    void onDisconnected();
    void onServerConfigReceived();
    void onFlowBarsReceived(SentinelStreamClient::FlowBatchPtr batch);
    void failFlowSeconds(quint64 id, const QString& message);
    void onFlowLiveFailed(quint64 sub, const QString& message);
    void onFlowLiveDropped(quint64 sub, const QString& symbol, int64_t tf);
    const FlowSeriesBuffer& flowBuffer(bool summary = false) const {
        return summary && !m_flowSummary.symbol().isEmpty() ? m_flowSummary : m_flowBuffer;
    }

    sentinel::flow::FlowChunkClient& chunkService() { return *m_flowChunks; }

signals:
    void flowBarsReceived(SentinelStreamClient::FlowBatchPtr batch);

private:
    friend struct FlowDataSourceTest;
    friend struct FlowStreamControllerTest;
    SentinelStreamClient& m_client;
    std::function<bool(const QString&)> m_permitted, m_secondsPermitted;
    std::function<bool()> m_connected;
    std::function<qint64()> m_clock;
    void initializeFlow();
    void requestNextFlowSecondPage();
    void onFlowSeconds(SentinelStreamClient::FlowBatchPtr);
    void publishFlowSeconds();
    sentinel::flow::FlowSecondHistory m_flowSeconds;
    QTimer m_flowSecondsTimer;
    void startFlowLive();
    void refreshFlowView();
    void invalidateVwapHistory();
    FlowSeriesBuffer m_flowBuffer, m_flowSummary, m_vwapBuffer;
    std::pair<int64_t, int64_t> m_vwapWindow{};
    std::optional<sentinel::flow::FlowChunkWant> m_vwapWant;
    quint64 m_vwapSubscription = 0, m_vwapVersion = 0;
    FlowTimingProbe m_flowProbe;
    QTimer m_flowTimer, m_flowViewTimer;
    QElapsedTimer m_flowClock;
    QString m_flowSymbol;
    int64_t m_flowTimeframeMs = 0, m_flowFrom = 0, m_flowTo = 0, m_flowAnchor = -1;
    quint64 m_flowSubscription = 0, m_flowGeneration = 0;
    bool m_flowConfigReady = false, m_flowAvailabilityReady = false, m_flowRows = false;
    int m_flowPan = 0, m_flowRetryMs = 100;
    bool m_flowComposing = false, m_flowDirty = false;
    struct FlowWork;
    std::shared_ptr<FlowWork> m_flowWork;
    // Only retirement metadata survives selection changes; live bars are reset.
    std::map<std::pair<QString, int64_t>, std::shared_ptr<FlowWork>> m_flowOwnership;
    std::deque<std::pair<QString, int64_t>> m_flowOwnershipOrder;
    std::unique_ptr<sentinel::flow::FlowChunkClient> m_flowChunks;
};
