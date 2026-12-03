// Exercise the actual Session worker predicates without sockets or provider I/O.
#include "servermodel/TradeOverlayPublisher.hpp"
#include <future>
#include <gtest/gtest.h>
#include <QScopeGuard>

namespace {
struct GatedOverlayFetch {
    std::promise<void> entered, release;
    std::shared_future<void> gate = release.get_future().share();
    int pages = 0;
    bool stoppedBefore = false, stoppedAfter = false;
    bool pagingCancelled = false;
};
GatedOverlayFetch* overlayFetch = nullptr;
}

namespace trade_overlay {
// Test-only adapter at the existing CandleFetcher seam. The exact lambda from
// pumpOverlays wins this overload; its stop predicate is forwarded unchanged to
// the real pager. Only the network fetch callback is replaced, not the worker,
// cancellation composition, paging loop, or Session completion path.
template <class Fetch, class Stop>
CandleFetchResult fetchTpoCandles(const Request& q, int64_t retainedFromMs, Fetch&&, const Stop& stopped) {
    auto& state = *overlayFetch;
    CandleFetcher fetch = [&](int64_t, int64_t, int64_t, int) {
        if (++state.pages == 1) {
            state.stoppedBefore = stopped();
            state.entered.set_value();
            state.gate.wait();
            state.stoppedAfter = stopped();
        }
        return CandleFetchResult{true, {}, {}};
    };
    using Pager = CandleFetchResult (*)(const Request&, int64_t, const CandleFetcher&, const StopRequested&);
    const auto pager = static_cast<Pager>(&fetchTpoCandles);
    auto result = pager(q, retainedFromMs, fetch, stopped);
    state.pagingCancelled = !result.ok && result.error == "overlay history cancelled";
    return result;
}
}

#include "protocol/StreamSessionOverlays.cpp"
#include "CandleWireFixture.hpp"

struct HeatmapChunkWireTest {
    static void start(SentinelStreamServer& server) {
        server.m_running = true;
        server.m_networkWorkers = std::make_unique<net::thread_pool>(1);
    }
    static void join(SentinelStreamServer& server) { server.m_networkWorkers->join(); }
    static bool submit(SentinelStreamServer& server, std::function<void()> work) {
        return server.submitHistoryTask(SentinelStreamServer::HistoryPool::Network, std::move(work));
    }
    template <class F> static void on(SentinelStreamServer& server, const std::shared_ptr<Session>& session, F fn) {
        net::post(session->ws_.get_executor(), [session, fn = std::move(fn)] { fn(*session); });
        server.m_ioc.restart(); server.m_ioc.poll();
    }
    static void pump(Session& session) { session.pumpOverlays(); }
    static void close(Session& session) { session.beginClose("REST cache waiter cancelled"); }
    static size_t pending(const SentinelStreamServer& server) { return server.m_pendingNetworkTasks.load(); }
    static bool busy(const Session& session) { return session.overlayBusy_; }
};

// Inspect an existing shared cache flight to fence the real REST call after it
// has attached as a waiter. No transport or production callback is replaced.
auto& cancellationCache(CoinbaseRestClient& client);
template <auto Member> struct CancellationRestAccess {
    friend auto& cancellationCache(CoinbaseRestClient& client) { return client.*Member; }
};
template struct CancellationRestAccess<&CoinbaseRestClient::m_history>;
auto& cancellationFlights(CandleHistoryCache& cache);
template <auto Member> struct CancellationFlightsAccess {
    friend auto& cancellationFlights(CandleHistoryCache& cache) { return cache.*Member; }
};
template struct CancellationFlightsAccess<&CandleHistoryCache::m_flights>;
auto& cancellationMutex(CandleHistoryCache& cache);
template <auto Member> struct CancellationMutexAccess {
    friend auto& cancellationMutex(CandleHistoryCache& cache) { return cache.*Member; }
};
template struct CancellationMutexAccess<&CandleHistoryCache::m_mutex>;

namespace {
struct CancellationModel : ServerDataModel {
    using ServerDataModel::ServerDataModel;
    int64_t exchangeNowMs() const override { return 1791244800000LL; }
};
struct StreamOffloadCancel : testing::Test {
    int argc = 1;
    char name[24] = "offload-cancel";
    char* argv[2] = {name, nullptr};
    QCoreApplication app{argc, argv};
    ServerConfig config;
    CancellationModel model{config};
    Authenticator auth{"/private/tmp/sentinel-offload-no-credentials"};
    SentinelStreamServer server{model, auth, config, 0};
    std::vector<std::string> frames;
    std::shared_ptr<Session> session = RecordingServerStopTest::offline(
        server, model, [this](std::string frame) { frames.push_back(std::move(frame)); });

