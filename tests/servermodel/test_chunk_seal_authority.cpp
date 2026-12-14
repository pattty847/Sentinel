// Seal authority end to end: a real RAWL2 journal, the roller writing HMC2
// minutes and its committed cutoff, ChunkService and RollupStore. The served
// cutoff is held back (startup before the roller publishes it, or a delayed
// checkpoint) while history already exists on disk. Owner rule: unknown is never
// empty and a seal needs evidence; no wall clock stands in for the cutoff. The
// recorded day lies in the past, so any wall-clock fallback would seal it.
#include "roller/Roller.hpp"
#include "capture/RawCapture.hpp"
#include "servermodel/ChunkService.hpp"
#include "servermodel/RollupStore.hpp"
#include "../marketdata/fixtures/coinbase_messages.hpp"
#include <QTemporaryDir>
#include <gtest/gtest.h>
#include <atomic>

namespace {
namespace cap = sentinel::capture;
namespace fs = std::filesystem;
using namespace recording;
using heatmap::BucketState;
using heatmap::ChunkKind;
using nlohmann::json;
using Kind = ChunkService::SealAuthority::Kind;
constexpr auto btc = "BTC-USD";
constexpr int64_t minute = 60'000, hour = 60 * minute, dayMs = 24 * hour;
constexpr int64_t day = 1'767'225'600'000LL; // 2026-01-01 UTC
constexpr int64_t start = day + 12 * hour, end = day + 13 * hour;
const heatmap::ChunkKey key{btc, "hmc2.deep", minute, start};

json meta() {
    return {{"tool_version", "test"}, {"product_metadata", {{"product_id", btc},
        {"quote_increment", "0.01"}, {"base_increment", "0.00000001"}}}};
}
cap::Record record(cap::Kind kind, int64_t ms, std::string body = "{}", uint64_t conn = 1) {
    return {kind, {ms * 1'000'000, (ms - day + 1) * 1'000'000}, conn, std::move(body)};
}
cap::Record event(char type, int64_t seq, int64_t ms) {
    auto frame = fixtures::coinbaseL2Snapshot(btc, {{99, 2}}, {{101, 3}});
    if (type == 'U') frame = fixtures::coinbaseL2Update(btc, {{"bid", 99, 5}});
    if (type == 'H') frame = {{"channel", "heartbeats"}, {"events", json::array()}};
    frame.erase("timestamp"); // replay uses receive time
    frame["sequence_num"] = seq;
    return record(cap::Kind::Frame, ms, frame.dump());
}

class ChunkSealAuthority : public testing::Test {
protected:
    QTemporaryDir temp;
    fs::path root, raw, out;
    sentinel::roller::RollOptions options;
    std::atomic<int64_t> committed{0}; // the roller's durable cutoff
    std::atomic<int64_t> served{0};    // what the server has been told (0 = not yet)
    ChunkService::WatermarkFn marks = [this](const std::string&, const std::string&) {
        return BookRecorder::Watermarks{served.load()};
    };

