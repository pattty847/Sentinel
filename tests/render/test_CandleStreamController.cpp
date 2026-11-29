// Exercise the candle owner with a real client's serialized queue, no data source
// or socket. Injected time and explicit timer delivery keep retry boundaries deterministic.
#include <gtest/gtest.h>
#include "datasources/CandleStreamController.hpp"
#include <QCoreApplication>
#include <QStringList>

// Reuse the client's existing candle-test friendship solely to drain its strand
// and inspect outbound wire messages; production transport needs no new test API.
struct CandleDataSourceTest {
    static std::vector<nlohmann::json> drain(SentinelStreamClient& client) {
        client.m_ioc.restart();
        client.m_ioc.poll();
        std::vector<nlohmann::json> messages;
        while (!client.m_writeQueue.empty()) {
            messages.push_back(nlohmann::json::parse(client.m_writeQueue.front()));
            client.m_writeQueue.pop_front();
        }
        return messages;
    }
};

struct CandleStreamControllerTest : testing::Test {
    using Json = nlohmann::json;
    static constexpr qint64 minute = 60'000;
    int argc = 1;
    char name[24] = "candle-controller-test";
    char* argv[2] = {name, nullptr};
    QCoreApplication app{argc, argv};
    SentinelStreamClient client{"127.0.0.1", "1"};
    QObject bufferParent;
    qint64 now = 1010 * minute + 30'000;
    bool permitted = true, reconnectPermitted = true;
    QStringList permissionChecks, reconnectChecks;
    CandleStreamController candles{client,
        [this](const std::string& symbol, const char* operation) {
            permissionChecks.push_back(QString::fromStdString(symbol) + ":" + operation);
            return permitted;
        },
        [this](const QString& symbol) { reconnectChecks.push_back(symbol); return reconnectPermitted; },
        [this] { return now; }, &bufferParent};

    std::vector<Json> drain() { return CandleDataSourceTest::drain(client); }
    void select(const QString& symbol = "BTC-USD", qint64 from = 1000, qint64 to = 1010) {
        candles.setCandleHistoryViewport(symbol, minute, from * minute, to * minute);
    }
    quint64 generation() const { return candles.m_candleDeliveryGeneration; }
    bool timerActive() const { return candles.m_candleBackfillTimer.isActive(); }
    int timerInterval() const { return candles.m_candleBackfillTimer.interval(); }
    qint64 retryDelay() const { return candles.m_candleBackfill.retryDelayMs(candles.candleLoaded(), now); }
    void fireTimer() { ASSERT_TRUE(QMetaObject::invokeMethod(&candles.m_candleBackfillTimer, "timeout", Qt::DirectConnection)); }
    static SentinelStreamClient::CandleBar bar(qint64 bucket, double close) {
        SentinelStreamClient::CandleBar result;
        result.timeStartMs = bucket * minute;
        result.timeEndMs = (bucket + 1) * minute;
        result.open = result.high = result.low = result.close = close;
        result.volume = 1;
        return result;
    }
    void live(quint64 delivery, qint64 seq, double close, bool closed = false,
              const QString& symbol = "BTC-USD", qint64 tf = minute, qint64 bucket = 1010) {
        if (closed)
            candles.onCandleBarClosedReceived(symbol, tf, bucket * minute, seq, bar(bucket, close), delivery);
        else
            candles.onCandleBarUpdateReceived(symbol, tf, bucket * minute, seq, bar(bucket, close), delivery);
    }
    std::vector<CandleSeriesBuffer::CandleBar> cached(const QString& symbol = "BTC-USD") const {
        std::vector<CandleSeriesBuffer::CandleBar> bars;
        candles.candleBuffer()->getVisibleSlice(symbol, minute, 990 * minute, 1020 * minute, bars);
        return bars;
    }
    const CandleCoverage* coverage(const QString& symbol = "BTC-USD") const {
        return candles.candleBuffer()->coverage(symbol, minute);
    }
    static qint64 start(const Json& request) {
        return request.at("end_time_ms").get<qint64>() -
            request.at("limit").get<int>() * request.at("timeframe_ms").get<qint64>();
    }
    void warming(const Json& request) {
        candles.onCandleHistoryWarming(QString::fromStdString(request.at("symbol").get<std::string>()),
            request.at("timeframe_ms"), start(request), request.at("end_time_ms"));
    }
    void reply(const Json& request, const QVector<SentinelStreamClient::CandleBar>& bars) {
        candles.onCandleHistoryReceived(QString::fromStdString(request.at("symbol").get<std::string>()),
            request.at("timeframe_ms"), start(request), request.at("end_time_ms"), bars);
    }
    void disconnect() {
        candles.beginDisconnect();
        candles.stopHistory();
        candles.finishDisconnect();
    }
};

