// Characterize the actual Session handlers without sockets or provider I/O.
#include "CandleWireFixture.hpp"
#include "../roller/fixtures/FlowJournal.hpp"
#include <QScopeGuard>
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
        server.m_networkWorkers = std::make_unique<net::thread_pool>(1);
        server.m_diskWorkers = std::make_unique<net::thread_pool>(1);
    }
    static void drainRest(SentinelStreamServer& server) {
        server.m_networkWorkers->join();
        server.m_diskWorkers->join();
    }
    static void captureWorkerReply(Session& session, std::function<void(std::string, bool)> sink) {
        session.transportForTest_ = [sink = std::move(sink)](const std::string& payload, bool binary, auto complete) {
            complete({});
            sink(payload, binary);
        };
    }
    static void throwingChunk(SentinelStreamServer& server, Session& session, const std::string& root) {
        server.m_chunks = std::make_shared<recording::ChunkService>(root,
            [](const auto&, const auto&) -> recording::BookRecorder::Watermarks { throw 42; });
        session.transportForTest_ = [](const auto&, bool, auto) {};
        session.handleHeatmapChunkRequest(protocol::chunkwire::buildRequest(
            {19, "BTC-USD", "hmc2.near", heatmap::kMinuteMs, {recording::kHmc2MinMs}, {0}}));
    }
    static size_t chunkJobs(const Session& session) { return session.chunkJobs_; }
    static std::vector<std::string> chunkReplies(const Session& session) {
        std::vector<std::string> replies;
        for (const auto& write : session.write_queue_) replies.push_back(write.payload);
        return replies;
    }
    static void close(Session& session) { session.beginClose("REST completion pending"); }
    static size_t pending(const SentinelStreamServer& server) { return server.m_pendingNetworkTasks.load(); }
    static bool submit(SentinelStreamServer& server, std::function<void()> work) {
        return server.submitHistoryTask(SentinelStreamServer::HistoryPool::Network, std::move(work));
    }
    static void refuseBusy(SentinelStreamServer& server, bool busy) { server.m_tradeHistoryBusy = busy; }
    static void refuseBytes(Session& session, bool busy) {
        session.chunkBytes_ = busy ? Session::kMaxChunkBytes : 0;
    }
};

