// Real Session handlers and REST cache flights; only transport is replaced.
// Two gated candle fetches must never occupy the local-history workers.
#include "CandleWireFixture.hpp"
#include <QScopeGuard>
#include <gtest/gtest.h>
#include <set>

auto& poolCache(CoinbaseRestClient& client);
template <auto Member> struct PoolCacheAccess {
    friend auto& poolCache(CoinbaseRestClient& client) { return client.*Member; }
};
template struct PoolCacheAccess<&CoinbaseRestClient::m_history>;
auto& poolFlights(CandleHistoryCache& cache);
template <auto Member> struct PoolFlightsAccess {
    friend auto& poolFlights(CandleHistoryCache& cache) { return cache.*Member; }
};
template struct PoolFlightsAccess<&CandleHistoryCache::m_flights>;
auto& poolMutex(CandleHistoryCache& cache);
template <auto Member> struct PoolMutexAccess {
    friend auto& poolMutex(CandleHistoryCache& cache) { return cache.*Member; }
};
template struct PoolMutexAccess<&CandleHistoryCache::m_mutex>;

struct HeatmapChunkWireTest {
    static void start(SentinelStreamServer& server, const std::string& root) {
        server.m_diskWorkers = std::make_unique<net::thread_pool>(server.kDiskWorkerCount);
        server.m_networkWorkers = std::make_unique<net::thread_pool>(server.kNetworkWorkerCount);
        server.m_chunks = std::make_shared<recording::ChunkService>(root,
            recording::ChunkService::WatermarkFn{}, [] { return recording::kHmc2MinMs + 86'400'000; });
        server.m_running = true;
    }
    static void liveOverlay(Session& session) {
        session.overlayState("BTC-USD").request.grid = {32, 1, 120};
        session.pumpOverlays();
    }
    static bool disk(SentinelStreamServer& server, std::function<void()> job) {
        return server.submitHistoryTask(SentinelStreamServer::HistoryPool::Disk, std::move(job));
    }
    static bool stopping(SentinelStreamServer& server) { return !server.m_running.load(); }
    static void queueReleases(Session& session, std::atomic<int>& worked, std::atomic<int>& released,
                              int& settled, int& delivered) {
        for (auto pool : {SentinelStreamServer::HistoryPool::Disk, SentinelStreamServer::HistoryPool::Network}) {
            EXPECT_TRUE(session.offload(pool, [&](std::stop_token) {
                ++worked;
                return 0;
            }, [&, caller = std::this_thread::get_id()] {
                EXPECT_NE(std::this_thread::get_id(), caller);
                ++released;
            }, [&](Session&) { ++settled; },
               [&](Session&, std::optional<int>, std::string) { ++delivered; }));
        }
    }
    static bool drained(SentinelStreamServer& server) {
        return !server.m_diskWorkers && !server.m_networkWorkers &&
            !server.m_pendingDiskTasks.load() && !server.m_pendingNetworkTasks.load();
    }
};

namespace {
struct PoolClockModel : ServerDataModel {
    using ServerDataModel::ServerDataModel;
    int64_t exchangeNowMs() const override { return recording::kHmc2MinMs + 61'000; }
};
struct HistoryPools : testing::Test {
    int argc = 1;
    char name[24] = "history-pools";
    char* argv[2] = {name, nullptr};
    QCoreApplication app{argc, argv};
    QTemporaryDir root;
    ServerConfig config;
    PoolClockModel model{config};
    Authenticator auth{"/private/tmp/sentinel-pools-no-credentials"};
    SentinelStreamServer server{model, auth, config, 0};
    std::vector<std::string> networkFrames, diskFrames;
    std::shared_ptr<Session> network = RecordingServerStopTest::offline(server, model,
        [this](std::string frame) { networkFrames.push_back(std::move(frame)); });
    std::shared_ptr<Session> disk = RecordingServerStopTest::offline(server, model,
        [this](std::string frame) { diskFrames.push_back(std::move(frame)); });
    std::promise<void> releaseRest;
    std::shared_future<void> restGate = releaseRest.get_future().share();
    std::vector<std::future<CandleFetchResult>> producers;

