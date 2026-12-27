#include "protocol/SentinelStreamClient.hpp" // shared-frame metatype
#include "protocol/SentinelStreamClientTransport.hpp"
#include "FakeChunkTransport.hpp"
#include "heatmap/ChunkFetcher.hpp"
#include "heatmap/HeatmapSpanPlanner.hpp"
#include "flow/FlowChunkCodec.hpp"
#include "flow/FlowChunkFetcher.hpp"
#include "protocol/FlowChunkWire.hpp"
#include <deque>
#include <iostream>
#include "heatmap/LocalChunkTransport.hpp"
#include "servermodel/RecordingChunks.hpp"
#include <QCoreApplication>
#include <QEventLoop>
#include <QTemporaryDir>
#include <gtest/gtest.h>
#include <future>
#include <condition_variable>
#include <atomic>
#include <set>

namespace {
using namespace heatmap;
constexpr int64_t epoch = recording::kHmc2MinMs;
ChunkKey key(int hour = 0, const std::string &source = "hmc2.deep", int64_t level = kMinuteMs) {
    return {"BTC-USD", source, level, epoch + hour * kHourMs};
}
ChunkFramePtr body(const ChunkKey &key, int minutes = 30, uint64_t salt = 0) {
    auto frame = std::make_shared<ChunkFrame>();
    frame->key = key;
    const auto end = recording::chunkEndMs(key);
    const auto through = std::min(end, key.startMs + minutes * kMinuteMs);
    const bool sealed = through >= end;
    frame->state = {sealed, sealed ? end : through, sealed ? 0 : uint64_t(minutes + 1)};
    frame->columns = {key.symbol, recording::hmc2Layer(key), key.levelMs, key.startMs, end};
    if (through > key.startMs) frame->columns.scannedRanges = {{key.startMs, through}};
    if (minutes) {
        NativeColumn native;
        native.grid = {17, 100, 100.0};
        native.observedMs = key.levelMs;
        native.baseRow = 100;
        native.coverage[0] = {{100, 110, uint64_t(key.levelMs)}};
        native.coverage[1] = native.coverage[0];
        native.entries = {{packRowSide(101, 100, false), recording::encodeSize(1.0 + salt)},
                          {packRowSide(109, 100, true), recording::encodeSize(2.0 + salt)}};
        frame->columns.columns.push_back({key.startMs, uint64_t(key.levelMs), 0, {std::move(native)}});
    }
    frame->contentHash = chunkContentHash(encodeChunk(*frame));
    return frame;
}
ChunkFramePtr unchanged(const ChunkFramePtr &frame) {
    auto out = std::make_shared<ChunkFrame>();
    out->kind = ChunkKind::NotModified;
    out->key = frame->key;
    out->state = frame->state;
    out->contentHash = frame->contentHash;
    return out;
}
ChunkAvailability available(int64_t through = epoch + 30 * kMinuteMs) {
    ChunkAvailability a;
    a.symbol = "BTC-USD";
    a.chunkWireVersion = kChunkWireVersion;
    for (const auto &source : kChunkSources) {
        protocol::chunkwire::SourceInfo s;
        s.id = source.id;
        s.levels.push_back({kMinuteMs, kHourMs, through, epoch, through - kMinuteMs});
        if (&source == &kChunkSources.back()) s.levels.push_back({kHourMs, kDayMs, epoch, epoch, epoch});
        a.sources.push_back(std::move(s));
    }
    return a;
}
std::shared_ptr<const StoredChunk> put(ChunkStore &store, const ChunkFramePtr &frame) {
    return store.put(frame->key, {frame, &frame->columns}, frame->state, frame->contentHash);
}
// All fake completions and fetcher scheduling are MetaCall events, never timers.
// Drain enough turns for transport -> fetcher -> scheduler/listener -> chart.
void drain() {
    for (int i = 0; i < 20; ++i) QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
}
// Timeout is only a deadlock watchdog. Completion is driven by queued signals.
bool await(QEventLoop &loop, const std::function<bool()> &done) {
    if (done()) return true;
    QTimer watchdog;
    watchdog.setSingleShot(true);
    QObject::connect(&watchdog, &QTimer::timeout, &loop, &QEventLoop::quit);
    watchdog.start(5000);
    loop.exec();
    return done();
}
struct WorkerGate {
    std::promise<void> entered;
    std::mutex mutex;
    std::condition_variable_any changed;
    bool open = false;
    void wait(std::stop_token stop) {
        entered.set_value();
        std::unique_lock lock(mutex);
        changed.wait(lock, stop, [&] { return open; });
    }
    void release() {
        std::scoped_lock lock(mutex);
        open = true;
        changed.notify_all();
    }
};
recording::Hmc2Record localRecord(int minute = 0) {
    recording::Hmc2Record r;
    r.header = {"BTC-USD", "deep", kMinuteMs, 100., 100, {}, 7};
    r.bucketStartMs = epoch + minute * kMinuteMs;
    r.observedMs = kMinuteMs;
    r.bidRowLo = r.askRowLo = 100;
    r.bidRowHi = r.askRowHi = 110;
    r.entries = {{101, false, recording::encodeSize(2), 0, uint32_t(kMinuteMs)}};
    return r;
}
class Fetcher : public testing::Test {
protected:
    int argc = 1;
    char name[16] = "chunk-fetcher";
    char *argv[2] = {name, nullptr};
    QCoreApplication app{argc, argv};
    ChunkStore store;
    FakeChunkTransport transport;
    int64_t now = 1000;
    std::unique_ptr<ChunkFetcher> fetcher;
    std::vector<ChunkKey> failures;
    void create(std::function<size_t(const ChunkKey &)> estimate = {}) {
        ChunkFetcher::Options options;
        options.nowMs = [this] { return now; };
        options.estimateBytes = std::move(estimate);
        fetcher = std::make_unique<ChunkFetcher>(store, transport, options);
        QObject::connect(fetcher.get(), &ChunkFetcher::chunkFailed, &app,
                         [this](ChunkKey k, const QString &, const QString &) { failures.push_back(k); },
                         Qt::QueuedConnection);
    }
    void SetUp() override { create(); }
    void online(ChunkAvailability a = available()) {
        transport.goOnline(); transport.push(std::move(a)); drain();
    }
    void reconnect() { transport.goOffline(); drain(); online(); }
    void answer(const FakeChunkTransport::Request &request, int minutes = 30) {
        // Copy because processing replies may append the next batch.
        const auto copy = request;
        for (size_t i = 0; i < copy.starts.size(); ++i) transport.reply(copy.id, body(copy.key(i), minutes));
        drain();
    }
};

TEST_F(Fetcher, GlobalRamTwoChartsShareOneRequestAndDecodedBodyPerUniqueKey) {
    online();
    std::vector<ChunkKey> keys{key(), key(1), key(2)};
    store.setMaxBytes(4 * sparseBytes(body(key())->columns));
    fetcher->want(1, keys); drain();
    fetcher->want(2, keys); drain();
    ASSERT_EQ(transport.requests.size(), 1u);
    const auto request = transport.requests.front();
    ASSERT_EQ(request.starts.size(), keys.size());
    std::vector<ChunkFramePtr> frames;
    for (size_t i = 0; i < keys.size(); ++i) {
        frames.push_back(body(request.key(i)));
        transport.hold(request.id, frames.back());
    }
    while (!transport.held.empty()) transport.releaseHeld();
    drain();
    for (const auto &frame : frames) {
        ASSERT_TRUE(store.peek(frame->key));
        EXPECT_EQ(store.peek(frame->key)->columns.get(), &frame->columns) << "no per-chart copy";
    }
    fetcher->want(1, keys); fetcher->want(2, keys); drain();
    EXPECT_EQ(transport.requests.size(), 1u) << "cached current bodies are deduplicated too";
    EXPECT_EQ(store.stats().loads, keys.size());
    EXPECT_EQ(fetcher->stats().bodies, keys.size());
    EXPECT_LE(store.stats().bytes, store.stats().maxBytes);
    EXPECT_EQ(fetcher->stats().inFlightChunks, 0u);
}
TEST_F(Fetcher, BatchesBySeriesAndCapsChunksAndEstimatedBytes) {
    online();
    std::vector<ChunkKey> keys;
    for (int i = 0; i < 10; ++i) keys.push_back(key(i));
    fetcher->want(1, keys); drain();
    ASSERT_EQ(transport.requests.size(), 1u);
    EXPECT_EQ(transport.requests[0].starts.size(), 4u);
    EXPECT_LE(transport.requests[0].starts.size(), protocol::chunkwire::kMaxStarts);
    EXPECT_EQ(fetcher->stats().inFlightChunks, 4u);
    EXPECT_EQ(fetcher->stats().inFlightBytes, 16ull << 20);
    answer(transport.requests[0]);
    ASSERT_EQ(transport.requests.size(), 2u);
    EXPECT_EQ(transport.requests[1].starts.size(), 4u);
    answer(transport.requests[1]);
    ASSERT_EQ(transport.requests.size(), 3u);
    EXPECT_EQ(transport.requests[2].starts.size(), 2u);
    answer(transport.requests[2]);
    EXPECT_EQ(fetcher->stats().inFlightBytes, 0u);

    fetcher.reset(); create([](const ChunkKey &) { return 9ull << 20; });
    online();
    fetcher->want(1, {key(20), key(21), key(22, "hmc2.near")}); drain();
    EXPECT_EQ(fetcher->stats().inFlightChunks, 1u) << "byte cap binds before the four-chunk cap";
    EXPECT_EQ(fetcher->stats().inFlightBytes, 9ull << 20);
    EXPECT_EQ(transport.requests.back().starts.size(), 1u);
    const auto count = transport.requests.size();
    answer(transport.requests.back());
    ASSERT_EQ(transport.requests.size(), count + 1);
    EXPECT_EQ(transport.requests.back().key(0), key(21));
    EXPECT_EQ(fetcher->stats().inFlightBytes, 9ull << 20);
}
TEST_F(Fetcher, SeparatesSymbolsSourcesAndLevelsAndHonorsPriority) {
    online();
    const auto minuteNear = key(0, "hmc2.near"), hourDeep = key(0, "hmc2.deep", kHourMs);
    fetcher->want(1, {key(1), minuteNear}, 1);
    fetcher->want(2, {hourDeep}, 20);
    drain();
    ASSERT_EQ(transport.requests.size(), 3u);
    EXPECT_EQ(transport.requests[0].key(0), hourDeep);
    EXPECT_EQ(transport.requests[1].key(0), key(1));
    EXPECT_EQ(transport.requests[2].key(0), minuteNear);
    auto eth = key(); eth.symbol = "ETH-USD";
    fetcher->want(2, {eth}); drain();
    EXPECT_EQ(transport.requests.size(), 3u) << "no fresh availability for ETH";
    auto a = available(); a.symbol = "ETH-USD"; transport.push(a); drain();
    ASSERT_EQ(transport.requests.size(), 4u);
    EXPECT_EQ(transport.requests.back().key(0), eth);
}
TEST_F(Fetcher, BatchingDoesNotPromotePrefetchAboveAnotherSourcesVisibleKeys) {
    online();
    fetcher->want(1, {key()}, 20);
    fetcher->want(1, {key(1), key(2), key(3)}, 0);
    fetcher->want(2, {key(0, "hmc2.near"), key(1, "hmc2.near"), key(2, "hmc2.near")}, 10);
    drain();
    ASSERT_EQ(transport.requests.size(), 2u);
    EXPECT_EQ(transport.requests[0].starts, std::vector<int64_t>{epoch});
    EXPECT_EQ(transport.requests[1].source, "hmc2.near");
    EXPECT_EQ(transport.requests[1].starts.size(), 3u);
}
TEST_F(Fetcher, BusyRetriesWithBoundedExponentialBackoff) {
    online(); fetcher->want(1, {key()}); drain();
    for (const int delay : {100, 200, 400, 800, 1600, 3200, 5000, 5000}) {
        const auto count = transport.requests.size();
        transport.error(transport.requests.back().id, key(), "busy"); drain();
        EXPECT_EQ(fetcher->stats().inFlightChunks, 0u);
        now += delay - 1; fetcher->pump(); drain();
        EXPECT_EQ(transport.requests.size(), count);
        ++now; fetcher->pump(); drain();
        ASSERT_EQ(transport.requests.size(), count + 1);
    }
    answer(transport.requests.back());
    EXPECT_TRUE(failures.empty());
    EXPECT_EQ(fetcher->stats().retries, 8u);
}
TEST_F(Fetcher, SupersededIsIgnoredAndReleasesItsSlot) {
    online(); fetcher->want(1, {key()}); drain();
    transport.error(transport.requests.back().id, key(), "superseded"); drain();
    now += 60'000; fetcher->pump(); drain();
    EXPECT_EQ(transport.requests.size(), 1u);
    EXPECT_TRUE(failures.empty());
    EXPECT_EQ(fetcher->stats().inFlightChunks, 0u);
    EXPECT_EQ(fetcher->stats().inFlightBytes, 0u);
}
TEST_F(Fetcher, KeylessMalformedFailsOnlyKeysOfThatRequest) {
    online(); fetcher->want(1, {key(), key(1), key(0, "hmc2.near")}); drain();
    ASSERT_EQ(transport.requests.size(), 2u);
    const auto first = transport.requests.front();
    transport.error(first.id, {}, "malformed"); drain();
    ASSERT_EQ(failures.size(), 2u);
    EXPECT_EQ(failures[0], first.key(0)); EXPECT_EQ(failures[1], first.key(1));
    EXPECT_EQ(fetcher->stats().inFlightChunks, 1u);
    answer(transport.requests.back());
    EXPECT_EQ(fetcher->stats().inFlightChunks, 0u);
}
TEST_F(Fetcher, MidFlightDisconnectWaitsForConnectAndFreshAvailabilityThenResends) {
    online(); fetcher->want(1, {key(), key(1)}); drain();
    const auto lost = transport.requests.front();
    transport.hold(lost.id, body(key()));
    transport.goOffline(); drain();
    EXPECT_EQ(fetcher->stats().inFlightChunks, 0u);
    transport.push(available()); drain();
    EXPECT_EQ(transport.requests.size(), 1u) << "availability while disconnected is stale";
    transport.goOnline(); drain();
    EXPECT_EQ(transport.requests.size(), 1u) << "connected alone must not resend";
    transport.releaseHeld(); drain();
    EXPECT_FALSE(store.contains(key())) << "late reply from the lost request must not store";
    transport.push(available()); drain();
    ASSERT_EQ(transport.requests.size(), 2u);
    EXPECT_EQ(transport.requests.back().starts, lost.starts);
    EXPECT_NE(transport.requests.back().id, lost.id);
    answer(transport.requests.back());
    EXPECT_EQ(store.stats().loads, 2u);
    EXPECT_EQ(fetcher->stats().inFlightChunks, 0u);
}
TEST_F(Fetcher, NotModifiedAfterReconnectKeepsGenerationAndDoesNotRevise) {
    online(); fetcher->want(1, {key()}); drain();
    const auto frame = body(key()); transport.reply(transport.requests.back().id, frame); drain();
    const auto before = store.peek(key());
    ASSERT_TRUE(before);
    int revised = 0;
    QObject::connect(fetcher.get(), &ChunkFetcher::chunkRevised, &app,
                     [&](ChunkKey, quint64) { ++revised; }, Qt::QueuedConnection);
    reconnect();
    ASSERT_EQ(transport.requests.size(), 2u);
    ASSERT_EQ(transport.requests.back().hashes.size(), 1u);
    EXPECT_EQ(transport.requests.back().hashes[0], frame->contentHash);
    transport.reply(transport.requests.back().id, unchanged(frame)); drain();
    ASSERT_TRUE(store.peek(key()));
    EXPECT_EQ(store.peek(key())->generation, before->generation);
    EXPECT_EQ(store.peek(key())->columns, before->columns);
    EXPECT_EQ(revised, 0);
    EXPECT_EQ(store.stats().loads, 1u);
    EXPECT_EQ(fetcher->stats().notModified, 1u);
}
TEST_F(Fetcher, ChangedOpenChunkRevisesOnceAndBothChartsHearIt) {
    online(); fetcher->want(1, {key()}); fetcher->want(2, {key()}); drain();
    answer(transport.requests.back());
    const auto before = store.peek(key())->generation;
    std::vector<quint64> chart1, chart2;
    QObject c1, c2;
    QObject::connect(fetcher.get(), &ChunkFetcher::chunkRevised, &c1,
                     [&](ChunkKey k, quint64 g) { if (k == key()) chart1.push_back(g); }, Qt::QueuedConnection);
    QObject::connect(fetcher.get(), &ChunkFetcher::chunkRevised, &c2,
                     [&](ChunkKey k, quint64 g) { if (k == key()) chart2.push_back(g); }, Qt::QueuedConnection);
    reconnect();
    const auto revised = body(key(), 45);
    transport.reply(transport.requests.back().id, revised); drain();
    const auto after = store.peek(key())->generation;
    EXPECT_NE(after, before);
    EXPECT_EQ(chart1, std::vector<quint64>{after});
    EXPECT_EQ(chart2, chart1);
    EXPECT_EQ(store.revisionCount(), 1u);
    transport.reply(transport.requests.back().id, revised); drain();
    EXPECT_EQ(chart1.size(), 1u) << "duplicate completion cannot revise twice";
}
TEST_F(Fetcher, CommittedThroughAdvanceRefreshesOnlyWantedOpenChunksOfThatLevel) {
    online();
    fetcher->want(1, {key(), key(1), key(2), key(0, "hmc2.deep", kHourMs)}); drain();
    const auto requests = transport.requests;
    for (const auto &r : requests) for (size_t i = 0; i < r.starts.size(); ++i)
        transport.reply(r.id, body(r.key(i), r.key(i) == key(2) ? 60 : r.levelMs == kHourMs ? 60 : 30));
    drain();
    fetcher->release(1, {key(1)});
    transport.push(available(epoch + 31 * kMinuteMs)); drain();
    ASSERT_EQ(transport.requests.size(), requests.size() + 1);
    const auto refresh = transport.requests.back();
    EXPECT_EQ(refresh.starts, std::vector<int64_t>{epoch});
    EXPECT_EQ(refresh.levelMs, kMinuteMs);
    transport.reply(refresh.id, body(key(), 31)); drain();
    transport.push(available(epoch + 31 * kMinuteMs)); drain();
    EXPECT_EQ(transport.requests.size(), requests.size() + 1) << "same cutoff is not an advance";
}
TEST_F(Fetcher, AdvanceDuringFlightSchedulesOneFollowupForOlderBody) {
    online(); fetcher->want(1, {key()}); drain();
    transport.push(available(epoch + 40 * kMinuteMs)); drain();
    EXPECT_EQ(transport.requests.size(), 1u) << "no duplicate in-flight key";
    answer(transport.requests.front(), 30);
    ASSERT_EQ(transport.requests.size(), 2u);
    answer(transport.requests.back(), 40);
    EXPECT_EQ(transport.requests.size(), 2u);
}
TEST_F(Fetcher, SealGivesOneNewGenerationAndIsNotRevalidatedOnReconnect) {
    online(); fetcher->want(1, {key()}); drain(); answer(transport.requests.back());
    const auto open = store.peek(key())->generation;
    transport.push(available(epoch + kHourMs)); drain();
    answer(transport.requests.back(), 60);
    const auto sealed = store.peek(key());
    ASSERT_TRUE(sealed->sealed);
    EXPECT_NE(sealed->generation, open);
    EXPECT_EQ(store.revisionCount(), 1u);
    reconnect();
    EXPECT_EQ(transport.requests.size(), 2u);
    EXPECT_EQ(store.peek(key())->generation, sealed->generation);
}
TEST_F(Fetcher, WireVersionMismatchClearsAndRejectsOutstandingReplies) {
    online(); fetcher->want(1, {key()}); drain(); answer(transport.requests.back());
    fetcher->want(1, {key(1)}); drain();
    const auto pending = transport.requests.back();
    auto bad = available(); ++bad.chunkWireVersion; transport.push(bad); drain();
    EXPECT_EQ(store.stats().entries, 0u);
    EXPECT_EQ(store.generationOf(key()), 0u);
    EXPECT_EQ(fetcher->stats().inFlightChunks, 0u);
    transport.reply(pending.id, body(key(1))); drain();
    EXPECT_EQ(store.stats().entries, 0u);
    const auto count = transport.requests.size(); fetcher->pump(); drain();
    EXPECT_EQ(transport.requests.size(), count);
}
TEST_F(Fetcher, HostChangeClearsSealedChunksAndRequiresFreshAvailability) {
    online(); fetcher->want(1, {key()}); drain(); answer(transport.requests.back(), 60);
    fetcher->hostChanged(); drain();
    EXPECT_FALSE(store.contains(key()));
    EXPECT_EQ(transport.requests.size(), 1u);
    transport.push(available()); drain();
    ASSERT_EQ(transport.requests.size(), 2u);
    EXPECT_FALSE(transport.requests.back().hashes.front());
}
TEST_F(Fetcher, ReleaseDropsPendingWorkButAnotherChartKeepsItsInterest) {
    online();
    std::vector<ChunkKey> keys; for (int i = 0; i < 6; ++i) keys.push_back(key(i));
    fetcher->want(1, keys); fetcher->want(2, {key(5)}); drain();
    fetcher->release(1); drain();
    answer(transport.requests.front());
    ASSERT_EQ(transport.requests.size(), 2u);
    EXPECT_EQ(transport.requests.back().starts, std::vector<int64_t>{key(5).startMs});
}
TEST_F(Fetcher, NotModifiedRetainsItsBodyAcrossStoreEviction) {
    online(); fetcher->want(1, {key()}); drain();
    const auto frame = body(key()); transport.reply(transport.requests.back().id, frame); drain();
    const auto generation = store.generationOf(key());
    reconnect();
    // Wanted keys are never evicted; simulate an eviction by another store user.
    put(store, body(key(1), 60)); store.setWanted(key(), false); store.setMaxBytes(1);
    ASSERT_FALSE(store.contains(key()));
    store.setMaxBytes(512ull << 20); store.setWanted(key(), true);
    transport.reply(transport.requests.back().id, unchanged(frame)); drain();
    ASSERT_TRUE(store.contains(key()));
    EXPECT_EQ(store.peek(key())->columns.get(), &frame->columns);
    EXPECT_EQ(store.generationOf(key()), generation);
    EXPECT_TRUE(failures.empty());
}

TEST_F(Fetcher, AdapterForwardsPublicClientSignalsAndDropsPreviousHostEvents) {
    fetcher.reset();
    SentinelStreamClient client("127.0.0.1", "1"), replacement("127.0.0.1", "2");
    protocol::SentinelStreamClientTransport adapter(client);
    ChunkFetcher remote(store, adapter);
    std::vector<ChunkKey> failed;
    QObject::connect(&remote, &ChunkFetcher::chunkFailed, &app,
                     [&](ChunkKey k, QString, QString) { failed.push_back(k); }, Qt::QueuedConnection);
    client.connected(); client.heatmapAvailabilityReceived(available()); drain();
    remote.want(1, {key(), key(1)}); drain();
    client.heatmapChunkReceived(1, body(key()));
    client.heatmapChunkFailed({1, {}, "malformed", "broken second frame"}); drain();
    EXPECT_TRUE(store.contains(key()));
    EXPECT_EQ(failed, std::vector<ChunkKey>{key(1)});
    client.errorOccurred("heatmap chunk wire version mismatch"); drain();
    EXPECT_FALSE(store.contains(key()));
    client.heatmapAvailabilityReceived(available()); drain();
    // Events already queued from the old host must also be refused on replacement.
    client.heatmapChunkReceived(2, body(key()));
    adapter.setClient(replacement); drain();
    EXPECT_FALSE(store.contains(key()));
    replacement.connected(); replacement.heatmapAvailabilityReceived(available()); drain();
    replacement.heatmapChunkReceived(1, body(key())); drain();
    EXPECT_TRUE(store.contains(key())) << "new client's wire id 1 is remapped to a fresh transport id";
}

TEST_F(Fetcher, LocalTransportReadsSyntheticHmc2WithoutWriterLockAndReusesHash) {
    fetcher.reset();
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto root = dir.path().toStdString();
    // Keep the actual exclusive writer alive throughout the asynchronous read.
    recording::Hmc2Store writer(root);
    recording::Hmc2Record record;
    record.header = {"BTC-USD", "deep", kMinuteMs, 100., 100, {}, 7};
    record.bucketStartMs = epoch;
    record.observedMs = kMinuteMs;
    record.bidRowLo = record.askRowLo = 100;
    record.bidRowHi = record.askRowHi = 110;
    record.entries = {{101, false, recording::encodeSize(2), 0, uint32_t(kMinuteMs)},
                      {109, true, recording::encodeSize(3), 0, uint32_t(kMinuteMs)}};
    writer.append(record);
    LocalChunkTransport local(root);
    ChunkFetcher reader(store, local);
    QEventLoop loop;
    QTimer watchdog;
    watchdog.setSingleShot(true);
    QObject::connect(&watchdog, &QTimer::timeout, &loop, &QEventLoop::quit);
    std::vector<quint64> generations;
    std::vector<QString> errors;
    QObject::connect(&reader, &ChunkFetcher::chunkStored, &loop, [&](ChunkKey, quint64 generation) {
        generations.push_back(generation); loop.quit();
    }, Qt::QueuedConnection);
    QObject::connect(&reader, &ChunkFetcher::chunkFailed, &loop, [&](ChunkKey, QString code, QString) {
        errors.push_back(code); loop.quit();
    }, Qt::QueuedConnection);
    reader.want(1, {key()});
    local.start({"BTC-USD"});
    watchdog.start(5000); loop.exec(); watchdog.stop();
    ASSERT_TRUE(errors.empty()); ASSERT_EQ(generations.size(), 1u);
    const auto loaded = store.peek(key()); ASSERT_TRUE(loaded);
    EXPECT_FALSE(loaded->sealed);
    EXPECT_EQ(loaded->committedThroughMs, epoch + kMinuteMs);
    ASSERT_EQ(loaded->columns->columns.size(), 1u);
    EXPECT_EQ(loaded->columns->columns.front().native.front().entries.size(), 2u);
    const auto availability = reader.availability("BTC-USD"); ASSERT_TRUE(availability);
    ASSERT_EQ(availability->sources.size(), 1u);
    EXPECT_EQ(availability->sources.front().levels.front().oldestMs, epoch);
    EXPECT_EQ(availability->sources.front().levels.front().committedThroughMs, epoch + kMinuteMs);

    local.disconnected(); local.start({"BTC-USD"});
    watchdog.start(5000); loop.exec(); watchdog.stop();
    ASSERT_EQ(generations.size(), 2u);
    EXPECT_EQ(generations[1], generations[0]);
    EXPECT_EQ(reader.stats().notModified, 1u);
    EXPECT_EQ(store.stats().loads, 1u);
    // Appending through the same live writer becomes a single open revision.
    record.bucketStartMs += kMinuteMs; writer.append(record);
    local.refreshAvailability("BTC-USD");
    watchdog.start(5000); loop.exec(); watchdog.stop();
    ASSERT_EQ(generations.size(), 3u);
    EXPECT_NE(generations[2], generations[1]);
    EXPECT_EQ(store.peek(key())->columns->columns.size(), 2u);
    EXPECT_EQ(store.revisionCount(), 1u);
}

TEST_F(Fetcher, AdapterRepeatedDownPublishesOnlyStateChangesAndRetiresPendingRequests) {
    fetcher.reset();
    SentinelStreamClient client("127.0.0.1", "1");
    protocol::SentinelStreamClientTransport adapter(client);
    unsigned downChanges = 0, received = 0;
    QObject::connect(&adapter, &ChunkTransport::disconnected, &app,
                     [&] { ++downChanges; }, Qt::QueuedConnection);
    QObject::connect(&adapter, &ChunkTransport::received, &app,
                     [&](quint64, ChunkFramePtr) { ++received; }, Qt::QueuedConnection);
    client.disconnected(); client.disconnected(); drain();
    EXPECT_EQ(downChanges, 0u);
    client.connected(); drain();
    client.disconnected(); client.disconnected(); drain();
    EXPECT_EQ(downChanges, 1u);
    // A request created while offline still needs retirement on the next failed attempt.
    adapter.request("BTC-USD", "hmc2.deep", kMinuteMs, {epoch}, {});
    client.disconnected(); client.heatmapChunkReceived(1, body(key())); drain();
    EXPECT_EQ(downChanges, 2u);
    EXPECT_EQ(received, 0u);
    client.disconnected(); drain();
    EXPECT_EQ(downChanges, 2u);
    adapter.subscribeLive("BTC-USD", {"hmc2.deep"}, epoch);
    client.disconnected(); client.disconnected(); drain();
    EXPECT_EQ(downChanges, 3u);
}

TEST_F(Fetcher, AdapterSecondConnectedReleasesLostSlotsAndRequiresFreshAvailability) {
    fetcher.reset();
    SentinelStreamClient client("127.0.0.1", "1");
    protocol::SentinelStreamClientTransport adapter(client);
    ChunkFetcher remote(store, adapter);
    client.connected(); client.heatmapAvailabilityReceived(available()); drain();
    remote.want(1, {key(), key(1), key(2), key(3)}); drain();
    ASSERT_EQ(remote.stats().inFlightChunks, 4u);
    // disconnectFromServer() has no disconnected signal; replay its public
    // observable sequence: another connected, then (later) availability.
    client.connected(); drain();
    EXPECT_EQ(remote.stats().inFlightChunks, 0u);
    EXPECT_FALSE(remote.availability("BTC-USD"));
    EXPECT_EQ(remote.stats().requests, 1u);
    client.heatmapChunkReceived(1, body(key())); drain();
    EXPECT_FALSE(store.contains(key()));
    client.heatmapAvailabilityReceived(available()); drain();
    ASSERT_EQ(remote.stats().requests, 2u);
    EXPECT_EQ(remote.stats().inFlightChunks, 4u);
    for (int i = 0; i < 4; ++i) client.heatmapChunkReceived(2, body(key(i)));
    drain();
    EXPECT_EQ(remote.stats().inFlightChunks, 0u);
    EXPECT_EQ(store.stats().loads, 4u);
}
TEST_F(Fetcher, LostRepliesExpireAfterThirtySecondsAndRetryWithBackoff) {
    online(); fetcher->want(1, {key(), key(1), key(2), key(3)}); drain();
    const auto lost = transport.requests.front();
    now += 29'999; fetcher->pump(); drain();
    EXPECT_EQ(fetcher->stats().inFlightChunks, 4u);
    EXPECT_EQ(transport.requests.size(), 1u);
    ++now; fetcher->pump(); drain();
    EXPECT_EQ(fetcher->stats().inFlightChunks, 0u);
    EXPECT_EQ(fetcher->stats().inFlightBytes, 0u);
    EXPECT_EQ(transport.forgotten, std::vector<quint64>{lost.id});
    EXPECT_TRUE(failures.empty());
    // Late replies to the abandoned request do not satisfy its replacement.
    transport.reply(lost.id, body(key())); drain();
    EXPECT_FALSE(store.contains(key()));
    now += 99; fetcher->pump(); drain();
    EXPECT_EQ(transport.requests.size(), 1u);
    ++now; fetcher->pump(); drain();
    ASSERT_EQ(transport.requests.size(), 2u);
    EXPECT_EQ(transport.requests.back().starts, lost.starts);
    answer(transport.requests.back());
    EXPECT_EQ(fetcher->stats().inFlightChunks, 0u);
    EXPECT_EQ(store.stats().loads, 4u);
}
TEST_F(Fetcher, VisibleKeyBlockedByBytesRunsBeforeFurtherPrefetch) {
    fetcher.reset();
    create([](const ChunkKey &k) { return k == key(1) ? 12ull << 20 : 8ull << 20; });
    online();
    fetcher->want(1, {key()}, 0); drain(); // existing 8 MiB prefetch
    fetcher->want(1, {key(1)}, 20);       // visible needs 12 MiB
    fetcher->want(1, {key(2)}, 0);       // another 8 MiB prefetch would fit
    drain();
    ASSERT_EQ(transport.requests.size(), 1u) << "leave spare bytes for the blocked visible key";
    answer(transport.requests.front());
    ASSERT_EQ(transport.requests.size(), 2u);
    EXPECT_EQ(transport.requests.back().key(0), key(1));
    EXPECT_EQ(fetcher->stats().inFlightBytes, 12ull << 20);
    answer(transport.requests.back());
    ASSERT_EQ(transport.requests.size(), 3u);
    EXPECT_EQ(transport.requests.back().key(0), key(2));
}
TEST_F(Fetcher, RequestLevelSentinelErrorRetiresAllRemainingKeysOfThatRequest) {
    online(); fetcher->want(1, {key(), key(1), key(0, "hmc2.near")}); drain();
    const auto request = transport.requests.front();
    auto sentinel = key(); sentinel.startMs = 0;
    transport.error(request.id, sentinel, "invalid_request"); drain();
    EXPECT_EQ(failures, (std::vector<ChunkKey>{key(), key(1)}));
    EXPECT_EQ(fetcher->stats().inFlightChunks, 1u);
    EXPECT_EQ(transport.forgotten, std::vector<quint64>{request.id});
    answer(transport.requests.back());
    EXPECT_EQ(fetcher->stats().inFlightChunks, 0u);
}
TEST_F(Fetcher, UnreadableRequestIdRetriesKeysNotShownBad) {
    online(); fetcher->want(1, {key(), key(1)}); drain();
    transport.error(0, key(), "malformed"); drain();
    EXPECT_EQ(failures, std::vector<ChunkKey>{key()});
    EXPECT_EQ(fetcher->stats().inFlightChunks, 0u);
    now += 100; fetcher->pump(); drain();
    ASSERT_EQ(transport.requests.size(), 2u);
    EXPECT_EQ(transport.requests.back().starts, std::vector<int64_t>{key(1).startMs});
    transport.error(0, {}, "malformed"); drain();
    EXPECT_EQ(failures.size(), 1u);
    now += 200; fetcher->pump(); drain();
    ASSERT_EQ(transport.requests.size(), 3u);
    answer(transport.requests.back());
    EXPECT_TRUE(store.contains(key(1)));
}
TEST_F(Fetcher, RejectedStoreInsertionRetriesInsteadOfLosingTheWantedKey) {
    online(); fetcher->want(1, {key()}); drain();
    const auto request = transport.requests.front();
    // Another producer installs a later revision, then it is evicted before
    // this request returns. The older reply cannot be returned as current.
    put(store, body(key(), 45));
    store.setWanted(key(), false); // wanted keys are never evicted; simulate it
    store.setMaxBytes(1);
    ASSERT_FALSE(store.contains(key()));
    transport.reply(request.id, body(key(), 30)); drain();
    store.setWanted(key(), true);
    EXPECT_EQ(fetcher->stats().inFlightChunks, 0u);
    EXPECT_TRUE(failures.empty());
    store.setMaxBytes(512ull << 20);
    now += 100; fetcher->pump(); drain();
    ASSERT_EQ(transport.requests.size(), 2u);
    answer(transport.requests.back(), 45);
    EXPECT_TRUE(store.contains(key()));
}
TEST_F(Fetcher, DisconnectAndClearResetBackoffToItsBaseDelay) {
    online(); fetcher->want(1, {key()}); drain();
    transport.error(transport.requests.back().id, key(), "busy"); drain();
    now += 100; fetcher->pump(); drain();
    transport.error(transport.requests.back().id, key(), "busy"); drain();
    reconnect();
    auto count = transport.requests.size();
    transport.error(transport.requests.back().id, key(), "busy"); drain();
    now += 100; fetcher->pump(); drain();
    EXPECT_EQ(transport.requests.size(), count + 1);
    transport.error(transport.requests.back().id, key(), "busy"); drain();
    fetcher->hostChanged(); transport.push(available()); drain();
    count = transport.requests.size();
    transport.error(transport.requests.back().id, key(), "busy"); drain();
    now += 100; fetcher->pump(); drain();
    EXPECT_EQ(transport.requests.size(), count + 1);
}
TEST_F(Fetcher, QueuedCallsAndNotificationsCrossARealDataThread) {
    fetcher.reset();
    QThread dataThread;
    auto *host = new QObject;
    auto *fake = new FakeChunkTransport;
    fake->setParent(host);
    auto *remote = new ChunkFetcher(store, *fake, host);
    host->moveToThread(&dataThread);
    QObject::connect(&dataThread, &QThread::finished, host, &QObject::deleteLater);
    QEventLoop loop;
    bool received = false;
    QThread *admissionThread = nullptr;
    struct Join { QThread &thread; ~Join() { thread.quit(); thread.wait(); } } join{dataThread};
    QObject::connect(remote, &ChunkFetcher::chunkStored, &loop, [&](ChunkKey k, quint64 generation) {
        EXPECT_EQ(QThread::currentThread(), app.thread());
        EXPECT_EQ(k, key());
        EXPECT_EQ(generation, store.generationOf(key()));
        received = true; loop.quit();
    }, Qt::QueuedConnection);
    dataThread.start();
    QMetaObject::invokeMethod(host, [&, host, fake, remote] {
        admissionThread = QThread::currentThread();
        fake->goOnline(); fake->push(available()); remote->want(1, {key()});
        QMetaObject::invokeMethod(host, [fake] {
            if (!fake->requests.empty()) fake->reply(fake->requests.front().id, body(key()));
        }, Qt::QueuedConnection);
    }, Qt::QueuedConnection);
    ASSERT_TRUE(await(loop, [&] { return received; }));
    EXPECT_EQ(admissionThread, &dataThread);
    EXPECT_NE(admissionThread, app.thread());
    EXPECT_TRUE(store.contains(key()));
}
TEST_F(Fetcher, LocalAvailabilityFailureDoesNotFailAnOutstandingRequest) {
    fetcher.reset();
    QTemporaryDir dir; ASSERT_TRUE(dir.isValid());
    recording::Hmc2Store writer(dir.path().toStdString()); writer.append(localRecord());
    WorkerGate gate;
    int scans = 0;
    LocalChunkTransport::TestHooks hooks;
    hooks.pollIntervalMs = 0;
    hooks.beforeAvailability = [&](recording::Hmc2Reader &, std::stop_token stop) {
        if (++scans == 2) { gate.wait(stop); throw std::runtime_error("scripted availability failure"); }
    };
    LocalChunkTransport local(dir.path().toStdString(), hooks);
    ChunkFetcher::Options options;
    options.nowMs = [] { return int64_t{1000}; }; // retries cannot race the scripted reply
    ChunkFetcher reader(store, local, options);
    QEventLoop loop;
    int availabilityCount = 0, requestErrors = 0, replies = 0;
    QObject::connect(&reader, &ChunkFetcher::availabilityChanged, &loop, [&](ChunkAvailability) {
        ++availabilityCount; loop.quit();
    }, Qt::QueuedConnection);
    QObject::connect(&reader, &ChunkFetcher::chunkFailed, &loop, [&](ChunkKey, QString, QString) {
        ++requestErrors;
    }, Qt::QueuedConnection);
    QObject::connect(&local, &ChunkTransport::received, &loop, [&](quint64, ChunkFramePtr) {
        ++replies; loop.quit();
    }, Qt::QueuedConnection);
    local.start({"BTC-USD"});
    ASSERT_TRUE(await(loop, [&] { return availabilityCount == 1; }));
    local.refreshAvailability("BTC-USD");
    gate.entered.get_future().wait(); // availability scan holds the worker
    reader.want(1, {key()}); drain(); // request is admitted behind the scan
    EXPECT_EQ(reader.stats().inFlightChunks, 1u);
    gate.release();
    ASSERT_TRUE(await(loop, [&] { return replies == 1; }));
    drain();
    EXPECT_EQ(requestErrors, 0);
    EXPECT_TRUE(store.contains(key()));
    EXPECT_EQ(reader.stats().inFlightChunks, 0u);
}
TEST_F(Fetcher, LocalRequestsReuseAvailabilityAndUnchangedRefreshDoesNotPublish) {
    fetcher.reset();
    QTemporaryDir dir; ASSERT_TRUE(dir.isValid());
    recording::Hmc2Store writer(dir.path().toStdString()); writer.append(localRecord());
    std::atomic<int> scans{0};
    LocalChunkTransport::TestHooks hooks;
    hooks.pollIntervalMs = 0;
    hooks.beforeAvailability = [&](recording::Hmc2Reader &, std::stop_token) { ++scans; };
    LocalChunkTransport local(dir.path().toStdString(), hooks);
    ChunkFetcher reader(store, local);
    QEventLoop loop;
    int publications = 0, replies = 0;
    QObject::connect(&reader, &ChunkFetcher::availabilityChanged, &loop, [&](ChunkAvailability) {
        ++publications; loop.quit();
    }, Qt::QueuedConnection);
    QObject::connect(&local, &ChunkTransport::received, &loop, [&](quint64, ChunkFramePtr) {
        ++replies; loop.quit();
    }, Qt::QueuedConnection);
    local.start({"BTC-USD"}); ASSERT_TRUE(await(loop, [&] { return publications == 1; }));
    reader.want(1, {key()}); drain();
    ASSERT_TRUE(await(loop, [&] { return replies == 1; })); drain();
    EXPECT_EQ(scans, 1);
    // Worker FIFO: the following reply is a barrier after this refresh.
    local.refreshAvailability("BTC-USD");
    local.request("BTC-USD", "hmc2.deep", kMinuteMs, {epoch}, {});
    ASSERT_TRUE(await(loop, [&] { return replies == 2; })); drain();
    EXPECT_EQ(scans, 2);
    EXPECT_EQ(publications, 1);
}
TEST_F(Fetcher, LocalDestructorCancelsAnActiveReaderScan) {
    fetcher.reset();
    QTemporaryDir dir; ASSERT_TRUE(dir.isValid());
    recording::Hmc2Store writer(dir.path().toStdString()); writer.append(localRecord());
    WorkerGate gate;
    std::atomic<bool> cancelled{false};
    LocalChunkTransport::TestHooks hooks;
    hooks.pollIntervalMs = 0;
    hooks.beforeBuild = [&](recording::Hmc2Reader &reader, std::stop_token stop) {
        reader.beforeCandidateForTest([&, stop] { gate.wait(stop); cancelled = stop.stop_requested(); });
    };
    auto local = std::make_unique<LocalChunkTransport>(dir.path().toStdString(), hooks);
    QEventLoop loop;
    bool available = false;
    QObject::connect(local.get(), &ChunkTransport::availability, &loop, [&](ChunkAvailability) {
        available = true; loop.quit();
    }, Qt::QueuedConnection);
    local->start({"BTC-USD"}); ASSERT_TRUE(await(loop, [&] { return available; }));
    local->request("BTC-USD", "hmc2.deep", kMinuteMs, {epoch}, {});
    gate.entered.get_future().wait();
    local.reset(); // requests stop, wakes the latch, and joins the cancelled read
    EXPECT_TRUE(cancelled);
}
TEST_F(Fetcher, LocalRequestsUseTheAdvertisedCutoffUntilAvailabilityRefreshes) {
    fetcher.reset();
    QTemporaryDir dir; ASSERT_TRUE(dir.isValid());
    recording::Hmc2Store writer(dir.path().toStdString()); writer.append(localRecord());
    LocalChunkTransport::TestHooks hooks;
    hooks.pollIntervalMs = 0;
    LocalChunkTransport local(dir.path().toStdString(), hooks);
    ChunkFetcher reader(store, local);
    QEventLoop loop;
    bool ready = false, received = false;
    QObject::connect(&reader, &ChunkFetcher::availabilityChanged, &loop, [&](ChunkAvailability) {
        ready = true; loop.quit();
    }, Qt::QueuedConnection);
    QObject::connect(&reader, &ChunkFetcher::chunkStored, &loop, [&](ChunkKey, quint64) {
        received = true; loop.quit();
    }, Qt::QueuedConnection);
    local.start({"BTC-USD"}); ASSERT_TRUE(await(loop, [&] { return ready; }));
    writer.append(localRecord(1)); // no availability refresh yet
    reader.want(1, {key()}); drain();
    ASSERT_TRUE(await(loop, [&] { return received; }));
    const auto cached = store.peek(key()); ASSERT_TRUE(cached);
    EXPECT_EQ(cached->committedThroughMs, epoch + kMinuteMs);
    EXPECT_EQ(cached->columns->columns.size(), 1u);
}
TEST_F(Fetcher, WantedBodyLargerThanTheBudgetStaysUntilReleased) {
    online();
    store.setMaxBytes(1); // smaller than one valid chunk
    fetcher->want(1, {key(), key(1)}); drain();
    ASSERT_EQ(transport.requests.size(), 1u);
    answer(transport.requests.back());
    ASSERT_TRUE(store.peek(key()) && store.peek(key(1)));
    EXPECT_GT(store.stats().wantedBytes, store.stats().maxBytes);
    fetcher->want(1, {key(), key(1)}); drain();
    EXPECT_EQ(transport.requests.size(), 1u) << "a delivered wanted body is not refetched";
    fetcher->release(1, {key()}); drain();
    EXPECT_FALSE(store.contains(key()));
    EXPECT_TRUE(store.contains(key(1)));
    fetcher->release(1); drain();
    EXPECT_EQ(store.stats().entries, 0u);
}
TEST_F(Fetcher, StoreRejectionFailsAfterFiveAttempts) {
    online();
    fetcher->want(1, {key()}); drain();
    put(store, body(key(), 45));
    store.setWanted(key(), false); // wanted keys are never evicted; simulate it
    store.setMaxBytes(1);
    for (unsigned i = 0; i < ChunkFetcher::kMaxStoreAttempts; ++i) {
        ASSERT_EQ(transport.requests.size(), i + 1);
        answer(transport.requests.back());
        EXPECT_EQ(failures.size(), i + 1 == ChunkFetcher::kMaxStoreAttempts ? 1u : 0u);
        now += 10'000; fetcher->pump(); drain();
    }
    EXPECT_EQ(transport.requests.size(), ChunkFetcher::kMaxStoreAttempts);
    EXPECT_EQ(fetcher->stats().inFlightChunks, 0u);
    EXPECT_EQ(fetcher->stats().retries, ChunkFetcher::kMaxStoreAttempts - 1);
}
TEST_F(Fetcher, RecordingChunkBuildHonorsCancellationDuringScan) {
    QTemporaryDir dir; ASSERT_TRUE(dir.isValid());
    recording::Hmc2Store writer(dir.path().toStdString()); writer.append(localRecord());
    recording::Hmc2Reader reader(dir.path().toStdString());
    std::stop_source stop;
    recording::ReadControl control;
    control.stop = stop.get_token();
    reader.beforeCandidateForTest([&] { stop.request_stop(); });
    const recording::BookRecorder::Watermarks marks{epoch + kMinuteMs, 0};
    EXPECT_THROW(recording::buildChunk(reader, key(), marks, control), std::runtime_error);
    EXPECT_EQ(control.status, recording::ReadStatus::Cancelled);
}

// ------------------------------------------------------------ backpressure
int visiblePriority(int distance = 0) { return SpanRank{SpanTier::Visible, distance}.fetchPriority(); }
int prefetchPriority(int distance = 1) { return SpanRank{SpanTier::Prefetch, distance}.fetchPriority(); }
std::vector<ChunkKey> requestedKeys(const FakeChunkTransport &t, size_t from = 0) {
    std::vector<ChunkKey> out;
    for (size_t r = from; r < t.requests.size(); ++r)
        for (size_t i = 0; i < t.requests[r].starts.size(); ++i) out.push_back(t.requests[r].key(i));
    return out;
}
TEST_F(Fetcher, RefusingServerGetsAtMostOneRoundPerBusyHold) {
    online();
    std::vector<ChunkKey> keys;
    for (int i = 0; i < 200; ++i) keys.push_back(key(i));
    fetcher->want(1, keys); drain();
    // Every request is refused at once, as the session budget does.
    size_t answered = 0;
    auto refuseAll = [&] {
        for (int turn = 0; turn < 1000 && answered < transport.requests.size(); ++turn) {
            for (; answered < transport.requests.size(); ++answered) {
                const auto r = transport.requests[answered];
                for (size_t i = 0; i < r.starts.size(); ++i) transport.error(r.id, r.key(i), "busy");
            }
            drain();
        }
    };
    std::vector<uint64_t> perSecond;
    const auto start = now;
    uint64_t before = 0;
    for (int step = 0; step <= 1000; ++step) {
        refuseAll();
        if ((now - start) % 1000 == 990) {
            perSecond.push_back(fetcher->stats().requestedChunks - before);
            before = fetcher->stats().requestedChunks;
        }
        now += 10; fetcher->pump(); drain();
    }
    // Rounds start at 0, 100, 300, 700, 1500, 2500, ... ms (hold 100 ms doubling
    // to 1 s); each round sends at most kMaxInFlightChunks keys. Before the hold,
    // all 200 keys went in the first drain.
    ASSERT_EQ(perSecond.size(), 10u);
    EXPECT_LE(perSecond[0], 4 * ChunkFetcher::kMaxInFlightChunks);
    for (size_t s = 1; s < perSecond.size(); ++s) EXPECT_LE(perSecond[s], 2 * ChunkFetcher::kMaxInFlightChunks) << s;
    EXPECT_LE(fetcher->stats().requestedChunks, 13 * ChunkFetcher::kMaxInFlightChunks);
}
TEST_F(Fetcher, BusyHoldsNewKeysUntilAnotherReplyArrives) {
    online();
    std::vector<ChunkKey> keys;
    for (int i = 0; i < 7; ++i) keys.push_back(key(i));
    fetcher->want(1, keys); drain();
    ASSERT_EQ(transport.requests.size(), 1u);
    const auto first = transport.requests.front();
    transport.error(first.id, key(0), "busy"); drain();
    fetcher->pump(); drain();
    EXPECT_EQ(transport.requests.size(), 1u) << "a busy reply is backpressure: the freed slot stays empty";
    transport.reply(first.id, body(key(1))); drain();
    ASSERT_EQ(transport.requests.size(), 2u) << "a stored reply ends the hold at once";
    EXPECT_EQ(transport.requests.back().key(0), key(4));
    // Without another reply, the hold expires on its own (key 6 is fresh).
    transport.error(transport.requests.back().id, key(4), "busy"); drain();
    now += 99; fetcher->pump(); drain(); // kBusyHoldMs - 1
    EXPECT_EQ(transport.requests.size(), 2u);
    ++now; fetcher->pump(); drain();
    EXPECT_EQ(transport.requests.size(), 3u);
}
TEST_F(Fetcher, ReleasedKeyKeepsItsBackoffWhenWantedAgain) {
    online();
    // key(1..3) are in flight only so their stored replies can end each busy hold;
    // every check below is then decided by key(0)'s own remembered backoff.
    fetcher->want(1, {key(0), key(1), key(2), key(3)}); drain();
    ASSERT_EQ(transport.requests.size(), 1u);
    const auto first = transport.requests.front();
    transport.error(first.id, key(0), "busy"); drain();
    transport.reply(first.id, body(key(1))); drain(); // ends the fetcher-wide hold
    fetcher->release(1, {key(0)}); drain();
    now += 50;
    fetcher->want(1, {key(0)}); drain(); fetcher->pump(); drain();
    EXPECT_EQ(transport.requests.size(), 1u) << "re-wanting a backing-off key must not resend it early";
    now += 50; fetcher->pump(); drain();
    ASSERT_EQ(transport.requests.size(), 2u);
    EXPECT_EQ(transport.requests.back().key(0), key(0));
    transport.error(transport.requests.back().id, key(0), "busy"); drain(); // second refusal: 200 ms
    transport.reply(first.id, body(key(2))); drain();
    fetcher->release(1, {key(0)}); fetcher->want(1, {key(0)}); drain();
    now += 199; fetcher->pump(); drain();
    EXPECT_EQ(transport.requests.size(), 2u) << "the remembered due time survives";
    ++now; fetcher->pump(); drain();
    ASSERT_EQ(transport.requests.size(), 3u);
    // Third refusal: a remembered count gives 400 ms; a lost count would give 100.
    transport.error(transport.requests.back().id, key(0), "busy"); drain();
    transport.reply(first.id, body(key(3))); drain();
    now += 399; fetcher->pump(); drain();
    EXPECT_EQ(transport.requests.size(), 3u) << "the remembered retry count survives";
    ++now; fetcher->pump(); drain();
    EXPECT_EQ(transport.requests.size(), 4u);
}
TEST_F(Fetcher, RememberedBackoffExpiresAfterItsMemoryWindow) {
    online();
    fetcher->want(1, {key(0), key(1)}); drain();
    const auto first = transport.requests.front();
    transport.error(first.id, key(0), "busy"); drain();
    transport.reply(first.id, body(key(1))); drain();
    fetcher->release(1, {key(0)}); drain();
    EXPECT_EQ(fetcher->rememberedBackoffs(), 1u);
    now += 100 + ChunkFetcher::kBackoffMemoryMs; // due + memory: forgotten
    fetcher->want(1, {key(0)}); drain();
    ASSERT_EQ(transport.requests.size(), 2u);
    EXPECT_EQ(fetcher->rememberedBackoffs(), 0u);
    transport.error(transport.requests.back().id, key(0), "busy"); drain();
    now += 100; fetcher->pump(); drain();
    EXPECT_EQ(transport.requests.size(), 3u) << "a forgotten count restarts at the base delay";
}
TEST_F(Fetcher, RememberedBackoffsAreBoundedEvictingTheEarliest) {
    fetcher.reset();
    ChunkFetcher::Options options;
    options.nowMs = [this] { return now; };
    options.requestTimeoutMs = 1; // timeouts back off without a busy hold
    fetcher = std::make_unique<ChunkFetcher>(store, transport, options);
    online();
    const int n = int(ChunkFetcher::kMaxRememberedBackoffs) + 40;
    std::vector<ChunkKey> keys;
    for (int i = 0; i < n; ++i) keys.push_back(key(i));
    fetcher->want(1, keys); drain();
    size_t expired = 0, released = 0;
    for (int guard = 0; guard < 4 * n && released < size_t(n); ++guard) {
        const auto sent = transport.requests.size();
        now += 1; fetcher->pump(); drain(); // expires everything sent before
        std::vector<ChunkKey> gone;
        for (; expired < sent; ++expired)
            for (size_t i = 0; i < transport.requests[expired].starts.size(); ++i)
                gone.push_back(transport.requests[expired].key(i));
        released += gone.size();
        fetcher->release(1, gone); drain();
        EXPECT_LE(fetcher->rememberedBackoffs(), ChunkFetcher::kMaxRememberedBackoffs);
    }
    ASSERT_GE(requestedKeys(transport).size(), size_t(n));
    EXPECT_EQ(fetcher->rememberedBackoffs(), ChunkFetcher::kMaxRememberedBackoffs);
    // The earliest-released key was evicted; the last one is still remembered.
    const auto count = transport.requests.size();
    const auto firstKey = requestedKeys(transport).front(), lastKey = requestedKeys(transport).back();
    fetcher->release(1); drain();
    fetcher->want(1, {firstKey}); drain();
    EXPECT_EQ(transport.requests.size(), count + 1) << "evicted: sent at once";
    fetcher->want(1, {lastKey}); drain();
    EXPECT_EQ(transport.requests.size(), count + 1) << "remembered: still backing off";
}
TEST_F(Fetcher, HoldExpiryWakesTheFetcherThroughItsOwnTimer) {
    fetcher.reset();
    ChunkFetcher::Options options;
    options.nowMs = [this] { return now; };
    options.retryBaseMs = 60'000; // the refused key cannot be what wakes it
    fetcher = std::make_unique<ChunkFetcher>(store, transport, options);
    online();
    std::vector<ChunkKey> keys;
    for (int i = 0; i < 5; ++i) keys.push_back(key(i));
    fetcher->want(1, keys); drain();
    transport.error(transport.requests.front().id, key(0), "busy"); drain();
    EXPECT_EQ(transport.requests.size(), 1u);
    now += ChunkFetcher::kBusyHoldMs; // no manual pump: only the retry timer can admit key(4)
    QEventLoop loop;
    QTimer poll;
    QObject::connect(&poll, &QTimer::timeout, &loop, [&] { if (transport.requests.size() > 1) loop.quit(); });
    poll.start(5);
    ASSERT_TRUE(await(loop, [&] { return transport.requests.size() > 1; }));
    EXPECT_EQ(transport.requests.back().key(0), key(4));
}
TEST_F(Fetcher, VisibleBackoffLimitsPrefetchToOneSlotAndVisibleGoesFirst) {
    online();
    const auto v0 = key(10), v1 = key(11);
    std::vector<ChunkKey> prefetch;
    for (int i = 0; i < 6; ++i) prefetch.push_back(key(20 + i));
    fetcher->want(1, {v0, v1}, visiblePriority());
    fetcher->want(1, prefetch, prefetchPriority());
    drain();
    ASSERT_EQ(transport.requests.size(), 1u);
    const auto first = transport.requests.front();
    ASSERT_EQ(first.starts.size(), 4u);
    EXPECT_EQ(first.key(0), v0); EXPECT_EQ(first.key(1), v1);
    transport.error(first.id, v0, "busy"); transport.error(first.id, v1, "busy"); drain();
    transport.reply(first.id, body(prefetch[0])); drain();
    // Two visible keys back off; one prefetch key is still in flight.
    EXPECT_EQ(transport.requests.size(), 1u) << "prefetch may not fill slots while visible keys wait";
    transport.reply(first.id, body(prefetch[1])); drain();
    ASSERT_EQ(transport.requests.size(), 2u);
    EXPECT_EQ(requestedKeys(transport, 1), std::vector<ChunkKey>{prefetch[2]}) << "exactly one prefetch slot";
    now += 100; fetcher->pump(); drain();
    ASSERT_EQ(transport.requests.size(), 3u);
    const auto due = requestedKeys(transport, 2);
    ASSERT_GE(due.size(), 2u);
    EXPECT_EQ(due[0], v0); EXPECT_EQ(due[1], v1);
}

// Flow side of the shared-budget model; helpers as in tests/core/test_flow_chunk_client.cpp.
namespace fw = protocol::chunks;
namespace fl = sentinel::flow;
constexpr int64_t kFlowT = 946684800000LL;
const std::string kFlowId = "coinbase:BTC-USD";
fw::Availability flowAvailable(int hours) {
    recording::FlowChunkStore::Snapshot s; s.epoch = 1; s.liveFromMs = kFlowT;
    s.levels[0] = {{kFlowT, kFlowT + hours * kHourMs}};
    return fw::parseAvailability(protocol::flowchunks::availability(kFlowId, s));
}
std::shared_ptr<fw::Reply> flowBody(const fw::Key &k) {
    auto r = std::make_shared<fw::Reply>(); auto &frame = r->frame;
    frame.key = k; frame.epoch = 1; frame.endMs = frame.committedThroughMs = k.startMs + chunkSpanMs(k.levelMs);
    fl::FlowBar b; b.startMs = k.startMs; b.timeframeMs = k.levelMs;
    b.nativeTick = 1; b.priceScale = b.baseScale = b.quoteScale = 1;
    b.open = b.high = b.low = b.close = 100; b.lowRow = 100;
    b.baseVolume = b.buyVol = b.quoteVolume = b.count = 1; b.delta = b.maxRowVol = 1; b.rows = {{0, 0, 1, 0, 1}};
    const auto n = uint16_t(chunkSpanMs(k.levelMs) / k.levelMs);
    const auto data = fl::chunks::fromBars(std::span(&b, 1), k.levelMs, k.startMs, n);
    frame.payload = fl::chunks::encode(data, false); frame.contentHash = fw::contentHash(frame);
    r->body = std::make_shared<const fl::chunks::FlowChunk>(fl::chunks::decode(frame.payload, k, n, 1));
    r->wireBytes = fw::encode(frame).size() + 14;
    return r;
}
class FlowFake final : public fw::Transport {
public:
    struct Request { quint64 id; std::vector<fw::Key> keys; };
    std::vector<Request> requests;
    quint64 request(const fw::Key &k, std::vector<int64_t> starts, std::vector<std::optional<uint64_t>>) override {
        Request r{++next_, {}};
        for (auto start : starts) { auto v = k; v.startMs = start; r.keys.push_back(v); }
        requests.push_back(r); return r.id;
    }
    void subscribe(const std::vector<std::string> &) override {}
    void forget(quint64) override {}
private:
    quint64 next_ = 0;
};
// ------------------------------------------------------------ session model
// One stream session as the server runs it: at most 4 chunk jobs (heatmap and
// flow together), counted from admission until the job's build ends; jobs wait
// FIFO for 2 disk workers; heatmap refusals are written at once; a flow batch
// replies in start order, so a refusal waits behind earlier admitted starts;
// every reply reaches the client kDeliverMs after it is written (the job count
// is already released by then). Service times from the 2026-12-03 probe log:
// heatmap reply p50 20 ms (p90 52 ms, queueing included), flow 3.4 ms per key.
struct SessionParams { int64_t heatServeMs = 15, flowServeMs = 3, deliverMs = 2; };
struct Camera { int64_t atMs; int center, pan; };
struct SimResult {
    uint64_t heatRequests = 0, flowRequests = 0, refusals = 0, heatRefusals = 0, flowRefusals = 0;
    int64_t heatVisibleMs = -1, flowVisibleMs = -1, flowFullMs = -1; // after the last camera change
    double panRefusalsPerSecond = 0, peakRefusalsPerSecond = 0;
    uint64_t requests() const { return heatRequests + flowRequests; }
};
std::ostream &operator<<(std::ostream &out, const SimResult &r) {
    return out << "requests=" << r.requests() << " (heat " << r.heatRequests << ", flow " << r.flowRequests
               << ") refusals=" << r.refusals << " (heat " << r.heatRefusals << ", flow " << r.flowRefusals
               << ") refusalsPerSecondInPan=" << r.panRefusalsPerSecond << " peak=" << r.peakRefusalsPerSecond
               << " heatVisibleMs=" << r.heatVisibleMs << " flowVisibleMs=" << r.flowVisibleMs
               << " flowFullMs=" << r.flowFullMs;
}
SimResult simulateSession(bool legacy, const std::vector<Camera> &script, int64_t horizonMs,
                          SessionParams params = {}) {
    constexpr size_t kJobs = 4, kWorkers = 2;
    constexpr int kView = 6, kPad = 6;
    int64_t now = 1000;
    ChunkStore store;
    FakeChunkTransport transport;
    ChunkFetcher::Options heatOptions;
    heatOptions.nowMs = [&now] { return now; };
    heatOptions.legacyBackpressure = legacy;
    ChunkFetcher heat(store, transport, heatOptions);
    fl::FlowChunkFetcher::Options flowOptions;
    flowOptions.nowMs = [&now] { return now; };
    flowOptions.legacyBackpressure = legacy;
    fl::FlowChunkCache flowCache;
    FlowFake flowTransport;
    fl::FlowChunkFetcher flow(flowCache, flowTransport, flowOptions);
    transport.goOnline(); transport.push(available(epoch + 4000 * kHourMs));
    emit flowTransport.connected(); emit flowTransport.availability(flowAvailable(4000));
    drain();

    struct Batch { quint64 id; std::vector<fw::Key> keys; std::vector<int> state; size_t next = 0; }; // 0 wait, 1 ok, 2 busy
    struct Task { bool isHeat; quint64 id; ChunkKey heatKey; std::shared_ptr<Batch> batch; size_t item; };
    struct Delivery { int64_t at; bool isHeat, ok; quint64 id; ChunkKey heatKey; fw::Key flowKey; };
    std::deque<Task> queue;
    std::vector<std::pair<int64_t, Task>> workers;
    std::deque<Delivery> deliveries;
    size_t jobs = 0, heatSeen = 0, flowSeen = 0;
    SimResult result;
    std::map<int64_t, uint64_t> refusalsBySecond;
    auto refuse = [&](bool isHeat) {
        ++result.refusals; ++(isHeat ? result.heatRefusals : result.flowRefusals); ++refusalsBySecond[now / 1000];
    };
    auto drainBatch = [&](Batch &b) {
        for (; b.next < b.keys.size() && b.state[b.next]; ++b.next)
            deliveries.push_back({now + params.deliverMs, false, b.state[b.next] == 1, b.id, {}, b.keys[b.next]});
    };
    auto startWorkers = [&] {
        while (workers.size() < kWorkers && !queue.empty()) {
            const auto serve = queue.front().isHeat ? params.heatServeMs : params.flowServeMs;
            workers.push_back({now + serve, std::move(queue.front())});
            queue.pop_front();
        }
    };
    auto serveRequests = [&] {
        for (; heatSeen < transport.requests.size(); ++heatSeen) {
            const auto r = transport.requests[heatSeen];
            for (size_t i = 0; i < r.starts.size(); ++i) {
                if (jobs < kJobs) { ++jobs; queue.push_back({true, r.id, r.key(i), {}, 0}); }
                else { refuse(true); deliveries.push_back({now + params.deliverMs, true, false, r.id, r.key(i), {}}); }
            }
        }
        for (; flowSeen < flowTransport.requests.size(); ++flowSeen) {
            const auto &r = flowTransport.requests[flowSeen];
            auto batch = std::make_shared<Batch>(Batch{r.id, r.keys, std::vector<int>(r.keys.size(), 0)});
            for (size_t i = 0; i < r.keys.size(); ++i) {
                if (jobs < kJobs) { ++jobs; queue.push_back({false, r.id, {}, batch, i}); }
                else { refuse(false); batch->state[i] = 2; }
            }
            drainBatch(*batch);
        }
        startWorkers();
    };

    std::unordered_map<ChunkKey, int, ChunkKeyHash> wanted;
    std::vector<ChunkKey> heatVisible;
    std::vector<fw::Key> flowVisible;
    fl::FlowChunkWant flowWant;
    auto camera = [&](int center, int pan) {
        std::unordered_map<ChunkKey, int, ChunkKeyHash> next;
        heatVisible.clear(); flowVisible.clear();
        const int lo = center - kView / 2, hi = center + kView / 2;
        for (int h = lo - kPad; h < hi + kPad; ++h) for (const auto &source : kChunkSources) {
            const ChunkKey k{"BTC-USD", std::string(source.id), kMinuteMs, epoch + h * kHourMs};
            if (h >= lo && h < hi) { next[k] = visiblePriority(std::abs(h - center)); heatVisible.push_back(k); }
            else next[k] = prefetchPriority(h < lo ? lo - h : h - hi + 1);
        }
        for (int h = lo; h < hi; ++h) flowVisible.push_back({kFlowId, "flow.rows", kMinuteMs, 1, kFlowT + h * kHourMs});
        std::vector<ChunkKey> released;
        for (const auto &[k, p] : wanted) if (!next.contains(k)) released.push_back(k);
        if (!released.empty()) heat.release(1, released);
        std::map<int, std::vector<ChunkKey>, std::greater<>> byPriority;
        for (const auto &[k, p] : next) byPriority[p].push_back(k);
        for (const auto &[p, keys] : byPriority) heat.want(1, keys, p);
        wanted = std::move(next);
        flowWant = {kFlowId, "flow.rows", kMinuteMs, kFlowT + lo * kHourMs, kFlowT + hi * kHourMs, pan};
        flow.want(1, flowWant);
    };
    auto held = [&](const fw::Key &k) { const auto e = flowCache.inspect(k); return e && !e->hidden; };
    const int64_t start = now, stopped = start + script.back().atMs;
    size_t nextCamera = 0;
    while (now < stopped + horizonMs) {
        ++now;
        for (auto it = workers.begin(); it != workers.end();) {
            if (it->first > now) { ++it; continue; }
            --jobs; // accounting ends before the reply is written
            const auto task = std::move(it->second);
            it = workers.erase(it);
            if (task.isHeat) deliveries.push_back({now + params.deliverMs, true, true, task.id, task.heatKey, {}});
            else { task.batch->state[task.item] = 1; drainBatch(*task.batch); }
        }
        startWorkers();
        bool delivered = false;
        while (!deliveries.empty() && deliveries.front().at <= now) {
            const auto d = deliveries.front();
            deliveries.pop_front();
            delivered = true;
            if (d.isHeat && d.ok) transport.reply(d.id, body(d.heatKey, 60));
            else if (d.isHeat) transport.error(d.id, d.heatKey, "busy");
            else if (d.ok) emit flowTransport.received(d.id, flowBody(d.flowKey));
            else emit flowTransport.failed({d.id, d.flowKey, "busy", "session chunk budget exhausted"});
        }
        if (delivered) drain();
        while (nextCamera < script.size() && start + script[nextCamera].atMs <= now) {
            camera(script[nextCamera].center, script[nextCamera].pan);
            ++nextCamera;
        }
        heat.pump(); flow.pump(); drain();
        serveRequests();
        if (now < stopped || nextCamera < script.size()) continue;
        const auto since = now - stopped;
        if (result.heatVisibleMs < 0 && std::all_of(heatVisible.begin(), heatVisible.end(),
                                                    [&](const ChunkKey &k) { return bool(store.peek(k)); }))
            result.heatVisibleMs = since;
        if (result.flowVisibleMs < 0 && std::all_of(flowVisible.begin(), flowVisible.end(), held))
            result.flowVisibleMs = since;
        if (result.flowFullMs < 0 && since % 10 == 0) {
            const auto a = flow.availability(kFlowId);
            const auto plan = fl::planFlowChunks(flowWant, *a, [&](const fw::Key &k) {
                const auto e = flowCache.inspect(k);
                return e ? std::max<size_t>(1, e->body->storageBytes) : fl::flowChunkEstimate(k);
            }, fl::FlowChunkFetcher::PaddingBytes);
            if (std::all_of(plan.begin(), plan.end(), [&](const auto &item) { return held(item.key); }))
                result.flowFullMs = since;
        }
        if (result.heatVisibleMs >= 0 && result.flowFullMs >= 0) break;
    }
    result.heatRequests = heat.stats().requestedChunks;
    result.flowRequests = flow.stats().requested;
    const auto panFirst = (start + script.front().atMs) / 1000, panLast = stopped / 1000;
    uint64_t inPan = 0;
    for (const auto &[second, n] : refusalsBySecond) {
        result.peakRefusalsPerSecond = std::max(result.peakRefusalsPerSecond, double(n));
        if (second >= panFirst && second <= panLast) inPan += n;
    }
    result.panRefusalsPerSecond = double(inPan) / double(std::max<int64_t>(1, panLast - panFirst + 1));
    return result;
}
std::vector<Camera> fastPanScript() {
    // Settle 0.5 s, then three pans at 40 camera changes per second (two hours
    // each, faster than one session can build heatmap chunks) with 0.5 s pauses:
    // 60 h forward, 120 h back, 60 h further back, so the final view is on
    // ground no earlier view or prefetch touched.
    std::vector<Camera> script{{0, 2000, 0}};
    int64_t t = 500;
    int center = 2000;
    for (const auto [dir, hours] : {std::pair{1, 60}, {-1, 120}, {-1, 60}}) {
        for (int n = 0; n < hours; n += 2) { center += 2 * dir; script.push_back({t, center, dir}); t += 25; }
        t += 475;
    }
    return script;
}
TEST_F(Fetcher, FastPanReplayAgainstOneSessionModel) {
    const auto base = simulateSession(true, fastPanScript(), 30'000);
    const auto branch = simulateSession(false, fastPanScript(), 30'000);
    std::cout << "[replay pan] base   " << base << "\n[replay pan] branch " << branch << std::endl;
    ASSERT_GE(branch.heatVisibleMs, 0); ASSERT_GE(branch.flowVisibleMs, 0); ASSERT_GE(branch.flowFullMs, 0);
    EXPECT_LE(branch.refusals * 10, base.refusals);
    EXPECT_LE(branch.heatVisibleMs, 500) << "heatmap view completes within 0.5 s of the pan stopping";
    EXPECT_LE(branch.flowVisibleMs, 500) << "flow view completes within 0.5 s of the pan stopping";
    EXPECT_LE(branch.flowFullMs, 5000) << "flow view and padding complete within 5 s";
}
TEST_F(Fetcher, ConnectFillAgainstOneSessionModel) {
    // A fresh view with no pan: hundreds of flow keys (padding) plus the heatmap view.
    const std::vector<Camera> script{{0, 2000, 0}};
    for (const auto params : {SessionParams{}, SessionParams{50, 50, 2}}) {
        const auto base = simulateSession(true, script, 60'000, params);
        const auto branch = simulateSession(false, script, 60'000, params);
        std::cout << "[replay connect serve=" << params.heatServeMs << "/" << params.flowServeMs << "] base   " << base
                  << "\n[replay connect serve=" << params.heatServeMs << "/" << params.flowServeMs << "] branch "
                  << branch << std::endl;
        ASSERT_GE(branch.flowFullMs, 0);
        ASSERT_GE(branch.heatVisibleMs, 0);
    }
}
} // namespace

TEST_F(Fetcher, LiveAdapterRoutesCurrentSubscriptionsAndDropsStaleHostAndConnectionEvents) {
    fetcher.reset();
    SentinelStreamClient client("127.0.0.1", "1"), replacement("127.0.0.1", "2");
    protocol::SentinelStreamClientTransport adapter(client);
    std::vector<std::pair<quint64, ChunkFramePtr>> frames;
    QObject::connect(&adapter, &ChunkTransport::liveReceived, &app,
        [&](quint64 id, ChunkFramePtr frame) { frames.emplace_back(id, frame); }, Qt::QueuedConnection);
    client.connected(); drain();
    const auto first = adapter.subscribeLive("BTC-USD", {"hmc2.deep"}, epoch);
    auto live = std::make_shared<ChunkFrame>(*body(key())); live->kind = ChunkKind::LiveColumn;
    client.heatmapLiveReceived(1, live); drain();
    ASSERT_EQ(frames.size(), 1); EXPECT_EQ(frames.back().first, first);
    const auto second = adapter.subscribeLive("BTC-USD", {"hmc2.deep"}, epoch+kMinuteMs);
    client.heatmapLiveReceived(1, live); client.heatmapLiveReceived(2, live); drain();
    ASSERT_EQ(frames.size(), 2); EXPECT_EQ(frames.back().first, second);
    adapter.unsubscribeLive("BTC-USD"); client.heatmapLiveReceived(2, live); drain();
    EXPECT_EQ(frames.size(), 2);
    adapter.subscribeLive("BTC-USD", {"hmc2.deep"}, epoch);
    client.disconnected(); client.heatmapLiveReceived(3, live); drain(); EXPECT_EQ(frames.size(), 2);
    client.connected(); drain();
    adapter.subscribeLive("BTC-USD", {"hmc2.deep"}, epoch);
    client.connected(); client.heatmapLiveReceived(4, live); drain(); EXPECT_EQ(frames.size(), 2);
    adapter.subscribeLive("BTC-USD", {"hmc2.deep"}, epoch);
    client.heatmapLiveReceived(5, live); adapter.setClient(replacement); drain(); EXPECT_EQ(frames.size(), 2);
    replacement.connected(); drain();
    const auto newHost = adapter.subscribeLive("BTC-USD", {"hmc2.deep"}, epoch);
    replacement.heatmapLiveReceived(1, live); drain();
    ASSERT_EQ(frames.size(), 3); EXPECT_EQ(frames.back().first, newHost); EXPECT_NE(newHost, first);
    auto wrongSource = std::make_shared<ChunkFrame>(*live); wrongSource->key.source = "hmc2.near";
    replacement.heatmapLiveReceived(1, wrongSource); drain(); EXPECT_EQ(frames.size(), 3);
    replacement.errorOccurred("heatmap chunk wire version mismatch");
    replacement.heatmapLiveReceived(1, live); drain(); EXPECT_EQ(frames.size(), 3);
}

TEST_F(Fetcher, FakeTransportScriptsLiveSubscriptionsAndHeldReplies) {
    fetcher.reset();
    std::vector<quint64> ids;
    QObject::connect(&transport, &ChunkTransport::liveReceived, &app,
        [&](quint64 id, ChunkFramePtr) { ids.push_back(id); }, Qt::QueuedConnection);
    const auto id = transport.subscribeLive("BTC-USD", {"hmc2.deep"}, epoch);
    ASSERT_EQ(transport.liveRequests.size(), 1);
    EXPECT_EQ(transport.liveRequests.front().sinceMs, epoch);
    transport.holdLive(id, body(key())); drain(); EXPECT_TRUE(ids.empty());
    transport.releaseLive(); drain(); EXPECT_EQ(ids, (std::vector<quint64>{id}));
    transport.unsubscribeLive("BTC-USD");
    EXPECT_EQ(transport.liveUnsubscribes, (std::vector<std::string>{"BTC-USD"}));
}

// Server restart with a retained live edge at 13:00: the restarted server first
// knows no cutoff and answers the wanted 12:00 hour with an empty open body,
// then publishes its checkpoint cutoff with no new live frame. The body is
// stale against its own cutoff (0), not against the live edge's 13:00.
TEST_F(Fetcher, EmptyOpenBodyAfterRestartRefetchesOnAStationaryCheckpointCutoff) {
    const auto hourEnd = epoch + kHourMs;
    const auto requestsFor = [&](const ChunkKey &k) {
        std::vector<FakeChunkTransport::Request> out;
        for (const auto &r : transport.requests)
            for (size_t i = 0; i < r.starts.size(); ++i) if (r.key(i) == k) out.push_back(r);
        return out;
    };
    fetcher->wantLive(1, "BTC-USD");
    online(available(hourEnd));
    ASSERT_FALSE(transport.liveRequests.empty());
    auto live = std::make_shared<ChunkFrame>(*body(key(1), 1));
    live->kind = ChunkKind::LiveColumn;
    live->state = {false, hourEnd, 1};
    live->columns.endMs = hourEnd + kMinuteMs;
    live->columns.scannedRanges = {{hourEnd, hourEnd + kMinuteMs}};
    live->columns.columns.front().flags = recording::kProvisional;
    transport.replyLive(transport.liveRequests.back().id, live); drain();
    const auto edgeThrough = [&] {
        for (const auto &edge : fetcher->live("BTC-USD"))
            if (edge->source == "hmc2.deep") return edge->committedThroughMs;
        return int64_t{-1};
    };
    ASSERT_EQ(edgeThrough(), hourEnd) << "live edge at 13:00";
    // Restart: the new server advertises no cutoff yet.
    transport.goOffline(); drain();
    transport.goOnline(); transport.push(available(0)); drain();
    ASSERT_EQ(edgeThrough(), hourEnd) << "retained across the restart";
    fetcher->want(2, {key()}); drain();
    ASSERT_EQ(requestsFor(key()).size(), 1u);
    auto unknown = std::make_shared<ChunkFrame>(*body(key(), 0));
    unknown->state = {false, 0, 1};
    unknown->contentHash = chunkContentHash(encodeChunk(*unknown));
    transport.reply(requestsFor(key()).back().id, unknown); drain();
    ASSERT_TRUE(store.peek(key()));
    ASSERT_EQ(store.peek(key())->committedThroughMs, 0);
    transport.push(available(0)); drain();
    EXPECT_EQ(requestsFor(key()).size(), 1u) << "nothing advanced";
    // The checkpoint reaches 12:30, then stays: one refetch, then none.
    transport.push(available(epoch + 30 * kMinuteMs)); drain();
    ASSERT_EQ(requestsFor(key()).size(), 2u);
    transport.reply(requestsFor(key()).back().id, body(key(), 30)); drain();
    for (int i = 0; i < 3; ++i) { transport.push(available(epoch + 30 * kMinuteMs)); drain(); }
    EXPECT_EQ(requestsFor(key()).size(), 2u) << "a repeated cutoff is not an advance";
    // Stationary at 13:00, the live edge's own cutoff: the hour seals.
    transport.push(available(hourEnd)); drain();
    ASSERT_EQ(requestsFor(key()).size(), 3u);
    transport.reply(requestsFor(key()).back().id, body(key(), 60)); drain();
    ASSERT_TRUE(store.peek(key()));
    EXPECT_TRUE(store.peek(key())->sealed);
    for (int i = 0; i < 3; ++i) { transport.push(available(hourEnd)); drain(); }
    EXPECT_EQ(requestsFor(key()).size(), 3u);
}

// The same restart, but the stationary checkpoint cutoff is advertised while
// the empty reply is still in flight; the reply arrives afterwards.
TEST_F(Fetcher, EmptyReplyOvertakenByAStationaryCheckpointCutoffIsFollowedUp) {
    const auto hourEnd = epoch + kHourMs;
    const auto requestsFor = [&](const ChunkKey &k) {
        std::vector<FakeChunkTransport::Request> out;
        for (const auto &r : transport.requests)
            for (size_t i = 0; i < r.starts.size(); ++i) if (r.key(i) == k) out.push_back(r);
        return out;
    };
    fetcher->wantLive(1, "BTC-USD");
    online(available(hourEnd));
    ASSERT_FALSE(transport.liveRequests.empty());
    auto live = std::make_shared<ChunkFrame>(*body(key(1), 1));
    live->kind = ChunkKind::LiveColumn;
    live->state = {false, hourEnd, 1};
    live->columns.endMs = hourEnd + kMinuteMs;
    live->columns.scannedRanges = {{hourEnd, hourEnd + kMinuteMs}};
    live->columns.columns.front().flags = recording::kProvisional;
    transport.replyLive(transport.liveRequests.back().id, live); drain();
    transport.goOffline(); drain();
    transport.goOnline(); transport.push(available(0)); drain();
    fetcher->want(2, {key()}); drain();
    ASSERT_EQ(requestsFor(key()).size(), 1u);
    auto unknown = std::make_shared<ChunkFrame>(*body(key(), 0));
    unknown->state = {false, 0, 1};
    unknown->contentHash = chunkContentHash(encodeChunk(*unknown));
    transport.hold(requestsFor(key()).back().id, unknown);
    transport.push(available(hourEnd)); drain(); // overtakes the reply
    EXPECT_EQ(requestsFor(key()).size(), 1u) << "no duplicate in-flight key";
    transport.releaseHeld(); drain();
    ASSERT_EQ(requestsFor(key()).size(), 2u) << "the empty body is behind the advertised cutoff";
    transport.reply(requestsFor(key()).back().id, body(key(), 60)); drain();
    ASSERT_TRUE(store.peek(key()));
    EXPECT_TRUE(store.peek(key())->sealed);
    for (int i = 0; i < 3; ++i) { transport.push(available(hourEnd)); drain(); }
    EXPECT_EQ(requestsFor(key()).size(), 2u);
}
// A reply already at the advertised cutoff needs no follow-up, also when the
// cutoff moved while it was in flight.
TEST_F(Fetcher, ReplyAtTheAdvertisedCutoffNeedsNoFollowUp) {
    online(available(epoch + 30 * kMinuteMs));
    fetcher->want(1, {key()}); drain();
    ASSERT_EQ(transport.requests.size(), 1u);
    transport.push(available(epoch + 30 * kMinuteMs)); drain();
    answer(transport.requests.back(), 30);
    EXPECT_EQ(transport.requests.size(), 1u);
    fetcher->want(1, {key(1)}); drain();
    ASSERT_EQ(transport.requests.size(), 2u);
    const auto inflight = transport.requests.back();
    transport.push(available(epoch + kHourMs + 40 * kMinuteMs)); drain();
    ASSERT_EQ(transport.requests.size(), 3u) << "key() itself advanced";
    answer(transport.requests.back(), 60);
    const auto before = transport.requests.size();
    transport.reply(inflight.id, body(key(1), 40)); drain();
    EXPECT_EQ(transport.requests.size(), before);
}
// Newest-first rollup rebuild: an open partial daily body (days 5-10 of its
// chunk) is held before the daily level is advertised; the level's first
// advertisement carries the same cutoff and must still refetch it.
TEST_F(Fetcher, FirstDailyAdvertisementRefetchesAnOpenPartialBodyWithTheSameCutoff) {
    const ChunkKey daily{"BTC-USD", "hmc2.deep", kDayMs, chunkStartOf(kDayMs, epoch + 20 * kDayMs)};
    const auto end = recording::chunkEndMs(daily);
    const auto runEnd = daily.startMs + 11 * kDayMs;
    ASSERT_GT(end, runEnd);
    online();
    fetcher->want(1, {daily}); drain();
    ASSERT_EQ(transport.requests.size(), 1u);
    auto partial = std::make_shared<ChunkFrame>();
    partial->key = daily;
    partial->state = {false, runEnd, 1 + 6};
    partial->columns = {daily.symbol, recording::hmc2Layer(daily), kDayMs, daily.startMs, end};
    partial->columns.scannedRanges = {{daily.startMs + 5 * kDayMs, runEnd}};
    partial->contentHash = chunkContentHash(encodeChunk(*partial));
    transport.reply(transport.requests.back().id, partial); drain();
    ASSERT_TRUE(store.peek(daily));
    auto withDaily = available();
    for (auto &s : withDaily.sources)
        if (s.id == "hmc2.deep") s.levels.push_back({kDayMs, end - daily.startMs, runEnd, daily.startMs, runEnd - kDayMs});
    transport.push(withDaily); drain();
    ASSERT_EQ(transport.requests.size(), 2u);
    EXPECT_EQ(transport.requests.back().levelMs, kDayMs);
}

// A rollup backfill runs newest day first: the daily interval's oldest day moves
// back while its end, every body's cutoff, stays fixed. A chunk below the
// advertised interval can still be held (a wanted key resent after a server
// restart), as an open body that scans only the days built so far.
struct DailyBackfill : Fetcher {
    const ChunkKey daily{"BTC-USD", "hmc2.deep", kDayMs, chunkStartOf(kDayMs, epoch + 40 * kDayMs)};
    const int64_t end = recording::chunkEndMs(daily);
    const int64_t runEnd = end + kDayMs; // one closed day in the next chunk
    ChunkFramePtr daysFrom(int day, const ChunkKey &k) {
        const auto kEnd = recording::chunkEndMs(k);
        const auto from = k.startMs + day * kDayMs;
        auto f = std::make_shared<ChunkFrame>();
        f->key = k;
        f->state = day ? ChunkState{false, runEnd, 1 + uint64_t((kEnd - from) / kDayMs)} : ChunkState{true, kEnd, 0};
        f->columns = {k.symbol, recording::hmc2Layer(k), kDayMs, k.startMs, kEnd};
        if (from < kEnd) f->columns.scannedRanges = {{from, kEnd}};
        f->contentHash = chunkContentHash(encodeChunk(*f));
        return f;
    }
    ChunkFramePtr daysFrom(int day) { return daysFrom(day, daily); }
    ChunkAvailability from(int64_t oldest, const std::string &source = "hmc2.deep") {
        auto a = available();
        for (auto &s : a.sources) {
            const auto start = s.id == source ? oldest : end;
            s.levels.push_back({kDayMs, chunkSpanMs(kDayMs), runEnd, start, runEnd - kDayMs});
        }
        return a;
    }
    void push(ChunkAvailability a) { transport.push(std::move(a)); drain(); }
    void reply(ChunkFramePtr frame) { transport.reply(transport.requests.back().id, std::move(frame)); drain(); }
    bool sealed() { const auto c = store.cached(daily); return c && c->sealed; }
};
TEST_F(DailyBackfill, WantedOpenBodyIsRefetchedOnceWhenItsMissingDaysAreAdvertised) {
    online(from(end));
    fetcher->want(1, {daily}); drain();
    reply(daysFrom(10));
    push(from(end));
    ASSERT_EQ(transport.requests.size(), 1u) << "an unchanged advertisement asks for nothing";
    push(from(daily.startMs));
    ASSERT_EQ(transport.requests.size(), 2u);
    EXPECT_EQ(transport.requests.back().key(0), daily);
    EXPECT_EQ(transport.requests.back().hashes[0], daysFrom(10)->contentHash);
    reply(daysFrom(0));
    EXPECT_TRUE(sealed());
    push(from(daily.startMs));
    push(from(daily.startMs - chunkSpanMs(kDayMs)));
    EXPECT_EQ(transport.requests.size(), 2u);
}
TEST_F(DailyBackfill, BodyWithoutAnyScannedDayIsRefetched) {
    online(from(end));
    fetcher->want(1, {daily}); drain();
    reply(daysFrom(16));
    push(from(daily.startMs + 3 * kDayMs)); // the first recorded day is inside this chunk
    ASSERT_EQ(transport.requests.size(), 2u);
    reply(daysFrom(0));
    EXPECT_TRUE(sealed());
}
TEST_F(DailyBackfill, ReleasedBodyStillCachedIsRefetchedByTheNextWant) {
    online(from(end));
    fetcher->want(1, {daily}); drain();
    reply(daysFrom(10));
    fetcher->release(1); drain();
    push(from(daily.startMs));
    EXPECT_EQ(transport.requests.size(), 1u) << "nobody wants it yet";
    ASSERT_TRUE(store.contains(daily));
    fetcher->want(2, {daily}); drain();
    ASSERT_EQ(transport.requests.size(), 2u);
    reply(daysFrom(0));
    EXPECT_TRUE(sealed());
}
TEST_F(DailyBackfill, ShortReplyOvertakenByTheGrowthIsFollowedUpOnce) {
    online(from(end));
    fetcher->want(1, {daily}); drain();
    push(from(daily.startMs));
    EXPECT_EQ(transport.requests.size(), 1u) << "no duplicate in-flight key";
    reply(daysFrom(10));
    ASSERT_EQ(transport.requests.size(), 2u);
    // A server that still answers short is not asked again until something grows.
    reply(unchanged(daysFrom(10)));
    for (int i = 0; i < 3; ++i) { push(from(daily.startMs)); fetcher->want(1, {daily}); drain(); }
    EXPECT_EQ(transport.requests.size(), 2u);
}
TEST_F(DailyBackfill, ShortReplyAfterTheLastReleaseIsRefetchedByTheNextWant) {
    online(from(end));
    fetcher->want(1, {daily}); drain();
    push(from(daily.startMs));
    fetcher->release(1); drain();
    reply(daysFrom(10)); // stored, then its demand is pruned
    ASSERT_TRUE(store.contains(daily));
    EXPECT_EQ(transport.requests.size(), 1u);
    fetcher->want(2, {daily}); drain();
    ASSERT_EQ(transport.requests.size(), 2u);
    reply(daysFrom(0));
    EXPECT_TRUE(sealed());
    fetcher->want(3, {daily}); drain();
    EXPECT_EQ(transport.requests.size(), 2u);
}
TEST_F(DailyBackfill, FollowUpLostAfterTheLastReleaseIsAskedAgainByTheNextWant) {
    online(from(end));
    fetcher->want(1, {daily}); drain();
    push(from(daily.startMs));
    reply(daysFrom(10));
    ASSERT_EQ(transport.requests.size(), 2u);
    fetcher->release(1); drain();
    transport.error(transport.requests.back().id, daily, "superseded"); drain();
    fetcher->want(2, {daily}); drain();
    ASSERT_EQ(transport.requests.size(), 3u);
}
TEST_F(DailyBackfill, GrowthLeavesSealedCompleteAndUnrelatedBodiesAlone) {
    const ChunkKey near{"BTC-USD", "hmc2.near", kDayMs, daily.startMs};
    const ChunkKey next{"BTC-USD", "hmc2.deep", kDayMs, end};
    const ChunkKey older{"BTC-USD", "hmc2.deep", kDayMs, chunkStartOf(kDayMs, daily.startMs - 1)};
    online(from(end));
    fetcher->want(1, {daily, near, next, older, key()}); drain();
    auto open = std::make_shared<ChunkFrame>(*daysFrom(16, next));
    open->state = {false, runEnd, 2};
    open->columns.scannedRanges = {{end, runEnd}}; // complete up to the cutoff
    open->contentHash = chunkContentHash(encodeChunk(*open));
    const auto requests = transport.requests;
    for (const auto &r : requests) for (size_t i = 0; i < r.starts.size(); ++i) {
        const auto k = r.key(i);
        transport.reply(r.id, k == daily ? daysFrom(0) : k == next ? open : k == key() ? body(k) : daysFrom(16, k));
    }
    drain();
    // The fifth key waits for a slot; answer it as well.
    for (size_t n = requests.size(); n < transport.requests.size(); ++n) {
        const auto r = transport.requests[n];
        for (size_t i = 0; i < r.starts.size(); ++i) {
            const auto k = r.key(i);
            transport.reply(r.id, k == daily ? daysFrom(0) : k == next ? open : k == key() ? body(k) : daysFrom(16, k));
        }
        drain();
    }
    for (const auto &k : {daily, near, next, older, key()}) ASSERT_TRUE(store.contains(k));
    const auto count = transport.requests.size();
    push(from(daily.startMs));
    EXPECT_EQ(transport.requests.size(), count);
    push(from(older.startMs));
    ASSERT_EQ(transport.requests.size(), count + 1) << "only the chunk the growth reached";
    EXPECT_EQ(transport.requests.back().starts, std::vector<int64_t>{older.startMs});
    EXPECT_EQ(transport.requests.back().source, "hmc2.deep");
}
// The same lost refresh on a minute key, where the cutoff itself moved.
TEST_F(Fetcher, StaleMinuteReplyAfterTheLastReleaseIsRefetchedByTheNextWant) {
    online(); fetcher->want(1, {key()}); drain();
    transport.push(available(epoch + 40 * kMinuteMs)); drain();
    fetcher->release(1); drain();
    answer(transport.requests.front(), 30);
    ASSERT_TRUE(store.contains(key()));
    EXPECT_EQ(transport.requests.size(), 1u);
    fetcher->want(2, {key()}); drain();
    ASSERT_EQ(transport.requests.size(), 2u);
    answer(transport.requests.back(), 40);
    fetcher->want(3, {key()}); drain();
    EXPECT_EQ(transport.requests.size(), 2u);
    EXPECT_EQ(store.cached(key())->committedThroughMs, epoch + 40 * kMinuteMs);
}
