#include "CandleStreamController.hpp"
#include "SentinelLogging.hpp"
#include <utility>

CandleStreamController::CandleStreamController(
    SentinelStreamClient& client, std::function<bool(const std::string&, const char*)> permitted,
    std::function<bool(const QString&)> reconnectPermitted, std::function<qint64()> clock, QObject* bufferParent)
    : m_client(client), m_permitted(std::move(permitted)), m_reconnectPermitted(std::move(reconnectPermitted)),
      m_clock(std::move(clock)), m_candleBuffer(std::make_unique<CandleSeriesBuffer>(bufferParent))
{
    m_candleBackfillTimer.setSingleShot(true);
    m_candleBackfillTimer.setInterval(100);
    connect(&m_candleBackfillTimer, &QTimer::timeout, this, &CandleStreamController::requestNextCandlePage);
}

void CandleStreamController::onConnected() {
    // Candle seq numbers restart with every server session.
    advanceCandleDeliveryGeneration();
    if (m_candleBuffer) m_candleBuffer->resetSequences();
    if (!m_candleSymbol.isEmpty() && m_reconnectPermitted(m_candleSymbol))
        m_client.selectLiveCandle(m_candleSymbol.toStdString(), m_candleTimeframeMs);
    m_candleBackfill.requestRefresh();
}

void CandleStreamController::resumeHistory() {
    requestNextCandlePage();
}

void CandleStreamController::beginDisconnect() {
    advanceCandleDeliveryGeneration();
}

void CandleStreamController::stopHistory() {
    m_candleHistoryReady = false;
    m_candleBackfillTimer.stop();
}

void CandleStreamController::finishDisconnect() {
    m_candleBackfill.disconnect();
    if (m_candleBuffer) m_candleBuffer->endLiveCoverage();
}

void CandleStreamController::onCandleHistoryFailed(const QString& symbol) {
    if (m_candleBackfill.fail(symbol, candleNow()))
        requestNextCandlePage();
}

void CandleStreamController::onCandleHistoryWarming(const QString& symbol, int64_t timeframeMs,
                                                  int64_t startMs, int64_t endMs) {
    if (m_candleBackfill.warming(symbol, timeframeMs, startMs, endMs, candleNow()))
        requestNextCandlePage();
}

void CandleStreamController::setCandleHistoryViewport(const QString& symbol, int64_t timeframeMs,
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
        const bool permitted = symbol.isEmpty() || m_permitted(symbol.toStdString(), "candle selection");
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

void CandleStreamController::advanceCandleDeliveryGeneration() {
    m_client.setCandleDeliveryGeneration(++m_candleDeliveryGeneration);
}

CandleBackfillState::Loaded CandleStreamController::candleLoaded() const {
    static const CandleCoverage kNoCoverage;
    const CandleCoverage* coverage = m_candleBuffer->coverage(m_candleSymbol, m_candleTimeframeMs);
    return {coverage ? *coverage : kNoCoverage, m_candleBuffer->oldestTimeMs(m_candleSymbol, m_candleTimeframeMs),
            m_candleBuffer->historyCapacityReached(m_candleSymbol, m_candleTimeframeMs)};
}

void CandleStreamController::requestNextCandlePage() {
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
    if (!m_permitted(request->symbol.toStdString(), "candle history")) return;
    m_client.requestCandleHistory(request->symbol.toStdString(), request->timeframeMs, request->endMs, request->limit);
}

void CandleStreamController::onCandleBarUpdateReceived(const QString &symbol, int64_t timeframeMs, int64_t, int64_t seq,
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

void CandleStreamController::onCandleBarClosedReceived(const QString &symbol, int64_t timeframeMs, int64_t, int64_t seq,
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

void CandleStreamController::onCandleHistoryReceived(const QString &symbol, int64_t timeframeMs, int64_t startTimeMs,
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