    void SetUp() override {
        ASSERT_TRUE(temp.isValid());
        root = temp.path().toStdString();
        raw = root / "raw";
        out = root / "hmc2";
        // Book from 12:58; heartbeats close 12:59 and 13:00.
        cap::WriterConfig config;
        config.root = QString::fromStdString(raw.string());
        config.symbol = btc;
        cap::Writer writer(config, meta());
        for (const auto& r : {record(cap::Kind::CaptureStarted, start, "{}", 0),
                              record(cap::Kind::TransportUp, start + 1),
                              event('S', 0, end - 2 * minute), event('U', 1, end - 2 * minute + 30'000),
                              event('H', 2, end - minute + 2000), event('H', 3, end + 2000),
                              record(cap::Kind::CaptureStopped, end + 3000)})
            writer.append(r);
        writer.close();
        options = {raw, out, btc, day, day + dayMs};
        options.productWriterLease = true;
        options.writeAnchors = options.useAnchors = false;
        options.rollupRoot = root / "rollups";
        options.onCommitted = [this](int64_t through) { committed = through; };
    }
    // The roller stops after the durable prefix that commits 12:58 only.
    void rollPrefix() {
        auto prefix = options;
        prefix.nextRecord = [n = 0](sentinel::roller::JournalReader& reader,
                                    sentinel::roller::JournalRecord& record) mutable {
            return ++n <= 5 && reader.next(record);
        };
        sentinel::roller::roll(prefix);
        ASSERT_EQ(committed.load(), end - minute);
        ASSERT_EQ(Hmc2Store::readRange(out, btc, "deep", minute, start, end).size(), 1u);
    }
    void rollRest() {
        sentinel::roller::roll(options);
        ASSERT_EQ(committed.load(), end);
        ASSERT_EQ(Hmc2Store::readRange(out, btc, "deep", minute, start, end).size(), 2u);
    }
    static heatmap::ChunkFrame decode(const std::shared_ptr<const std::vector<uint8_t>>& wire) {
        return heatmap::decodeChunk(*wire);
    }
    // A minute chunk that claims nothing: open, no cutoff, no scanned range.
    static void expectUnclaimed(const heatmap::ChunkFrame& frame) {
        ASSERT_EQ(frame.kind, ChunkKind::Chunk) << frame.message;
        EXPECT_FALSE(frame.state.sealed);
        EXPECT_EQ(frame.state.committedThroughMs, 0);
        EXPECT_TRUE(frame.columns.scannedRanges.empty());
        EXPECT_TRUE(frame.columns.columns.empty());
        for (int64_t t = start; t < end; t += minute)
            EXPECT_EQ(heatmap::bucketState(frame.columns, t), BucketState::NotLoaded) << t;
    }
};

// (a) Zero watermark over existing old minutes: nothing sealed, nothing
// scanned; the real cutoff then seals the hour with its true columns.
TEST_F(ChunkSealAuthority, ZeroWatermarkSealsNothingUntilTheRealCutoff) {
    rollPrefix();
    ChunkService service(out, marks);
    EXPECT_EQ(service.sealAuthority(btc, "deep").kind, Kind::Unknown);
    expectUnclaimed(decode(service.serve(key, 0)));
    EXPECT_EQ(service.cache().size(), 0u);
    const auto sources = service.availability(btc);
    ASSERT_EQ(sources.size(), 2u) << "existing minutes stay advertised";
    for (const auto& source : sources) {
        ASSERT_EQ(source.levels.size(), 1u);
        EXPECT_EQ(source.levels[0].committedThroughMs, 0) << source.id;
        EXPECT_EQ(source.levels[0].latestMs, end - 2 * minute) << source.id;
    }
    rollRest();
    served = committed.load();
    const auto sealed = decode(service.serve(key, 0));
    ASSERT_EQ(sealed.kind, ChunkKind::Chunk);
    EXPECT_TRUE(sealed.state.sealed);
    ASSERT_EQ(sealed.columns.scannedRanges.size(), 1u);
    EXPECT_EQ(sealed.columns.scannedRanges[0].startMs, start);
    EXPECT_EQ(sealed.columns.scannedRanges[0].endMs, end);
    EXPECT_EQ(sealed.columns.columns.size(), 2u);
    EXPECT_EQ(heatmap::bucketState(sealed.columns, end - 3 * minute), BucketState::Gap);
    EXPECT_EQ(heatmap::bucketState(sealed.columns, end - 2 * minute), BucketState::Present);
    EXPECT_EQ(heatmap::bucketState(sealed.columns, end - minute), BucketState::Present);
    EXPECT_EQ(service.cache().size(), 1u);
}

// (b) Delayed checkpoint publication, then recorder catch-up: 12:59 goes
// NotLoaded -> Present and is never Gap; no old hash is answered NotModified.
TEST_F(ChunkSealAuthority, DelayedCheckpointThenCatchUpNeverReportsAGap) {
    rollPrefix();
    ChunkService service(out, marks);
    const int64_t lastMinute = end - minute;
    const auto unknown = decode(service.serve(key, 0));
    expectUnclaimed(unknown);
    EXPECT_EQ(service.availabilityFingerprint(btc), (std::vector<int64_t>{0, 0, 0}));
    // The roller's checkpoint (cutoff 12:59) reaches the server.
    served = committed.load();
    EXPECT_EQ(service.availabilityFingerprint(btc), (std::vector<int64_t>{lastMinute, lastMinute, 0}));
    const auto checkpoint = decode(service.serve(key, unknown.contentHash));
    ASSERT_EQ(checkpoint.kind, ChunkKind::Chunk) << "the empty open body changed";
    EXPECT_FALSE(checkpoint.state.sealed);
    EXPECT_EQ(checkpoint.state.committedThroughMs, lastMinute);
    EXPECT_EQ(checkpoint.state.revision, 1u + 59u);
    ASSERT_EQ(checkpoint.columns.scannedRanges.size(), 1u);
    EXPECT_EQ(checkpoint.columns.scannedRanges[0].endMs, lastMinute);
    EXPECT_EQ(heatmap::bucketState(checkpoint.columns, end - 2 * minute), BucketState::Present);
    EXPECT_EQ(heatmap::bucketState(checkpoint.columns, lastMinute), BucketState::NotLoaded);
    EXPECT_EQ(service.cache().size(), 0u);
    // The recorder catches up through 13:00.
    rollRest();
    served = committed.load();
    const auto sealed = decode(service.serve(key, checkpoint.contentHash));
    ASSERT_EQ(sealed.kind, ChunkKind::Chunk);
    EXPECT_TRUE(sealed.state.sealed);
    EXPECT_EQ(heatmap::bucketState(sealed.columns, lastMinute), BucketState::Present);
    for (const auto old : {unknown.contentHash, checkpoint.contentHash}) {
        const auto reply = decode(service.serve(key, old));
        EXPECT_EQ(reply.kind, ChunkKind::Chunk);
        EXPECT_EQ(reply.contentHash, sealed.contentHash);
    }
    EXPECT_EQ(decode(service.serve(key, sealed.contentHash)).kind, ChunkKind::NotModified);
}

// The sealed cache never answers for a series whose current authority does not
// cover the chunk, even when it holds a body sealed earlier.
TEST_F(ChunkSealAuthority, CachedSealedBodyNeedsCurrentAuthority) {
    rollPrefix();
    rollRest();
    served = committed.load();
    ChunkService service(out, marks);
    const auto sealed = service.serve(key, 0);
    const auto hash = decode(sealed).contentHash;
    ASSERT_TRUE(decode(sealed).state.sealed);
    ASSERT_EQ(service.cache().size(), 1u);
    served = 0;
    const auto again = service.serve(key, hash);
    EXPECT_NE(again, sealed);
    expectUnclaimed(decode(again));
}

// (c) Rollups: a later wall-clock day without a cutoff closes no day; the
// recorder's next-day cutoff does.
TEST_F(ChunkSealAuthority, RollupsBuildNoClosedDayWithoutAuthority) {
    rollPrefix();
    rollRest();
    auto service = std::make_shared<ChunkService>(out, marks);
    RollupStore::Options rollupOptions;
    rollupOptions.hmc2Root = out;
    rollupOptions.root = options.rollupRoot;
    rollupOptions.symbols = {btc};
    rollupOptions.minuteThrough = [svc = service.get()](const std::string& symbol, const std::string& layer) {
        return svc->sealAuthority(symbol, layer).committedThroughMs();
    };
    auto rollups = std::make_shared<RollupStore>(rollupOptions);
    service->attachRollups(rollups);
    const heatmap::ChunkKey hourly{btc, "hmc2.deep", hour, day};
    EXPECT_EQ(rollups->runPass().built, 0u);
    EXPECT_TRUE(rollups->levels(btc, "deep").empty());
    for (const auto& source : service->availability(btc)) EXPECT_EQ(source.levels.size(), 1u) << source.id;
    const auto refused = decode(service->serve(hourly, 0));
    EXPECT_EQ(refused.kind, ChunkKind::Error);
    EXPECT_EQ(refused.error, heatmap::ChunkError::Unavailable);
    served = day + dayMs; // the recorder passed midnight
    EXPECT_EQ(rollups->runPass().built, 2u) << "one day per layer";
    const auto built = decode(service->serve(hourly, 0));
    ASSERT_EQ(built.kind, ChunkKind::Chunk) << built.message;
    EXPECT_TRUE(built.state.sealed);
}

// (e) A brand-new series with no minutes: unadvertised, open, never sealed.
TEST_F(ChunkSealAuthority, BrandNewSeriesStaysUnadvertisedAndOpen) {
    ChunkService service(out, marks);
    EXPECT_TRUE(service.availability(btc).empty());
    expectUnclaimed(decode(service.serve(key, 0)));
    EXPECT_EQ(service.cache().size(), 0u);
}
} // namespace
