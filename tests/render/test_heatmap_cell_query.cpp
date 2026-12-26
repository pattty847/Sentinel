#include "HeatmapNodeFixtures.hpp"
#include "render/heatmap/HeatmapCellQuery.hpp"
#include "heatmap/DrawPieces.hpp"
#include "heatmap/BinCell.hpp"
#include <gtest/gtest.h>
#include "../servermodel/FakeChunkTransport.hpp"
#include "protocol/SentinelStreamClient.hpp"
#include <QCoreApplication>
#include <QEvent>
#include "SyntheticHmc2Fixture.hpp"
#include "heatmap/RecordingLoader.hpp"
#include "servermodel/RecordingPage.hpp"
#include <QtEndian>
#include <cstring>
#include <map>
#include <tuple>

namespace {
using namespace heatmap;
constexpr auto start = (nodefx::kEpoch / kHourMs) * kHourMs;
constexpr auto end = start + 2 * kHourMs;
struct Fixture {
    ChunkStore store;
    std::map<std::string, std::vector<std::shared_ptr<const StoredChunk>>> chunks;
    Fixture() {
        nodefx::Shape shape{99800, 100200, 99900, 100100, 100000, true};
        for (const auto& source : {nodefx::kCoarse, nodefx::kFine}) {
            for (auto h = start; h < end; h += kHourMs) {
                auto raw = nodefx::minuteColumns(source, h, h + kHourMs, 1, shape);
                const auto coarseGrid = nodefx::minuteColumns(nodefx::kCoarse, h, h + kHourMs, 1, shape);
                for (auto& column : raw.columns) if (column.bucketStartMs >= start + 40 * kMinuteMs) {
                    for (auto& n : column.native) ++n.grid.configHash;
                    if (source == nodefx::kFine && column.bucketStartMs < start + kHourMs) {
                        const auto it = std::find_if(coarseGrid.columns.begin(), coarseGrid.columns.end(), [&](const auto& c) {
                            return c.bucketStartMs == column.bucketStartMs;
                        });
                        if (it != coarseGrid.columns.end()) column.native = it->native; // physical $1 -> $5 grid
                    }
                }
                if (h == start) {
                    raw.scannedRanges = {{h, h + 50 * kMinuteMs}, {h + 55 * kMinuteMs, h + kHourMs}};
                    std::erase_if(raw.columns, [&](const auto& c) {
                        return c.bucketStartMs >= h + 50 * kMinuteMs && c.bucketStartMs < h + 55 * kMinuteMs;
                    });
                }
                const ChunkKey key{"BTC-USD", source, kMinuteMs, h};
                chunks[source].push_back(store.put(key, std::make_shared<const SparseColumns>(raw), {true, h + kHourMs, 1}, h));
            }
        }
    }
    SparseColumns composed(const std::string& source, int64_t tf, const ComposeOptions& clip = {}) {
        std::vector<const SparseColumns*> inputs;
        for (const auto& c : chunks[source]) inputs.push_back(c->columns.get());
        return compose(inputs, tf, clip);
    }
    SpanSet spans(int64_t tf) {
        SpanSet set; set.tfMs = tf; set.symbol = "BTC-USD"; set.version = 1;
        set.availableStartMs = start; set.availableEndMs = end;
        const auto range = tiles::tilesCovering(start, end, tf);
        for (auto t = range.first; t < range.end; ++t) {
            SpanSnapshot span{{"BTC-USD", tf, t}, {}, {}, true};
            for (const auto& source : {nodefx::kCoarse, nodefx::kFine}) {
                auto b = std::make_shared<SpanSourceBuild>();
                b->key = {span.id, source, start, end, 100, 0, {}};
                b->completeEndMs = end;
                for (const auto& c : chunks[source]) b->key.generations.push_back({"BTC-USD", source, kMinuteMs,
                    c->key.startMs, c->generation, true});
                span.sources.push_back({source, b}); // upload images have been released
            }
            set.spans.push_back(std::move(span));
        }
        return set;
    }
};

TEST(HeatmapCellQuery, PriceClippedComposePreservesWordsValuesAndCoverageAtEveryTickAndTimeframe) {
    Fixture f;
    for (const auto tf : {kMinuteMs, 5 * kMinuteMs, kHourMs}) {
        for (const auto& source : {nodefx::kCoarse, nodefx::kFine}) {
            const auto full = f.composed(source, tf);
            ComposeOptions options; options.price = ComposeOptions::PriceClip{99980, 100040};
            const auto clipped = f.composed(source, tf, options);
            EXPECT_EQ(full.scannedRanges, clipped.scannedRanges);
            EXPECT_LT(sparseBytes(clipped), sparseBytes(full)); // fails if clipping is ignored
            for (const auto& c : clipped.columns) for (const auto& n : c.native)
                for (const auto& e : n.entries) {
                    const double p = (n.baseRow + e.row()) * n.grid.rowTickUnits / n.grid.priceScale;
                    EXPECT_GE(p, 99980); EXPECT_LT(p, 100040);
                }
            for (const auto tick : {1., 5., 10.}) {
                ASSERT_EQ(full.columns.size(), clipped.columns.size());
                for (size_t i = 0; i < full.columns.size(); ++i) {
                    const auto a = binColumn(full.columns[i], 99980, 100040, tick);
                    const auto b = binColumn(clipped.columns[i], 99980, 100040, tick);
                    ASSERT_EQ(a.size(), b.size());
                    for (size_t j = 0; j < a.size(); ++j) {
                        EXPECT_EQ(a[j].code, b[j].code); EXPECT_EQ(a[j].valid, b[j].valid);
                        EXPECT_DOUBLE_EQ(a[j].bid, b[j].bid); EXPECT_DOUBLE_EQ(a[j].ask, b[j].ask);
                    }
                }
            }
        }
    }
}

TEST(HeatmapCellQuery, LabelsEqualTheFillOracleAndExactValuesAfterUploadImagesAreReleased) {
    Fixture f;
    for (const auto tf : {kMinuteMs, 5 * kMinuteMs, kHourMs}) {
        auto spans = f.spans(tf);
        for (const int64_t tick : {100, 500, 1000}) {
            LabelWindowBuilder builder;
            LabelRequest q{1, 1, 0, tf, tick, 100, start / tf, 99980 * 100 / tick,
                           uint32_t((end-start) / tf), uint32_t(60 * 100 / tick), "BTC"};
            const auto labels = builder.build(q, spans, nullptr, f.store);
            auto expected = tiles::buildCells(f.composed(nodefx::kCoarse, tf), labels->grid, {start, end});
            tiles::fillVeiled(expected, tiles::buildCells(f.composed(nodefx::kFine, tf), labels->grid, {start, end}));
            ASSERT_EQ(labels->cells.size(), expected.size());
            std::vector<double> exact(expected.size());
            const auto coarse = f.composed(nodefx::kCoarse, tf), fine = f.composed(nodefx::kFine, tf);
            for (uint32_t x = 0; x < q.columns; ++x) {
                const auto time = (q.firstBucket + x) * tf;
                auto values = [&](const SparseColumns& source) {
                    const auto it = std::find_if(source.columns.begin(), source.columns.end(), [&](const auto& c) { return c.bucketStartMs == time; });
                    return it == source.columns.end() ? std::vector<BinCell>(q.rows) : binColumn(*it, 99980, 100040, tick/100.0);
                };
                const auto a = values(coarse), b = values(fine);
                for (uint32_t y = 0; y < q.rows; ++y) {
                    const auto& winner = a[y].valid ? a[y] : b[y];
                    exact[size_t(y)*q.columns+x] = winner.dominantAsk ? winner.ask : winner.bid;
                }
            }
            size_t nonzero = 0;
            for (size_t i = 0; i < expected.size(); ++i) {
                const auto& c = labels->cells[i];
                EXPECT_EQ(c.word, expected[i]) << "tf=" << tf << " tick=" << tick << " cell=" << i;
                if (tiles::cellState(c.word) == tiles::kCellValid) {
                    EXPECT_DOUBLE_EQ(c.value, exact[i]);
                    EXPECT_EQ(recording::encodeSize(c.value), c.word & 0x7fff);
                    if (c.value > 0) { ++nonzero; EXPECT_EQ(c.usd[0][0], '$'); EXPECT_EQ(std::string(c.asset[0]).find(' '), std::string::npos); } // number only
                } else EXPECT_EQ(c.usd[0][0], 0);
            }
            EXPECT_GT(nonzero, 0u);
            auto warm = builder.build(q, spans, nullptr, f.store);
            EXPECT_EQ(warm->composedWindows, 0u); EXPECT_GT(warm->cacheHits, 0u);
        }
    }
}

TEST(HeatmapCellQuery, LabelWindowsFindChunksAtEveryStoredLevel) {
    for (const auto level : {kMinuteMs, kHourMs, kDayMs}) {
        const auto chunkStart = chunkStartOf(level, nodefx::kEpoch);
        const auto bucket = chunkStart + 2 * level;
        const auto span = chunkSpanMs(nodefx::kCoarse, level);
        ASSERT_GT(span, 2 * level);

        auto columns = nodefx::minuteColumns(nodefx::kCoarse, bucket, bucket + kMinuteMs);
        columns.tfMs = level;
        columns.startMs = chunkStart;
        columns.endMs = chunkStart + span;
        columns.scannedRanges = {{bucket, bucket + level}};
        ChunkStore store;
        const ChunkKey key{"BTC-USD", nodefx::kCoarse, level, chunkStart};
        const auto chunk = store.put(key, std::make_shared<const SparseColumns>(std::move(columns)),
                                     {true, chunkStart + span, 1}, 1);

        SpanSet spans;
        spans.symbol = "BTC-USD"; spans.tfMs = level; spans.version = 1;
        spans.availableStartMs = bucket; spans.availableEndMs = bucket + level;
        SpanSnapshot picture{{"BTC-USD", level, tiles::tileOfBucket(bucket / level)}, {}, {}, true};
        auto source = std::make_shared<SpanSourceBuild>();
        source->key = {picture.id, nodefx::kCoarse, bucket, bucket + level, 100, 0,
                       {{key.symbol, key.source, level, chunkStart, chunk->generation, true}}};
        source->completeEndMs = bucket + level;
        picture.sources.push_back({nodefx::kCoarse, source});
        spans.spans.push_back(std::move(picture));

        LabelWindowBuilder builder;
        LabelRequest request{1, spans.version, 0, level, 500, 100, bucket / level,
                             99980 * 100 / 500, 1, 12, "BTC"};
        const auto labels = builder.build(request, spans, nullptr, store);
        EXPECT_TRUE(labels->missing.empty()) << level;
        EXPECT_EQ(labels->composedWindows, 1u) << level;
        EXPECT_EQ(labels->columnStates.front(), BucketState::Present) << level;
        EXPECT_TRUE(std::any_of(labels->cells.begin(), labels->cells.end(), [](const auto& cell) {
            return tiles::cellState(cell.word) == tiles::kCellValid && cell.value > 0;
        })) << level;
    }
}

TEST(HeatmapCellQuery, LabelCodesUseTheDisplayScale) {
    Fixture f;
    auto spans = f.spans(kMinuteMs);
    LabelWindowBuilder builder;
    LabelRequest request{1, spans.version, 0, kMinuteMs, 500, 100, start / kMinuteMs,
                         99980 * 100 / 500, 10, 12, "BTC"};
    request.outputScale = {1e-3, 500};
    const auto labels = builder.build(request, spans, nullptr, f.store);
    size_t checked = 0;
    for (const auto &cell : labels->cells) {
        if (tiles::cellState(cell.word) != tiles::kCellValid || cell.value <= 0) continue;
        EXPECT_EQ(cell.word & 0x7fffu, recording::encodeSize(cell.value, request.outputScale));
        ++checked;
    }
    EXPECT_GT(checked, 0u);
}

TEST(HeatmapCellQuery, CoarseValidCellsStopFineCompositionAndGenerationMismatchCannotLabelANewerPicture) {
    Fixture f;
    auto spans = f.spans(5 * kMinuteMs);
    LabelWindowBuilder builder;
    LabelRequest q{1, 1, 0, 5 * kMinuteMs, 1000, 100, (start + kHourMs) / (5*kMinuteMs), 9998, 12, 6, "BTC"};
    auto labels = builder.build(q, spans, nullptr, f.store);
    EXPECT_EQ(labels->composedWindows, 1u); // no veiled rows in the complete second hour
    builder.clear();
    const auto& chunk = f.chunks[nodefx::kCoarse].back();
    auto revised = std::make_shared<SparseColumns>(*chunk->columns);
    revised->columns.front().native.front().entries.front().code += 1;
    f.store.put(chunk->key, revised, {true, end, 2}, 987654);
    labels = builder.build(q, spans, nullptr, f.store);
    EXPECT_FALSE(labels->missing.empty());
    for (const auto& c : labels->cells) EXPECT_EQ(c.usd[0][0], 0);
}

TEST(HeatmapDrawPieces, CompleteHistoryAndLiveHaveExclusiveOwnershipAndKeepTheELHole) {
    constexpr int64_t tf = kMinuteMs, tile = start / (tiles::kTileColumns * tf);
    const auto ts = tiles::tileStartMs(tile, tf), te = tiles::tileEndMs(tile, tf);
    const std::vector<DrawSpan> spans{{11, tile, tf, ts + 20*tf}, {12, tile+1, tf, te + 40*tf}};
    const std::vector<DrawLive> live{{13, tf, ts + 25*tf, te + 10*tf}};
    const auto pieces = drawPieces(spans, live, tf);
    const std::vector<DrawPiece> expected{{13, ts+25*tf, te, true}, {11, ts, ts+20*tf, false}, {12, te, te+40*tf, false}};
    EXPECT_EQ(pieces, expected); // E < L gap and a later history span stopping live
    const std::vector<DrawSpan> complete{{11, tile, tf, te}, {12, tile+1, tf, te+64*tf}};
    const auto covered = drawPieces(complete, live, tf);
    ASSERT_EQ(covered.size(), 2u);
    EXPECT_FALSE(covered.front().live);
}

void drainQueries() {
    for (int i = 0; i < 32; ++i) QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
}
void queryApp() {
    if (QCoreApplication::instance()) return;
    static int argc = 1;
    static char name[] = "cell-query-tests";
    static char* argv[] = {name, nullptr};
    static QCoreApplication app(argc, argv);
}
TEST(HeatmapCellQuery, LatestWinsBoundedJobsPublishImmutableLabelsAndChargeTheLedger) {
    queryApp(); Fixture f;
    FakeChunkTransport transport;
    ChunkFetcher fetcher(f.store, transport);
    std::deque<std::function<void()>> jobs;
    SpanSourceCache::Options options;
    options.maxJobs = 1;
    options.executor = [&](auto job, int rank) { EXPECT_EQ(rank, SpanRank(SpanTier::Label, 0).fetchPriority()); jobs.push_back(std::move(job)); };
    SpanSourceCache cache(options);
    HeatmapCellQuery query(f.store, fetcher, cache, 91);
    const auto spans = std::make_shared<const SpanSet>(f.spans(kMinuteMs));
    LabelRequest q{1, 1, 0, kMinuteMs, 100, 100, start / kMinuteMs, 99980, 10, 60, "BTC"};
    int labelSignals = 0;
    QObject::connect(&query, &HeatmapCellQuery::labelsChanged, &query, [&] { ++labelSignals; }, Qt::QueuedConnection);
    query.requestLabels(q, spans);
    ASSERT_EQ(jobs.size(), 1u);
    EXPECT_GT(cache.committedCpuBytes(), 64ull << 20);
    EXPECT_GT(f.store.stats().wantedBytes, 0u);
    ++q.serial; query.requestLabels(q, spans);
    ++q.serial; query.requestLabels(q, spans);
    EXPECT_EQ(jobs.size(), 1u);
    auto run = [&] { auto job = std::move(jobs.front()); jobs.pop_front(); job(); drainQueries(); };
    run();
    EXPECT_EQ(query.latestLabels(), nullptr); EXPECT_EQ(labelSignals, 0);
    ASSERT_EQ(jobs.size(), 1u);
    run();
    const auto published = query.latestLabels();
    ASSERT_NE(published, nullptr); EXPECT_EQ(published->key.serial, 3u); EXPECT_EQ(labelSignals, 1);
    EXPECT_EQ(f.store.stats().wantedBytes, 0u);
    EXPECT_GE(cache.committedCpuBytes(), published->cells.size() * sizeof(LabelCell));
    auto old = q; old.serial = 2; query.requestLabels(old, spans);
    EXPECT_TRUE(jobs.empty()); // late delivery of an older serial cannot win
    const auto retainedCharge = cache.committedCpuBytes();
    auto invalid = q; invalid.serial = ++q.serial; invalid.firstBin = -1;
    query.requestLabels(invalid, spans);
    ASSERT_EQ(jobs.size(), 1u); run();
    EXPECT_EQ(query.latestLabels(), published);
    EXPECT_EQ(cache.committedCpuBytes(), retainedCharge); // cache AND published labels survive the error
    ++q.serial; query.requestLabels(q, spans);
    ASSERT_EQ(jobs.size(), 1u);
    query.cancel(); run();
    EXPECT_EQ(query.latestLabels(), nullptr);
    EXPECT_EQ(published->key.serial, 3u); // no mutation of published results
    EXPECT_EQ(cache.committedCpuBytes(), 0u);
}
TEST(HeatmapCellQuery, CpuRefusalDoesNotWantChunksOrSubmitJobs) {
    queryApp(); Fixture f;
    FakeChunkTransport transport; ChunkFetcher fetcher(f.store, transport);
    int submitted = 0;
    SpanSourceCache::Options options; options.cpuCeiling = 1;
    options.executor = [&](auto, int) { ++submitted; };
    SpanSourceCache cache(options);
    HeatmapCellQuery query(f.store, fetcher, cache, 92);
    const auto spans = std::make_shared<const SpanSet>(f.spans(kMinuteMs));
    query.requestLabels({1, 1, 0, kMinuteMs, 100, 100, start/kMinuteMs, 99980, 10, 60, "BTC"}, spans);
    drainQueries();
    EXPECT_EQ(submitted, 0); EXPECT_TRUE(transport.requests.empty());
    EXPECT_EQ(f.store.stats().wantedBytes, 0u); EXPECT_EQ(cache.committedCpuBytes(), 0u);
}
TEST(HeatmapCellQuery, EvictedSealedChunksAreRewantedAtTheLabelRankAndReloadTheSameGeneration) {
    queryApp(); Fixture f;
    FakeChunkTransport transport; ChunkFetcher fetcher(f.store, transport);
    std::deque<std::function<void()>> jobs;
    SpanSourceCache::Options options; options.executor = [&](auto job, int) { jobs.push_back(std::move(job)); };
    SpanSourceCache cache(options);
    HeatmapCellQuery query(f.store, fetcher, cache, 93);
    const auto spans = std::make_shared<const SpanSet>(f.spans(kMinuteMs));
    f.store.setMaxBytes(1); // bodies gone, generation identity and test copies retained
    transport.goOnline(); transport.push(nodefx::availability(start, end)); drainQueries();
    query.requestLabels({1, 1, 0, kMinuteMs, 100, 100, start/kMinuteMs, 99980, 10, 60, "BTC"}, spans);
    ASSERT_EQ(jobs.size(), 1u);
    { auto job = std::move(jobs.front()); jobs.pop_front(); job(); drainQueries(); }
    ASSERT_EQ(query.latestLabels(), nullptr);
    EXPECT_GT(cache.committedCpuBytes(), 0u);
    emit fetcher.chunkFailed({"OTHER-USD", nodefx::kCoarse, kMinuteMs, start}, "missing", "unrelated chart");
    drainQueries();
    EXPECT_GT(cache.committedCpuBytes(), 0u); // another chart's failure cannot cancel our reload
    std::optional<heatmap::WallsSnapshot> wallResult;
    WallScanRequest wall{{}, kMinuteMs, 100, 100, double(start), double(start + 10*kMinuteMs), 99980, 100040};
    query.scanWalls(wall, spans, {}, &query, [&](auto result) { wallResult = std::move(result); });
    ASSERT_EQ(jobs.size(), 1u);
    { auto job = std::move(jobs.front()); jobs.pop_front(); job(); drainQueries(); }
    ASSERT_TRUE(wallResult); EXPECT_EQ(wallResult->status, 200);
    ASSERT_EQ(jobs.size(), 1u); // the waiting label must resume after a wall scan
    for (int step = 0; step < 10 && !query.latestLabels(); ++step) {
        while (!jobs.empty()) { auto job = std::move(jobs.front()); jobs.pop_front(); job(); drainQueries(); }
        fetcher.pump();
        auto requests = std::move(transport.requests); transport.requests.clear();
        for (const auto& request : requests) for (size_t i = 0; i < request.starts.size(); ++i) {
            const auto key = request.key(i);
            const auto& copies = f.chunks[key.source];
            const auto it = std::find_if(copies.begin(), copies.end(), [&](const auto& c) { return c->key == key; });
            ASSERT_NE(it, copies.end());
            auto frame = std::make_shared<ChunkFrame>(); frame->key = key;
            frame->state = {true, key.startMs + kHourMs, 1}; frame->contentHash = (*it)->contentHash;
            frame->columns = *(*it)->columns;
            transport.reply(request.id, frame);
        }
        drainQueries();
    }
    ASSERT_NE(query.latestLabels(), nullptr);
    EXPECT_TRUE(query.latestLabels()->missing.empty());
    EXPECT_GT(query.latestLabels()->cells.front().value, 0);
}
TEST(HeatmapCellQuery, HeldLabelGenerationSurvivesARevisionBeforeTheWorkerRuns) {
    queryApp(); Fixture f;
    FakeChunkTransport transport; ChunkFetcher fetcher(f.store, transport);
    std::deque<std::function<void()>> jobs;
    SpanSourceCache::Options options; options.executor = [&](auto job, int) { jobs.push_back(std::move(job)); };
    SpanSourceCache cache(options); HeatmapCellQuery query(f.store, fetcher, cache, 96);
    const auto picture = std::make_shared<const SpanSet>(f.spans(kMinuteMs));
    query.requestLabels({1, 1, 0, kMinuteMs, 100, 100, start/kMinuteMs, 99980, 10, 60, "BTC"}, picture);
    ASSERT_EQ(jobs.size(), 1u);
    const auto old = f.chunks[nodefx::kCoarse].front();
    const auto newer = f.store.put(old->key, old->columns, {true, start+kHourMs, 2}, old->contentHash+1);
    ASSERT_NE(newer->generation, old->generation);
    { auto job = std::move(jobs.front()); jobs.pop_front(); job(); drainQueries(); }
    const auto labels = query.latestLabels();
    ASSERT_NE(labels, nullptr);
    EXPECT_TRUE(labels->missing.empty());
    EXPECT_EQ(labels->key.serial, 1u);
    EXPECT_TRUE(jobs.empty());
}
TEST(HeatmapCellQuery, SupersededReloadReleasesWantsAndHintsWithoutAnotherRequest) {
    queryApp(); Fixture f;
    FakeChunkTransport transport; ChunkFetcher fetcher(f.store, transport);
    std::deque<std::function<void()>> jobs;
    SpanSourceCache::Options options; options.executor = [&](auto job, int) { jobs.push_back(std::move(job)); };
    SpanSourceCache cache(options); HeatmapCellQuery query(f.store, fetcher, cache, 94);
    const auto spans = std::make_shared<const SpanSet>(f.spans(kMinuteMs));
    f.store.setMaxBytes(1);
    query.requestLabels({1, 1, 0, kMinuteMs, 100, 100, start/kMinuteMs, 99980, 10, 60, "BTC"}, spans);
    ASSERT_EQ(jobs.size(), 1u);
    { auto job = std::move(jobs.front()); jobs.pop_front(); job(); drainQueries(); }
    ASSERT_GT(cache.committedCpuBytes(), 0u); // waiting, with hint bytes admitted
    const auto old = f.chunks[nodefx::kCoarse].front();
    const auto newer = f.store.put(old->key, old->columns, {true, start+kHourMs, 2}, old->contentHash+1);
    ASSERT_NE(newer->generation, old->generation);
    EXPECT_GT(f.store.stats().wantedBytes, 0u);
    emit fetcher.chunkStored(old->key, newer->generation);
    drainQueries();
    EXPECT_EQ(cache.committedCpuBytes(), 0u);
    EXPECT_EQ(f.store.stats().wantedBytes, 0u);
    EXPECT_FALSE(f.store.contains(old->key)); // release let the one-byte LRU evict it
    EXPECT_EQ(query.latestLabels(), nullptr);
    EXPECT_TRUE(jobs.empty());
}
TEST(HeatmapWalls, HeldChunksSurviveLruEvictionBeforeTheWorkerScans) {
    queryApp(); Fixture f;
    FakeChunkTransport transport; ChunkFetcher fetcher(f.store, transport);
    std::deque<std::function<void()>> jobs;
    SpanSourceCache::Options options; options.executor = [&](auto job, int) { jobs.push_back(std::move(job)); };
    SpanSourceCache cache(options); HeatmapCellQuery query(f.store, fetcher, cache, 95);
    const auto picture = std::make_shared<const SpanSet>(f.spans(kMinuteMs));
    WallScanRequest q{{}, kMinuteMs, 1000, 100, double(start+kHourMs), double(end), 99990, 100010};
    std::optional<heatmap::WallsSnapshot> answer;
    query.scanWalls(q, picture, {}, &query, [&](auto result) { answer = std::move(result); });
    ASSERT_EQ(jobs.size(), 1u);
    EXPECT_EQ(f.store.stats().wantedBytes, 0u); // walls never pin via fetch wants
    f.store.setMaxBytes(1); // another builder may cause this eviction while the job is queued
    ASSERT_EQ(f.store.stats().entries, 0u);
    { auto job = std::move(jobs.front()); jobs.pop_front(); job(); drainQueries(); }
    ASSERT_TRUE(answer);
    EXPECT_EQ(answer->status, 200);
    EXPECT_EQ(answer->recordedColumns, 60);
    EXPECT_EQ(answer->missingColumns, 0);
    EXPECT_FALSE(answer->unknownRows);
    EXPECT_FALSE(answer->walls.empty());
    EXPECT_TRUE(transport.requests.empty());
}
TEST(HeatmapCellQuery, LabelsUseTheSharedLiveClipAtEveryTimeframeAndTick) {
    Fixture f;
    for (const auto tf : {kMinuteMs, 5*kMinuteMs, kHourMs}) for (const int64_t tick : {100, 500, 1000}) {
        auto spans = f.spans(tf);
        const auto boundary = start + tf;
        for (auto& span : spans.spans) for (auto& source : span.sources) {
            auto b = std::make_shared<SpanSourceBuild>(*source.build); b->completeEndMs = boundary; source.build = b;
        }
        LiveSnapshot live; live.tfMs = tf; live.symbol = "BTC-USD"; live.version = 7;
        for (const auto& source : {nodefx::kCoarse, nodefx::kFine}) {
            auto columns = std::make_shared<SparseColumns>(f.composed(source, tf));
            for (auto& c : columns->columns) for (auto& n : c.native) for (auto& numerator : n.numerators) numerator *= 7;
            LiveSourceSnapshot s; s.source = source; s.startMs = start; s.openEndMs = end; s.columns = columns;
            live.sources.push_back(std::move(s));
        }
        LabelRequest q{1, 1, 7, tf, tick, 100, start/tf, 99980*100/tick, uint32_t((end-start)/tf), uint32_t(60*100/tick), "BTC"};
        LabelWindowBuilder builder; auto labels = builder.build(q, spans, &live, f.store);
        auto history = tiles::buildCells(f.composed(nodefx::kCoarse, tf), labels->grid, {start, end});
        tiles::fillVeiled(history, tiles::buildCells(f.composed(nodefx::kFine, tf), labels->grid, {start, end}));
        auto forming = tiles::buildCells(*live.sources[0].columns, labels->grid, {start, end});
        tiles::fillVeiled(forming, tiles::buildCells(*live.sources[1].columns, labels->grid, {start, end}));
        for (uint32_t y = 0; y < q.rows; ++y) for (uint32_t x = 0; x < q.columns; ++x) {
            const auto i = size_t(y)*q.columns+x;
            EXPECT_EQ(labels->cells[i].word, x == 0 ? history[i] : forming[i]) << tf << ":" << tick << ":" << x;
            if (tiles::cellState(labels->cells[i].word) == tiles::kCellValid)
                EXPECT_EQ(recording::encodeSize(labels->cells[i].value), labels->cells[i].word & 0x7fff);
        }
        EXPECT_TRUE(labels->formingColumns.back());
        ++live.version; ++q.liveVersion; ++q.serial;
        auto update = builder.build(q, spans, &live, f.store);
        EXPECT_GT(update->reusedHistoryColumns, 0u);
        EXPECT_EQ(update->composedWindows, 0u);
        EXPECT_EQ(update->cacheHits, 0u); // only the live window ran on this revision
        WallScanRequest wall{{}, tf, tick, 100, double(end-tf), double(end), 99980, 100040};
        wall.query.priceMin = 99980; wall.query.priceMax = 100040;
        auto walls = scanWalls(wall, spans, &live, f.store, builder);
        ASSERT_FALSE(walls.walls.empty());
        for (const auto& w : walls.walls) EXPECT_TRUE(w.forming);
        // The E/L hole stays loading; a later live start cannot backfill it.
        for (auto& source : live.sources) source.startMs = boundary + tf;
        ++live.version; ++q.liveVersion; ++q.serial;
        auto gap = builder.build(q, spans, &live, f.store);
        for (uint32_t y = 0; y < q.rows; ++y)
            EXPECT_EQ(tiles::cellState(gap->cells[size_t(y)*q.columns+1].word), tiles::kCellLoading);
    }
}
// With a live book the forming average answers nothing: closed columns are exactly what they
// were, and the book is a section of its own.
struct RawNow : testing::TestWithParam<int64_t> {
    Fixture f;
    const int64_t tf = GetParam(), forming = end - tf;
    SpanSet spans = f.spans(tf);
    LiveSnapshot live;
    gpu::NowBook book;
    LabelWindowBuilder builder;
    void SetUp() override {
        for (auto& span : spans.spans) for (auto& source : span.sources) {
            auto b = std::make_shared<SpanSourceBuild>(*source.build); b->completeEndMs = start + tf; source.build = b;
        }
        live.tfMs = tf; live.symbol = "BTC-USD"; live.version = 7;
        for (const auto& source : {nodefx::kCoarse, nodefx::kFine}) {
            LiveSourceSnapshot s; s.source = source; s.startMs = start; s.openEndMs = end;
            auto columns = std::make_shared<SparseColumns>(f.composed(source, tf));
            for (auto& n : columns->columns.back().native) for (auto& numerator : n.numerators) numerator *= 50; // a bright average
            s.columns = columns;
            live.sources.push_back(std::move(s));
        }
        book.symbol = "BTC-USD"; book.serial = 3; book.tick = 1; book.base = 99985; // prices 99985..100034
        book.knownLo = 99985; book.knownEnd = 100035;
        book.bids = {{14, 2}, {13, 1.5}, {0, 1}};  // 99999, 99998, 99985
        book.asks = {{16, 3}, {49, 4}};            // 100001, 100034
    }
    WallScanRequest request(int64_t from, int64_t to, double lo = 99985, double hi = 100035) const {
        WallScanRequest r{{}, tf, 500, 100, double(from), double(to), lo, hi, true};
        r.query.priceMin = lo; r.query.priceMax = hi; r.query.limit = 100;
        return r;
    }
    gpu::MarketMoment now() const { return {forming + tf / 2, forming + tf / 2 - 1}; }
    WallsSnapshot ask(const WallScanRequest& r, gpu::MarketMoment market) {
        auto out = scanWalls(r, spans, &live, f.store, builder);
        addRestingBook(out, r, "BTC-USD", book, market);
        return out;
    }
};
INSTANTIATE_TEST_SUITE_P(Timeframes, RawNow, testing::Values(kMinuteMs, 5 * kMinuteMs, kHourMs));

TEST_P(RawNow, TheFormingAverageAnswersNoQueryAndClosedColumnsAreUnchanged) {
    LabelRequest q{1, 1, 7, tf, 500, 100, start / tf, 99980 / 5, uint32_t((end - start) / tf), 12, "BTC"};
    const auto average = builder.build(q, spans, &live, f.store);
    q.rawNow = true;
    const auto raw = builder.build(q, spans, &live, f.store);
    const uint32_t last = q.columns - 1;
    size_t bright = 0;
    for (uint32_t y = 0; y < q.rows; ++y) for (uint32_t x = 0; x < q.columns; ++x) {
        const auto &a = average->cells[size_t(y) * q.columns + x], &r = raw->cells[size_t(y) * q.columns + x];
        if (x < last) { EXPECT_EQ(a.word, r.word); EXPECT_EQ(a.value, r.value); continue; }
        bright += a.value > 0;
        EXPECT_NE(tiles::cellState(r.word), tiles::kCellValid);
        EXPECT_EQ(r.value, 0);
    }
    EXPECT_GT(bright, 0u);

    auto closedOnly = request(start, forming); closedOnly.rawNow = false;
    const auto before = scanWalls(closedOnly, spans, &live, f.store, builder);
    const auto all = ask(request(start, end), now());
    EXPECT_EQ(all.formingMs, forming);
    EXPECT_EQ(all.recordedColumns, before.recordedColumns);
    EXPECT_EQ(all.missingColumns, before.missingColumns) << "the open candle is in neither count";
    ASSERT_EQ(all.walls.size(), before.walls.size());
    if (tf < kHourMs) ASSERT_FALSE(before.walls.empty()); // the fixture's one closed hour has a hole
    for (size_t i = 0; i < before.walls.size(); ++i) {
        const auto &a = all.walls[i], &b = before.walls[i];
        EXPECT_EQ(a.priceLow, b.priceLow); EXPECT_EQ(a.ask, b.ask); EXPECT_EQ(a.qty, b.qty); EXPECT_EQ(a.meanQty, b.meanQty);
        EXPECT_EQ(a.columns, b.columns); EXPECT_EQ(a.bucketStartMs, b.bucketStartMs); EXPECT_EQ(a.lastSeenMs, b.lastSeenMs);
        EXPECT_EQ(a.qualifyingMeanQty, b.qualifyingMeanQty); EXPECT_FALSE(a.forming);
    }
}
TEST_P(RawNow, TheOpenCandleIsTheBookRankedAndExact) {
    const auto out = ask(request(forming, end), now());
    EXPECT_TRUE(out.walls.empty());
    EXPECT_EQ(out.recordedColumns, 0); EXPECT_EQ(out.missingColumns, 0);
    ASSERT_TRUE(out.resting);
    const auto& r = *out.resting;
    EXPECT_EQ(r.state, RestingState::Known); EXPECT_FALSE(r.unknownRows);
    EXPECT_EQ(r.bucketStartMs, forming); EXPECT_EQ(r.extendedToMs, 0); EXPECT_EQ(r.serial, 3u);
    EXPECT_EQ(r.knownLow, 99985); EXPECT_EQ(r.knownHigh, 100035);
    ASSERT_EQ(r.levels.size(), 4u);
    EXPECT_EQ(r.levels[0].priceLow, 100030); EXPECT_EQ(r.levels[0].qty, 4); EXPECT_TRUE(r.levels[0].ask);
    EXPECT_EQ(r.levels[1].priceLow, 99995); EXPECT_EQ(r.levels[1].qty, 3.5); EXPECT_FALSE(r.levels[1].ask);
    EXPECT_EQ(r.levels[1].notional, 3.5 * 99997.5);
    EXPECT_EQ(r.levels[2].priceLow, 100000); EXPECT_EQ(r.levels[3].qty, 1);
    auto large = request(forming, end); large.query.minQty = 3.2; large.query.limit = 1;
    const auto one = ask(large, now());
    ASSERT_EQ(one.resting->levels.size(), 1u);
    large.query.minQty = 5;
    const auto none = ask(large, now());
    EXPECT_EQ(none.resting->state, RestingState::Known); EXPECT_TRUE(none.resting->levels.empty());
}
TEST_P(RawNow, UnknownIsNeverAnEmptyBook) {
    const auto state = [&](const WallScanRequest& r, gpu::MarketMoment m) { return ask(r, m).resting.value().state; };
    const auto open = request(forming, end);
    EXPECT_TRUE(ask(request(forming, end, 99980, 100035), now()).resting->unknownRows);
    EXPECT_EQ(state(request(forming, end, 100035, 100045), now()), RestingState::UnknownPrices);
    EXPECT_EQ(state(open, {forming + 5, 0}), RestingState::AwaitingCandle);
    const auto full = book;
    book.tick = 0;
    EXPECT_EQ(state(open, now()), RestingState::NoBook);
    book = full; book.symbol = "ETH-USD";
    EXPECT_EQ(state(open, now()), RestingState::NoBook);
    book = full; book.tick = 2;
    EXPECT_EQ(state(open, now()), RestingState::NoBook) << "$5 cells are no whole number of $2 levels";
    book = full;
    live.sources.clear();
    EXPECT_EQ(state(open, now()), RestingState::NoLiveColumn);
}
TEST_P(RawNow, ADelayedRolloverLeavesTheOldCandleMissingAndMovesTheBook) {
    const auto range = request(forming, end + 2 * tf);
    const auto unconfirmed = ask(range, {end + 1, end - 1});
    EXPECT_EQ(unconfirmed.resting->state, RestingState::AwaitingCandle);
    EXPECT_EQ(unconfirmed.missingColumns, 2) << "the ended candle and the one after the open one";
    EXPECT_FALSE(ask(request(forming, end), {end + 1, end - 1}).resting) << "the ended candle shows no book";
    const auto confirmed = ask(range, {end + 1, end});
    EXPECT_EQ(confirmed.resting->state, RestingState::Known);
    EXPECT_EQ(confirmed.resting->bucketStartMs, end);
    EXPECT_EQ(confirmed.missingColumns, 2); EXPECT_EQ(confirmed.recordedColumns, 0);
    EXPECT_TRUE(confirmed.walls.empty()) << "the unfinished average is not history";
}
// Scrolled back, the chart holds no live column. The open candle is still open, not missing.
TEST_P(RawNow, WithoutALiveColumnTheOpenCandleIsStillInNeitherCount) {
    const auto completeThrough = [&](int64_t ms) {
        for (auto& span : spans.spans) for (auto& source : span.sources) {
            auto b = std::make_shared<SpanSourceBuild>(*source.build); b->completeEndMs = ms; source.build = b;
        }
        builder.clear();
    };
    const auto closed = [&](int64_t to) { // the scan main has always made
        auto r = request(start, to); r.rawNow = false;
        return scanWalls(r, spans, nullptr, f.store, builder);
    };
    live.sources.clear();
    completeThrough(forming);
    const auto before = closed(forming);
    const bool hour = tf == kHourMs; // the fixture's five minute hole leaves its one closed hour unrecorded
    EXPECT_EQ(before.recordedColumns, tf == kMinuteMs ? 114 : hour ? 0 : 22);
    EXPECT_EQ(before.missingColumns, tf == kMinuteMs ? 5 : 1);

    const auto open = ask(request(forming, end), now());
    EXPECT_EQ(open.resting.value().state, RestingState::NoLiveColumn);
    EXPECT_EQ(open.recordedColumns, 0); EXPECT_EQ(open.missingColumns, 0);

    const auto mixed = ask(request(start, end), now());
    EXPECT_EQ(mixed.formingMs, 0);
    EXPECT_EQ(mixed.resting.value().state, RestingState::NoLiveColumn);
    EXPECT_EQ(mixed.recordedColumns, before.recordedColumns);
    EXPECT_EQ(mixed.missingColumns, before.missingColumns);
    EXPECT_EQ(mixed.walls.size(), before.walls.size());

    // The candle ends and nothing records it: missing now. The next one is the open one.
    for (const auto market : {gpu::MarketMoment{end + 1, end}, gpu::MarketMoment{end + 1, end - 1}}) {
        const auto rolled = ask(request(start, end + tf), market);
        EXPECT_EQ(rolled.resting.value().state, RestingState::NoLiveColumn);
        EXPECT_EQ(rolled.recordedColumns, before.recordedColumns);
        EXPECT_EQ(rolled.missingColumns, before.missingColumns + 1);
        const auto ended = ask(request(forming, end), market);
        EXPECT_FALSE(ended.resting);
        EXPECT_EQ(ended.missingColumns, 1);
    }

    // A closed candle that is not recorded stays missing next to the open one.
    completeThrough(forming - tf);
    const auto shorter = closed(forming);
    EXPECT_EQ(shorter.recordedColumns, before.recordedColumns - !hour);
    const auto hole = ask(request(start, end), now());
    EXPECT_EQ(hole.recordedColumns, shorter.recordedColumns);
    EXPECT_EQ(hole.missingColumns, before.missingColumns + !hour);

    // A slow clock names a candle that is recorded: it has closed, and is counted as such.
    completeThrough(end);
    const auto all = closed(end), slow = ask(request(start, end), {end - 1, end - 1});
    EXPECT_EQ(slow.recordedColumns, all.recordedColumns); EXPECT_EQ(slow.missingColumns, all.missingColumns);
}
// limit cuts walls and levels separately, and each says so. The true counts come from one bin at
// a time, where nothing can be cut. The range spans two of the scan's 250-bin stripes.
TEST_P(RawNow, ALimitThatLosesRowsSaysSoForWallsAndLevelsSeparately) {
    const double lo = 99720, hi = 99990;
    book.bids.clear(); book.asks.clear();
    book.base = 99700; book.knownLo = 99700; book.knownEnd = 100035;
    const auto fill = [&](uint32_t levels) {
        book.bids.clear();
        for (uint32_t i = 0; i < levels; ++i) book.bids.push_back({20 + i, 1 + i * .5}); // 99720 upwards
    };
    const auto make = [&](double from, double to, int limit, double minQty) {
        auto r = request(start, end, from, to); r.query.tick = 1; r.query.limit = limit; r.query.minQty = minQty;
        return r;
    };
    const auto run = [&](int limit, double minQty = 0) { return ask(make(lo, hi, limit, minQty), now()); };
    struct Truth { std::vector<Wall> walls; std::vector<RestingLevel> levels; int belowStripe = 0; };
    const auto truth = [&](double minQty) {
        Truth t;
        for (double p = lo; p < hi; ++p) {
            const auto one = ask(make(p, p + 1, 100, minQty), now());
            EXPECT_FALSE(one.wallsTruncated); EXPECT_FALSE(one.resting->truncated);
            t.walls.insert(t.walls.end(), one.walls.begin(), one.walls.end());
            t.levels.insert(t.levels.end(), one.resting->levels.begin(), one.resting->levels.end());
            if (p < lo + 250) t.belowStripe = int(t.walls.size());
        }
        std::sort(t.walls.begin(), t.walls.end(), [](const auto& a, const auto& b) {
            return std::tuple(-a.qty, a.bucketStartMs, a.priceLow, a.ask) < std::tuple(-b.qty, b.bucketStartMs, b.priceLow, b.ask); });
        std::sort(t.levels.begin(), t.levels.end(), [](const auto& a, const auto& b) {
            return std::tuple(-a.qty, a.priceLow) < std::tuple(-b.qty, b.priceLow); });
        return t;
    };
    const auto check = [&](const Truth& t, int limit, double minQty = 0) {
        SCOPED_TRACE(testing::Message() << "limit " << limit << " of " << t.walls.size() << " walls, " << t.levels.size() << " levels");
        const auto out = run(limit, minQty);
        EXPECT_EQ(out.wallsTruncated, t.walls.size() > size_t(limit));
        EXPECT_EQ(out.resting->truncated, t.levels.size() > size_t(limit));
        ASSERT_EQ(out.walls.size(), std::min(t.walls.size(), size_t(limit)));
        ASSERT_EQ(out.resting->levels.size(), std::min(t.levels.size(), size_t(limit)));
        for (size_t i = 0; i < out.walls.size(); ++i) {
            EXPECT_EQ(out.walls[i].priceLow, t.walls[i].priceLow); EXPECT_EQ(out.walls[i].qty, t.walls[i].qty);
            EXPECT_EQ(out.walls[i].meanQty, t.walls[i].meanQty); EXPECT_EQ(out.walls[i].columns, t.walls[i].columns);
        }
        for (size_t i = 0; i < out.resting->levels.size(); ++i) EXPECT_EQ(out.resting->levels[i].priceLow, t.levels[i].priceLow);
    };
    fill(3);
    auto t = truth(0);
    const int walls = int(t.walls.size());
    if (tf < kHourMs) { // the fixture's one closed hour holds no average
        ASSERT_GT(walls, 6); ASSERT_LT(walls, 100);
        ASSERT_GT(t.belowStripe, 0); ASSERT_LT(t.belowStripe, walls);
        for (const int limit : {walls - 1, walls, walls + 1, 3, 20, 100}) check(t, limit); // walls only, or neither
        for (const int limit : {1, 2}) check(t, limit);                                     // both
        const double some = (t.walls[2].qty + t.walls[3].qty) / 2; // filtered rows are no loss
        const auto large = truth(some);
        ASSERT_LT(large.walls.size(), t.walls.size()); ASSERT_GT(large.walls.size(), 0u);
        for (const int limit : {int(large.walls.size()) - 1, int(large.walls.size()), 100}) if (limit > 0) check(large, limit, some);
    } else EXPECT_EQ(walls, 0);
    for (const uint32_t levels : {19u, 20u, 21u, 99u, 100u, 101u}) { // the default and the largest limit
        fill(levels);
        t = truth(0);
        ASSERT_EQ(t.levels.size(), levels); ASSERT_EQ(int(t.walls.size()), walls);
        check(t, WallQuery{}.limit); check(t, 100);
    }
    // Unknown is not cut, and an answer reused for the next scan forgets the last one's flags.
    auto reused = run(1);
    EXPECT_TRUE(reused.resting->truncated); EXPECT_EQ(reused.wallsTruncated, walls > 1);
    const auto known = book;
    book.tick = 0;
    addRestingBook(reused, make(lo, hi, 1, 0), "BTC-USD", book, now());
    EXPECT_EQ(reused.resting->state, RestingState::NoBook); EXPECT_FALSE(reused.resting->truncated);
    book = known;
    const auto after = run(100, 1e6);
    EXPECT_TRUE(after.walls.empty()); EXPECT_FALSE(after.wallsTruncated);
    EXPECT_EQ(after.resting->state, RestingState::Known); EXPECT_TRUE(after.resting->levels.empty()); EXPECT_FALSE(after.resting->truncated);
}
// 100 ms and 1 s: the live book answers alone. Loaded minute averages are never offered as finer history.
TEST_P(RawNow, BelowAMinuteOnlyTheBookAnswers) {
    if (tf != kMinuteMs) GTEST_SKIP() << "one picture is enough";
    for (const int64_t fine : {int64_t(100), int64_t(1'000)}) {
        const gpu::MarketMoment market{end - 1, end - 400};
        const int64_t open = (end - 1) / fine * fine;
        auto all = request(end - 60 * fine, end);
        all.tfMs = fine;
        const auto out = ask(all, market);
        EXPECT_EQ(out.status, 200);
        EXPECT_TRUE(out.noHistory);
        EXPECT_TRUE(out.walls.empty());
        EXPECT_EQ(out.recordedColumns, 0);
        EXPECT_EQ(out.missingColumns, 59) << "every closed one";
        ASSERT_TRUE(out.resting);
        EXPECT_EQ(out.resting->state, RestingState::Known);
        EXPECT_EQ(out.resting->bucketStartMs, open);
        EXPECT_EQ(out.resting->levels.size(), 4u);
        auto closed = request(end - 60 * fine, open);
        closed.tfMs = fine;
        EXPECT_FALSE(ask(closed, market).resting) << "the book is in no closed column";
        auto silent = ask(all, {end - 1, end - 1 - kMinuteMs});
        ASSERT_TRUE(silent.resting);
        EXPECT_EQ(silent.resting->state, RestingState::AwaitingCandle);
        all.rawNow = false;
        EXPECT_EQ(scanWalls(all, spans, &live, f.store, builder).status, 422) << "without a live book there is nothing to say";
    }
}
TEST_P(RawNow, ExtendIsTheSameColumnOnceAndOnlyWhereItIsDrawn) {
    auto ahead = request(end + tf, end + 2 * tf);
    EXPECT_FALSE(ask(ahead, now()).resting) << "Extend off: nothing is drawn there";
    ahead.extendToMs = double(end + 3 * tf);
    const auto out = ask(ahead, now());
    ASSERT_TRUE(out.resting);
    EXPECT_EQ(out.resting->bucketStartMs, forming); EXPECT_EQ(out.resting->extendedToMs, end + 3 * tf);
    EXPECT_EQ(out.resting->levels.size(), 4u);
    EXPECT_EQ(out.recordedColumns, 0); EXPECT_EQ(out.missingColumns, 1) << "repeating a column records nothing";
    ahead.extendToMs = double(end + tf);
    EXPECT_FALSE(ask(ahead, now()).resting) << "right of the pane";
    auto closed = request(start, forming); closed.extendToMs = double(end + 3 * tf);
    EXPECT_FALSE(ask(closed, now()).resting);
}
TEST(HeatmapWalls, ViewportMarginExplicitPeriodTickBudgetAndMissingColumns) {
    Fixture f; const auto spans = f.spans(kMinuteMs); LabelWindowBuilder builder;
    WallScanRequest q{{}, kMinuteMs, 500, 100, double(start+kHourMs), double(end), 99990, 100010};
    auto walls = scanWalls(q, spans, nullptr, f.store, builder);
    EXPECT_EQ(walls.status, 200);
    EXPECT_EQ(walls.rangeStartMs, start+kHourMs); EXPECT_EQ(walls.rangeEndMs, end);
    EXPECT_EQ(walls.rangePriceMin, 99970); EXPECT_EQ(walls.rangePriceMax, 100030); EXPECT_EQ(walls.bandTick, 5);
    ASSERT_FALSE(walls.walls.empty());
    EXPECT_GE(walls.walls.front().qty, walls.walls.back().qty);
    q.query.startMs = start; q.query.endMs = start + 60*kMinuteMs; q.query.tick = 1;
    walls = scanWalls(q, spans, nullptr, f.store, builder);
    EXPECT_EQ(walls.status, 200); EXPECT_EQ(walls.bandTick, 1); EXPECT_EQ(walls.missingColumns, 5);
    q.query.tick = 1.234;
    const auto badTick = scanWalls(q, spans, nullptr, f.store, builder);
    EXPECT_EQ(badTick.status, 422);
    EXPECT_EQ(badTick.error, heatmap::WallError::BadTick);
    q.query.tick = .01; q.query.endMs = start + 1000000*kMinuteMs;
    EXPECT_EQ(scanWalls(q, spans, nullptr, f.store, builder).status, 422);
}

// One $1 ask level at $100,000 over six minutes: sizes 1, 4, covered-but-empty,
// recorder gap (unrecorded), 6, row outside coverage (unknown). Means divide by the
// four known columns; the gap and the unknown row never count as zero.
TEST(HeatmapWalls, MeanQtyIgnoresMinQtyAndQualifyingStatsAreExact) {
    ChunkStore store;
    const int64_t row = 100000, base = 99990;
    SparseColumns raw{"BTC-USD", "near", kMinuteMs, start, start + kHourMs, {}, {{start, start + kHourMs}}};
    const std::map<int, double> sizes{{0, 1}, {1, 4}, {2, 0}, {4, 6}, {5, 0}};
    for (const auto& [minute, size] : sizes) {
        NativeColumn n;
        n.grid = {3u, 100, 100}; n.observedMs = uint64_t(kMinuteMs); n.baseRow = base;
        const int64_t coveredHi = minute == 5 ? row - 1 : base + 19;
        n.coverage[0] = n.coverage[1] = {{base, coveredHi, uint64_t(kMinuteMs)}};
        if (size > 0) n.entries.push_back({packRowSide(row, base, true), recording::encodeSize(size)});
        raw.columns.push_back({start + minute * kMinuteMs, uint64_t(kMinuteMs), 0, {std::move(n)}});
    }
    validate(raw);
    const ChunkKey key{"BTC-USD", nodefx::kFine, kMinuteMs, start};
    const auto chunk = store.put(key, std::make_shared<const SparseColumns>(raw), {true, start + kHourMs, 1}, start);
    SpanSet spans; spans.symbol = "BTC-USD"; spans.tfMs = kMinuteMs; spans.version = 1;
    spans.availableStartMs = start; spans.availableEndMs = start + kHourMs;
    const auto range = tiles::tilesCovering(start, start + kHourMs, kMinuteMs);
    for (auto t = range.first; t < range.end; ++t) {
        SpanSnapshot span{{"BTC-USD", kMinuteMs, t}, {}, {}, true};
        auto b = std::make_shared<SpanSourceBuild>();
        b->key = {span.id, nodefx::kFine, start, start + kHourMs, 100, 0, {}}; b->completeEndMs = start + kHourMs;
        b->key.generations.push_back({"BTC-USD", nodefx::kFine, kMinuteMs, start, chunk->generation, true});
        span.sources.push_back({nodefx::kFine, b});
        spans.spans.push_back(std::move(span));
    }
    const auto q = [](double v) { return recording::decodeSize(recording::encodeSize(v)); };
    auto scan = [&](double minQty) {
        WallScanRequest r{{}, kMinuteMs, 100, 100, double(start), double(start + 6 * kMinuteMs), 100000, 100001};
        r.query.startMs = start; r.query.endMs = start + 6 * kMinuteMs;
        r.query.priceMin = 100000; r.query.priceMax = 100001; r.query.minQty = minQty;
        LabelWindowBuilder builder;
        return scanWalls(r, spans, nullptr, store, builder);
    };
    const auto all = scan(0), large = scan(3), none = scan(7);
    for (const auto* s : {&all, &large, &none}) {
        EXPECT_EQ(s->status, 200); EXPECT_EQ(s->recordedColumns, 5); EXPECT_EQ(s->missingColumns, 1);
        EXPECT_TRUE(s->unknownRows);
    }
    EXPECT_TRUE(none.walls.empty());
    ASSERT_EQ(all.walls.size(), 1u); ASSERT_EQ(large.walls.size(), 1u);
    const auto& a = all.walls.front(); const auto& l = large.walls.front();
    EXPECT_TRUE(a.ask); EXPECT_EQ(a.priceLow, 100000);
    const double total = q(1) + q(4) + q(6);
    EXPECT_DOUBLE_EQ(a.meanQty, total / 4); EXPECT_DOUBLE_EQ(l.meanQty, a.meanQty);
    EXPECT_EQ(a.columns, 3); EXPECT_DOUBLE_EQ(a.qualifyingMeanQty, total / 3); EXPECT_DOUBLE_EQ(a.qualifyingFraction, .75);
    EXPECT_EQ(l.columns, 2); EXPECT_DOUBLE_EQ(l.qualifyingMeanQty, (q(4) + q(6)) / 2); EXPECT_DOUBLE_EQ(l.qualifyingFraction, .5);
    EXPECT_DOUBLE_EQ(a.qty, q(6)); EXPECT_DOUBLE_EQ(l.qty, q(6));
    EXPECT_EQ(a.bucketStartMs, start + 4 * kMinuteMs); EXPECT_EQ(l.bucketStartMs, a.bucketStartMs);
    EXPECT_EQ(a.firstSeenMs, start); EXPECT_EQ(l.firstSeenMs, start + kMinuteMs);
    EXPECT_EQ(a.lastSeenMs, start + 4 * kMinuteMs); EXPECT_EQ(l.lastSeenMs, a.lastSeenMs);
}

// Wall means sum sizes; finite sizes near DBL_MAX must not overflow to inf (JSON null).
TEST(HeatmapWalls, SizeSumMeansStayFiniteNearDoubleMaxAndExactForOrdinarySizes) {
    WallSizeSum huge;
    for (const double v : {8e307, 8e307, 1e308}) huge.add(v);
    EXPECT_TRUE(std::isfinite(huge.mean(3)));
    EXPECT_NEAR(huge.mean(3), 8e307 / 3 * 2 + 1e308 / 3, 1e293);
    EXPECT_TRUE(std::isfinite(huge.mean(4)));
    WallSizeSum ordinary; double plain = 0;
    for (const double v : {0.1, 0.2, 0.3, 1e-6, 12345.678}) { ordinary.add(v); plain += v; }
    EXPECT_EQ(ordinary.mean(7), plain / 7); // bit for bit with a plain sum
    // A scaled-only sum loses the low bit here (subnormal intermediate) and drops
    // 2^-1043 to zero; a finite plain sum must win exactly.
    const double x = 0x1.0000000000001p-990;
    WallSizeSum boundary; boundary.add(x); boundary.add(0);
    EXPECT_EQ(boundary.mean(2), x / 2);
    EXPECT_EQ(boundary.mean(2), 0x1.0000000000001p-991);
    const double tiny = std::ldexp(1.0, -1043);
    WallSizeSum small; small.add(tiny);
    EXPECT_EQ(small.mean(1), tiny);
    EXPECT_GT(small.mean(1), 0);
}

recording::Hmc2Record parityHour(const std::vector<recording::Hmc2Record>& minutes) {
    auto out = minutes.front();
    out.header.tfMs = kHourMs;
    out.bucketStartMs = out.bucketStartMs / kHourMs * kHourMs;
    out.entries.clear(); out.coverage.clear(); out.observedMs = 0; out.flags = 0;
    out.bidRowLo = out.askRowLo = INT64_MAX;
    out.bidRowHi = out.askRowHi = 0;
    for (const auto& r : minutes) {
        out.observedMs += r.observedMs;
        out.flags |= r.flags;
        out.bidRowLo = std::min(out.bidRowLo, r.bidRowLo);
        out.bidRowHi = std::max(out.bidRowHi, r.bidRowHi);
        out.askRowLo = std::min(out.askRowLo, r.askRowLo);
        out.askRowHi = std::max(out.askRowHi, r.askRowHi);
    }
    for (bool ask : {false, true}) {
        for (int64_t row = ask ? out.askRowLo : out.bidRowLo; row <= (ask ? out.askRowHi : out.bidRowHi); ++row) {
            uint32_t covered = 0;
            long double numerator = 0;
            for (const auto& r : minutes) {
                if (row < (ask ? r.askRowLo : r.bidRowLo) || row > (ask ? r.askRowHi : r.bidRowHi)) continue;
                covered += r.observedMs;
                for (const auto& e : r.entries)
                    if (e.row == row && e.isAsk == ask)
                        numerator += static_cast<long double>(recording::decodeSize(e.twapCode, r.header.sizeScale)) * r.observedMs;
            }
            if (!covered) continue;
            if (!out.coverage.empty() && out.coverage.back().isAsk == ask &&
                out.coverage.back().hi + 1 == row && out.coverage.back().coveredMs == covered)
                out.coverage.back().hi = row;
            else out.coverage.push_back({row, row, ask, covered});
            if (numerator) {
                const auto code = recording::encodeSize(static_cast<double>(numerator / covered), out.header.sizeScale);
                out.entries.push_back({row, ask, code, code, covered});
            }
        }
    }
    std::sort(out.entries.begin(), out.entries.end(), [](const auto& a, const auto& b) {
        return std::pair(a.row, a.isAsk) < std::pair(b.row, b.isAsk);
    });
    return out;
}
// The walls oracle: recording::buildPage's served columns at its band tick, ranked
// by peak quantity per (price cell, side) over [startMs, endMs) (the scan rule the
// retired legacy column window applied to the same page, S8a). meanQty sums every
// positive size whatever minQty is and divides by the row's known (valid) columns.
heatmap::WallsSnapshot pageWalls(const recording::BuildResult& page, const heatmap::WallQuery& query,
                                 int64_t tfMs, int64_t startMs, int64_t endMs) {
    heatmap::WallsSnapshot out;
    const int rows = int(page.band.rows);
    const double tick = page.band.tick, top = page.band.lo + tick * rows;
    const int64_t first = (startMs + tfMs - 1) / tfMs * tfMs;
    std::map<int64_t, const recording::ServedColumn*> byBucket;
    for (const auto& c : page.columns) byBucket[c.bucketStartMs] = &c;
    struct Level { heatmap::Wall wall; double total = 0, qualifying = 0; };
    std::map<std::pair<int64_t, bool>, Level> levels;
    std::map<int64_t, int> known;
    for (int64_t bucket = first; bucket < endMs; bucket += tfMs) {
        const auto it = byBucket.find(bucket);
        if (it == byBucket.end()) { ++out.missingColumns; continue; }
        const auto& c = *it->second;
        ++out.recordedColumns;
        for (int row = 0; row < rows && row < int(c.cells.size()); ++row) {
            const double high = top - row * tick, low = high - tick;
            if (query.priceMin && high <= *query.priceMin) continue;
            if (query.priceMax && low >= *query.priceMax) continue;
            if (!(c.validity.at(size_t(row / 8)) & (1u << (row % 8)))) { out.unknownRows = true; continue; }
            const auto bin = std::llround(low / tick);
            ++known[bin];
            const double qty = double(c.quantities[size_t(row)]) * c.quantityScale;
            const uint16_t code = c.cells[size_t(row)];
            if (!(qty > 0.0) || (code & 0x7fffu) == 0) continue;
            auto& level = levels[{bin, (code & 0x8000u) != 0}];
            level.total += qty;
            if (qty < query.minQty) continue;
            auto& w = level.wall;
            if (!w.columns) w = {bucket, low, high, (code & 0x8000u) != 0, qty, qty * (low + high) / 2.0, false, 0, bucket};
            else if (qty > w.qty) { w.qty = qty; w.notional = qty * (low + high) / 2.0; w.bucketStartMs = bucket; }
            level.qualifying += qty;
            w.lastSeenMs = bucket;
            ++w.columns;
        }
    }
    for (auto& [key, level] : levels) {
        auto& w = level.wall;
        if (!w.columns) continue;
        w.meanQty = level.total / known[key.first];
        w.qualifyingMeanQty = level.qualifying / w.columns;
        w.qualifyingFraction = double(w.columns) / known[key.first];
        out.walls.push_back(w);
    }
    std::sort(out.walls.begin(), out.walls.end(), [](const auto& a, const auto& b) {
        if (a.qty != b.qty) return a.qty > b.qty;
        if (a.bucketStartMs != b.bucketStartMs) return a.bucketStartMs < b.bucketStartMs;
        if (a.priceLow != b.priceLow) return a.priceLow < b.priceLow;
        return a.ask < b.ask;
    });
    if (out.walls.size() > size_t(query.limit)) out.walls.resize(size_t(query.limit));
    return out;
}
TEST(HeatmapWalls, MatchesThePageOracleAtItsBandTickOnTheSameHmc2Recording) {
    QTemporaryDir dir; ASSERT_TRUE(dir.isValid());
    constexpr auto epoch = synthetic_hmc2::epoch;
    {
        recording::Hmc2Store writer(dir.path().toStdString());
        std::array<std::vector<recording::Hmc2Record>, 2> hours;
        for (int64_t i = 0; i < 120; ++i) for (const auto* layer : {"deep", "near"}) {
            if (i == 7 || i == 53) continue;
            auto record = synthetic_hmc2::syntheticMinute(layer, i);
            if (i >= 35) ++record.header.configHash;
            writer.append(record);
            if (std::string(layer) == "deep") hours[size_t(i/60)].push_back(record);
        }
        for (const auto& minutes : hours) writer.append(parityHour(minutes));
    }
    recording::Hmc2Reader reader(dir.path().toStdString());
    ChunkStore store;
    std::map<std::string, std::vector<std::shared_ptr<const StoredChunk>>> chunks;
    for (const auto& source : kChunkSources) for (int h = 0; h < 2; ++h) {
        const auto from = epoch + h*kHourMs;
        const ChunkKey key{"BTC-USD", std::string(source.id), kMinuteMs, from};
        auto raw = loadRecording(reader, "BTC-USD", std::string(source.hmc2Layer), kMinuteMs, from, from+kHourMs);
        chunks[std::string(source.id)].push_back(store.put(key, std::make_shared<const SparseColumns>(raw), {true, from+kHourMs, 1}, from));
    }
    for (const auto tf : {kMinuteMs, 5*kMinuteMs, kHourMs}) {
        if (tf == kHourMs) {
            auto hours = loadRecording(reader, "BTC-USD", "deep", kHourMs, epoch, epoch+2*kHourMs);
            const ChunkKey key{"BTC-USD", nodefx::kCoarse, kHourMs, epoch};
            chunks[nodefx::kCoarse] = {store.put(key, std::make_shared<const SparseColumns>(hours),
                                                {false, epoch+2*kHourMs, 1}, 555)};
        }
        recording::BuildRequest q{"BTC-USD", tf, epoch+2*kHourMs-tf, uint32_t(2*kHourMs/tf), 100000, 100200, 20, 10.};
        const auto page = recording::buildPage(reader, q);
        ASSERT_EQ(page.status, recording::BuildStatus::Complete) << page.message;
        ASSERT_FALSE(page.columns.empty()); ASSERT_EQ(page.band.tick, 10);
        const double low = page.band.lo, high = low + page.band.tick*page.band.rows;
        double quantization = 0;
        for (const auto& c : page.columns) quantization = std::max(quantization, c.quantityScale);
        SpanSet spans; spans.symbol = "BTC-USD"; spans.tfMs = tf; spans.version = 1;
        spans.availableStartMs = epoch; spans.availableEndMs = epoch+2*kHourMs;
        const auto range = tiles::tilesCovering(epoch, epoch+2*kHourMs, tf);
        for (auto tile = range.first; tile < range.end; ++tile) {
            SpanSnapshot span{{"BTC-USD", tf, tile}, {}, {}, true};
            for (const auto& source : kChunkSources) {
                auto b = std::make_shared<SpanSourceBuild>();
                b->key = {span.id, std::string(source.id), epoch, epoch+2*kHourMs, 100, 0, {}}; b->completeEndMs = epoch+2*kHourMs;
                for (const auto& c : chunks[std::string(source.id)]) b->key.generations.push_back({"BTC-USD", std::string(source.id), c->key.levelMs,
                    c->key.startMs, c->generation, c->sealed});
                span.sources.push_back({std::string(source.id), b});
            }
            // The wire's sources are coarse then fine in this synthetic recording.
            std::stable_sort(span.sources.begin(), span.sources.end(), [](const auto& a, const auto& b) {
                return a.source == nodefx::kCoarse && b.source != nodefx::kCoarse;
            });
            spans.spans.push_back(std::move(span));
        }
        heatmap::WallQuery wallQuery; wallQuery.limit = 100; wallQuery.startMs = epoch; wallQuery.endMs = epoch+2*kHourMs;
        wallQuery.priceMin = low; wallQuery.priceMax = high;
        std::vector<heatmap::Wall> unfiltered;
        for (const bool filtered : {false, true}) {
            if (filtered) { // mid-gap between page sizes, so the two quantizations agree on every cell
                std::vector<double> sizes;
                for (const auto& c : page.columns) for (const auto q : c.quantities) if (q) sizes.push_back(q * c.quantityScale);
                std::sort(sizes.begin(), sizes.end());
                ASSERT_GT(sizes.size(), 4u);
                size_t i = sizes.size() * 3 / 4;
                while (i + 1 < sizes.size() && sizes[i + 1] - sizes[i] <= 2 * quantization) ++i;
                ASSERT_LT(i + 1, sizes.size());
                wallQuery.minQty = (sizes[i] + sizes[i + 1]) / 2;
            }
            const auto expected = pageWalls(page, wallQuery, tf, epoch, epoch+2*kHourMs);
            LabelWindowBuilder builder;
            auto actual = scanWalls({wallQuery, tf, 1000, 100, double(epoch), double(epoch+2*kHourMs), low, high},
                                    spans, nullptr, store, builder);
            EXPECT_EQ(actual.status, 200); EXPECT_EQ(actual.recordedColumns, expected.recordedColumns);
            EXPECT_EQ(actual.missingColumns, expected.missingColumns); ASSERT_EQ(actual.walls.size(), expected.walls.size());
            size_t partlyBelow = 0;
            for (const auto& wall : actual.walls) {
                const auto found = std::find_if(expected.walls.begin(), expected.walls.end(), [&](const auto& e) {
                    return e.priceLow == wall.priceLow && e.ask == wall.ask;
                });
                ASSERT_NE(found, expected.walls.end());
                EXPECT_NEAR(wall.qty, found->qty, quantization * .501 + 1e-12);
                EXPECT_NEAR(wall.meanQty, found->meanQty, quantization * .501 + 1e-12);
                EXPECT_NEAR(wall.qualifyingMeanQty, found->qualifyingMeanQty, quantization * .501 + 1e-12);
                EXPECT_DOUBLE_EQ(wall.qualifyingFraction, found->qualifyingFraction);
                EXPECT_NEAR(wall.notional, found->notional, quantization * wall.priceHigh * .501 + 1e-8);
                EXPECT_EQ(wall.firstSeenMs, found->firstSeenMs); EXPECT_EQ(wall.lastSeenMs, found->lastSeenMs);
                EXPECT_EQ(wall.columns, found->columns); EXPECT_EQ(wall.bucketStartMs, found->bucketStartMs);
                if (!filtered) continue;
                const auto same = std::find_if(unfiltered.begin(), unfiltered.end(), [&](const auto& u) {
                    return u.priceLow == wall.priceLow && u.ask == wall.ask;
                });
                ASSERT_NE(same, unfiltered.end());
                EXPECT_EQ(wall.meanQty, same->meanQty); // moving minQty never moves the mean
                EXPECT_EQ(wall.qty, same->qty); EXPECT_EQ(wall.bucketStartMs, same->bucketStartMs);
                partlyBelow += wall.columns < same->columns;
            }
            if (filtered) EXPECT_GT(partlyBelow, 0u); // the threshold really split some levels
            else unfiltered = actual.walls;
        }
    }
}
TEST(HeatmapCellQuery, TickChangesReuseTickFreeCompositionsAndTextUsesTheCellMidpoint) {
    Fixture f; auto spans = f.spans(kMinuteMs); LabelWindowBuilder builder;
    LabelRequest q{1, 1, 0, kMinuteMs, 1000, 100, (start+kHourMs)/kMinuteMs, 9998, 12, 6, "BTC"};
    builder.build(q, spans, nullptr, f.store);
    q.tickUnits = 500; q.firstBin *= 2; q.rows *= 2; ++q.serial;
    const auto labels = builder.build(q, spans, nullptr, f.store);
    EXPECT_EQ(labels->composedWindows, 0u); EXPECT_GT(labels->cacheHits, 0u);
    auto parse = [](std::string text) {
        if (text.front() == '$') text.erase(text.begin());
        text = text.substr(0, text.find(' '));
        const char suffix = text.back();
        double scale = suffix == 'k' ? 1e3 : suffix == 'M' ? 1e6 : suffix == 'B' ? 1e9 : suffix == 'T' ? 1e12 : 1;
        return std::stod(text) * scale;
    };
    size_t checked = 0;
    for (uint32_t y = 0; y < q.rows; ++y) for (uint32_t x = 0; x < q.columns; ++x) {
        const auto& cell = labels->cells[size_t(y)*q.columns+x];
        if (!(cell.value > 0)) continue;
        ++checked;
        const double usd = cell.value * (q.firstBin+q.rows-y-.5) * 5;
        // Three significant digits, at most three decimals (formatChartNumber).
        const auto tolerance = [](double v) { return std::max(.501 * std::pow(10., std::floor(std::log10(v)) - 2), .000501); };
        EXPECT_NEAR(parse(cell.usd[0]), usd, tolerance(usd));
        if (cell.value >= .0005) EXPECT_NEAR(parse(cell.asset[0]), cell.value, tolerance(cell.value));
        else EXPECT_STREQ(cell.asset[0], "<0.001");
    }
    EXPECT_GT(checked, 0u);
}
TEST(HeatmapWalls, AsyncScansNeedNoLabelsAndNeverFetchUnheldHistory) {
    queryApp(); Fixture f;
    FakeChunkTransport transport; ChunkFetcher fetcher(f.store, transport);
    transport.goOnline(); transport.push(nodefx::availability(start, end)); drainQueries();
    std::deque<std::function<void()>> jobs;
    SpanSourceCache::Options options; options.executor = [&](auto job, int) { jobs.push_back(std::move(job)); };
    SpanSourceCache cache(options); HeatmapCellQuery query(f.store, fetcher, cache, 99);
    auto picture = std::make_shared<SpanSet>(f.spans(kMinuteMs)); picture->spans.clear(); // period outside drawn spans
    WallScanRequest q{{}, kMinuteMs, 1000, 100, double(start), double(end), 99990, 100010};
    std::optional<heatmap::WallsSnapshot> answer;
    query.scanWalls(q, picture, {}, &query, [&](auto result) { answer = std::move(result); });
    ASSERT_EQ(jobs.size(), 1u);
    EXPECT_EQ(query.latestLabels(), nullptr); EXPECT_TRUE(transport.requests.empty());
    auto job = std::move(jobs.front()); jobs.pop_front(); job(); drainQueries();
    ASSERT_TRUE(answer); EXPECT_EQ(answer->status, 200); EXPECT_FALSE(answer->walls.empty());
    EXPECT_TRUE(transport.requests.empty());
    f.store.setMaxBytes(1); answer.reset();
    query.cancel(); // also discard its composed windows
    query.scanWalls(q, picture, {}, &query, [&](auto result) { answer = std::move(result); });
    ASSERT_EQ(jobs.size(), 1u);
    job = std::move(jobs.front()); jobs.pop_front(); job(); drainQueries();
    ASSERT_TRUE(answer); EXPECT_EQ(answer->recordedColumns, 0); EXPECT_GT(answer->missingColumns, 0);
    EXPECT_TRUE(transport.requests.empty());
}
} // namespace