    void SetUp() override { HeatmapChunkWireTest::start(server); }
    void poll() { auto& io = RecordingServerStopTest::io(server); io.restart(); io.poll(); }
    void message(const Json& request) {
        HeatmapChunkWireTest::on(server, session, [request](Session& s) {
            RecordingServerStopTest::offlineMessage(s, request);
        });
    }
    void overlay(const char* cancellation) {
        GatedOverlayFetch fetch;
        overlayFetch = &fetch;
        auto cleanup = qScopeGuard([&] {
            fetch.release.set_value();
            HeatmapChunkWireTest::join(server);
            overlayFetch = nullptr;
        });
        const Json request{{"type", "tpo_history_request"}, {"symbol", "BTC-USD"},
            {"timeframe_ms", 60000}, {"count", 512}, {"end_time", 1791158400000LL}, {"request_id", "old"}};
        message(request);
        HeatmapChunkWireTest::on(server, session, [](Session& s) { HeatmapChunkWireTest::pump(s); });
        ASSERT_EQ(fetch.entered.get_future().wait_for(10s), std::future_status::ready);
        if (std::string(cancellation) == "request")
            message({{"type", "tpo_history_cancel"}, {"request_id", "old"}});
        else if (std::string(cancellation) == "selection") {
            auto next = request;
            next["request_id"] = "new"; next["timeframe_ms"] = 300000;
            message(next);
        }
        std::promise<void> workerFree;
        auto freed = workerFree.get_future();
        ASSERT_TRUE(HeatmapChunkWireTest::submit(server, [&] { workerFree.set_value(); }));
        cleanup.dismiss(); fetch.release.set_value();
        HeatmapChunkWireTest::join(server); overlayFetch = nullptr;
        poll();
        const bool cancelled = std::string(cancellation) != "none";
        EXPECT_FALSE(fetch.stoppedBefore);
        EXPECT_EQ(fetch.stoppedAfter, cancelled);
        EXPECT_EQ(fetch.pages, cancelled ? 1 : 2);
        EXPECT_EQ(fetch.pagingCancelled, cancelled);
        EXPECT_EQ(freed.wait_for(0s), std::future_status::ready);
        EXPECT_FALSE(HeatmapChunkWireTest::busy(*session));
        if (cancelled) EXPECT_TRUE(frames.empty());
    }
};

TEST_F(StreamOffloadCancel, OverlayRequestCancelStopsWorkerRestPaging) { overlay("request"); }
TEST_F(StreamOffloadCancel, OverlaySelectionChangeStopsWorkerRestPaging) { overlay("selection"); }
TEST_F(StreamOffloadCancel, OverlayWithoutCancellationFetchesBothPages) { overlay("none"); }

TEST_F(StreamOffloadCancel, CandleCloseCancelsInFlightRestWaitAndFreesWorker) {
    auto& cache = cancellationCache(server.restClient());
    std::promise<void> entered, release;
    auto gate = release.get_future().share();
    auto producer = std::async(std::launch::async, [&] {
        return cache.fetch("BTC-USD", 60, 60, 120, 3600,
            [&](int64_t, int64_t, const std::string&) {
                entered.set_value(); gate.wait();
                return CandleFetchResult{true, {}, {}};
            });
    });
    auto cleanup = qScopeGuard([&] {
        release.set_value(); producer.wait(); HeatmapChunkWireTest::join(server);
    });
    ASSERT_EQ(entered.get_future().wait_for(10s), std::future_status::ready);
    message({{"type", "candle_history_request"}, {"symbol", "BTC-USD"},
             {"timeframe_ms", 60000}, {"end_time_ms", 120000}, {"limit", 1}});
    const auto attached = [&] {
        std::lock_guard lock(cancellationMutex(cache));
        const auto& flights = cancellationFlights(cache);
        const auto it = flights.find({"BTC-USD", 60, 1, 2});
        // Map + gated producer + the Session's fetchClosedCandleHistory waiter.
        return it != flights.end() && it->second.use_count() >= 3;
    };
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (!attached() && std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
    ASSERT_TRUE(attached());
    std::promise<void> workerFree;
    auto freed = workerFree.get_future();
    ASSERT_TRUE(HeatmapChunkWireTest::submit(server, [&] { workerFree.set_value(); }));
    EXPECT_EQ(freed.wait_for(0s), std::future_status::timeout);
    HeatmapChunkWireTest::on(server, session, [](Session& s) { HeatmapChunkWireTest::close(s); });
    // With its producer still gated, the REST waiter can return only when the
    // actual predicate passed by Session turns true. A final reply-drop guard
    // cannot make this next job run on the sole history worker.
    EXPECT_EQ(freed.wait_for(10s), std::future_status::ready);
    EXPECT_EQ(producer.wait_for(0s), std::future_status::timeout);
    cleanup.dismiss(); release.set_value();
    EXPECT_TRUE(producer.get().ok);
    HeatmapChunkWireTest::join(server);
    poll();
    EXPECT_EQ(HeatmapChunkWireTest::pending(server), 0u);
    EXPECT_TRUE(frames.empty());
}

}
