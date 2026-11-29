// Characterize the actual Session handlers without sockets or provider I/O.
#include "CandleWireFixture.hpp"
#include <gtest/gtest.h>

// Narrow test-only access to the REST cache: explicit instantiation permits a
// private member pointer without changing the production class or its layout.
// Seed both flag values so replacing the REST flag with wall time is observable.
auto& restCache(CoinbaseRestClient& client);
template<auto Member> struct RestCacheAccess {
    friend auto& restCache(CoinbaseRestClient& client) { return client.*Member; }
};
template struct RestCacheAccess<&CoinbaseRestClient::m_history>;
auto& restSeries(CandleHistoryCache& cache);
template<auto Member> struct RestSeriesAccess {
    friend auto& restSeries(CandleHistoryCache& cache) { return cache.*Member; }
};
template struct RestSeriesAccess<&CandleHistoryCache::m_series>;

struct HeatmapChunkWireTest {
    static auto& state(Session& session, int64_t tf) {
        return session.candleStates_.at("BTC-USD|" + std::to_string(tf));
    }
    static void restReply(SentinelStreamServer& server) {
        server.m_running = true;
        server.m_historyWorkers = std::make_unique<net::thread_pool>(1);
    }
    static void drainRest(SentinelStreamServer& server) { server.m_historyWorkers->join(); }
    static void refuseBusy(SentinelStreamServer& server, bool busy) { server.m_tradeHistoryBusy = busy; }
    static void refuseBytes(Session& session, bool busy) {
        session.chunkBytes_ = busy ? Session::kMaxChunkBytes : 0;
    }
};

