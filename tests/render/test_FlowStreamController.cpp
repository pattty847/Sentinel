// Exercise the flow owner without a data source or socket. Service barriers wait
// for queued work; retry boundaries use explicit timer delivery and injected time.
#include <gtest/gtest.h>
#include "datasources/FlowStreamController.hpp"
#include "flow/FlowChunkCodec.hpp"
#include "protocol/FlowChunkWire.hpp"
#include <QCoreApplication>
#include <QStringList>
#include <algorithm>
#include <future>

namespace f = sentinel::flow;
namespace w = protocol::chunks;
using Client = SentinelStreamClient;

// Existing client friendship is only used to hold writes and inspect wire messages.
struct FlowDataSourceTest {
    static void ready(Client& client) { client.m_isConnected = true; client.m_writeInFlight = true; }
    static std::vector<nlohmann::json> drain(Client& client) {
        client.m_ioc.restart(); client.m_ioc.poll();
        std::vector<nlohmann::json> out;
        for (const auto& payload : client.m_writeQueue) out.push_back(nlohmann::json::parse(payload));
        client.m_writeQueue.clear();
        return out;
    }
};

struct FlowStreamControllerTest : testing::Test {
    static constexpr int64_t T = 946684800000LL, M = 60000, H = 60*M;
    int argc = 1;
    char name[24] = "flow-controller-test";
    char* argv[2] = {name, nullptr};
    QCoreApplication app{argc, argv};
    Client client{"127.0.0.1", "1"};
    bool connected = true, permitted = true, secondsPermitted = true;
    qint64 now = T + H;
    QStringList permissionChecks, secondsChecks;
    FlowStreamController flow{client,
        [this](const QString& symbol) { permissionChecks.push_back(symbol); return permitted; },
        [this](const QString& symbol) { secondsChecks.push_back(symbol); return secondsPermitted; },
        [this] { return connected; }, [this] { return now; }};

