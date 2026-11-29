// In-memory transport harness: drain the real client's serialized outgoing queue
// instead of opening a socket, and deliver fake replies. Time and timer delivery
// are explicit, so timeout boundaries do not depend on the machine's speed.
#include <gtest/gtest.h>
#include "datasources/TpoHistoryController.hpp"
#include <QCoreApplication>
#include <QStringList>

// Reuse the existing overlay wire-test peer; production transport is unchanged.
struct TradeOverlayWireTest {
    static std::vector<nlohmann::json> drain(SentinelStreamClient& client) {
        client.m_ioc.restart();
        client.m_ioc.poll();
        std::vector<nlohmann::json> out;
        while (!client.m_writeQueue.empty()) {
            out.push_back(nlohmann::json::parse(client.m_writeQueue.front()));
            client.m_writeQueue.pop_front();
        }
        return out;
    }
};

struct TpoHistoryControllerTest : testing::Test {
    using Json = nlohmann::json;
    static constexpr qint64 day = 86'400'000, period = 1'800'000;
    int argc = 1;
    char name[24] = "tpo-controller-test";
    char* argv[2] = {name, nullptr};
    QCoreApplication app{argc, argv};
    SentinelStreamClient client{"127.0.0.1", "1"};
    qint64 now = 20'000 * day + 10 * period;
    bool permitted = true;
    QStringList permissionChecks;
    TpoHistoryController history{client,
        [this](const std::string& symbol, const char* operation) {
            permissionChecks.push_back(QString::fromStdString(symbol) + ":" + operation);
            return permitted;
        }, [this] { return now; }};

    std::vector<Json> drain() { return TradeOverlayWireTest::drain(client); }
    void select(const QString& symbol = "BTC-USD", int sessions = 3,
                qint64 tf = period, int session = 4) {
        history.requestTpoSelection(symbol, tf, session, sessions);
    }
    bool busy() const { return history.m_tpoPager.busy(); }
    bool timerActive() const { return history.m_timer.isActive(); }
    int interval() const { return history.m_timer.interval(); }
    uint64_t generation() const { return history.m_tpoPager.generation(); }
    int failures() const { return history.m_tpoPager.failures(); }
    void tick() { ASSERT_TRUE(QMetaObject::invokeMethod(&history.m_timer, "timeout", Qt::DirectConnection)); }
    void chunk(const Json& request) {
        history.onChunk(QString::fromStdString(request.at("symbol").get<std::string>()),
                        QString::fromStdString(request.at("request_id").get<std::string>()),
                        request.at("timeframe_ms"), request.at("session_type"), request.at("end_time"), 0);
    }
    void fail(const Json& request) {
        history.onFailure(QString::fromStdString(request.at("symbol").get<std::string>()),
                          QString::fromStdString(request.at("request_id").get<std::string>()), "refused");
    }
};

