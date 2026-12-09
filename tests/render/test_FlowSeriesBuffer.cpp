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
namespace {
// 2026-03-10, between the US and UK DST changes: London opens 08:00 UTC, New York 13:30 UTC,
// Asia 21:00 UTC. Every minute trades: +1 before 13:30, -2 until 21:00, +3 after.
constexpr int64_t Mar10 = 1773100800000LL;
int minuteDelta(int64_t t) { return t < Mar10 + 13*H + 30*M ? 1 : t < Mar10 + 21*H ? -2 : 3; }
f::FlowBar signedCandle(int64_t time, int64_t tf, int64_t delta) {
    auto b = candle(time, tf, 1);
    b.buyVol = std::max<int64_t>(delta, 0); b.sellVol = std::max<int64_t>(-delta, 0);
    b.baseVolume = b.quoteVolume = b.buyVol + b.sellVol; b.delta = delta;
    b.rows = {{0, b.sellVol, b.buyVol, 0, 1}}; b.maxRowVol = b.baseVolume;
    return b;
}
void put(f::FlowChunkCache& cache, int64_t level, int64_t start, const std::vector<f::FlowBar>& bars) {
    const auto span = heatmap::chunkSpanMs(level);
    const w::Key key{"coinbase:BTC-USD", "flow.rows", level, 1, start};
    const auto data = f::chunks::fromBars(bars, level, start, uint32_t(span / level));
    const auto bytes = f::chunks::encode(data);
    cache.put(key, std::make_shared<const f::chunks::FlowChunk>(f::chunks::decode(bytes, key, uint16_t(span / level), 1)),
              1, uint64_t(start / level));
}
// Sealed 1m hours and the 1h day of Mar10, as the server stores them; `skipHour` leaves one
// minute hour out of the cache (a sealed hour not fetched yet).
void cacheMar10(f::FlowChunkCache& cache, int skipHour = -1) {
    std::vector<f::FlowBar> hours;
    for (int h = 0; h < 24; ++h) {
        std::vector<f::FlowBar> minutes;
        int64_t sum = 0;
        for (int m = 0; m < 60; ++m) {
            const auto t = Mar10 + h*H + m*M;
            minutes.push_back(signedCandle(t, M, minuteDelta(t))); sum += minuteDelta(t);
        }
        if (h != skipHour) put(cache, M, Mar10 + h*H, minutes);
        hours.push_back(signedCandle(Mar10 + h*H, H, sum));
    }
    put(cache, H, Mar10, hours);
}
w::Availability mar10Availability() {
    recording::FlowChunkStore::Snapshot s; s.epoch = 1; s.liveFromMs = Mar10 + D;
    s.levels[0] = {{Mar10, Mar10 + D}}; s.levels[1] = {{Mar10, Mar10 + D}};
    return w::parseAvailability(protocol::flowchunks::availability("coinbase:BTC-USD", s));
}
// The chart's own path: the CVD feed's anchor and splits, the planner's want, composition from
// the cached chunks, the series buffer and the CVD fold.
std::unique_ptr<chart::CvdSnapshot> sessionCvd(f::FlowChunkCache& cache, int64_t tf, int64_t from, int64_t to,
                                                std::vector<f::PlannedFlowChunk>* planned = nullptr) {
    const auto zone = QTimeZone::utc();
    const auto unit = SessionCalendar::Unit::Sessions;
    const auto anchor = chart::cvdHistoryAnchor(from, tf, 1, chart::CvdReset::Session, unit, zone);
    f::FlowChunkWant want{"coinbase:BTC-USD", "flow.summary", tf, from, to, 0};
    want.splits = chart::cvdHistorySplits(from, to, tf, 1, chart::CvdReset::Session, unit, zone, anchor);
    if (planned) *planned = f::planFlowChunks(want, mar10Availability(), f::flowChunkEstimate);
    f::FlowChunkView view; FlowSeriesBuffer buffer;
    buffer.replace("BTC-USD", tf, view.compose(cache, want, mar10Availability(), anchor));
    MappingFrameContext frame; frame.activeTimeframeMs = tf; frame.raster.valid = true;
    frame.raster.drawnStartMs = double(from); frame.raster.drawnEndMs = double(to);
    auto out = std::make_unique<chart::CvdSnapshot>();
    chart::CvdFeed::build(*out, *buffer.series(tf), frame, chart::CvdReset::Session, unit);
    return out;
}
std::vector<std::pair<int64_t, double>> points(const chart::CvdSnapshot& s) {
    std::vector<std::pair<int64_t, double>> out;
    for (int i = 0; i < s.series.count; ++i) out.push_back({s.series.points[size_t(i)].timeMs, s.series.points[size_t(i)].value});
    return out;
}
}
TEST(CvdSessionSplit, OneHourBarHoldingTheNewYorkOpenSplitsAtTheOpenMinute) {
    f::FlowChunkCache cache; cacheMar10(cache);
    std::vector<f::PlannedFlowChunk> planned;
    const auto cvd = sessionCvd(cache, H, Mar10 + 10*H, Mar10 + 16*H, &planned);
    // The 13:00 bar's minutes before 13:30 are planned with the view.
    EXPECT_TRUE(std::any_of(planned.begin(), planned.end(), [](const auto& p) {
        return p.key.levelMs == M && p.key.startMs == Mar10 + 13*H && p.tier == 0;
    }));
    // London from 08:00: +60 an hour; its last point (12:00) also holds 13:00-13:30 (+30).
    // New York from 13:30: the 13:00 bar shows only its last half hour (-60), then -120 an hour.
    using P = std::vector<std::pair<int64_t, double>>;
    EXPECT_EQ(points(*cvd), (P{{Mar10 + 10*H, 180}, {Mar10 + 11*H, 240}, {Mar10 + 12*H, 330},
                               {Mar10 + 13*H, -60}, {Mar10 + 14*H, -180}, {Mar10 + 15*H, -300}}));
    EXPECT_EQ(cvd->series.points[3].resetMs, Mar10 + 13*H + 30*M) << "the New York period starts at its open";
    EXPECT_EQ(cvd->totals[3].delta, -30) << "the footer keeps the whole bar";
    // History before the view: a view starting inside New York reads the 13:00 bar's part from
    // 13:30 only (the anchor is not on the bar grid).
    const auto later = sessionCvd(cache, H, Mar10 + 15*H, Mar10 + 17*H);
    EXPECT_EQ(points(*later), (P{{Mar10 + 15*H, -300}, {Mar10 + 16*H, -420}}));
    // Until that minute hour is cached, the whole 13:00 bar starts New York (no guess).
    f::FlowChunkCache missing; cacheMar10(missing, 13);
    EXPECT_EQ(points(*sessionCvd(missing, H, Mar10 + 10*H, Mar10 + 16*H)),
              (P{{Mar10 + 10*H, 180}, {Mar10 + 11*H, 240}, {Mar10 + 12*H, 300},
                 {Mar10 + 13*H, -30}, {Mar10 + 14*H, -150}, {Mar10 + 15*H, -270}}));
}
TEST(CvdSessionSplit, FourHourBarsSplitAtTheNewYorkOpenAndTheAsiaStart) {
    // A session is at least 5.5 h, so a 4 h bar holds at most one boundary; this day's 4 h bars
    // hold two (12:00-16:00: 13:30; 20:00-24:00: 21:00), read from 1h and 1m summaries.
    f::FlowChunkCache cache; cacheMar10(cache);
    const auto cvd = sessionCvd(cache, 4*H, Mar10 + 8*H, Mar10 + 24*H);
    using P = std::vector<std::pair<int64_t, double>>;
    // London 08:00: 240, then +90 to 13:30. New York: -300 to 16:00, -480 to 20:00, -120 to
    // 21:00 on its last point. Asia from 21:00: +3 a minute to midnight, 540.
    EXPECT_EQ(points(*cvd), (P{{Mar10 + 8*H, 330}, {Mar10 + 12*H, -300}, {Mar10 + 16*H, -900},
                               {Mar10 + 20*H, 540}}));
    EXPECT_EQ(cvd->series.points[3].resetMs, Mar10 + 21*H);
}
TEST(CvdSessionSplit, MissingCityZonesDrawNoResetAndSayWhy) {
    const SessionCalendar::Cities missing{QTimeZone("Not/A_Zone"), QTimeZone("Europe/London")};
    chart::CvdResetBoundary boundary(chart::CvdReset::Session, SessionCalendar::Unit::Sessions, QTimeZone::utc(), missing);
    EXPECT_EQ(boundary.at(Mar10), chart::CvdResetBoundary::kNoReset);
    EXPECT_TRUE(boundary.unavailable());
    EXPECT_TRUE(boundary.inside(Mar10, Mar10 + D).empty());
    EXPECT_EQ(chart::cvdHistoryAnchor(Mar10 + 12*H, H, 1, chart::CvdReset::Session, SessionCalendar::Unit::Sessions,
                                      QTimeZone::utc(), missing), -1) << "no history prefix for a calendar that is not there";
    f::FlowChunkCache cache; cacheMar10(cache);
    f::FlowChunkView view; FlowSeriesBuffer buffer;
    f::FlowChunkWant want{"coinbase:BTC-USD", "flow.summary", H, Mar10 + 10*H, Mar10 + 16*H, 0};
    buffer.replace("BTC-USD", H, view.compose(cache, want, mar10Availability()));
    MappingFrameContext frame; frame.activeTimeframeMs = H; frame.raster.valid = true;
    frame.raster.drawnStartMs = double(want.fromMs); frame.raster.drawnEndMs = double(want.toMs);
    chart::CvdSnapshot out;
    chart::CvdFeed::build(out, *buffer.series(H), frame, chart::CvdReset::Session, SessionCalendar::Unit::Sessions, missing);
    ASSERT_EQ(out.series.count, 6);
    EXPECT_EQ(out.series.points[5].value, 60 + 60 + 60 + (30 - 60) - 120 - 120) << "one running sum, never UTC days";
    EXPECT_STREQ(out.label.data(), "CVD session calendar unavailable");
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