    void SetUp() override {
        FlowDataSourceTest::ready(client); client.connected(); settle(); drain();
        flow.onServerConfigReceived();
    }
    void barrier() {
        auto done = std::make_shared<std::promise<void>>();
        auto finished = done->get_future();
        flow.m_flowChunks->queued([done](auto&) { done->set_value(); });
        ASSERT_EQ(finished.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    }
    void settle() {
        // GUI -> service -> transport -> service -> GUI boundaries, no clock sleeps.
        for (int i = 0; i < 12; ++i) { QCoreApplication::processEvents(); barrier(); }
        QCoreApplication::processEvents();
    }
    std::vector<nlohmann::json> drain() { return FlowDataSourceTest::drain(client); }
    void select(const QString& symbol = "BTC-USD", int64_t tf = 1000) { flow.subscribeFlowLive(symbol, tf); }
    void viewport(int64_t tf = 1000) { flow.setFlowViewport("BTC-USD", tf, T, T + M, -1, true); }
    quint64 sub() const { return flow.m_flowSubscription; }
    void start() { flow.startFlowLive(); }
    void retryNow() { flow.m_flowTimer.stop(); start(); }
    bool timerActive() const { return flow.m_flowTimer.isActive(); }
    int interval() const { return flow.m_flowTimer.interval(); }
    int retry() const { return flow.m_flowRetryMs; }
    quint64 generation() const { return flow.m_flowGeneration; }
    int64_t from() const { return flow.m_flowFrom; }
    bool composing() const { return flow.m_flowComposing; }
    void refresh() { flow.refreshFlowView(); }
    void seconds() { flow.requestNextFlowSecondPage(); }
    bool flight() const { return flow.m_flowSeconds.flight().has_value(); }
    bool secondsTimer() const { return flow.m_flowSecondsTimer.isActive(); }
    void deliverSeconds(uint64_t revision, bool notice, uint64_t staleId = 0) {
        auto batch = std::make_shared<Client::FlowBatch>();
        batch->symbol = "BTC-USD"; batch->timeframeMs = 1000;
        batch->secondRevision = revision;
        if (notice) {
            batch->id = sub();
            batch->secondRevisionNotice = true;
        } else {
            ASSERT_TRUE(flight());
            const auto request = *flow.m_flowSeconds.flight();
            batch->secondHistory = true;
            batch->id = staleId ? staleId : request.id;
            batch->oldestMs = request.fromMs;
            batch->ranges.push_back({request.fromMs, request.toMs, Client::FlowStatus::Complete});
        }
        flow.onFlowBarsReceived(batch);
    }
    uint64_t secondId() const { return flight() ? flow.m_flowSeconds.flight()->id : 0; }
    void checkDisconnected() {
        EXPECT_EQ(sub(), 0u);
        EXPECT_FALSE(flow.m_flowConfigReady);
        EXPECT_FALSE(flow.m_flowAvailabilityReady);
        EXPECT_TRUE(flow.m_flowSymbol.isEmpty());
        EXPECT_EQ(flow.m_flowTimeframeMs, 0);
        EXPECT_FALSE(flow.m_flowTimer.isActive());
        EXPECT_FALSE(flow.m_flowViewTimer.isActive());
        EXPECT_FALSE(flow.m_flowSecondsTimer.isActive());
        EXPECT_FALSE(flight());
        EXPECT_FALSE(flow.m_flowWork);
        EXPECT_TRUE(flow.flowBuffer().symbol().isEmpty());
    }
    void armTimersAndAvailability() {
        flow.m_flowAvailabilityReady = true;
        flow.m_flowTimer.start(5000);
        flow.m_flowViewTimer.start();
        flow.m_flowSecondsTimer.start(5000);
    }
    void available(int hours = 0) {
        recording::FlowChunkStore::Snapshot snapshot;
        snapshot.epoch = 1; snapshot.liveFromMs = T;
        if (hours) snapshot.levels[0] = {{T, T + hours*H}};
        client.chunkAvailabilityReceived(w::parseAvailability(
            protocol::flowchunks::availability("coinbase:BTC-USD", snapshot)));
        settle();
    }
    void holdBtcAvailability() {
        flow.m_flowChunks->queued([](auto& fetch) {
            fetch.want(99, {"coinbase:BTC-USD", "flow.rows", M, T, T + H, 0});
        });
        barrier();
    }
    static f::FlowBar bar(int64_t time) {
        f::FlowBar b;
        b.startMs = time; b.timeframeMs = M;
        b.nativeTick = 1; b.priceScale = b.baseScale = b.quoteScale = 1;
        b.open = b.high = b.low = b.close = b.lowRow = 100;
        b.baseVolume = b.buyVol = b.quoteVolume = b.delta = b.maxRowVol = b.count = 1;
        b.rows = {{0, 0, 1, 0, 1}};
        return b;
    }
    void live(int64_t time) {
        auto batch = std::make_shared<Client::FlowBatch>();
        batch->id = sub(); batch->symbol = "BTC-USD"; batch->timeframeMs = M;
        batch->bars.push_back({bar(time), 1, true, Client::FlowSource::Live});
        flow.onFlowBarsReceived(batch); settle();
    }
    void warm() {
        const w::Key key{"coinbase:BTC-USD", "flow.rows", M, 1, T};
        const auto b = bar(T);
        const auto data = f::chunks::fromBars(std::span(&b, 1), M, T, 60);
        const auto bytes = f::chunks::encode(data);
        auto chunk = std::make_shared<f::chunks::FlowChunk>(f::chunks::decode(bytes, key, 60, 1));
        flow.m_flowChunks->cache().put(key, chunk, 1, 1);
    }
    void hide() { flow.m_flowChunks->cache().hide({"coinbase:BTC-USD", "flow.rows", M, 1, T}); }
    size_t ownership() const { return flow.m_flowOwnership.size(); }
};

TEST_F(FlowStreamControllerTest, NewSecondRevisionRefetchesCoveredWindowAndRejectsStaleReply) {
    select(); viewport(); seconds();
    ASSERT_TRUE(flight());
    const auto original = secondId();
    for (int i = 0; i < 10 && flight(); ++i) deliverSeconds(11, false);
    ASSERT_FALSE(flight());
    drain();
    deliverSeconds(11, true);
    EXPECT_TRUE(drain().empty());
    deliverSeconds(12, true);
    ASSERT_TRUE(flight());
    ASSERT_GT(secondId(), original);
    const auto pending = secondId();
    auto requests = drain();
    ASSERT_EQ(requests.size(), 1u);
    ASSERT_EQ(requests[0]["type"], "flow_history_request");
    deliverSeconds(13, true);
    ASSERT_GT(secondId(), pending);
    const auto fresh = secondId();
    deliverSeconds(12, false, pending);
    EXPECT_EQ(secondId(), fresh);
    deliverSeconds(12, true);
    EXPECT_EQ(secondId(), fresh);
    for (int i = 0; i < 10 && flight(); ++i) deliverSeconds(13, false);
    EXPECT_FALSE(flight());
}

TEST_F(FlowStreamControllerTest, RefusedChunkConfigurationDoesNotRearmSecondHistory) {
    select(); viewport(); seconds();
    ASSERT_TRUE(flight());
    drain();
    auto batch = std::make_shared<Client::FlowBatch>();
    batch->symbol = "BTC-USD"; batch->timeframeMs = 1000;
    batch->id = secondId(); batch->secondHistory = true;
    batch->status = Client::FlowStatus::Refused;
    batch->error = "invalid flow chunk configuration for 1s history";
    flow.onFlowBarsReceived(batch);
    EXPECT_FALSE(flight());
    EXPECT_FALSE(secondsTimer());
    now += 60'000;
    seconds();
    EXPECT_FALSE(flight());
    EXPECT_FALSE(secondsTimer());
}

TEST_F(FlowStreamControllerTest, DisconnectClearsSubscriptionReadinessAndStopsLive) {
    select(); viewport(); seconds();
    ASSERT_NE(sub(), 0u);
    ASSERT_TRUE(flight());
    drain();
    armTimersAndAvailability();
    const auto before = generation();
    flow.onDisconnected();
    checkDisconnected();
    EXPECT_EQ(generation(), before + 1);
    EXPECT_TRUE(drain().empty()); // disconnected server already discarded the old subscription
    select(); start(); seconds();
    EXPECT_EQ(sub(), 0u);
    EXPECT_TRUE(drain().empty());
}

TEST_F(FlowStreamControllerTest, ResubscribeUnsubscribesTheOldSubscriptionFirst) {
    select(); const auto old = sub();
    ASSERT_NE(old, 0u);
    drain();
    select("ETH-USD");
    const auto messages = drain();
    ASSERT_EQ(messages.size(), 2u);
    EXPECT_EQ(messages[0].at("type"), "flow_live_unsubscribe");
    EXPECT_EQ(messages[0].at("sub"), old);
    EXPECT_EQ(messages[1].at("type"), "flow_live_subscribe");
    EXPECT_EQ(messages[1].at("symbol"), "ETH-USD");
    EXPECT_NE(sub(), old);
    select("ETH-USD");
    EXPECT_TRUE(drain().empty());
}

TEST_F(FlowStreamControllerTest, InvalidTimeframesAreRefused) {
    for (const int64_t tf : std::initializer_list<int64_t>{-1, 0, 999, 1001, 59999, 60001, 7*M, 86400001}) {
        SCOPED_TRACE(tf);
        select("BTC-USD", tf);
        EXPECT_EQ(sub(), 0u);
        EXPECT_TRUE(drain().empty());
    }
    select();
    EXPECT_NE(sub(), 0u);
}

TEST_F(FlowStreamControllerTest, GateBlocksRefusedLiveViewportHandoffAndSeconds) {
    permitted = false;
    select("REFUSED");
    EXPECT_EQ(sub(), 0u);
    EXPECT_TRUE(drain().empty());
    ASSERT_EQ(permissionChecks, QStringList{"REFUSED"});
    permitted = true;
    select("BTC-USD", M);
    permitted = false;
    const auto before = generation();
    viewport(M);
    EXPECT_EQ(generation(), before);
    EXPECT_EQ(from(), 0);
    permitted = true;
    viewport(M);
    permitted = false;
    refresh();
    EXPECT_FALSE(composing()); // no asynchronous chunk want crossed the handoff
    available();
    EXPECT_EQ(sub(), 0u); // availability cannot bypass the live gate
    EXPECT_TRUE(drain().empty());
    permitted = true;
    select(); viewport();
    drain();
    secondsPermitted = false;
    seconds();
    EXPECT_FALSE(flight());
    EXPECT_TRUE(drain().empty());
    EXPECT_EQ(secondsChecks, QStringList{"BTC-USD"});
}

TEST_F(FlowStreamControllerTest, RetryBackoffCapsAndReplayReadyResetsIt) {
    select();
    for (const int expected : {100, 200, 400, 800, 1600, 3200, 5000, 5000}) {
        const auto old = sub();
        ASSERT_NE(old, 0u);
        drain();
        flow.onFlowLiveFailed(old + 1, "stale");
        EXPECT_EQ(sub(), old);
        flow.onFlowLiveFailed(old, "busy");
        EXPECT_EQ(sub(), 0u);
        ASSERT_TRUE(timerActive());
        EXPECT_EQ(interval(), expected);
        EXPECT_EQ(retry(), std::min(5000, expected * 2));
        start();
        EXPECT_TRUE(drain().empty()); // timer blocks an early retry
        retryNow();
        EXPECT_NE(sub(), old);
        ASSERT_EQ(drain().size(), 1u);
    }
    auto batch = std::make_shared<Client::FlowBatch>();
    batch->id = sub(); batch->replayReady = true;
    flow.onFlowBarsReceived(batch);
    EXPECT_EQ(retry(), 100);
    flow.onFlowLiveDropped(sub(), "BTC-USD", 1000);
    EXPECT_EQ(sub(), 0u);
    EXPECT_EQ(interval(), 100);
    EXPECT_EQ(retry(), 200);
}

TEST_F(FlowStreamControllerTest, SelectionChangeKeepsRetirementButDropsLiveBars) {
    warm(); select("BTC-USD", M);
    flow.setFlowViewport("BTC-USD", M, T, T + 2*H, -1, true);
    settle(); available(1);
    const auto* sealed = flow.flowBuffer().series(M);
    ASSERT_NE(sealed, nullptr);
    ASSERT_TRUE(sealed->bars.contains(T));
    EXPECT_EQ(sealed->bars.at(T).source, Client::FlowSource::Store);
    live(T + H);
    ASSERT_TRUE(flow.flowBuffer().series(M)->bars.contains(T + H));
    select("ETH-USD", M); settle();
    EXPECT_TRUE(flow.flowBuffer().symbol().isEmpty());
    hide();
    select("BTC-USD", M);
    flow.setFlowViewport("BTC-USD", M, T, T + 2*H, -1, true);
    available();
    ASSERT_EQ(ownership(), 2u);
    const auto* switched = flow.flowBuffer().series(M);
    ASSERT_NE(switched, nullptr);
    EXPECT_FALSE(switched->bars.contains(T + H)); // old live body was dropped
    live(T); // retirement must survive even after its sealed cache body is hidden
    const auto* replayed = flow.flowBuffer().series(M);
    ASSERT_NE(replayed, nullptr);
    EXPECT_FALSE(replayed->bars.contains(T));
    EXPECT_EQ(replayed->coverage.at(T).status, Client::FlowStatus::Building);
}

TEST_F(FlowStreamControllerTest, TimeframeSwitchStartsLiveFromSharedFetcherAvailability) {
    holdBtcAvailability();
    select("BTC-USD", M);
    viewport(M);
    settle();
    available();
    ASSERT_NE(sub(), 0u);
    drain();

    select("BTC-USD", 15*M);
    flow.setFlowViewport("BTC-USD", 15*M, T, T + 2*H, -1, true);
    settle(); // The other holder keeps the fetcher subscribed; no new availability arrives.

    const auto messages = drain();
    const auto live = std::find_if(messages.begin(), messages.end(), [](const auto& message) {
        return message.value("type", "") == "flow_live_subscribe";
    });
    ASSERT_NE(live, messages.end());
    EXPECT_EQ(live->at("symbol"), "BTC-USD");
    EXPECT_EQ(live->at("timeframe_ms"), 900000);
    EXPECT_NE(sub(), 0u);
}

TEST_F(FlowStreamControllerTest, SymbolSwitchStartsLiveFromSharedFetcherAvailability) {
    holdBtcAvailability();
    select("BTC-USD", M);
    viewport(M);
    settle();
    available();
    ASSERT_NE(sub(), 0u);
    drain();

    select("ETH-USD", M);
    flow.setFlowViewport("ETH-USD", M, T, T + M, -1, true);
    settle();
    drain();
    select("BTC-USD", M);
    flow.setFlowViewport("BTC-USD", M, T, T + 2*H, -1, true);
    settle();

    const auto messages = drain();
    const auto live = std::find_if(messages.begin(), messages.end(), [](const auto& message) {
        return message.value("type", "") == "flow_live_subscribe";
    });
    ASSERT_NE(live, messages.end());
    EXPECT_EQ(live->at("symbol"), "BTC-USD");
    EXPECT_EQ(live->at("timeframe_ms"), M);
    EXPECT_NE(sub(), 0u);
}