TEST_F(TpoHistoryControllerTest, SelectionSendsExactlyOnePageAndWaitsForItsChunk) {
    EXPECT_FALSE(timerActive());
    select();
    auto sent = drain();
    ASSERT_EQ(sent.size(), 1u);
    EXPECT_EQ(sent[0], (Json{{"type", "tpo_history_request"}, {"symbol", "BTC-USD"},
        {"timeframe_ms", period}, {"session_type", 4}, {"end_time", now},
        {"count", 10}, {"request_id", "tpo-1-0"}}));
    EXPECT_TRUE(busy());
    EXPECT_TRUE(timerActive());
    EXPECT_EQ(interval(), 5000);
    now += 5000;
    tick();
    EXPECT_TRUE(drain().empty());
    chunk(sent[0]);
    sent = drain();
    ASSERT_EQ(sent.size(), 1u);
    EXPECT_EQ(sent[0].at("end_time"), 20'000 * day);
    EXPECT_EQ(sent[0].at("count"), 48);
    EXPECT_EQ(sent[0].at("request_id"), "tpo-1-1");
}

TEST_F(TpoHistoryControllerTest, SameSelectionWhilePagingIsANoop) {
    select();
    const auto first = drain();
    ASSERT_EQ(first.size(), 1u);
    now += 5000;
    select();
    EXPECT_TRUE(drain().empty());
    EXPECT_EQ(generation(), 1u);
    EXPECT_TRUE(timerActive());
    chunk(first[0]);
    const auto next = drain();
    ASSERT_EQ(next.size(), 1u);
    EXPECT_EQ(next[0].at("request_id"), "tpo-1-1");
}

TEST_F(TpoHistoryControllerTest, NewSelectionCancelsOldPageBeforeSendingAndIgnoresOldReplies) {
    select();
    const auto first = drain();
    ASSERT_EQ(first.size(), 1u);
    select("ETH-USD");
    auto sent = drain();
    ASSERT_EQ(sent.size(), 2u);
    EXPECT_EQ(sent[0], (Json{{"type", "tpo_history_cancel"}, {"symbol", "BTC-USD"}, {"request_id", "tpo-1-0"}}));
    EXPECT_EQ(sent[1].at("symbol"), "ETH-USD");
    EXPECT_EQ(sent[1].at("request_id"), "tpo-2-0");
    chunk(first[0]);
    fail(first[0]);
    EXPECT_TRUE(drain().empty());
    EXPECT_TRUE(busy());
    chunk(sent[1]);
    sent = drain();
    ASSERT_EQ(sent.size(), 1u);
    EXPECT_EQ(sent[0].at("request_id"), "tpo-2-1");
}

TEST_F(TpoHistoryControllerTest, FailureSkipsTheFailedPageAndFinishesAtTheLastPage) {
    select("BTC-USD", 2);
    auto sent = drain();
    ASSERT_EQ(sent.size(), 1u);
    fail(sent[0]);
    sent = drain();
    ASSERT_EQ(sent.size(), 1u);
    EXPECT_EQ(sent[0].at("request_id"), "tpo-1-1");
    EXPECT_EQ(sent[0].at("end_time"), 20'000 * day);
    EXPECT_EQ(failures(), 1);
    fail(sent[0]);
    EXPECT_TRUE(drain().empty());
    EXPECT_EQ(failures(), 2);
    EXPECT_FALSE(busy());
    EXPECT_FALSE(timerActive());
}

TEST_F(TpoHistoryControllerTest, FinalChunkStopsTimerAndAnIdleSelectionCanRestart) {
    select("BTC-USD", 1);
    auto sent = drain();
    ASSERT_EQ(sent.size(), 1u);
    chunk(sent[0]);
    EXPECT_TRUE(drain().empty());
    EXPECT_FALSE(busy());
    EXPECT_FALSE(timerActive());
    select("BTC-USD", 1);
    sent = drain();
    ASSERT_EQ(sent.size(), 1u);
    EXPECT_EQ(sent[0].at("request_id"), "tpo-2-0");
    EXPECT_TRUE(timerActive());
}

TEST_F(TpoHistoryControllerTest, DisconnectDropsLocalStateStopsTimerAndSendsNoCancel) {
    select();
    const auto first = drain();
    ASSERT_EQ(first.size(), 1u);
    history.onDisconnected();
    EXPECT_FALSE(busy());
    EXPECT_FALSE(timerActive());
    EXPECT_EQ(generation(), 2u);
    EXPECT_TRUE(drain().empty());
    now += tpo::HistoryPager::kTimeoutMs;
    tick();
    chunk(first[0]);
    fail(first[0]);
    EXPECT_TRUE(drain().empty());
    select();
    const auto restarted = drain();
    ASSERT_EQ(restarted.size(), 1u);
    EXPECT_EQ(restarted[0].at("request_id"), "tpo-3-0");
}

TEST_F(TpoHistoryControllerTest, GuardBlocksRefusedSymbolsOnInitialAndFollowingPages) {
    permitted = false;
    select("REFUSED");
    EXPECT_TRUE(drain().empty());
    EXPECT_EQ(permissionChecks, (QStringList{"REFUSED:tpo history"}));
    history.onDisconnected();
    permitted = true;
    select();
    const auto first = drain();
    ASSERT_EQ(first.size(), 1u);
    permitted = false;
    chunk(first[0]);
    EXPECT_TRUE(drain().empty());
    EXPECT_EQ(permissionChecks.back(), "BTC-USD:tpo history");
    EXPECT_EQ(permissionChecks.size(), 3);
}

TEST_F(TpoHistoryControllerTest, TimeoutCancelsOnlyAtDeadlineAndStopsAfterLastPage) {
    select("BTC-USD", 2);
    auto sent = drain();
    ASSERT_EQ(sent.size(), 1u);
    now += tpo::HistoryPager::kTimeoutMs - 1;
    tick();
    EXPECT_TRUE(drain().empty());
    ++now;
    tick();
    sent = drain();
    ASSERT_EQ(sent.size(), 2u);
    EXPECT_EQ(sent[0].at("type"), "tpo_history_cancel");
    EXPECT_EQ(sent[0].at("request_id"), "tpo-1-0");
    EXPECT_EQ(sent[1].at("request_id"), "tpo-1-1");
    EXPECT_TRUE(timerActive());
    now += tpo::HistoryPager::kTimeoutMs;
    tick();
    sent = drain();
    ASSERT_EQ(sent.size(), 1u);
    EXPECT_EQ(sent[0].at("type"), "tpo_history_cancel");
    EXPECT_EQ(sent[0].at("request_id"), "tpo-1-1");
    EXPECT_FALSE(busy());
    EXPECT_FALSE(timerActive());
}

TEST_F(TpoHistoryControllerTest, EmptyPagePlanStopsTimerAndCancelsSupersededPage) {
    select();
    ASSERT_EQ(drain().size(), 1u);
    select("BTC-USD", 0);
    const auto sent = drain();
    ASSERT_EQ(sent.size(), 1u);
    EXPECT_EQ(sent[0].at("type"), "tpo_history_cancel");
    EXPECT_FALSE(busy());
    EXPECT_FALSE(timerActive());
}