namespace {
OHLCVBar sample(int64_t start, bool closed = false) {
    return {start, 10.25, 12.5, 9.75, 11.125, 3.5, 7, closed};
}
Json expectedItem(int64_t start, int64_t tf, bool closed) {
    return {{"time_start_ms", start}, {"time_end_ms", start + tf},
        {"open", 10.25}, {"high", 12.5}, {"low", 9.75}, {"close", 11.125},
        {"volume", 3.5}, {"is_closed", closed}};
}
Json expectedFrame(const char* type, int64_t tf, int64_t start, int64_t seq, bool closed,
                   uint64_t selection = 0) {
    Json frame = {{"type", type}, {"schema_version", 2}, {"symbol", "BTC-USD"},
        {"timeframe_ms", tf}, {"bucket_start_ms", start}, {"seq", seq},
        {"candle", expectedItem(start, tf, closed)}};
    if (tf >= 60000) frame["selection"] = selection;
    return frame;
}
Json expectedHistory(int64_t tf, int64_t start, int64_t end, Json candles) {
    return {{"type", "candle_history_chunk"}, {"schema_version", 2}, {"symbol", "BTC-USD"},
        {"timeframe_ms", tf}, {"start_time_ms", start}, {"end_time_ms", end},
        {"candles", std::move(candles)}};
}
struct CandleCharacterization : testing::Test {
    int argc = 1;
    char name[24] = "candle-characterization";
    char* argv[2] = {name, nullptr};
    QCoreApplication app{argc, argv};
    ServerConfig config = [] {
        ServerConfig cfg;
        cfg.chart.timeframesMs = {100, 1000, 60000, 300000};
        return cfg;
    }();
    ServerDataModel model{config};
    Authenticator auth{"/private/tmp/sentinel-candle-no-credentials"};
    SentinelStreamServer server{model, auth, config, 0};
    std::vector<std::string> frames;
    std::shared_ptr<Session> session = RecordingServerStopTest::offline(
        server, model, [this](std::string frame) { frames.push_back(std::move(frame)); });
    void history(int64_t tf, int64_t end, int limit) {
        RecordingServerStopTest::offlineMessage(*session, {{"type", "candle_history_request"},
            {"symbol", "BTC-USD"}, {"timeframe_ms", tf}, {"end_time_ms", end}, {"limit", limit}});
    }
    void expectOnly(const Json& expected) {
        ASSERT_EQ(frames.size(), 1u);
        EXPECT_EQ(frames.front(), expected.dump()); // all fields, types, ordering and bytes
        frames.clear();
    }
    void select(int64_t tf, uint64_t generation) {
        RecordingServerStopTest::offlineSelect(*session, "BTC-USD", tf, generation);
        frames.clear();
    }
};

TEST_F(CandleCharacterization, WarmingStatusOnlyWhileWarming) {
    model.setCandleHistoryWarming({"BTC-USD"});
    for (const int64_t tf : {100, 1000}) {
        history(tf, 1000, 2);
        auto expected = expectedHistory(tf, std::max<int64_t>(0, 1000 - tf * 2), 1000, Json::array());
        expected["status"] = "warming";
        expectOnly(expected);
    }
    model.onCandleHistoryRestored("BTC-USD", std::nullopt);
    history(1000, 1000, 2);
    expectOnly(expectedHistory(1000, 0, 1000, Json::array()));
}

TEST_F(CandleCharacterization, RamHistoryUsesWallClockInsteadOfStoredClosedFlag) {
    const auto now = QDateTime::currentMSecsSinceEpoch();
    const int64_t past = (now / 1000 - 86400) * 1000;
    const int64_t future = (now / 1000 + 86400) * 1000;
    sentinel::roller::CandleRestore restore;
    restore.product = "BTC-USD";
    restore.outcome = sentinel::roller::RestoreOutcome::complete;
    for (const int64_t tf : {100, 1000})
        restore.series[tf].closed = {sample(past, false), sample(future, true)};
    model.setCandleHistoryWarming({"BTC-USD"});
    model.onCandleHistoryRestored("BTC-USD", std::move(restore));
    for (const int64_t tf : {100, 1000}) {
        const auto stored = model.getHistory("BTC-USD", tf, future, 2);
        ASSERT_EQ(stored.size(), 2u);
        ASSERT_FALSE(stored[0].is_closed);
        ASSERT_TRUE(stored[1].is_closed);
        history(tf, future, 2);
        expectOnly(expectedHistory(tf, future - tf * 2, future,
            Json::array({expectedItem(past, tf, true), expectedItem(future, tf, false)})));
    }
}

TEST_F(CandleCharacterization, RestHistoryUsesStoredClosedFlagInsteadOfWallClock) {
    auto& series = restSeries(restCache(server.restClient()))[{"BTC-USD", 60}];
    series.buckets[1] = sample(60000, false);
    series.buckets[2] = sample(120000, true);
    HeatmapChunkWireTest::restReply(server);
    history(60000, 180000, 2);
    HeatmapChunkWireTest::drainRest(server); // happens-before reading the worker's sink
    expectOnly(expectedHistory(60000, 60000, 180000,
        Json::array({expectedItem(60000, 60000, false), expectedItem(120000, 60000, true)})));
}

TEST_F(CandleCharacterization, UpdatesPreserveFlagsAndSequenceAcrossSelectionAndUnsubscribe) {
    for (const int64_t tf : {100, 1000, 60000, 300000}) {
        if (tf >= 60000) select(tf, 17);
        RecordingServerStopTest::offlineBar(*session, tf, sample(300000, false));
        expectOnly(expectedFrame("candle_bar_update", tf, 300000, 1, false, 17));
        auto second = sample(600000, true);
        second.high = 13; // force even the sub-minute gate
        RecordingServerStopTest::offlineBar(*session, tf, second);
        auto expected = expectedFrame("candle_bar_update", tf, 600000, 2, true, 17);
        expected["candle"]["high"] = 13.0;
        expectOnly(expected);
        const auto& state = HeatmapChunkWireTest::state(*session, tf);
        EXPECT_EQ(state.seq, 2);
        EXPECT_TRUE(state.hasLast);
        EXPECT_FALSE(state.pending);
        EXPECT_TRUE(state.lastBar.is_closed);
    }
    select(60000, 18);
    RecordingServerStopTest::offlineBar(*session, 60000, sample(900000));
    expectOnly(expectedFrame("candle_bar_update", 60000, 900000, 3, false, 18));
    RecordingServerStopTest::offlineUnsubscribe(*session, "BTC-USD");
    RecordingServerStopTest::offlineSubscribe(*session, "BTC-USD");
    frames.clear();
    RecordingServerStopTest::offlineClosed(*session, 100, sample(900000));
    expectOnly(expectedFrame("candle_bar_closed", 100, 900000, 3, true));
    // Each session owns its per-series counter; a new session starts at one.
    auto other = RecordingServerStopTest::offline(server, model,
        [this](std::string frame) { frames.push_back(std::move(frame)); });
    RecordingServerStopTest::offlineBar(*other, 100, sample(900000));
    expectOnly(expectedFrame("candle_bar_update", 100, 900000, 1, false));
}

TEST_F(CandleCharacterization, CloseFirstInitializesStateAndForcesWireClosed) {
    RecordingServerStopTest::offlineBookTick(*session, "BTC-USD", 0.25);
    frames.clear();
    const auto wallNow = [] {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
    };
    for (const int64_t tf : {100, 1000, 60000, 300000}) {
        if (tf >= 60000) select(tf, 23);
        const auto before = wallNow();
        RecordingServerStopTest::offlineClosed(*session, tf, sample(300000, false));
        expectOnly(expectedFrame("candle_bar_closed", tf, 300000, 1, true, 23));
        const auto& state = HeatmapChunkWireTest::state(*session, tf);
        EXPECT_EQ(state.symbol, "BTC-USD");
        EXPECT_EQ(state.timeframeMs, tf);
        EXPECT_DOUBLE_EQ(state.tickSize, 0.25);
        EXPECT_EQ(state.seq, 1);
        EXPECT_TRUE(state.hasLast);
        EXPECT_FALSE(state.pending);
        EXPECT_FALSE(state.lastBar.is_closed); // stored input stays unchanged
        EXPECT_GE(state.lastSentMs, before);
        EXPECT_LE(state.lastSentMs, wallNow());
        auto update = sample(600000, false);
        update.high = 13;
        RecordingServerStopTest::offlineBar(*session, tf, update);
        auto expected = expectedFrame("candle_bar_update", tf, 600000, 2, false, 23);
        expected["candle"]["high"] = 13.0;
        expectOnly(expected);
    }
}

TEST_F(CandleCharacterization, RefusedTradePagesHaveExactBytesForEachAdmissionPath) {
    const Json request = {{"type", "trade_history_request"}, {"req", uint64_t(9)},
        {"symbol", "BTC-USD"}, {"start_ms", 60000}, {"end_ms", 120000}};
    const auto expectRefusal = [&](const char* reason, int64_t start, int64_t end) {
        // Literal sorted header and independently written TRD1 framing: this
        // checks JSON ordering as well as the binary lengths and zero row count.
        const std::string header = "{\"count\":0,\"coverage\":{\"from_ms\":" + std::to_string(start) +
            ",\"to_ms\":" + std::to_string(start) + "},\"end_ms\":" + std::to_string(end) +
            ",\"reason\":\"" + reason + "\",\"req\":9,\"schema_version\":1,\"start_ms\":" +
            std::to_string(start) + ",\"status\":\"refused\",\"symbol\":\"BTC-USD\",\"type\":\"trade_history_chunk\"}";
        std::string bytes = "TRD1";
        for (unsigned shift : {0, 8, 16, 24}) bytes.push_back(char(header.size() >> shift));
        bytes += header;
        bytes.append(4, '\0');
        ASSERT_EQ(frames.size(), 1u);
        EXPECT_EQ(frames.front(), bytes);
        frames.clear();
    };
    HeatmapChunkWireTest::refuseBytes(*session, true);
    RecordingServerStopTest::offlineMessage(*session, request);
    expectRefusal("busy", 60000, 120000);
    HeatmapChunkWireTest::refuseBytes(*session, false);
    HeatmapChunkWireTest::refuseBusy(server, true);
    RecordingServerStopTest::offlineMessage(*session, request);
    expectRefusal("busy", 60000, 120000);
    HeatmapChunkWireTest::refuseBusy(server, false);
    // No worker pool: submission refuses after taking the global flight.
    RecordingServerStopTest::offlineMessage(*session, request);
    expectRefusal("busy", 60000, 120000);
    auto invalid = request;
    invalid["start_ms"] = -1;
    RecordingServerStopTest::offlineMessage(*session, invalid);
    expectRefusal("trade history window must be <= 3600000 ms (1 h)", 0, 120000);
}
} // namespace