struct TradeOverlayModelTest {
    static void seed(ServerDataModel& model, int64_t ms, size_t count) {
        std::lock_guard lock(model.m_tradeMutex);
        auto& tape = model.m_recentTrades["BTC-USD"];
        for (size_t i = 0; i < count; ++i)
            tape.push_back({ms, 100000, 0.1, AggressorSide::Buy, std::to_string(i)});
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
struct CharacterizationModel : ServerDataModel {
    using ServerDataModel::ServerDataModel;
    int64_t exchangeNowMs() const override { return flow_fixture::Epoch + 120000; }
};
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
    CharacterizationModel model{config};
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
    void expectRefusal(const char* reason, int64_t start, int64_t end) {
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
    // Prove the exact request is a hit before the handler can use its real
    // fetcher. A miss invokes only this local callback and aborts the test.
    size_t misses = 0;
    const auto cached = restCache(server.restClient()).fetch("BTC-USD", 60, 60, 180,
        QDateTime::currentSecsSinceEpoch(), [&](int64_t, int64_t, const std::string&) {
            ++misses;
            return CandleFetchResult{false, "unexpected cache miss: network forbidden", {}};
        });
    ASSERT_EQ(misses, 0u) << "REST fixture cache miss; handler was not called";
    ASSERT_TRUE(cached.ok) << cached.error;
    ASSERT_EQ(cached.candles.size(), 2u);
    HeatmapChunkWireTest::restReply(server);
    history(60000, 180000, 2);
    HeatmapChunkWireTest::drainRest(server);
    RecordingServerStopTest::io(server).poll(); // REST replies now arrive on the strand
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
TEST_F(CandleCharacterization, WorkerExceptionClearsJournalRowsAndKeepsRefusalCoverage) {
    using namespace flow_fixture;
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto root = std::filesystem::path(dir.path().toStdString());
    std::filesystem::create_directory(root / "journal");
    std::filesystem::create_directory(root / "hmc");
    Journal writer(root / "journal");
    writer.snapshot(0);
    writer.trades(1000, {trade(1000, "journal-a", 100000), trade(1000, "journal-b", 100001)});
    writer.heartbeat(70000);
    writer.close();

    recording::FlowStore::Options options;
    options.root = root / "flow";
    options.journalRoot = root / "journal";
    options.hmc2Root = root / "hmc";
    options.symbols = {"BTC-USD"};
    options.hourThrough = [](const std::string&) { return Epoch + Hour; };
    std::thread::id journalThread;
    options.afterRecordForTest = [&](std::stop_token) { journalThread = std::this_thread::get_id(); };
    recording::FlowStore store(std::move(options));
    model.attachFlowStore(&store);
    const auto detach = qScopeGuard([&] { model.attachFlowStore(nullptr); });
    TradeOverlayModelTest::seed(model, Epoch + 3000, 99999);
    const auto snapshot = model.tradeHistorySnapshot("BTC-USD", Epoch, Epoch + 60000, 100000);
    ASSERT_EQ(snapshot.rows.size(), 99999u);
    ASSERT_FALSE(snapshot.exceededLimit); // must reach the journal with a budget of one
    ASSERT_EQ(snapshot.retainedFromMs, Epoch + 3000);

    HeatmapChunkWireTest::captureWorkerReply(*session, [&](std::string payload, bool binary) {
        EXPECT_TRUE(binary);
        frames.push_back(std::move(payload));
    });
    HeatmapChunkWireTest::restReply(server);
    RecordingServerStopTest::offlineMessage(*session,
        {{"type", "trade_history_request"}, {"req", uint64_t(9)}, {"symbol", "BTC-USD"},
         {"start_ms", Epoch}, {"end_ms", Epoch + 60000}});
    HeatmapChunkWireTest::drainRest(server);
    RecordingServerStopTest::io(server).poll(); // deliver the worker's posted reply
    EXPECT_NE(journalThread, std::thread::id{});
    EXPECT_NE(journalThread, std::this_thread::get_id());
    // readTrades returns budget + 1 rows; the handler moves those two rows into
    // page before throwing. Refusal still has zero rows and coverage [start,start].
    expectRefusal("trade history exceeds 100000 trades", Epoch, Epoch + 60000);
}

TEST_F(CandleCharacterization, Int64FieldRefusalBytesThroughTradeAndFlowHandlers) {
    const auto check = [&](const Json& value, bool missing, const char* tradeReason, const char* flowReason) {
        SCOPED_TRACE(missing ? "missing" : value.dump());
        Json trade = {{"type", "trade_history_request"}, {"req", uint64_t(9)}, {"symbol", "BTC-USD"},
                      {"start_ms", 60000}};
        if (!missing) trade["end_ms"] = value;
        RecordingServerStopTest::offlineMessage(*session, trade);
        // Integer conversion failure leaves end at zero; normalization clamps
        // it to start. Successfully parsed INT64_MAX survives in the refusal.
        const auto end = value.is_number_integer() && value == INT64_MAX ? INT64_MAX : int64_t(60000);
        expectRefusal(tradeReason, 60000, end);

        Json flow = {{"type", "flow_history_request"}, {"req", uint64_t(9)}, {"symbol", "BTC-USD"},
                     {"timeframe_ms", 1000}, {"limit", 1}};
        if (!missing) flow["end_time_ms"] = value;
        RecordingServerStopTest::offlineMessage(*session, flow);
        const std::string header = std::string("{\"bars\":[],\"error\":\"") + flowReason +
            "\",\"oldest_ms\":0,\"price_scale\":0,\"ranges\":[{\"from_ms\":0,\"status\":\"refused\",\"to_ms\":0}],"
            "\"req\":9,\"row_tick_units\":0,\"schema_version\":1,\"sealed_through_ms\":0,\"status\":\"refused\","
            "\"symbol\":\"BTC-USD\",\"timeframe_ms\":1000,\"type\":\"flow_history_chunk\"}";
        std::string bytes = "FHE1";
        for (unsigned shift : {0, 8, 16, 24}) bytes.push_back(char(header.size() >> shift));
        bytes += header;
        ASSERT_EQ(frames.size(), 1u);
        EXPECT_EQ(frames.front(), bytes);
        frames.clear();
    };
    for (const Json& value : {Json(1.5), Json(uint64_t(INT64_MAX) + 1), Json("123")})
        check(value, false, "end_ms must be an int64", "end_time_ms must be an int64");
    check(nullptr, true, "[json.exception.out_of_range.403] key 'end_ms' not found",
          "[json.exception.out_of_range.403] key 'end_time_ms' not found");
    // Both representable boundaries pass int64Field and reach domain validation.
    for (const Json& value : {Json(INT64_MIN), Json(uint64_t(INT64_MAX))}) {
        EXPECT_EQ(int64Field(Json{{"value", value}}, "value"), value.get<int64_t>());
        check(value, false, "trade history window must be <= 3600000 ms (1 h)",
              "end_time_ms is outside the supported range");
    }
}
} // namespace

TEST_F(CandleCharacterization, ThrowingHeatmapJobSettlesAndReturnsBuildFailed) {
    QTemporaryDir root;
    ASSERT_TRUE(root.isValid());
    HeatmapChunkWireTest::restReply(server);
    HeatmapChunkWireTest::throwingChunk(server, *session, root.path().toStdString());
    EXPECT_EQ(HeatmapChunkWireTest::chunkJobs(*session), 1u);
    HeatmapChunkWireTest::drainRest(server);
    RecordingServerStopTest::io(server).poll();
    EXPECT_EQ(HeatmapChunkWireTest::chunkJobs(*session), 0u);
    const auto replies = HeatmapChunkWireTest::chunkReplies(*session);
    ASSERT_EQ(replies.size(), 1u);
    const auto& bytes = replies.front();
    const auto envelope = heatmap::decodeChunkEnvelope(
        {reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()});
    EXPECT_EQ(envelope.requestId, 19u);
    EXPECT_EQ(envelope.chunk.kind, heatmap::ChunkKind::Error);
    EXPECT_EQ(envelope.chunk.error, heatmap::ChunkError::BuildFailed);
}

TEST_F(CandleCharacterization, RestCompletionAfterCloseIsDroppedAndWorkerIsFree) {
    auto& series = restSeries(restCache(server.restClient()))[{"BTC-USD", 60}];
    series.buckets[1] = sample(60000, true);
    HeatmapChunkWireTest::restReply(server);
    history(60000, 120000, 1);
    std::atomic_bool nextJob = false;
    ASSERT_TRUE(HeatmapChunkWireTest::submit(server, [&] { nextJob = true; }));
    HeatmapChunkWireTest::drainRest(server);
    EXPECT_TRUE(nextJob.load());
    EXPECT_EQ(HeatmapChunkWireTest::pending(server), 0u);
    EXPECT_TRUE(frames.empty()); // a worker must not publish before the strand runs
    HeatmapChunkWireTest::close(*session);
    RecordingServerStopTest::io(server).poll();
    EXPECT_TRUE(frames.empty());
}

TEST_F(CandleCharacterization, QueuedRestJobDoesNotOwnSession) {
    auto& series = restSeries(restCache(server.restClient()))[{"BTC-USD", 60}];
    series.buckets[1] = sample(60000, true);
    HeatmapChunkWireTest::restReply(server);
    std::promise<void> release;
    auto gate = release.get_future().share();
    ASSERT_TRUE(HeatmapChunkWireTest::submit(server, [gate] { gate.wait(); }));
    history(60000, 120000, 1);
    const auto weak = std::weak_ptr<Session>(session);
    session.reset();
    EXPECT_TRUE(weak.expired());
    release.set_value();
    HeatmapChunkWireTest::drainRest(server);
    RecordingServerStopTest::io(server).poll();
    EXPECT_TRUE(frames.empty());
    EXPECT_EQ(HeatmapChunkWireTest::pending(server), 0u);
}