TEST_F(CandleStreamControllerTest, ConnectAndDisconnectAdvanceGenerationAndDropStaleBars) {
    select("BTC-USD", 0, 0); // live selection is independent of history readiness
    const auto selected = generation();
    ASSERT_GT(selected, 0u);
    auto messages = drain();
    ASSERT_EQ(messages.size(), 1u);
    EXPECT_EQ(messages.front().at("selection"), selected);
    EXPECT_EQ(candles.candleBuffer()->parent(), &bufferParent);
    EXPECT_EQ(bufferParent.findChild<CandleSeriesBuffer*>(), candles.candleBuffer());
    live(selected, 100, 1);
    ASSERT_EQ(cached().size(), 1u);
    candles.onConnected();
    EXPECT_EQ(generation(), selected + 1);
    messages = drain();
    ASSERT_EQ(messages.size(), 1u);
    EXPECT_EQ(messages.front().at("selection"), generation());
    EXPECT_EQ(reconnectChecks, QStringList{"BTC-USD"});
    live(selected, 101, 99);
    live(selected, 102, 99, true);
    EXPECT_EQ(cached().front().close, 1);
    EXPECT_FALSE(cached().front().isClosed);
    live(generation(), 1, 2); // a new server session restarts sequence numbers
    EXPECT_EQ(cached().front().close, 2);
    const auto connected = generation();
    candles.beginDisconnect();
    EXPECT_EQ(generation(), connected + 1);
    live(connected, 2, 99);
    live(connected, 3, 99, true);
    EXPECT_EQ(cached().front().close, 2);
    EXPECT_FALSE(cached().front().isClosed);
    candles.stopHistory();
    candles.finishDisconnect();
    EXPECT_EQ(coverage()->liveFromMs(), 0);
    EXPECT_FALSE(coverage()->covers(1012 * minute));
}

TEST_F(CandleStreamControllerTest, LiveBarsRequireMatchingSymbolTimeframeAndGeneration) {
    select("BTC-USD", 0, 0);
    for (bool closed : {false, true}) {
        live(generation(), 1, 99, closed, "ETH-USD");
        live(generation(), 1, 99, closed, "BTC-USD", 2 * minute);
        live(generation(), 1, 99, closed, "BTC-USD", 0);
        live(generation() - 1, 1, 99, closed);
    }
    EXPECT_TRUE(cached().empty());
    EXPECT_TRUE(cached("ETH-USD").empty());
    live(generation(), 1, 2);
    live(generation(), 2, 3, true);
    ASSERT_EQ(cached().size(), 1u);
    EXPECT_EQ(cached().front().close, 3);
    EXPECT_TRUE(cached().front().isClosed);
}

TEST_F(CandleStreamControllerTest, SelectionChangeEndsLiveCoverageAndRefreshesCachedSeries) {
    select();
    auto messages = drain();
    ASSERT_EQ(messages.size(), 2u);
    reply(messages.back(), {bar(990, 1), bar(1009, 1)});
    ASSERT_TRUE(drain().empty());
    live(generation(), 100, 2, true, "BTC-USD", minute, 1009);
    ASSERT_NE(coverage(), nullptr);
    EXPECT_TRUE(coverage()->covers(1012 * minute));
    select("ETH-USD", 0, 0);
    EXPECT_EQ(coverage()->liveFromMs(), 0);
    EXPECT_FALSE(coverage()->covers(1012 * minute));
    drain();
    now += 100;
    select();
    messages = drain();
    ASSERT_EQ(messages.size(), 2u);
    EXPECT_EQ(messages.back().at("type"), "candle_history_request");
    EXPECT_EQ(messages.back().at("end_time_ms"), 1010 * minute);
    reply(messages.back(), {bar(990, 3), bar(1009, 3)});
    ASSERT_EQ(cached().size(), 2u);
    EXPECT_EQ(cached().back().close, 3); // refresh can correct the old live-owned bar
}

TEST_F(CandleStreamControllerTest, ConnectRefreshWaitsForExplicitHistoryResume) {
    select();
    auto messages = drain();
    ASSERT_EQ(messages.size(), 2u);
    reply(messages.back(), {bar(990, 1), bar(1009, 1)});
    ASSERT_TRUE(drain().empty());
    now += 100;
    candles.onConnected();
    messages = drain();
    ASSERT_EQ(messages.size(), 1u);
    EXPECT_EQ(messages.front().at("type"), "candle_live_select");
    candles.resumeHistory();
    messages = drain();
    ASSERT_EQ(messages.size(), 1u);
    EXPECT_EQ(messages.front().at("type"), "candle_history_request");
    EXPECT_EQ(messages.front().at("end_time_ms"), 1010 * minute);
}

