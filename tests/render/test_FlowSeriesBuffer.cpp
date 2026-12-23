#include "../support/FixedDisplayTime.hpp"
#include <gtest/gtest.h>
#include "datasources/FlowSeriesBuffer.hpp"
#include "datasources/FlowTimingProbe.hpp"
#include "marketdata/model/TradeData.h"
#include "chart/feeds/CvdFeed.hpp"
#include "chart/feeds/FlowFeed.hpp"
#include "flow/FlowBarBuilder.hpp"
#include "flow/FlowCodec.hpp"
#include "protocol/SentinelStreamClientParseHelpers.hpp"
#include <future>
#include "chart/core/CvdHistory.hpp"
#include "models/DisplayTime.hpp"
#include "datasources/RemoteGridDataSource.hpp"
#include <QCoreApplication>
#include <QEvent>
#include <QEventLoop>
#include <QScopeGuard>

namespace {
using Client = SentinelStreamClient;
using Source = Client::FlowSource;
using Status = Client::FlowStatus;
Client::FlowRecord bar(uint32_t revision = 1, bool complete = false, Source source = Source::Live,
                       int64_t start = 60'000, int64_t tf = 60'000) {
    Client::FlowRecord out;
    out.bar.startMs = start; out.bar.timeframeMs = tf;
    out.revision = revision; out.complete = complete; out.source = source;
    return out;
}
Client::FlowBatch batch(Client::FlowRecord record = bar()) {
    Client::FlowBatch out;
    out.symbol = "BTC-USD"; out.timeframeMs = record.bar.timeframeMs;
    out.bars.push_back(record);
    return out;
}
}
TEST(FlowTimingProbe, BookBytesFollowReplicaSlots) {
    LiveOrderBook empty("BTC-USD");
    EXPECT_EQ(approxBookBytes(empty), 0u);
    LiveOrderBook book("BTC-USD");
    book.initialize(0, 127, 1); // 128 slots per side
    const size_t dense = 2 * 128 * sizeof(double);
    EXPECT_GE(approxBookBytes(book), dense + 2 * 2 * (sizeof(uint64_t) + sizeof(double) + 1));
    EXPECT_LT(approxBookBytes(book), dense + 512);
}
TEST(FlowSeriesBuffer, ApproxMemoryCountsBarsRowsNotablesAndCoverage) {
    FlowSeriesBuffer buffer;
    const auto none = buffer.approxMemory();
    EXPECT_EQ(none.bars, 0u);
    EXPECT_EQ(none.totalBytes(), 0u);
    auto record = bar();
    record.bar.rows.resize(3);
    record.bar.rows.shrink_to_fit();
    record.bar.notable.resize(1);
    buffer.apply(batch(record), 0);
    const auto memory = buffer.approxMemory();
    EXPECT_EQ(memory.series, 1u);
    EXPECT_EQ(memory.bars, 1u);
    EXPECT_EQ(memory.rows, 3u);
    EXPECT_GE(memory.rowBytes, 3 * sizeof(sentinel::flow::Row));
    EXPECT_GE(memory.notableBytes, sizeof(sentinel::flow::Notable));
    EXPECT_GE(memory.nodeBytes, sizeof(FlowSeriesBuffer::Record) + FlowSeriesBuffer::kMapNodeOverheadBytes);
    EXPECT_EQ(memory.coverageRanges, 1u);
    EXPECT_EQ(memory.coveredFromMs, 60'000);
    EXPECT_EQ(memory.coveredToMs, 120'000);
    EXPECT_EQ(memory.totalBytes(), memory.rowBytes + memory.notableBytes + memory.nodeBytes);
    buffer.clear();
    EXPECT_EQ(buffer.approxMemory().totalBytes(), 0u);
}

TEST(FeedTiming, CvdSignatureFollowsFooterDeltaAtTheSameVolume) {
    auto first = std::make_unique<chart::CvdSnapshot>();
    first->series.count = 1;
    first->series.points[0] = {60'000, 60'000, 0.0, 60'000}; // visible reset: the first point stays zero
    first->totals[0] = {2.0, 10.0, true};
    auto same = std::make_unique<chart::CvdSnapshot>(*first);
    EXPECT_EQ(chart::CvdFeed::contentSignature(*first), chart::CvdFeed::contentSignature(*same));
    auto flipped = std::make_unique<chart::CvdSnapshot>(*first);
    flipped->totals[0].delta = -2.0; // buy/sell mix changed, volume did not
    EXPECT_NE(chart::CvdFeed::contentSignature(*first), chart::CvdFeed::contentSignature(*flipped));
}
TEST(FeedTiming, FootprintSignatureFollowsACellThatMovesAtTheSameVolume) {
    auto first = std::make_unique<chart::FlowSnapshot>();
    first->barCount = 1;
    first->cellCount = 1;
    first->bars[0].startMs = 60'000;
    first->bars[0].cellCount = 1;
    first->cells[0] = {100, 1, 5, 7};
    auto same = std::make_unique<chart::FlowSnapshot>(*first);
    EXPECT_EQ(chart::FlowFeed::contentSignature(*first), chart::FlowFeed::contentSignature(*same));
    auto moved = std::make_unique<chart::FlowSnapshot>(*first);
    moved->cells[0].row = 101;
    EXPECT_NE(chart::FlowFeed::contentSignature(*first), chart::FlowFeed::contentSignature(*moved));
    auto widened = std::make_unique<chart::FlowSnapshot>(*first);
    widened->cells[0].span = 2;
    EXPECT_NE(chart::FlowFeed::contentSignature(*first), chart::FlowFeed::contentSignature(*widened));
}
TEST(FeedTiming, FootprintSignatureTracksRowPriceAndAuthorityAcrossCameraChanges) {
    auto out = std::make_unique<chart::FlowSnapshot>();
    const auto signature = [&] { return chart::FlowFeed::contentSignature(*out); };
    out->tickSupplied = false;
    out->nativePrice = 1;
    out->tick = 34. / 675;
    const auto original = signature();
    out->tick = 30. / 675;
    EXPECT_EQ(signature(), original);
    out->nativePrice = .5;
    EXPECT_NE(signature(), original);
    out->tickSupplied = true;
    out->tick = 1;
    const auto supplied = signature();
    EXPECT_NE(supplied, original);
    out->nativePrice = 0;
    EXPECT_EQ(signature(), supplied);
    out->tick = .5;
    EXPECT_NE(signature(), supplied);
    out->nativePrice = out->tick = 1;
    out->grouping = {{1, 1}, true};
    const auto fixed = signature();
    EXPECT_NE(fixed, supplied);
    out->grouping.issue = chart::FootprintRowIssue::Capacity;
    EXPECT_NE(signature(), fixed);
}

#include "flow/FlowChunkCodec.hpp"
#include "protocol/FlowChunkWire.hpp"
namespace {
namespace f = sentinel::flow;
namespace w = protocol::chunks;
constexpr int64_t T = 946684800000LL, M = 60000, H = 60*M, D = 24*H;
w::Availability availability(const QString& symbol = "BTC-USD", int hours = 24) {
    recording::FlowChunkStore::Snapshot s; s.epoch = 1; s.liveFromMs = T;
    if (hours) s.levels[0] = {{T, T+hours*H}};
    return w::parseAvailability(protocol::flowchunks::availability("coinbase:" + symbol.toStdString(), s));
}
f::FlowBar candle(int64_t time, int64_t tf = M, int delta = 1) {
    f::FlowBar b; b.startMs = time; b.timeframeMs = tf;
    b.nativeTick = 1; b.priceScale = b.baseScale = b.quoteScale = 1;
    b.open = b.high = b.low = b.close = b.lowRow = 100;
    b.baseVolume = b.buyVol = b.quoteVolume = delta; b.count = 1;
    b.delta = b.maxRowVol = delta; b.rows = {{0, 0, delta, 0, 1}};
    return b;
}
void cacheHour(f::FlowChunkCache& cache, int hour, const QString& symbol = "BTC-USD") {
    const w::Key key{"coinbase:" + symbol.toStdString(), "flow.rows", M, 1, T+hour*H};
    const auto b = candle(key.startMs);
    const auto data = f::chunks::fromBars(std::span(&b, 1), M, key.startMs, 60);
    const auto bytes = f::chunks::encode(data);
    auto decoded = std::make_shared<const f::chunks::FlowChunk>(f::chunks::decode(bytes, key, 60, 1));
    cache.put(key, decoded, 1, uint64_t(hour+1));
}
}
struct FlowDataSourceTest : testing::Test {
    using Json = nlohmann::json;
    int argc = 1; char name[16] = "flow-source"; char* argv[2] = {name, nullptr};
    QCoreApplication app{argc, argv};
    RemoteGridDataSource source{"127.0.0.1", "1"};
    Client& client() { return *source.streamClient(); }
    void settle() {
        // Cross GUI -> compositor -> transport -> fetcher queued boundaries;
        // no sleeps or sockets, and no worker thread reads GUI members.
        for (int i=0; i<12; ++i) {
            QCoreApplication::processEvents();
            std::promise<void> done;
            source.m_flow.m_flowChunks->queued([&](auto& fetch) { fetch.pump(); done.set_value(); });
            done.get_future().wait();
        }
        QCoreApplication::processEvents();
    }
    std::vector<Json> requests() {
        settle(); client().m_ioc.restart(); client().m_ioc.poll();
        std::vector<Json> out;
        for (const auto& payload : client().m_writeQueue) out.push_back(Json::parse(payload));
        client().m_writeQueue.clear(); return out;
    }
    void ready() {
        // Model a handshake while keeping the final socket write held.
        client().m_isConnected = true; client().m_writeInFlight = true;
        client().connected(); client().serverConfigReceived(ServerConfig{}); settle(); requests();
    }
    void select(const QString& symbol = "BTC-USD", int64_t tf = M, int64_t from = T, int64_t to = T+H) {
        source.subscribeFlowLive(symbol, tf); source.setFlowViewport(symbol, tf, from, to, -1, true); settle();
    }
    void available(const QString& symbol = "BTC-USD", int hours = 24) {
        client().chunkAvailabilityReceived(availability(symbol, hours)); settle();
    }
    void warm(const QString& symbol = "BTC-USD", int hours = 24) {
        for (int h=0; h<hours; ++h) cacheHour(source.m_flow.m_flowChunks->cache(), h, symbol);
    }
    void hideFirst() { source.m_flow.m_flowChunks->cache().hide({"coinbase:BTC-USD", "flow.rows", M, 1, T}); }
    quint64 sub() const { return source.m_flow.m_flowSubscription; }
    std::optional<f::FlowSecondHistory::Request> secondFlight() const { return source.m_flow.m_flowSeconds.flight(); }
    void now(int64_t time) { source.m_candleClockOffsetMs = time-QDateTime::currentMSecsSinceEpoch(); }
    void secondPage() {
        const auto request = secondFlight(); ASSERT_TRUE(request);
        auto b = std::make_shared<Client::FlowBatch>();
        b->secondHistory = true; b->id = request->id; b->symbol = "BTC-USD"; b->timeframeMs = 1000;
        b->oldestMs = request->fromMs;
        b->ranges.push_back({request->fromMs, request->toMs, Status::Complete});
        for (auto time=request->fromMs; time<request->toMs; time+=1000)
            b->bars.push_back({candle(time,1000),1,true,Source::Store});
        client().flowBarsReceived(b); settle();
    }
    int retry() const { return source.m_flow.m_flowRetryMs; }
    int delay() const { return source.m_flow.m_flowTimer.remainingTime(); }
    void retryNow() { source.m_flow.m_flowTimer.stop(); source.m_flow.startFlowLive(); settle(); }
    void live(quint64 id, uint32_t revision, int delta = 1, int64_t tf = M, const QString& symbol = "BTC-USD") {
        auto b = std::make_shared<Client::FlowBatch>(); b->id = id; b->symbol = symbol; b->timeframeMs = tf;
        b->bars.push_back({candle(T, tf, delta), revision, true, Source::Live});
        client().flowBarsReceived(b); settle();
    }
    void barrier() {
        auto b = std::make_shared<Client::FlowBatch>(); b->id = sub(); b->replayReady = true; b->liveFromMs = T;
        client().flowBarsReceived(b); settle();
    }
    size_t ownershipSize() const { return source.m_flow.m_flowOwnership.size(); }
    void hostChanged() { source.m_flow.m_flowChunks->queued([](auto& fetch) { fetch.hostChanged(); }); settle(); }
    void receive(const Json& message) {
        client().handleMessage(message.dump());
        std::promise<void> done;
        net::post(*client().m_decodePool, [&] { done.set_value(); });
        done.get_future().wait(); settle();
    }
    void receiveChunk(quint64 request, const w::Frame& frame) {
        client().handleBinaryMessage(std::make_shared<std::vector<uint8_t>>(
            heatmap::encodeChunkEnvelope(request, w::encode(frame))));
        const auto done = std::make_shared<std::promise<void>>();
        auto finished = done->get_future();
        net::post(*client().m_decodePool, [done] { done->set_value(); });
        ASSERT_EQ(finished.wait_for(std::chrono::seconds(10)), std::future_status::ready);
        settle();
    }
    void checkDestructionOrder() {
        auto owned = std::make_unique<RemoteGridDataSource>("127.0.0.1", "1");
        bool serviceGone = false;
        QObject::connect(&owned->m_flow.m_flowChunks->fetcher(), &QObject::destroyed, [&] { serviceGone = true; });
        QObject::connect(owned->streamClient(), &QObject::destroyed, [&] { EXPECT_TRUE(serviceGone); });
        owned.reset(); EXPECT_TRUE(serviceGone);
    }
};
TEST_F(FlowDataSourceTest, AvailabilityPrecedesLiveAndReadyEndsReplay) {
    ready(); select();
    const auto before = requests();
    ASSERT_FALSE(before.empty());
    for (const auto& j : before) EXPECT_EQ(j.at("type"), "chunk_availability_subscribe");
    EXPECT_EQ(sub(), 0u);
    available();
    EXPECT_NE(sub(), 0u);
    live(sub(), 9); barrier(); EXPECT_EQ(retry(), 100);
    ASSERT_NE(source.flowBuffer().series(M), nullptr);
    EXPECT_EQ(source.flowBuffer().series(M)->bars.at(T).revision, 9u);
}
TEST_F(FlowDataSourceTest, RefusalBackoffAndResubscribeResetLiveRevisions) {
    ready(); select(); available("BTC-USD", 0);
    const auto old = sub(); live(old, 99, 7); barrier();
    client().flowLiveFailed(old, "busy"); settle();
    EXPECT_EQ(sub(), 0u); EXPECT_GE(delay(), 0); EXPECT_LE(delay(), 100); EXPECT_EQ(retry(), 200);
    retryNow(); const auto replacement = sub(); ASSERT_NE(old, replacement);
    ASSERT_NE(source.flowBuffer().series(M), nullptr);
    EXPECT_TRUE(source.flowBuffer().series(M)->bars.empty());
    live(old, 100, 8); EXPECT_TRUE(source.flowBuffer().series(M)->bars.empty());
    live(replacement, 1, 2); barrier();
    EXPECT_EQ(source.flowBuffer().series(M)->bars.at(T).bar.delta, 2);
    EXPECT_EQ(retry(), 100);
}
TEST_F(FlowDataSourceTest, WarmPanAndSymbolTimeframeRoundTripNeverRefetch) {
    ready(); warm(); warm("ETH-USD"); select(); available(); requests();
    for (const auto tf : {M, 5*M, H, 4*H, D}) {
        select("BTC-USD", tf, T, T+D); available();
        ASSERT_NE(source.flowBuffer().series(tf), nullptr);
        EXPECT_EQ(source.flowBuffer().series(tf)->bars.size(), size_t(tf < H ? 24 : D/tf));
        for (const auto& j : requests()) EXPECT_NE(j.at("type"), "chunk_request");
    }
    select("ETH-USD"); available("ETH-USD");
    for (const auto& j : requests()) EXPECT_NE(j.at("type"), "chunk_request");
    select(); available();
    for (const auto& j : requests()) EXPECT_NE(j.at("type"), "chunk_request");
    source.setFlowViewport("BTC-USD", M, T+H, T+2*H, -1, true); settle();
    for (const auto& j : requests()) EXPECT_NE(j.at("type"), "chunk_request");
    EXPECT_EQ(source.flowBuffer().series(M)->bars.begin()->first, T);
    EXPECT_EQ(source.flowBuffer().series(M)->coverage.size(), 180u);
}
TEST_F(FlowDataSourceTest, OneSecondHistoryNeverUsesChunksAndDisconnectClearsSelection) {
    ready(); now(T+1000); select("BTC-USD", 1000, T, T+1000);
    const auto sent = requests();
    ASSERT_EQ(sent.size(), 2u);
    EXPECT_EQ(sent[0].at("type"), "flow_live_subscribe");
    EXPECT_EQ(sent[1].at("type"), "flow_history_request");
    EXPECT_EQ(sent[1].at("timeframe_ms"), 1000);
    EXPECT_LT(sent[1].at("end_time_ms").get<int64_t>(), T+1000);
    live(sub(), 1, 3, 1000);
    ASSERT_NE(source.flowBuffer().series(1000), nullptr);
    EXPECT_EQ(source.flowBuffer().series(1000)->bars.at(T).bar.delta, 3);
    client().disconnected(); settle();
    EXPECT_TRUE(source.flowBuffer().symbol().isEmpty());
    select(); EXPECT_EQ(sub(), 0u);
}
TEST(FlowTimingProbe, ReportsCacheFetchAndLiveWithVisibleLatency) {
    FlowTimingProbe probe(true); FlowSeriesBuffer buffer;
    auto b = batch({candle(T), 0, true, Source::Store}); buffer.apply(b, 0);
    probe.viewChanged("BTC-USD", M, T, T+M, 10);
    auto filled = probe.applied(buffer, 10, T+M); ASSERT_TRUE(filled);
    EXPECT_EQ(filled->sinceLastChangeMs, 0); EXPECT_FALSE(filled->fetched); EXPECT_EQ(filled->sealed, 1u);
    probe.viewChanged("BTC-USD", M, T+M, T+2*M, 20);
    EXPECT_FALSE(probe.applied(buffer, 30, T+2*M)); probe.fetched();
    b.bars[0].bar.startMs = T+M; buffer.apply(b, 0);
    filled = probe.applied(buffer, 40, T+2*M); ASSERT_TRUE(filled);
    EXPECT_EQ(filled->sinceLastChangeMs, 20); EXPECT_TRUE(filled->fetched);
    buffer.clear(); b.bars[0].source = Source::Live; buffer.apply(b, 0);
    probe.viewChanged("BTC-USD", M, T+M, T+2*M, 50);
    filled = probe.applied(buffer, 51, T+2*M); ASSERT_TRUE(filled);
    EXPECT_EQ(filled->live, 1u); EXPECT_FALSE(filled->fetched);
}
TEST(FlowSeriesBuffer, SummaryPrefixKeepsCvdAndFooterStableAcrossPans) {
    const auto before = DisplayTime::instance().zoneId();
    const auto cleanup = qScopeGuard([&] { DisplayTime::instance().setZone(before); });
    DisplayTime::instance().setZone("UTC");
    f::FlowChunkCache cache; f::FlowChunkView state; FlowSeriesBuffer buffer;
    for (int h=0; h<24; ++h) cacheHour(cache, h);
    auto first = std::make_unique<chart::CvdSnapshot>();
    auto pan = std::make_unique<chart::CvdSnapshot>();
    const auto build = [&](int start, chart::CvdSnapshot& out) {
        f::FlowChunkWant want{"coinbase:BTC-USD", "flow.summary", H, T+start*H, T+(start+2)*H, 1};
        buffer.replace("BTC-USD", H, state.compose(cache, want, availability(), T));
        const auto* series = buffer.series(H); ASSERT_NE(series, nullptr);
        EXPECT_EQ(series->bars.size(), 2u);
        for (const auto& [time, record] : series->bars) EXPECT_TRUE(record.bar.rows.empty());
        MappingFrameContext frame; frame.activeTimeframeMs = H; frame.raster.valid = true;
        frame.raster.drawnStartMs = double(want.fromMs); frame.raster.drawnEndMs = double(want.toMs);
        chart::CvdFeed::build(out, *series, frame, chart::CvdReset::Day, SessionCalendar::Unit::Day);
    };
    build(2, *first); build(3, *pan);
    ASSERT_EQ(first->series.count, 2); ASSERT_EQ(pan->series.count, 2);
    EXPECT_EQ(first->series.points[0].value, 3);
    EXPECT_EQ(first->series.points[1].timeMs, pan->series.points[0].timeMs);
    EXPECT_EQ(first->series.points[1].value, pan->series.points[0].value);
    EXPECT_EQ(pan->series.points[0].loadedFromMs, T);
    EXPECT_TRUE(pan->totals[0].valid); EXPECT_EQ(pan->totals[0].delta, 1); EXPECT_EQ(pan->totals[0].volume, 1);
}
TEST_F(FlowDataSourceTest, NoDemandBeforeConfigAndNoChunkAtOrAfterLiveEdge) {
    select(); EXPECT_TRUE(requests().empty());
    client().connected(); settle(); requests();
    select(); EXPECT_TRUE(requests().empty());
    client().serverConfigReceived(ServerConfig{}); settle();
    select("BTC-USD", M, T, T+3*H); requests(); available("BTC-USD", 1);
    const auto sent = requests(); size_t chunks = 0;
    for (const auto& j : sent) if (j.at("type") == "chunk_request") {
        for (const auto& time : j.at("starts")) { ++chunks; EXPECT_EQ(time, T); }
    }
    EXPECT_EQ(chunks, 1u);
}
TEST_F(FlowDataSourceTest, SubscribeBackoffCapsAtFiveSeconds) {
    ready(); select(); available("BTC-USD", 0);
    for (const int expected : {100, 200, 400, 800, 1600, 3200, 5000, 5000}) {
        client().flowLiveFailed(sub(), "busy"); settle();
        EXPECT_GT(delay(), expected-100); EXPECT_LE(delay(), expected);
        retryNow(); ASSERT_NE(sub(), 0u);
    }
}

TEST_F(FlowDataSourceTest, SwitchingAwayAndBackCannotReviveASealedPreview) {
    ready(); warm(); select(); available();
    ASSERT_EQ(source.flowBuffer().series(M)->bars.at(T).source, Source::Store);
    select("ETH-USD"); select(); hideFirst(); available("BTC-USD", 0);
    live(sub(), UINT32_MAX, 99);
    const auto* series = source.flowBuffer().series(M); ASSERT_NE(series, nullptr);
    EXPECT_FALSE(series->bars.contains(T));
    EXPECT_EQ(series->coverage.at(T).status, Status::Building);
}

TEST(FlowSeriesBuffer, StoreBeatsLiveAndRevisionsCompareOnlyWithinSource) {
    FlowSeriesBuffer buffer;
    buffer.apply(batch(bar(99)), 0);
    buffer.apply(batch(bar(1, false, Source::Store)), 0);
    buffer.apply(batch(bar(UINT32_MAX, true)), 0);
    EXPECT_EQ(buffer.series(M)->bars.at(M).source, Source::Store);
    buffer.apply(batch(bar(1, true, Source::Store)), 0);
    buffer.apply(batch(bar(1, false, Source::Store)), 0);
    buffer.apply(batch(bar(0, false, Source::Store)), 0);
    EXPECT_TRUE(buffer.series(M)->bars.at(M).complete);
    buffer.apply(batch(bar(2, false, Source::Store)), 0);
    EXPECT_FALSE(buffer.series(M)->bars.at(M).complete);
}
TEST_F(FlowDataSourceTest, RoundTripWaitsForFreshAvailabilityBeforeLive) {
    ready(); warm(); select(); available(); const auto old = sub(); requests();
    select("ETH-USD"); available("ETH-USD", 0); select();
    EXPECT_EQ(sub(), 0u);
    for (const auto& request : requests())
        if (request.at("type") == "flow_live_subscribe") EXPECT_EQ(request.at("symbol"), "ETH-USD");
    available(); EXPECT_NE(sub(), 0u); EXPECT_NE(sub(), old);
}
TEST_F(FlowDataSourceTest, DrawnMarginKeepsBarsLeftOfTheRequestedWindow) {
    ready(); warm(); select("BTC-USD", M, T+5*M, T+H); available();
    const auto* series = source.flowBuffer().series(M); ASSERT_NE(series, nullptr);
    EXPECT_TRUE(series->bars.contains(T));
    EXPECT_TRUE(source.flowBuffer(true).series(M)->bars.contains(T));
    EXPECT_LE(series->coverage.size(), FlowSeriesBuffer::kMaxBuckets);
}
TEST_F(FlowDataSourceTest, DisconnectReconnectAndDroppedFrameReplayResetRevisions) {
    ready(); select(); available("BTC-USD", 0); const auto old = sub(); live(old, 99);
    client().disconnected(); settle(); ready(); select(); EXPECT_EQ(sub(), 0u);
    available("BTC-USD", 0); const auto connected = sub(); EXPECT_NE(old, connected);
    live(old, 100, 9); live(connected, 1, 2); barrier();
    EXPECT_EQ(source.flowBuffer().series(M)->bars.at(T).bar.delta, 2);
    client().flowLiveDropped(connected, "BTC-USD", M, T); settle();
    EXPECT_EQ(sub(), 0u); EXPECT_EQ(retry(), 200); retryNow();
    EXPECT_TRUE(source.flowBuffer().series(M)->bars.empty());
    live(connected, 100, 9); live(sub(), 1, 3); barrier();
    EXPECT_EQ(source.flowBuffer().series(M)->bars.at(T).bar.delta, 3);
}
TEST_F(FlowDataSourceTest, OwnershipMetadataIsBoundedAndHostScoped) {
    ready();
    for (int i=0; i<40; ++i) select(QString("TEST%1-USD").arg(i));
    EXPECT_EQ(ownershipSize(), 32u);
    hostChanged(); EXPECT_EQ(ownershipSize(), 1u); EXPECT_EQ(sub(), 0u);
}
TEST_F(FlowDataSourceTest, DestructionJoinsServiceBeforeStreamClient) { checkDestructionOrder(); }

TEST_F(FlowDataSourceTest, CvdSecondBarsRespectCapAndLabelActualLoadedTime) {
    auto& display = DisplayTime::instance();
    const auto before = display.zoneId();
    const auto restore = qScopeGuard([&] { display.setZone(before); });
    display.setZone("UTC"); // this fixture pins a UTC clock, independent of the default and host
    ready(); now(T+20*H); select("BTC-USD", 1000, T+12*H, T+15*H);
    source.setFlowViewport("BTC-USD",1000,T+12*H,T+15*H,T,true); settle();
    for (int i=0; i<40 && secondFlight(); ++i) secondPage();
    EXPECT_FALSE(secondFlight());
    const auto* series=source.flowBuffer().series(1000); ASSERT_NE(series,nullptr);
    ASSERT_EQ(series->bars.size(),FlowSeriesBuffer::kMaxBuckets);
    EXPECT_EQ(series->bars.begin()->first,T+15*H-int64_t(FlowSeriesBuffer::kMaxBuckets)*1000);
    auto out=std::make_unique<chart::CvdSnapshot>(); MappingFrameContext frame;
    frame.activeTimeframeMs=1000; frame.raster.valid=true;
    frame.raster.drawnStartMs=T+12*H; frame.raster.drawnEndMs=T+15*H;
    chart::CvdFeed::build(*out,*series,frame,chart::CvdReset::Day, SessionCalendar::Unit::Day);
    EXPECT_STREQ(out->label.data(),"CVD day since 12:43 loaded");
    EXPECT_TRUE(out->totals[0].valid); EXPECT_EQ(out->totals[0].delta,1);
}
TEST_F(FlowDataSourceTest, ColdSecondReplayRejectsPreviousSelectionAndDuplicatePages) {
    ready(); now(T+H); select("BTC-USD",1000,T,T+1000);
    const auto first=secondFlight(); ASSERT_TRUE(first);
    select("ETH-USD",1000,T,T+1000); select("BTC-USD",1000,T,T+1000);
    ASSERT_TRUE(secondFlight()); EXPECT_NE(secondFlight()->id,first->id);
    auto stale=std::make_shared<Client::FlowBatch>(); stale->id=first->id;
    stale->secondHistory=true; stale->symbol="BTC-USD"; stale->timeframeMs=1000;
    stale->bars.push_back({candle(T,1000,99),1,true,Source::Store});
    client().flowBarsReceived(stale); settle(); EXPECT_TRUE(source.flowBuffer().symbol().isEmpty());
    secondPage(); EXPECT_FALSE(secondFlight());
    EXPECT_EQ(source.flowBuffer().series(1000)->bars.at(T).bar.delta,1);
    client().flowBarsReceived(stale); settle();
    EXPECT_EQ(source.flowBuffer().series(1000)->bars.at(T).bar.delta,1);
}
TEST_F(FlowDataSourceTest, FreshSecondHistoryRebinsWithoutAnyHeatmapPresetOrAnotherDelivery) {
    ready(); now(T + H); select("BTC-USD", 1000, T, T + 9000);
    MappingFrameContext frame;
    frame.activeTimeframeMs = 1000;
    chart_raster::RasterInputs in{T, T + 9000, 85, 119, {}, 1000, 0, 1053, 675};
    frame.raster = chart_raster::computeRaster(in, {});
    chart::FlowMailbox mailbox;
    chart::FlowFeed feed(mailbox);
    feed.setPorts({[&] { return frame; }, [] { return QString("BTC-USD"); }, [] {}});
    feed.bindSource(source);
    feed.setEnabled(true);
    auto current = std::make_unique<chart::FlowSnapshot>();
    feed.publishRows();
    ASSERT_TRUE(mailbox.take(current));
    EXPECT_EQ(current->cellCount, 0);
    EXPECT_EQ(current->windowState, chart::FlowSnapshot::WindowState::Loading);
    secondPage();
    for (double tick : {0., 2., 0.}) {
        in.tick = tick;
        frame.raster = chart_raster::computeRaster(in, {});
        feed.onFrameChanged();
        feed.publishRows();
        ASSERT_TRUE(mailbox.take(current));
        ASSERT_TRUE(current->valid);
        EXPECT_EQ(current->tick, frame.raster.tick);
        EXPECT_EQ(current->tickSupplied, tick > 0);
        EXPECT_EQ(current->rowPrice(), tick > 0 ? tick : 1);
        EXPECT_EQ(current->visibleBarCount, 9);
        EXPECT_EQ(current->skippedBars, 0);
        EXPECT_EQ(current->truncatedBars, 0);
        ASSERT_GE(current->cellCount, 9);
        EXPECT_EQ(current->cells[0].row, tick > 0 ? 50 : 100);
        EXPECT_EQ(current->cells[0].askVol, 1);
    }
}
TEST_F(FlowDataSourceTest, APartialWindowCanLockAndPauseOnAnIncompatibleReplacementWithoutLosingTheLock) {
    using Issue = chart::FootprintRowIssue;
    using State = chart::FlowSnapshot::WindowState;
    MappingFrameContext frame;
    frame.activeTimeframeMs = 1000;
    frame.raster = chart_raster::computeRaster({T, T+2000, 90, 120, {}, 1000, 0, 200, 600}, {});
    chart::FootprintCoverage coverage;
    chart::FlowMailbox mailbox(&coverage);
    chart::FlowFeed feed(mailbox);
    chart::FootprintStep saved;
    feed.setPorts({[&] { return frame; }, [] { return QString("BTC-USD"); }, [] {}});
    feed.setRowLookup([&](const QString&, int64_t) { return saved; });
    feed.setEnabled(true);
    auto out = std::make_unique<chart::FlowSnapshot>();
    const auto rows = [&] { return feed.rowSelection().rows; };
    const auto deliver = [&](int64_t start, int step, int volume, uint32_t revision, bool sealed) {
        auto bar = candle(start, 1000, volume);
        bar.nativeTick = step; bar.lowRow = 100 / step;
        auto update = std::make_shared<Client::FlowBatch>(batch({bar, revision, false, Source::Live}));
        update->ranges.push_back({T, T+2000, Status::Partial, 1, 1, sealed});
        feed.receive(update);
        feed.publishRows();
    };
    feed.publishRows();
    ASSERT_TRUE(mailbox.take(out));
    EXPECT_FALSE(rows().canLock());
    deliver(T, 5, 10, 1, false);
    EXPECT_FALSE(rows().canLock()) << "a pending snapshot has not been drawn";
    ASSERT_TRUE(mailbox.take(out));
    EXPECT_EQ(out->windowState, State::Loading);
    ASSERT_TRUE(rows().canLock());
    EXPECT_EQ(rows().step, (chart::FootprintStep{5, 1}));
    frame.raster.drawnMinPrice += 1;
    EXPECT_FALSE(rows().canLock()) << "a menu opened after a pan needs the new visible rows";
    frame.raster.drawnMinPrice -= 1;
    const auto height = frame.raster.heightDev;
    frame.raster.heightDev = 0;
    EXPECT_FALSE(rows().canLock()) << "the old snapshot cannot authorize an empty surface";
    frame.raster.heightDev = height;
    deliver(T, 5, 11, 2, true);
    ASSERT_TRUE(mailbox.take(out));
    EXPECT_EQ(out->windowState, State::Incomplete);
    ASSERT_TRUE(rows().canLock());
    const auto shown = feed.rowSelection();
    saved = shown.rows.step;
    feed.refreshRows();
    EXPECT_FALSE(feed.rowSelection().matches(shown));
    EXPECT_TRUE(coverage.fixed);
    EXPECT_EQ(coverage.barCount, 0);
    ASSERT_TRUE(mailbox.take(out));
    EXPECT_FALSE(out->valid);
    deliver(T+1000, 1, 20, 1, true);
    ASSERT_TRUE(mailbox.take(out));
    EXPECT_TRUE(rows().fixed);
    EXPECT_FALSE(rows().paused());
    EXPECT_EQ(out->windowState, State::Incomplete);
    ASSERT_EQ(out->barCount, 2);
    EXPECT_EQ(out->bars[0].askVol, 11);
    EXPECT_EQ(out->bars[1].askVol, 20);
    EXPECT_EQ(coverage.barCount, 2);
    deliver(T+1000, 2, 30, 2, true);
    ASSERT_TRUE(mailbox.take(out));
    EXPECT_EQ(rows().issue, Issue::Incompatible);
    EXPECT_EQ(rows().step, saved);
    EXPECT_EQ(out->windowState, State::Incomplete);
    EXPECT_EQ(out->cellCount, 0);
    EXPECT_EQ(coverage.barCount, 0);
    deliver(T+1000, 1, 40, 3, true);
    ASSERT_TRUE(mailbox.take(out));
    EXPECT_EQ(rows().issue, Issue::None);
    ASSERT_EQ(out->cellCount, 2);
    const auto& replaced = out->bars[1];
    EXPECT_EQ(out->cells[size_t(replaced.firstCell)].askVol, 40);
    EXPECT_EQ(replaced.maxSideVol, 40);
    EXPECT_EQ(replaced.askVol, 40);
    deliver(T+1000, 2, 50, 4, true);
    ASSERT_TRUE(mailbox.take(out));
    ASSERT_TRUE(rows().paused());
    saved = {};
    feed.refreshRows();
    EXPECT_FALSE(rows().fixed);
    EXPECT_FALSE(coverage.fixed);
    feed.publishRows();
    ASSERT_TRUE(mailbox.take(out));
    EXPECT_EQ(out->cellCount, 2);
    EXPECT_EQ(rows().issue, Issue::Mixed);
    EXPECT_FALSE(rows().canLock());
}
TEST_F(FlowDataSourceTest, WireLiveBarReachesFootprintBinning) {
    ready(); select(); available("BTC-USD",0);
    const auto bytes=f::encodeFlowBar(candle(T,M,7));
    receive(Json{{"type","flow_bar"},{"schema_version",1},{"sub",sub()},
        {"symbol","BTC-USD"},{"timeframe_ms",M},{"bucket_start_ms",T},{"revision",1},
        {"complete",true},{"source","live"},{"price_scale",1},{"row_tick_units",1},
        {"encoding","FLB1/base64"},{"bar",QByteArray(reinterpret_cast<const char*>(bytes.data()),bytes.size()).toBase64().toStdString()}});
    const auto* series=source.flowBuffer().series(M); ASSERT_NE(series,nullptr);
    ASSERT_TRUE(series->bars.contains(T));
    MappingFrameContext frame; frame.activeTimeframeMs=M; frame.viewportValid=true;
    frame.surfaceBounds={0,0,200,180}; frame.surfaceDpr=1;
    auto& r=frame.raster; r.valid=true; r.dpr=1; r.tick=1; r.tfMs=M;
    r.rowPx=r.rowPxF=18; r.colPx=r.colPxF=100; r.drawnStartMs=T; r.drawnEndMs=T+M;
    r.drawnMinPrice=95; r.drawnMaxPrice=105; r.topF=1890; r.topRowIndex=1890; r.heightDev=180; r.widthDev=200;
    auto out=std::make_unique<chart::FlowSnapshot>();
    ASSERT_TRUE(chart::FlowFeed::bin(*out,*series,frame));
    ASSERT_EQ(out->barCount,1); ASSERT_EQ(out->cellCount,1);
    EXPECT_EQ(out->bars[0].delta,7); EXPECT_EQ(out->cells[0].askVol,7);
}

TEST_F(FlowDataSourceTest, RestartBucketReplacedAtSeal) {
    ready();
    int scenario = 0;
    for (const bool rows : {true, false}) for (const bool partial : {false, true}) {
        SCOPED_TRACE(testing::Message() << "rows=" << rows << " partial=" << partial);
        // Each scenario has its own day, so neither cached chunks nor retired live
        // ownership from another scenario can satisfy this demand.
        const int64_t hour = T + scenario++ * D + 17 * H, tf = 5 * M, restart = hour + tf;
        source.unsubscribeFlowLive(); settle(); requests();
        source.subscribeFlowLive("BTC-USD", tf);
        source.setFlowViewport("BTC-USD", tf, hour, hour + 3 * tf, -1, rows);
        recording::FlowChunkStore::Snapshot availability;
        availability.epoch = 1; availability.liveFromMs = hour;
        const auto advertise = [&] {
            client().chunkAvailabilityReceived(w::parseAvailability(
                protocol::flowchunks::availability("coinbase:BTC-USD", availability)));
            settle();
        };
        advertise();
        const auto subscription = sub(); ASSERT_NE(subscription, 0u);
        for (const auto& message : requests()) EXPECT_NE(message.at("type"), "chunk_request");
        const auto sendLive = [&](int64_t time, int delta, bool complete, uint32_t revision) {
            const auto bytes = f::encodeFlowBar(candle(time, tf, delta));
            receive(Json{{"type", "flow_bar"}, {"schema_version", 1}, {"sub", subscription},
                {"symbol", "BTC-USD"}, {"timeframe_ms", tf}, {"bucket_start_ms", time},
                {"revision", revision}, {"complete", complete}, {"coverage", complete ? "complete" : "building"},
                {"source", "live"}, {"price_scale", 1}, {"row_tick_units", 1}, {"encoding", "FLB1/base64"},
                {"bar", QByteArray(reinterpret_cast<const char*>(bytes.data()), bytes.size()).toBase64().toStdString()}});
        };
        sendLive(hour, 2, true, 1);
        sendLive(restart, 3, false, 99); // Only the 17:08:47 post-restart trade is in RAM.
        sendLive(hour + 2 * tf, 7, true, 1);
        MappingFrameContext frame;
        frame.activeTimeframeMs = tf; frame.viewportValid = true;
        frame.surfaceBounds = {0, 0, 300, 180}; frame.surfaceDpr = 1;
        auto& raster = frame.raster;
        raster.valid = true; raster.dpr = 1; raster.tick = 1; raster.tfMs = tf;
        raster.rowPx = raster.rowPxF = 18; raster.colPx = raster.colPxF = 100;
        raster.drawnStartMs = hour; raster.drawnEndMs = hour + 3 * tf;
        raster.drawnMinPrice = 95; raster.drawnMaxPrice = 105;
        raster.topF = raster.topRowIndex = 1890; raster.heightDev = 180; raster.widthDev = 300;
        const auto check = [&](bool sealed) {
            const auto* summary = source.flowBuffer(true).series(tf); ASSERT_NE(summary, nullptr);
            ASSERT_TRUE(summary->bars.contains(restart));
            const auto& record = summary->bars.at(restart);
            EXPECT_EQ(record.source, sealed ? Source::Store : Source::Live);
            EXPECT_EQ(record.complete, sealed && !partial);
            EXPECT_EQ(summary->coverage.at(restart).status,
                sealed ? (partial ? Status::Partial : Status::Complete) : Status::Building);
            auto cvd = std::make_unique<chart::CvdSnapshot>();
            chart::CvdFeed::build(*cvd, *summary, frame, chart::CvdReset::Day, SessionCalendar::Unit::Day);
            ASSERT_EQ(cvd->series.count, 3);
            const double deltas[] = {2, sealed ? 9.0 : 3.0, 7};
            const double volumes[] = {2, sealed ? 13.0 : 3.0, 7};
            double cumulative = 0;
            for (int i = 0; i < 3; ++i) {
                cumulative += deltas[i];
                EXPECT_EQ(cvd->series.points[size_t(i)].timeMs, hour + i * tf);
                EXPECT_DOUBLE_EQ(cvd->series.points[size_t(i)].value, cumulative);
                EXPECT_TRUE(cvd->totals[size_t(i)].valid);
                EXPECT_DOUBLE_EQ(cvd->totals[size_t(i)].delta, deltas[i]);
                EXPECT_DOUBLE_EQ(cvd->totals[size_t(i)].volume, volumes[i]);
            }
            const auto* picture = source.flowBuffer().series(tf); ASSERT_NE(picture, nullptr);
            if (!rows) { EXPECT_TRUE(picture->bars.empty()); return; }
            auto footprint = std::make_unique<chart::FlowSnapshot>();
            ASSERT_TRUE(chart::FlowFeed::bin(*footprint, *picture, frame));
            ASSERT_EQ(footprint->barCount, 3); ASSERT_EQ(footprint->cellCount, 3);
            EXPECT_EQ(footprint->bars[1].startMs, restart);
            EXPECT_EQ(footprint->bars[1].delta, sealed ? 9 : 3);
            const auto& cell = footprint->cells[size_t(footprint->bars[1].firstCell)];
            EXPECT_EQ(cell.askVol, sealed ? 11 : 3); EXPECT_EQ(cell.bidVol, sealed ? 2 : 0);
        };
        ASSERT_NO_FATAL_FAILURE(check(false));
        availability.levels[0] = {{hour, hour + H}};
        advertise();
        std::vector<Json> chunks;
        for (const auto& message : requests()) {
            EXPECT_NE(message.at("type"), "flow_live_subscribe");
            if (message.at("type") == "chunk_request") chunks.push_back(message);
        }
        ASSERT_EQ(chunks.size(), 1u);
        const auto& request = chunks.front();
        EXPECT_EQ(request.at("instrument"), "coinbase:BTC-USD");
        EXPECT_EQ(request.at("channel"), rows ? "flow.rows" : "flow.summary");
        EXPECT_EQ(request.at("level_ms"), M); EXPECT_EQ(request.at("price_step"), rows ? 1 : 0);
        EXPECT_EQ(request.at("starts"), Json::array({hour}));
        auto sell = candle(hour + 7 * M, M, 2);
        sell.buyVol = 0; sell.sellVol = 2; sell.delta = -2; sell.rows = {{0, 2, 0, 1, 0}};
        const std::vector<f::FlowBar> bars{candle(hour, M, 2), candle(restart, M, 8), sell,
            candle(hour + 8 * M, M, 3), candle(hour + 10 * M, M, 7)};
        using Coverage = f::chunks::Status;
        const std::vector<f::chunks::CoverageRun> coverage{{0, 5, Coverage::Complete},
            {5, 10, partial ? Coverage::Partial : Coverage::Complete}, {10, 60, Coverage::Complete}};
        const auto data = f::chunks::fromBars(bars, M, hour, 60, nullptr, {}, coverage);
        w::Frame reply;
        reply.key = {"coinbase:BTC-USD", rows ? "flow.rows" : "flow.summary", M, rows ? 1u : 0u, hour};
        reply.epoch = 1; reply.endMs = reply.committedThroughMs = hour + H;
        reply.payload = f::chunks::encode(data, !rows); reply.contentHash = w::contentHash(reply);
        ASSERT_NO_FATAL_FAILURE(receiveChunk(request.at("req").get<quint64>(), reply));
        ASSERT_NO_FATAL_FAILURE(check(true));
        // A higher-revision queued preview must not reclaim sealed ownership.
        sendLive(restart, 999, false, UINT32_MAX);
        ASSERT_NO_FATAL_FAILURE(check(true));
        EXPECT_EQ(sub(), subscription);
        for (const auto& message : requests()) {
            EXPECT_NE(message.at("type"), "chunk_request");
            EXPECT_NE(message.at("type"), "flow_live_subscribe");
        }
    }
}

namespace {
// 2026-03-10: New York opens at 13:30 UTC (between the US and UK DST changes).
constexpr int64_t Mar10 = 1773100800000LL;
FlowSeriesBuffer::Series bars(int64_t tf, int64_t from, int count) {
    FlowSeriesBuffer::Series s;
    for (int i = 0; i < count; ++i) {
        Client::FlowRecord r; r.bar.startMs = from + i * tf; r.bar.timeframeMs = tf;
        r.bar.baseScale = 1; r.bar.delta = i + 1; r.complete = true;
        s.bars[r.bar.startMs] = r;
        s.coverage[r.bar.startMs] = {r.bar.startMs, r.bar.startMs + tf, Status::Complete};
    }
    return s;
}
chart::CvdSnapshot fold(const FlowSeriesBuffer::Series& s, int64_t tf, chart::CvdReset reset, SessionCalendar::Unit unit,
                        const SessionCalendar::Cities& cities = SessionCalendar::Cities::standard()) {
    MappingFrameContext frame; frame.activeTimeframeMs = tf; frame.raster.valid = true;
    frame.raster.drawnStartMs = double(s.bars.begin()->first); frame.raster.drawnEndMs = double(s.bars.rbegin()->first + tf);
    chart::CvdSnapshot out;
    chart::CvdFeed::build(out, s, frame, reset, unit, cities);
    return out;
}
std::vector<std::pair<int64_t, double>> values(const chart::CvdSnapshot& s) {
    std::vector<std::pair<int64_t, double>> out;
    for (int i = 0; i < s.series.count; ++i) out.push_back({s.series.points[size_t(i)].timeMs, s.series.points[size_t(i)].value});
    return out;
}
}
// Declared rule: CVD resets at bar level. With the trading sessions, the 1h bar that contains
// New York's 09:30 open (13:00 UTC) starts New York and counts wholly to it; on 30m bars the
// reset is exactly at the open.
TEST(CvdSessionReset, BarHoldingTheNewYorkOpenStartsNewYork) {
    const auto before = DisplayTime::instance().zoneId();
    const auto cleanup = qScopeGuard([&] { DisplayTime::instance().setZone(before); });
    DisplayTime::instance().setZone("UTC");
    using P = std::vector<std::pair<int64_t, double>>;
    const auto hourly = fold(bars(H, Mar10 + 10*H, 5), H, chart::CvdReset::Session, SessionCalendar::Unit::Sessions);
    // Bars 10:00..14:00 carry deltas 1..5. London: 1, 3, 6. New York from the 13:00 bar: 4, 9.
    EXPECT_EQ(values(hourly), (P{{Mar10 + 10*H, 1}, {Mar10 + 11*H, 3}, {Mar10 + 12*H, 6}, {Mar10 + 13*H, 4}, {Mar10 + 14*H, 9}}));
    EXPECT_EQ(hourly.series.points[3].resetMs, Mar10 + 13*H) << "New York begins at its bar";
    EXPECT_EQ(chart::cvdHistoryAnchor(Mar10 + 14*H, H, 1, chart::CvdReset::Session, SessionCalendar::Unit::Sessions,
                                      QTimeZone::utc()), Mar10 + 13*H) << "history from that bar";
    const auto halfHourly = fold(bars(30*M, Mar10 + 12*H, 4), 30*M, chart::CvdReset::Session, SessionCalendar::Unit::Sessions);
    // 12:00, 12:30, 13:00 London (1, 3, 6); 13:30 New York (4): exact at the open.
    EXPECT_EQ(values(halfHourly), (P{{Mar10 + 12*H, 1}, {Mar10 + 12*H + 30*M, 3}, {Mar10 + 13*H, 6}, {Mar10 + 13*H + 30*M, 4}}));
    // Day resets keep the bar-start rule: Kolkata's midnight (18:30 UTC) inside the 18:00 bar.
    DisplayTime::instance().setZone("Asia/Kolkata");
    const auto day = fold(bars(H, Mar10 + 17*H, 3), H, chart::CvdReset::Day, SessionCalendar::Unit::Sessions);
    EXPECT_EQ(values(day), (P{{Mar10 + 17*H, 1}, {Mar10 + 18*H, 3}, {Mar10 + 19*H, 3}}));
}
TEST(CvdSessionReset, MissingCityZonesDrawNoResetAndSayWhy) {
    const SessionCalendar::Cities missing{QTimeZone("Not/A_Zone"), QTimeZone("Europe/London")};
    chart::CvdResetBoundary boundary(chart::CvdReset::Session, SessionCalendar::Unit::Sessions, QTimeZone::utc(), missing);
    EXPECT_EQ(boundary.at(Mar10), chart::CvdResetBoundary::kNoReset);
    EXPECT_TRUE(boundary.unavailable());
    EXPECT_EQ(chart::cvdHistoryAnchor(Mar10 + 12*H, H, 1, chart::CvdReset::Session, SessionCalendar::Unit::Sessions,
                                      QTimeZone::utc(), missing), -1) << "no history prefix for a calendar that is not there";
    const auto out = fold(bars(H, Mar10 + 10*H, 6), H, chart::CvdReset::Session, SessionCalendar::Unit::Sessions, missing);
    ASSERT_EQ(out.series.count, 6);
    EXPECT_EQ(out.series.points[5].value, 21) << "one running sum, never UTC days";
    EXPECT_STREQ(out.label.data(), "CVD session calendar unavailable");
}

TEST(FlowSeriesBuffer, ResolvedEmptyPartialCoverageSurvivesWithoutABar) {
    FlowSeriesBuffer buffer;
    sentinel::flow::FlowViewSnapshot snapshot;
    snapshot.buckets[0] = {sentinel::flow::chunks::Status::Partial, {}, true};
    snapshot.buckets[60000] = {sentinel::flow::chunks::Status::Unrecorded, {}, true};
    buffer.replace("BTC-USD", 60000, snapshot);
    const auto* series = buffer.series(60000); ASSERT_TRUE(series);
    EXPECT_TRUE(series->bars.empty()); EXPECT_TRUE(series->coverage.at(0).sealed);
    MappingFrameContext frame; frame.viewportValid = true;
    frame.viewportTimeStart = 0; frame.viewportTimeEnd = 120000; frame.activeTimeframeMs = 60000;
    using State = chart::FlowSnapshot::WindowState;
    EXPECT_EQ(chart::FlowFeed::windowState(*series, frame), State::Incomplete);
    snapshot.buckets[0].sealed = false;
    buffer.replace("BTC-USD", 60000, snapshot);
    EXPECT_EQ(chart::FlowFeed::windowState(*buffer.series(60000), frame), State::Loading);
    snapshot.buckets[0] = {sentinel::flow::chunks::Status::Unrecorded, {}, true};
    buffer.replace("BTC-USD", 60000, snapshot);
    EXPECT_EQ(chart::FlowFeed::windowState(*buffer.series(60000), frame), State::Ready);
}
