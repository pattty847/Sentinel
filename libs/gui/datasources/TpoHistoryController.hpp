// GUI-thread owner of TPO history selection, pager generations, page sends/cancels,
// replies/failures and the 5 s pacing timer. Selection starts or deduplicates paging;
// completion stops the timer. Disconnect drops local state and stops the timer:
// the server session is gone, so there is no wire cancel. The adapter calls this
// before publishing connectionStatusChanged(false). Each outbound page consults
// the adapter's symbolPermitted guard; transport and clock outlive this controller.
#pragma once
#include "../render/TpoHistoryPager.hpp"
#include "../../core/protocol/SentinelStreamClient.hpp"
#include <QObject>
#include <QTimer>
#include <functional>

class TpoHistoryController : public QObject {
    Q_OBJECT
public:
    TpoHistoryController(SentinelStreamClient& client,
                         std::function<bool(const std::string&, const char*)> permitted,
                         std::function<qint64()> clock);
    void requestTpoSelection(const QString& symbol, int64_t timeframeMs, int sessionType, int sessions);
    void onChunk(const QString& symbol, const QString& requestId, qint64 timeframeMs,
                 int sessionType, qint64 lastEndMs, int columns);
    void onFailure(const QString& symbol, const QString& requestId, const QString& message);
    void onDisconnected();

private:
    friend struct TpoHistoryControllerTest;
    void sendPage(const std::optional<tpo::HistoryPager::Request>& request);
    SentinelStreamClient& m_client;
    std::function<bool(const std::string&, const char*)> m_permitted;
    std::function<qint64()> m_clock;
    tpo::HistoryPager m_tpoPager;
    QTimer m_timer;
};