TEST_F(CandleStreamControllerTest, WarmingHoldsAndResendsTheSameRequestAfterViewportMoves) {
    select();
    const auto messages = drain();
    ASSERT_EQ(messages.size(), 2u);
    const auto request = messages.back();
    warming(request);
    ASSERT_TRUE(timerActive());
    EXPECT_EQ(timerInterval(), 2000);
    EXPECT_EQ(retryDelay(), 2000);
    EXPECT_TRUE(drain().empty());
    select("BTC-USD", 800, 810);
    now += 1999;
    candles.resumeHistory();
    EXPECT_TRUE(drain().empty());
    EXPECT_EQ(retryDelay(), 1);
    now += 1;
    fireTimer();
    const auto resent = drain();
    ASSERT_EQ(resent.size(), 1u);
    EXPECT_EQ(resent.front(), request);
    EXPECT_FALSE(timerActive());
    EXPECT_TRUE(cached().empty()); // warming never manufactures coverage or bars
}

TEST_F(CandleStreamControllerTest, FailedRequestRetriesOnlyAfterBackoff) {
    select();
    const auto messages = drain();
    ASSERT_EQ(messages.size(), 2u);
    const auto request = messages.back();
    candles.onCandleHistoryFailed("ETH-USD");
    EXPECT_FALSE(timerActive());
    candles.onCandleHistoryFailed("BTC-USD");
    ASSERT_TRUE(timerActive());
    EXPECT_EQ(timerInterval(), 2000);
    EXPECT_EQ(retryDelay(), 2000);
    now += 1999;
    candles.resumeHistory();
    EXPECT_TRUE(drain().empty());
    now += 1;
    fireTimer();
    auto resent = drain();
    ASSERT_EQ(resent.size(), 1u);
    EXPECT_EQ(resent.front(), request);
    EXPECT_FALSE(timerActive());
    candles.onCandleHistoryFailed("BTC-USD");
    EXPECT_EQ(retryDelay(), 2000); // failure backoff is fixed, not exponential
    now += 2000;
    fireTimer();
    resent = drain();
    ASSERT_EQ(resent.size(), 1u);
    EXPECT_EQ(resent.front(), request);
}

TEST_F(CandleStreamControllerTest, DisconnectStopsRetryTimerAndEndsCoverage) {
    select();
    const auto messages = drain();
    ASSERT_EQ(messages.size(), 2u);
    live(generation(), 1, 2);
    warming(messages.back());
    ASSERT_TRUE(timerActive());
    disconnect();
    EXPECT_FALSE(timerActive());
    EXPECT_EQ(coverage()->liveFromMs(), 0);
    EXPECT_FALSE(coverage()->covers(1012 * minute));
    now += 2000;
    candles.resumeHistory();
    EXPECT_TRUE(drain().empty());
    candles.onConnected();
    auto reconnect = drain();
    ASSERT_EQ(reconnect.size(), 1u);
    candles.resumeHistory();
    EXPECT_TRUE(drain().empty()); // wait for the consumer to redeclare its viewport
    select();
    reconnect = drain();
    ASSERT_EQ(reconnect.size(), 1u);
    EXPECT_EQ(reconnect.front().at("type"), "candle_history_request");
}

TEST_F(CandleStreamControllerTest, GateBlocksRefusedSelectionHistoryAndReconnect) {
    permitted = false;
    select("REFUSED");
    auto messages = drain();
    ASSERT_EQ(messages.size(), 1u);
    EXPECT_EQ(messages.front().at("type"), "candle_live_select");
    EXPECT_EQ(messages.front().at("symbol"), ""); // withdraw the old live selection
    EXPECT_EQ(permissionChecks, (QStringList{"REFUSED:candle selection", "REFUSED:candle history"}));
    reconnectPermitted = false;
    candles.onConnected();
    EXPECT_TRUE(drain().empty());
    EXPECT_EQ(reconnectChecks, QStringList{"REFUSED"});
    disconnect();
    permitted = reconnectPermitted = true;
    candles.onConnected();
    messages = drain();
    ASSERT_EQ(messages.size(), 1u);
    EXPECT_EQ(messages.front().at("symbol"), "REFUSED");
    select("BTC-USD");
    messages = drain();
    ASSERT_EQ(messages.size(), 2u);
    EXPECT_EQ(messages.front().at("symbol"), "BTC-USD");
    EXPECT_EQ(messages.back().at("symbol"), "BTC-USD");
}