    void SetUp() override {
        ASSERT_TRUE(root.isValid());
        HeatmapChunkWireTest::start(server, root.path().toStdString());
    }
    void TearDown() override {
        server.stop();
        releaseRest.set_value();
        for (auto& producer : producers) producer.wait();
        poll();
    }
    void poll() {
        QCoreApplication::processEvents();
        auto& io = RecordingServerStopTest::io(server);
        io.restart(); io.poll();
    }
    template <class Predicate> bool until(Predicate predicate) {
        const auto deadline = std::chrono::steady_clock::now() + 10s;
        while (!predicate() && std::chrono::steady_clock::now() < deadline) {
            poll(); std::this_thread::yield();
        }
        return predicate();
    }
    void message(const std::shared_ptr<Session>& session, Json request) {
        // The offline executor is pumped only by this test thread.
        RecordingServerStopTest::offlineMessage(*session, request);
    }
    void candle(int endSeconds) {
        message(network, {{"type", "candle_history_request"}, {"symbol", "BTC-USD"},
            {"timeframe_ms", 60000}, {"end_time_ms", endSeconds * 1000}, {"limit", 1}});
    }
    void blockRest() {
        auto& cache = poolCache(server.restClient());
        for (int end : {120, 240}) {
            auto entered = std::make_shared<std::promise<void>>();
            auto ready = entered->get_future();
            producers.push_back(std::async(std::launch::async, [&, end, entered] {
                return cache.fetch("BTC-USD", 60, end - 60, end, 3600,
                    [&, entered](int64_t, int64_t, const std::string&) {
                        entered->set_value(); restGate.wait();
                        return CandleFetchResult{true, {}, {}};
                    });
            }));
            ASSERT_EQ(ready.wait_for(10s), std::future_status::ready);
            candle(end);
        }
        // Both real REST handlers have attached to separate producer flights;
        // no sleep or worker-count observation stands in for actual entry.
        ASSERT_TRUE(until([&] {
            std::lock_guard lock(poolMutex(cache));
            for (int end : {2, 4}) {
                const auto it = poolFlights(cache).find({"BTC-USD", 60, end - 1, end});
                if (it == poolFlights(cache).end() || it->second.use_count() < 3) return false;
            }
            return true;
        }));
    }
    void localRequests() {
        message(disk, protocol::chunkwire::buildRequest(
            {19, "BTC-USD", "hmc2.near", heatmap::kMinuteMs, {recording::kHmc2MinMs}, {0}}));
        message(disk, {{"type", "flow_history_request"}, {"req", uint64_t(20)},
            {"symbol", "BTC-USD"}, {"timeframe_ms", 60000},
            {"end_time_ms", recording::kHmc2MinMs}, {"limit", 1}});
    }
    void expectLocalReplies() {
        ASSERT_TRUE(until([&] {
            return diskFrames.size() == 2;
        })) << "local history stalled behind gated REST";
        const auto heatmap = std::find_if(diskFrames.begin(), diskFrames.end(),
            [](const auto& frame) { return frame.starts_with("SHE1"); });
        const auto flow = std::find_if(diskFrames.begin(), diskFrames.end(),
            [](const auto& frame) { return frame.starts_with("FHE1"); });
        ASSERT_NE(heatmap, diskFrames.end());
        ASSERT_NE(flow, diskFrames.end());
        const auto& bytes = *heatmap;
        const auto chunk = heatmap::decodeChunkEnvelope(
            {reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()});
        EXPECT_EQ(chunk.requestId, 19u);
        EXPECT_EQ(chunk.chunk.kind, heatmap::ChunkKind::Chunk);
        const auto& frame = *flow;
        uint32_t length = 0;
        for (unsigned i = 0; i < 4; ++i) length |= uint32_t(uint8_t(frame.at(4 + i))) << (8 * i);
        const auto header = Json::parse(frame.substr(8, length));
        EXPECT_EQ(header.at("type"), "flow_history_chunk");
        EXPECT_EQ(header.at("req"), 20u);
        for (auto& producer : producers)
            EXPECT_EQ(producer.wait_for(0s), std::future_status::timeout);
        EXPECT_TRUE(networkFrames.empty());
    }
};

TEST_F(HistoryPools, GatedCandleRestLeavesHeatmapAndFlowHistoryAvailable) {
    ASSERT_NO_FATAL_FAILURE(blockRest());
    localRequests();
    expectLocalReplies();
}

TEST_F(HistoryPools, NetworkSaturationRefusesCandleButAcceptsDisk) {
    ASSERT_NO_FATAL_FAILURE(blockRest());
    candle(120); candle(240); // Two running + two queued is the network limit.
    candle(120);
    ASSERT_EQ(networkFrames.size(), 1u);
    EXPECT_EQ(Json::parse(networkFrames.front()), (Json{{"type", "error"},
        {"context", "candle_history_request"}, {"symbol", "BTC-USD"},
        {"message", "history worker queue is full"}}));
    networkFrames.clear();
    localRequests();
    expectLocalReplies();
}

TEST_F(HistoryPools, GatedCandleRestLeavesLiveOverlayAvailable) {
    ASSERT_NO_FATAL_FAILURE(blockRest());
    Trade trade{};
    trade.product_id = "BTC-USD";
    trade.price = 100;
    trade.size = 2;
    trade.side = AggressorSide::Buy;
    trade.timestamp = std::chrono::system_clock::time_point(std::chrono::milliseconds(model.exchangeNowMs()));
    model.onTrade(trade);
    HeatmapChunkWireTest::liveOverlay(*disk);
    ASSERT_TRUE(until([&] { return diskFrames.size() >= 2; })) << "live overlay stalled behind gated REST";
    std::set<std::string> types;
    for (const auto& frame : diskFrames) {
        const auto message = Json::parse(frame);
        types.insert(message.at("type").get<std::string>());
        EXPECT_EQ(message.at("symbol"), "BTC-USD");
        if (message.at("type") == "volume_profile_slice") EXPECT_EQ(message.at("total_volume"), 2);
    }
    EXPECT_EQ(types, (std::set<std::string>{"tpo_slice", "volume_profile_slice"}));
    for (auto& producer : producers)
        EXPECT_EQ(producer.wait_for(0s), std::future_status::timeout);
    EXPECT_TRUE(networkFrames.empty());
}

TEST_F(HistoryPools, StopJoinsBothPoolsWithBlockedJobs) {
    ASSERT_NO_FATAL_FAILURE(blockRest());
    std::promise<void> releaseDisk, first, second;
    auto gate = releaseDisk.get_future().share();
    auto cleanup = qScopeGuard([&] { releaseDisk.set_value(); });
    ASSERT_TRUE(HeatmapChunkWireTest::disk(server, [&] { first.set_value(); gate.wait(); }));
    ASSERT_TRUE(HeatmapChunkWireTest::disk(server, [&] { second.set_value(); gate.wait(); }));
    ASSERT_EQ(first.get_future().wait_for(10s), std::future_status::ready);
    ASSERT_EQ(second.get_future().wait_for(10s), std::future_status::ready);
    std::atomic<int> worked{0}, released{0};
    int settled = 0, delivered = 0;
    HeatmapChunkWireTest::queueReleases(*disk, worked, released, settled, delivered);
    auto stopped = std::async(std::launch::async, [&] { server.stop(); });
    EXPECT_TRUE(until([&] { return HeatmapChunkWireTest::stopping(server); }));
    EXPECT_EQ(stopped.wait_for(0s), std::future_status::timeout);
    cleanup.dismiss(); releaseDisk.set_value();
    EXPECT_EQ(stopped.wait_for(5s), std::future_status::ready);
    stopped.get();
    EXPECT_EQ(worked.load(), 0);
    EXPECT_EQ(released.load(), 2);
    EXPECT_TRUE(HeatmapChunkWireTest::drained(server));
    poll();
    EXPECT_EQ(settled, 2);
    EXPECT_EQ(delivered, 0); // The offline session is still alive and open.
    // Stop cancelled both REST waiters without needing their producers to end.
    for (auto& producer : producers)
        EXPECT_EQ(producer.wait_for(0s), std::future_status::timeout);
}
} // namespace
