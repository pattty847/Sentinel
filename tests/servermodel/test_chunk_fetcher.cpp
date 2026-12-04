#include "protocol/SentinelStreamClient.hpp" // shared-frame metatype
#include "protocol/SentinelStreamClientTransport.hpp"
#include "FakeChunkTransport.hpp"
#include "heatmap/ChunkFetcher.hpp"
#include "heatmap/HeatmapSpanPlanner.hpp"
#include "flow/FlowChunkCodec.hpp"
#include "flow/FlowChunkFetcher.hpp"
#include "protocol/FlowChunkWire.hpp"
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
    fetcher->want(1, {key(0), key(1)}); drain();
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
    transport.error(transport.requests.back().id, key(0), "busy"); drain();
    fetcher->release(1, {key(0)}); fetcher->want(1, {key(0)}); drain();
    now += 199; fetcher->pump(); drain();
    EXPECT_EQ(transport.requests.size(), 2u) << "the retry count survives too (second delay 200 ms)";
    ++now; fetcher->pump(); drain();
    EXPECT_EQ(transport.requests.size(), 3u);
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
// Measured by this test against the fetchers of c6f2d0fe (heatmap 4 + flow 8 in
// flight, per-key backoff only), recorded when the busy hold, backoff memory,
// visible-first rule and flow limit of 2 were added (those measured 549 and 60).
// Both runs deliver about 490 bodies, so total requests cannot fall 10x: the
// refusals, which are the storm, must.
constexpr uint64_t kBaseReplayRequests = 1476, kBaseReplayRefusals = 1002;
TEST_F(Fetcher, FastPanReplayAgainstSharedFourJobSession) {
    // One session, as StreamSession: 4 chunk jobs shared by heatmap and flow, a
    // job held from admission until its reply, anything over 4 refused at once.
    constexpr size_t kJobs = 4;
    constexpr int64_t kStepMs = 5, kHeatJobMs = 80, kFlowJobMs = 20, kCameraMs = 25; // 40 camera changes/s
    constexpr int kView = 6, kPad = 6, kStart = 1000, kPanHours = 60;
    fl::FlowChunkFetcher::Options flowOptions;
    flowOptions.nowMs = [this] { return now; };
    fl::FlowChunkCache flowCache;
    FlowFake flowTransport;
    fl::FlowChunkFetcher flow(flowCache, flowTransport, flowOptions);
    online(available(epoch + 2000 * kHourMs));
    emit flowTransport.connected(); emit flowTransport.availability(flowAvailable(2000)); drain();

    struct Job { int64_t doneMs; quint64 id; std::optional<ChunkKey> heat; fw::Key flow; };
    std::vector<Job> jobs;
    size_t heatSeen = 0, flowSeen = 0;
    uint64_t refusals = 0;
    uint64_t serveTurn = 0;
    auto serve = [&] {
        for (int turn = 0; turn < 100'000; ++turn) {
            bool any = false;
            auto heat = [&] {
                for (; heatSeen < transport.requests.size(); ++heatSeen, any = true) {
                    const auto r = transport.requests[heatSeen];
                    for (size_t i = 0; i < r.starts.size(); ++i) {
                        if (jobs.size() < kJobs) jobs.push_back({now + kHeatJobMs, r.id, r.key(i), {}});
                        else { ++refusals; transport.error(r.id, r.key(i), "busy"); }
                    }
                }
            };
            auto flows = [&] {
                for (; flowSeen < flowTransport.requests.size(); ++flowSeen, any = true) {
                    const auto r = flowTransport.requests[flowSeen];
                    for (const auto &k : r.keys) {
                        if (jobs.size() < kJobs) jobs.push_back({now + kFlowJobMs, r.id, std::nullopt, k});
                        else { ++refusals; emit flowTransport.failed({r.id, k, "busy", "session chunk budget exhausted"}); }
                    }
                }
            };
            // Neither side always reaches the session first.
            if (++serveTurn % 2) { heat(); flows(); } else { flows(); heat(); }
            if (!any) return;
            drain();
        }
        FAIL() << "request storm did not settle within one step";
    };
    auto complete = [&] {
        std::vector<Job> done;
        for (auto it = jobs.begin(); it != jobs.end();)
            if (it->doneMs <= now) { done.push_back(*it); it = jobs.erase(it); } else ++it;
        for (const auto &job : done) {
            if (job.heat) transport.reply(job.id, body(*job.heat, 60));
            else emit flowTransport.received(job.id, flowBody(job.flow));
        }
        drain();
    };
    std::unordered_map<ChunkKey, int, ChunkKeyHash> wanted;
    std::vector<ChunkKey> visible;
    auto camera = [&](int center, int pan) {
        std::unordered_map<ChunkKey, int, ChunkKeyHash> next;
        visible.clear();
        const int lo = center - kView / 2, hi = center + kView / 2;
        for (int h = lo - kPad; h < hi + kPad; ++h) for (const auto &source : kChunkSources) {
            const ChunkKey k{"BTC-USD", std::string(source.id), kMinuteMs, epoch + h * kHourMs};
            if (h >= lo && h < hi) { next[k] = visiblePriority(std::abs(h - center)); visible.push_back(k); }
            else next[k] = prefetchPriority(h < lo ? lo - h : h - hi + 1);
        }
        std::vector<ChunkKey> released;
        for (const auto &[k, p] : wanted) if (!next.contains(k)) released.push_back(k);
        if (!released.empty()) fetcher->release(1, released);
        std::map<int, std::vector<ChunkKey>, std::greater<>> byPriority;
        for (const auto &[k, p] : next) byPriority[p].push_back(k);
        for (const auto &[p, keys] : byPriority) fetcher->want(1, keys, p);
        wanted = std::move(next);
        flow.want(1, {kFlowId, "flow.rows", kMinuteMs, kFlowT + lo * kHourMs, kFlowT + hi * kHourMs, pan});
    };
    // Settle 0.5 s, then three pans at 40 camera changes per second (one hour
    // each) with 0.5 s pauses: 60 h forward, 120 h back, 60 h further back, so
    // the final view is on ground no earlier view or prefetch touched.
    std::vector<std::pair<int64_t, std::pair<int, int>>> script{{now, {kStart, 0}}};
    int64_t t = now + 500;
    int center = kStart;
    for (const auto [dir, hours] : {std::pair{1, kPanHours}, {-1, 2 * kPanHours}, {-1, kPanHours}}) {
        for (int n = 0; n < hours; ++n) { center += dir; script.push_back({t, {center, dir}}); t += kCameraMs; }
        t += 500 - kCameraMs;
    }
    const int64_t stopped = script.back().first;
    size_t nextCamera = 0;
    auto complete_ = [&] {
        return std::all_of(visible.begin(), visible.end(), [&](const ChunkKey &k) { return bool(store.peek(k)); });
    };
    int64_t completeMs = -1;
    // A fixed horizon, so both fetchers' remaining work counts the same way.
    while (now < stopped + 10'000) {
        now += kStepMs;
        complete();
        while (nextCamera < script.size() && script[nextCamera].first <= now) {
            camera(script[nextCamera].second.first, script[nextCamera].second.second);
            ++nextCamera;
        }
        fetcher->pump(); flow.pump(); drain();
        serve();
        if (completeMs < 0 && now >= stopped && nextCamera == script.size() && complete_()) completeMs = now - stopped;
    }
    const auto requests = fetcher->stats().requestedChunks + flow.stats().requested;
    std::cout << "[replay] heatRequests=" << fetcher->stats().requestedChunks << " flowRequests=" << flow.stats().requested
              << " requests=" << requests << " refusals=" << refusals << " visibleCompleteMs=" << completeMs
              << " heatBodies=" << fetcher->stats().bodies << " flowBodies=" << flow.stats().bodies
              << " flowWanted=" << flow.stats().wanted << " heatRetries=" << fetcher->stats().retries
              << " flowRetries=" << flow.stats().retries << std::endl;
    ASSERT_GE(completeMs, 0) << "visible set never completed";
    EXPECT_LE(completeMs, 500) << "visible view completes within 0.5 s of the pan stopping";
    EXPECT_LE(refusals * 10, kBaseReplayRefusals);
    EXPECT_LE(requests * 2, kBaseReplayRequests);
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
