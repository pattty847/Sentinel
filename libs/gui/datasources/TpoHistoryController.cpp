#include "TpoHistoryController.hpp"
#include "SentinelLogging.hpp"
#include <utility>

TpoHistoryController::TpoHistoryController(
    SentinelStreamClient& client, std::function<bool(const std::string&, const char*)> permitted,
    std::function<qint64()> clock)
    : m_client(client), m_permitted(std::move(permitted)), m_clock(std::move(clock))
{
    m_timer.setInterval(5000);
    connect(&m_timer, &QTimer::timeout, this, [this] {
        const auto next = m_tpoPager.onTick(m_clock());
        if (next) sLog_Warning("TPO history page timed out; continuing with the next page");
        sendPage(next);
    });
}

void TpoHistoryController::requestTpoSelection(const QString& symbol, int64_t timeframeMs,
                                               int sessionType, int sessions) {
    // Long sessions (W1, M1) arrive in pages of <= 7 days; pages are sent one at a
    // time (the server rejects more than eight queued overlay history requests).
    const int64_t nowMs = m_clock();
    const auto pages = tpo::historyPages(sessionType, timeframeMs, nowMs, sessions,
                                         tpo::historyPageBudget(sessionType, timeframeMs, sessions));
    const tpo::HistoryPager::Selection selection{symbol.toStdString(), timeframeMs, sessionType, sessions};
    const bool running = m_tpoPager.busy();
    const auto first = m_tpoPager.start(selection, pages, nowMs);
    sLog_Data("TPO history: symbol=" << symbol << " tfMs=" << timeframeMs
              << " session=" << tpo::sessionTypeName(sessionType) << " sessions=" << sessions
              << " pages=" << pages.size()
              << (running && !first ? " (already paging this selection)" : "")
              << " generation=" << m_tpoPager.generation());
    sendPage(first);
}

void TpoHistoryController::sendPage(const std::optional<tpo::HistoryPager::Request>& request) {
    for (const auto& abandoned : m_tpoPager.takeAbandoned()) {
        sLog_Probe("tpo.history", "cancel id=" << abandoned.requestId);
        m_client.cancelTpoHistory(abandoned.symbol, abandoned.requestId);
    }
    if (!request) {
        if (!m_tpoPager.busy()) m_timer.stop();
        return;
    }
    sLog_Probe("tpo.history", "send id=" << request->requestId << " end=" << request->endMs
               << " count=" << request->count << " pending=" << m_tpoPager.pending());
    if (m_permitted(request->symbol, "tpo history"))
        m_client.requestTpoHistory(request->symbol, request->periodMs, request->sessionType,
                                   request->endMs, request->count, request->requestId);
    if (!m_timer.isActive()) m_timer.start();
}

void TpoHistoryController::onChunk(const QString& symbol, const QString& requestId, qint64 timeframeMs,
                                   int sessionType, qint64 lastEndMs, int columns) {
    sLog_Probe("tpo.history", "reply id=" << requestId << " lastEnd=" << lastEndMs
               << " columns=" << columns);
    sendPage(m_tpoPager.onChunk(symbol.toStdString(), requestId.toStdString(),
                               timeframeMs, sessionType, m_clock()));
}

void TpoHistoryController::onFailure(const QString& symbol, const QString& requestId, const QString& message) {
    sLog_Warning("TPO history page failed: symbol=" << symbol << " id=" << requestId
                 << " message=" << message);
    sendPage(m_tpoPager.onError(requestId.toStdString(), m_clock()));
}

void TpoHistoryController::onDisconnected() {
    m_tpoPager.cancel();
    m_timer.stop();
}
