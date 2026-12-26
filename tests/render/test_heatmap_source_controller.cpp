#include "protocol/SentinelStreamClient.hpp" // shared-frame metatype
#include "render/heatmap/HeatmapSourceController.hpp"
#include "render/heatmap/HeatmapCellQuery.hpp"
#include "../servermodel/FakeChunkTransport.hpp"
#include <QCoreApplication>
#include <QEvent>
#include <QEventLoop>
#include <QTimer>
#include <gtest/gtest.h>
#include <climits>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <random>
#include <cstdio>
#include <deque>
#include <map>
#include <set>
#include <utility>

// Fake-node tests: FakeChunkTransport, a manual build executor
// (jobs run only when the test says), no GPU and no sleeps.
namespace {
using namespace heatmap;
// Aligned to 5m tiles (320 minutes), so 1m and 5m tile edges coincide.
constexpr int64_t epoch = ((recording::kHmc2MinMs / (320 * kMinuteMs)) + 3) * (320 * kMinuteMs);
constexpr int64_t availableStart = epoch - 12 * kHourMs, availableEnd = epoch + 36 * kHourMs;
constexpr int64_t tileMs = tiles::kTileColumns * kMinuteMs;
// Deliberately not "near"/"deep" by position: the controller must not care.
bool coarse(const std::string &source) { return source == kChunkSources.back().id; }

// Hour level (oldest, committed-through) for sources that have one; 0 = none.
ChunkAvailability availability(int64_t end = availableEnd, int64_t hourFrom = 0, int64_t hourThrough = 0) {
    ChunkAvailability a;
    a.symbol = "BTC-USD";
    a.chunkWireVersion = kChunkWireVersion;
    for (const auto &source : kChunkSources) {
        protocol::chunkwire::SourceInfo s;
        s.id = source.id;
        s.latestGrid = protocol::chunkwire::GridInfo{};
        s.latestGrid->priceScale = 100;
        s.levels.push_back({kMinuteMs, kHourMs, end, availableStart, end - kMinuteMs});
        if (coarse(std::string(source.id)) && hourThrough)
            s.levels.push_back({kHourMs, kDayMs, hourThrough, hourFrom, hourThrough - kHourMs});
        a.sources.push_back(std::move(s));
    }
    return a;
}
// Hour rollups exist from here on (hour-level chunks omit earlier columns but
// still scan their whole day, as the server does).
int64_t hourOldest = 0;
// Fine source: $1 rows over $95-$105. Coarse source: $5 rows over $0-$200.
ChunkFramePtr body(const ChunkKey &key, uint64_t revision = 1) {
    auto frame = std::make_shared<ChunkFrame>();
    frame->key = key;
    const int64_t span = chunkSpanMs(key.source, key.levelMs);
    frame->state = {true, key.startMs + span, revision};
    frame->contentHash = revision;
    const bool isCoarse = coarse(key.source);
    const int64_t tick = isCoarse ? 500 : 100, lo = isCoarse ? 0 : 9500, hi = isCoarse ? 20000 : 10500;
    frame->columns = {key.symbol, std::string(findChunkSource(key.source)->hmc2Layer), key.levelMs, key.startMs,
                      key.startMs + span, {}, {}};
    frame->columns.scannedRanges = {{key.startMs, key.startMs + span}};
    for (auto t = key.startMs; t < key.startMs + span; t += key.levelMs) {
        if (key.levelMs == kHourMs && t < hourOldest) continue;
        NativeColumn n;
        n.grid = {1, tick, 100};
        n.observedMs = uint64_t(key.levelMs);
        n.baseRow = lo / tick;
        n.coverage[0] = {{lo / tick, hi / tick - 1, uint64_t(key.levelMs)}};
        n.coverage[1] = n.coverage[0];
        n.entries = {{0, recording::encodeSize(double(1 + revision))}};
        frame->columns.columns.push_back({t, uint64_t(key.levelMs), 0, {std::move(n)}});
    }
    return frame;
}
void revise(ChunkStore &store, const ChunkKey &key, uint64_t revision) {
    const auto frame = body(key, revision);
    ASSERT_TRUE(store.put(key, std::shared_ptr<const SparseColumns>(frame, &frame->columns), frame->state,
                          frame->contentHash));
}
void drain() {
    for (int i = 0; i < 32; ++i) QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
}
std::set<const SpanSourceBuild *> builds(const SpanSet &set, std::optional<SpanTier> tier = {}) {
    std::set<const SpanSourceBuild *> out;
    for (const auto &span : set.spans)
        if (!tier || span.rank.tier == *tier)
            for (const auto &source : span.sources)
                if (source.build) out.insert(source.build.get());
    return out;
}
bool visibleComplete(const SpanSet &set) {
    bool any = false;
    for (const auto &span : set.spans)
        if (span.rank.tier == SpanTier::Visible) {
            any = true;
            if (!span.complete) return false;
        }
    return any;
}

class SourceController : public testing::Test {
protected:
    int argc = 1;
    char name[16] = "controller";
    char *argv[2]{name, nullptr};
    QCoreApplication app{argc, argv};
    ChunkStore store;
    FakeChunkTransport transport;
    ChunkFetcher fetcher{store, transport};
    std::deque<std::function<void()>> jobs;
    std::unique_ptr<SpanSourceCache> cache;
    std::vector<std::unique_ptr<HeatmapSourceController>> charts;
    size_t answered = 0;
    std::function<void()> beforeBuild, buildCheckpoint;

    void SetUp() override {
        hourOldest = 0;
        makeCache();
        transport.goOnline();
        transport.push(availability());
        drain();
    }
    void TearDown() override {
        charts.clear();
        jobs.clear();
        cache.reset();
        drain();
    }
    size_t visibleUploadBytes(const SpanSet &set) {
        size_t bytes = 0;
        for (const auto &span : set.spans)
            if (span.rank.tier == SpanTier::Visible)
                for (const auto &source : span.sources) bytes += source.build ? source.build->uploadBytes : 0;
        return bytes;
    }
    void makeCache(size_t maxBytes = 256ull << 20, size_t maxJobs = 8) {
        SpanSourceCache::Options options;
        options.maxBytes = maxBytes;
        options.maxJobs = maxJobs;
        options.beforeBuild = [this] { if (beforeBuild) beforeBuild(); };
        options.buildCheckpoint = [this] { if (buildCheckpoint) buildCheckpoint(); };
        options.executor = [this](std::function<void()> job, int) { jobs.push_back(std::move(job)); };
        cache = std::make_unique<SpanSourceCache>(options);
    }
    SpanSourceInput input() {
        const ChunkKey key{"BTC-USD", std::string(kChunkSources[0].id), kMinuteMs, epoch / kHourMs * kHourMs};
        revise(store, key, 1);
        auto chunk = store.cached(key);
        SpanSourceInput out;
        out.key = {{key.symbol, kMinuteMs, tiles::tileOfBucket(epoch / kMinuteMs)}, key.source,
                   availableStart, availableEnd, 100, 0,
                   {{key.symbol, key.source, key.levelMs, key.startMs, chunk->generation, chunk->sealed}}};
        out.chunks.push_back(std::move(chunk));
        return out;
    }
    void runFirst() {
        ASSERT_FALSE(jobs.empty());
        auto job = std::move(jobs.front());
        jobs.pop_front();
        job();
    }
    HeatmapSourceController &chart(size_t gpuBytes = 320ull << 20, size_t estimate = 64 * 1024,
                                   size_t wave = HeatmapSourceController::Options{}.historyWaveSpans) {
        HeatmapSourceController::Options options;
        options.gpuBytes = gpuBytes;
        options.sourceEstimateBytes = estimate;
        options.historyWaveSpans = wave;
        options.capacityPollMs = 0;
        charts.push_back(std::make_unique<HeatmapSourceController>(store, fetcher, *cache, options));
        return *charts.back();
    }
    void view(HeatmapSourceController &c, int64_t tfMs = kMinuteMs) {
        c.setView("BTC-USD", tfMs, double(epoch), double(epoch + tileMs));
    }
    // Answers every outstanding request (and follow-ups); builds stay queued.
    void answerAll() {
        for (int i = 0; i < 1000; ++i) {
            drain();
            if (answered == transport.requests.size()) break;
            while (answered < transport.requests.size()) {
                const auto request = transport.requests[answered++];
                for (size_t k = 0; k < request.starts.size(); ++k) transport.reply(request.id, body(request.key(k)));
            }
        }
    }
    // Fake node frame: uploads every image of the latest snapshot and reports.
    size_t upload(HeatmapSourceController &c, size_t freeBytes) {
        std::vector<SpanSourceKey> uploaded;
        for (const auto &span : c.latestSnapshot()->spans)
            for (const auto &source : span.sources)
                if (source.build && source.build->gpu) uploaded.push_back(source.build->key);
        const size_t count = uploaded.size();
        c.capacity()->report(freeBytes, std::move(uploaded));
        c.pollCapacity();
        step();
        return count;
    }
    // One round: every outstanding request answered, then queued builds run.
    bool step() {
        drain();
        bool progressed = false;
        while (answered < transport.requests.size()) {
            const auto request = transport.requests[answered++];
            for (size_t i = 0; i < request.starts.size(); ++i) transport.reply(request.id, body(request.key(i)));
            progressed = true;
        }
        drain();
        while (!jobs.empty()) {
            auto job = std::move(jobs.front());
            jobs.pop_front();
            job();
            progressed = true;
        }
        drain();
        return progressed;
    }
    void settle() {
        for (int i = 0; i < 200 && step(); ++i) {}
        ASSERT_TRUE(jobs.empty());
        ASSERT_EQ(answered, transport.requests.size());
    }
    std::vector<ChunkKey> requestedKeys() const {
        std::vector<ChunkKey> out;
        for (const auto &r : transport.requests)
            for (size_t i = 0; i < r.starts.size(); ++i) out.push_back(r.key(i));
        return out;
    }
};

// Nothing is recorded below a minute: no span, no availability and no live average, but the
// new timeframe and the price scale are published so the chart can draw the live book.
TEST_F(SourceController, BelowAMinuteTheTimeframeIsPublishedWithoutHistory) {
    auto &c = chart();
    view(c);
    drain();
    ASSERT_GT(c.latestSnapshot()->availableEndMs, 0);
    for (const int64_t tf : {int64_t(1'000), int64_t(100), int64_t(1'000)}) {
        view(c, tf);
        drain();
        const auto set = c.latestSnapshot();
        ASSERT_EQ(set->tfMs, tf);
        EXPECT_FALSE(set->suspended);
        EXPECT_TRUE(set->priceScaleKnown);
        EXPECT_EQ(set->availableEndMs, 0);
        EXPECT_TRUE(set->resolution.columns.empty());
        EXPECT_FALSE(c.latestLive());
    }
    view(c);
    drain();
    EXPECT_GT(c.latestSnapshot()->availableEndMs, 0);
}
TEST_F(SourceController, ChunkSetAndPrefetchOrderCoverBothSourcesAndTwoTilesPerSide) {
    auto &a = chart();
    view(a);
    // Expected best fetch priority per key, from the planner.
    std::vector<SourceAvailability> sources;
    for (const auto &s : kChunkSources)
        sources.push_back({std::string(s.id), {availableStart, availableEnd, 0}});
    const auto plan = planSpans("BTC-USD", kMinuteMs, double(epoch), double(epoch + tileMs), sources);
    std::map<std::tuple<std::string, int64_t>, int> priority;
    std::set<int64_t> planned;
    for (const auto &span : plan) {
        planned.insert(span.id.tile);
        ASSERT_EQ(span.sources.size(), kChunkSources.size());
        for (const auto &source : span.sources)
            for (const auto &key : source.chunks) {
                auto &p = priority[{key.source, key.startMs}];
                p = std::max(p, span.rank.fetchPriority());
            }
    }
    const int64_t visible = tiles::tileOfBucket(epoch / kMinuteMs);
    EXPECT_EQ(planned, (std::set<int64_t>{visible - 2, visible - 1, visible, visible + 1, visible + 2}));
    // Rounds of admitted requests are in rank order: nothing in a later round
    // outranks anything in an earlier round, and the first round is the view.
    std::vector<std::pair<int, int>> rounds; // min, max priority per round
    std::set<std::string> firstRoundSources;
    for (int round = 0; round < 100; ++round) {
        drain();
        if (answered == transport.requests.size()) break;
        int lo = INT_MAX, hi = INT_MIN;
        for (size_t r = answered; r < transport.requests.size(); ++r)
            for (size_t i = 0; i < transport.requests[r].starts.size(); ++i) {
                const auto key = transport.requests[r].key(i);
                const int p = priority.at({key.source, key.startMs});
                lo = std::min(lo, p);
                hi = std::max(hi, p);
                if (rounds.empty()) firstRoundSources.insert(key.source);
            }
        rounds.push_back({lo, hi});
        step();
    }
    ASSERT_GE(rounds.size(), 2u);
    EXPECT_EQ(rounds.front().first, (SpanRank{SpanTier::Visible, 0}).fetchPriority());
    EXPECT_EQ(firstRoundSources.size(), kChunkSources.size());
    for (size_t i = 1; i < rounds.size(); ++i) EXPECT_GE(rounds[i - 1].first, rounds[i].second) << i;
    // Every planned key was requested exactly once.
    EXPECT_EQ(requestedKeys().size(), priority.size());
    settle();
    const auto snapshot = a.latestSnapshot();
    ASSERT_EQ(snapshot->spans.size(), 5u);
    for (const auto &span : snapshot->spans) {
        EXPECT_TRUE(span.complete);
        ASSERT_EQ(span.sources.size(), 2u);
        // Coarsest common tick first (fill order), whatever the source ids are.
        EXPECT_TRUE(coarse(span.sources[0].source));
        EXPECT_GT(span.sources[0].build->commonUnits, span.sources[1].build->commonUnits);
    }
}

TEST_F(SourceController, TwoChartsShareEveryChunkAndEverySpanBuild) {
    auto &a = chart();
    auto &b = chart();
    view(a);
    view(b);
    settle();
    const auto sa = a.latestSnapshot(), sb = b.latestSnapshot();
    ASSERT_EQ(sa->spans.size(), 5u);
    ASSERT_EQ(sb->spans.size(), 5u);
    std::set<std::tuple<std::string, int64_t, int64_t>> unique;
    for (const auto &key : requestedKeys()) unique.emplace(key.source, key.levelMs, key.startMs);
    EXPECT_EQ(requestedKeys().size(), unique.size());
    EXPECT_EQ(store.stats().loads, unique.size());
    EXPECT_LE(store.stats().bytes, store.stats().maxBytes);
    // One build per (span, source), and both charts publish the same objects.
    EXPECT_EQ(cache->stats().builds, 10u);
    EXPECT_EQ(builds(*sa), builds(*sb));
    EXPECT_EQ(builds(*sa).size(), 10u);
    // A tick change never rebuilds (sources are tick-free).
    a.setTickRequest(100);
    step();
    EXPECT_EQ(cache->stats().builds, 10u);
}

TEST_F(SourceController, RecentTimeframeReturnsWithoutRequestsOrBuilds) {
    auto &a = chart();
    view(a, kMinuteMs);
    settle();
    const auto oneMinute = builds(*a.latestSnapshot(), SpanTier::Visible);
    ASSERT_EQ(oneMinute.size(), 2u);
    view(a, 5 * kMinuteMs);
    settle();
    EXPECT_EQ(a.latestSnapshot()->tfMs, 5 * kMinuteMs);
    EXPECT_EQ(builds(*a.latestSnapshot(), SpanTier::RecentTf), oneMinute);
    // No CPU room beyond what the slots claim: the LRU keeps nothing else, so
    // only recent-tf retention can keep the 1m view.
    cache->setMaxBytes(cache->stats().claimedBytes);
    const auto requests = requestedKeys().size();
    // Switch back: the visible spans are published on the first reconcile,
    // before any build job runs or any chunk is answered.
    view(a, kMinuteMs);
    drain();
    EXPECT_EQ(a.latestSnapshot()->tfMs, kMinuteMs);
    EXPECT_TRUE(visibleComplete(*a.latestSnapshot()));
    EXPECT_EQ(builds(*a.latestSnapshot(), SpanTier::Visible), oneMinute);
    EXPECT_EQ(requestedKeys().size(), requests);
    settle();
    EXPECT_EQ(requestedKeys().size(), requests); // zero requests overall
}

TEST_F(SourceController, RevisionRebuildsBothChartsAffectedSpansExactlyOnce) {
    auto &a = chart();
    auto &b = chart();
    view(a);
    view(b);
    settle();
    const auto before = a.latestSnapshot();
    // A coarse chunk the visible span depends on.
    const SpanSnapshot *visible = nullptr;
    for (const auto &span : before->spans)
        if (span.rank.tier == SpanTier::Visible) visible = &span;
    ASSERT_TRUE(visible);
    const auto dependency = visible->sources[0].build->key.generations.front();
    const ChunkKey key{dependency.symbol, dependency.source, dependency.levelMs, dependency.startMs};
    std::set<const SpanSourceBuild *> affected;
    for (const auto *build : builds(*before)) {
        const auto &g = build->key.generations;
        if (std::find(g.begin(), g.end(), dependency) != g.end()) affected.insert(build);
    }
    ASSERT_GE(affected.size(), 1u);
    const auto built = cache->stats().builds;
    const auto requests = requestedKeys().size();
    const auto revised = body(key, 2);
    ASSERT_TRUE(store.put(key, std::shared_ptr<const SparseColumns>(revised, &revised->columns), revised->state,
                          revised->contentHash));
    settle();
    EXPECT_EQ(cache->stats().builds, built + affected.size());
    EXPECT_EQ(requestedKeys().size(), requests);
    const auto sa = a.latestSnapshot(), sb = b.latestSnapshot();
    EXPECT_EQ(builds(*sa), builds(*sb));
    size_t replaced = 0;
    for (const auto &span : sa->spans) {
        EXPECT_TRUE(span.complete);
        for (const auto &source : span.sources) {
            const auto old = std::find_if(before->spans.begin(), before->spans.end(),
                                          [&](const auto &s) { return s.id == span.id; });
            ASSERT_NE(old, before->spans.end());
            const auto previous = std::find_if(old->sources.begin(), old->sources.end(),
                                               [&](const auto &s) { return s.source == source.source; });
            const bool touched = affected.contains(previous->build.get());
            EXPECT_EQ(source.build != previous->build, touched);
            replaced += touched;
        }
    }
    EXPECT_EQ(replaced, affected.size());
}

TEST_F(SourceController, SuppressedPrefetchReturnsAfterCapacityEpochAndStaticViewSettles) {
    constexpr size_t estimate = 64 * 1024, spanBytes = 2 * estimate, need = spanBytes + (spanBytes + 9) / 10;
    auto &a = chart(64ull << 20, estimate);
    // The fake node has no free bytes: only the visible span is admitted.
    a.capacity()->reportFree(0);
    a.pollCapacity();
    view(a);
    settle();
    EXPECT_EQ(a.stats().suppressed, 4u);
    ASSERT_EQ(a.latestSnapshot()->spans.size(), 1u);
    EXPECT_EQ(cache->stats().builds, 2u);
    // The node uploads the view; free bytes below bytes + 10% admit nothing.
    EXPECT_EQ(upload(a, need - 1), 2u);
    settle();
    EXPECT_EQ(a.latestSnapshot()->spans.size(), 1u);
    EXPECT_EQ(cache->stats().builds, 2u);
    // A release leaves exactly bytes + 10%: only the capacity epoch changed,
    // and the nearest prefetch span returns, strictly by rank.
    a.capacity()->reportFree(need);
    a.pollCapacity();
    settle();
    const auto admitted = a.latestSnapshot();
    ASSERT_EQ(admitted->spans.size(), 2u);
    EXPECT_EQ(admitted->spans[1].rank, (SpanRank{SpanTier::Prefetch, 1}));
    EXPECT_TRUE(admitted->spans[1].complete);
    EXPECT_EQ(cache->stats().builds, 4u);
    EXPECT_EQ(a.stats().suppressed, 3u);
    size_t prefetchBytes = 0;
    for (const auto &source : admitted->spans[1].sources) prefetchBytes += source.build->uploadBytes;
    // Static view: the node uploads that span, then keeps reporting without new room.
    upload(a, need - prefetchBytes);
    const auto stable = cache->stats();
    const auto stats = a.stats();
    const auto version = a.latestSnapshot()->version;
    for (int i = 0; i < 20; ++i) {
        a.capacity()->reportFree(need - prefetchBytes);
        a.pollCapacity();
        settle();
    }
    EXPECT_EQ(cache->stats().builds, stable.builds);
    EXPECT_EQ(cache->stats().evictions, stable.evictions);
    EXPECT_EQ(a.stats().evictions, 0u);
    EXPECT_EQ(a.stats().admissions, stats.admissions);
    EXPECT_EQ(a.latestSnapshot()->version, version);
}

TEST_F(SourceController, TightGpuBudgetEvictsOnlyLowerRanks) {
    constexpr size_t estimate = 64 * 1024;
    // Room for the visible span plus one prefetch span by estimate.
    auto &a = chart(2 * 2 * estimate + 2 * estimate / 10 + 1, estimate);
    view(a);
    drain();
    const auto first = a.latestSnapshot();
    ASSERT_EQ(first->spans.size(), 2u);
    EXPECT_EQ(first->spans[1].rank, (SpanRank{SpanTier::Prefetch, 1}));
    // Pan one tile right: the old visible tile is now prefetch distance 1 and
    // the admitted set follows rank; nothing evicts the new visible span.
    a.setView("BTC-USD", kMinuteMs, double(epoch + tileMs), double(epoch + 2 * tileMs));
    drain();
    const auto panned = a.latestSnapshot();
    ASSERT_GE(panned->spans.size(), 1u);
    EXPECT_EQ(panned->spans[0].rank.tier, SpanTier::Visible);
    EXPECT_EQ(panned->spans[0].id.tile, first->spans[0].id.tile + 1);
    for (size_t i = 1; i < panned->spans.size(); ++i) EXPECT_EQ(panned->spans[i].rank.distance, 1);
}

TEST_F(SourceController, ManualReportsTheVeilAcrossTheFineBandEdge) {
    auto &a = chart();
    view(a);
    settle();
    const auto snapshot = a.latestSnapshot();
    const auto &summary = snapshot->resolution;
    EXPECT_EQ(summary.tfMs, kMinuteMs);
    EXPECT_EQ(summary.columns.size(), 5u * tiles::kTileColumns);
    const double lo = double(epoch), hi = double(epoch + tileMs);
    // Rows in view inside the fine band: $1. Beyond it: the coarse $5.
    EXPECT_TRUE(buildsInView(summary, 100, lo, hi, 96, 104));
    EXPECT_FALSE(buildsInView(summary, 100, lo, hi, 94, 104));
    EXPECT_TRUE(buildsInView(summary, 500, lo, hi, 94, 104));
    // Manual offers $1 (some loaded data builds it) and reports where it veils.
    const auto presets = manualPresetUnits(summary, 1000);
    EXPECT_EQ(presets, (std::vector<int64_t>{100, 200, 500, 1000}));
    const auto veil = veiledRanges(summary, 100, lo, hi, 94, 106);
    ASSERT_EQ(veil.size(), 2u);
    EXPECT_EQ(veil[0], (VeiledRange{epoch, epoch + tileMs, {9400, 9500}}));
    EXPECT_EQ(veil[1], (VeiledRange{epoch, epoch + tileMs, {10500, 10600}}));
    EXPECT_TRUE(veiledRanges(summary, 500, lo, hi, 94, 106).empty());
}

// The production wave admits two sources. Both workers can be occupied when
// the timeframe switches; cancellation retains their charges until acknowledgement.
TEST_F(SourceController, TimeframeSwitchCancelsTwoRunningBuilds) {
    auto &a = chart();
    view(a);
    answerAll();
    ASSERT_EQ(cache->stats().jobs, 2u);
    ASSERT_EQ(jobs.size(), 2u);
    int started = 0;
    beforeBuild = [&] {
        ++started;
        if (started == 1) {
            runFirst(); // second occupied worker
        } else if (started == 2) {
            view(a, 5 * kMinuteMs);
            EXPECT_EQ(cache->stats().jobs, 2u); // both A jobs are running
            EXPECT_EQ(cache->stats().queuedCancels, 0u);
            EXPECT_EQ(cache->stats().runningCancels, 2u);
            answerAll(); // B can enter before either cancelled worker acknowledges
            EXPECT_GT(cache->stats().jobs, 2u);
        }
    };
    runFirst();
    EXPECT_EQ(started, 2);
    drain();
    runFirst(); // first B build
    EXPECT_EQ(started, 3);
    beforeBuild = {};
    settle();
    EXPECT_EQ(a.stats().staleResults, 0u);
    EXPECT_TRUE(visibleComplete(*a.latestSnapshot()));
}

// C2: stop after composition and after image allocation. Actual chunk bodies,
// reservations, image bytes and admission must all be released, exactly once.
TEST_F(SourceController, RunningCancellationStopsAtCheckpointAndReleasesResources) {
    for (int stopAt : {2, 4}) {
        SCOPED_TRACE(stopAt);
        QObject consumer;
        auto in = input();
        const auto key = in.key;
        std::weak_ptr<const StoredChunk> chunk = in.chunks.front();
        const size_t baseline = cache->committedCpuBytes();
        const size_t chunkBytes = in.chunks.front()->bytes;
        int checkpoints = 0, completions = 0, freed = 0;
        const auto connection = QObject::connect(cache.get(), &SpanSourceCache::capacityFreed, &consumer, [&] { ++freed; });
        buildCheckpoint = [&] {
            if (++checkpoints != stopAt) return;
            cache->cancelRequests(&consumer);
            EXPECT_EQ(cache->stats().jobs, 1u);
            EXPECT_EQ(cache->stats().reservedBytes, 1234u);
            EXPECT_EQ(cache->committedCpuBytes(), baseline + chunkBytes + 1234);
            EXPECT_FALSE(chunk.expired());
        };
        ASSERT_TRUE(cache->request(std::move(in), 0, 1234, &consumer,
                                  [&](auto, auto) { ++completions; }));
        store.clear(); // only the job owns the StoredChunk now
        runFirst();
        EXPECT_EQ(checkpoints, stopAt); // the build did not proceed to the next phase
        EXPECT_TRUE(chunk.expired());
        EXPECT_EQ(cache->stats().jobs, 1u); // no early ledger release
        drain();
        EXPECT_EQ(cache->stats().jobs, 0u);
        EXPECT_EQ(cache->stats().reservedBytes, 0u);
        EXPECT_EQ(cache->committedCpuBytes(), baseline);
        EXPECT_EQ(cache->stats().liveBytes, 0);
        EXPECT_EQ(cache->stats().failures, 0u); // cancellation is not a build failure
        EXPECT_EQ(completions, 0);
        EXPECT_EQ(freed, 1);
        EXPECT_FALSE(cache->find(key));
        QObject::disconnect(connection);
        buildCheckpoint = {};
    }
}

// C3: cancellation is per consumer, including while a shared job is running.
TEST_F(SourceController, SharedRunningBuildSurvivesOneConsumersCancellation) {
    QObject a, b;
    auto in = input();
    const auto key = in.key;
    int calledA = 0, calledB = 0;
    ASSERT_TRUE(cache->request(in, 0, 100, &a, [&](auto, auto) { ++calledA; }));
    ASSERT_TRUE(cache->request(in, 0, 100, &b, [&](auto build, auto error) {
        ++calledB;
        EXPECT_TRUE(build);
        EXPECT_TRUE(error.isEmpty());
    }));
    beforeBuild = [&] { cache->cancelRequests(&a); };
    runFirst();
    beforeBuild = {};
    drain();
    EXPECT_EQ(calledA, 0);
    EXPECT_EQ(calledB, 1);
    EXPECT_TRUE(cache->find(key));
    EXPECT_EQ(cache->stats().builds, 1u);
    EXPECT_EQ(cache->stats().queuedCancels, 0u);
    EXPECT_EQ(cache->stats().runningCancels, 0u);
}

TEST_F(SourceController, SharedChartBuildsSurviveOtherChartsTimeframeSwitch) {
    auto &a = chart();
    auto &b = chart();
    view(a);
    view(b);
    answerAll();
    const auto admitted = cache->stats().builds;
    ASSERT_EQ(cache->stats().jobs, 2u);
    view(a, 5 * kMinuteMs);
    EXPECT_EQ(cache->stats().jobs, 2u); // every A key still has B's waiter
    for (size_t i = 0; i < admitted; ++i) runFirst();
    drain();
    EXPECT_TRUE(visibleComplete(*b.latestSnapshot()));
    EXPECT_EQ(a.stats().staleResults, 0u);
    settle();
    EXPECT_TRUE(visibleComplete(*a.latestSnapshot()));
}

// C4: cancelling old work does not release the already-built picture.
TEST_F(SourceController, TimeframeSwitchKeepsBuiltFallbackWhileNewBuildsWait) {
    auto &a = chart();
    view(a);
    settle();
    const auto picture = builds(*a.latestSnapshot(), SpanTier::Visible);
    ASSERT_FALSE(picture.empty());
    // Queue a revision of that picture, then leave while it is pending.
    const auto g = (*picture.begin())->key.generations.front();
    revise(store, {g.symbol, g.source, g.levelMs, g.startMs}, 2);
    drain();
    ASSERT_FALSE(jobs.empty());
    view(a, 5 * kMinuteMs);
    answerAll();
    EXPECT_EQ(builds(*a.latestSnapshot(), SpanTier::Fallback), picture);
    EXPECT_FALSE(visibleComplete(*a.latestSnapshot()));
    settle();
    EXPECT_EQ(builds(*a.latestSnapshot(), SpanTier::RecentTf), picture);
    EXPECT_TRUE(visibleComplete(*a.latestSnapshot()));
}

TEST_F(SourceController, ReturningTimeframeKeepsPendingFallbackRebuild) {
    auto &a = chart();
    view(a);
    settle();
    upload(a, 1ull << 30);
    view(a, 5 * kMinuteMs);
    drain(); // 5m chunks remain unanswered
    a.capacity()->report(1ull << 30, {}, true);
    a.pollCapacity();
    drain(); // two 1m fallback rebuilds, plus two 5m jobs using the cached first hour
    const auto pending = cache->stats().jobs;
    ASSERT_EQ(pending, 4u);
    const auto admitted = cache->stats().builds;
    view(a, kMinuteMs);
    EXPECT_EQ(cache->stats().jobs, 2u); // fallback keys survive; the 5m jobs cancel
    // Deliver before the new view's reconcile as well as across its serial.
    for (size_t i = 0; i < pending; ++i) runFirst();
    drain();
    EXPECT_TRUE(visibleComplete(*a.latestSnapshot()));
    EXPECT_EQ(a.stats().staleResults, 0u);
    settle();
    // The other four spans each need two fresh sources after loss.
    EXPECT_EQ(cache->stats().builds, admitted + 8);
}

// C5: queued, already-posted and reentrant completion removal. A replacement
// for the same key must never be erased by its cancelled predecessor.
TEST_F(SourceController, CancelledCompletionCannotConsumeSameKeyReplacement) {
    QObject consumer, otherConsumer;
    auto in = input();
    int oldCalls = 0, newCalls = 0, otherCalls = 0;
    ASSERT_TRUE(cache->request(in, 0, 100, &consumer, [&](auto, auto) { ++oldCalls; }));
    runFirst(); // completed on worker; owner-thread delivery still pending
    cache->cancelRequests(&consumer);
    ASSERT_TRUE(cache->request(in, 0, 100, &consumer, [&](auto build, auto) {
        ++newCalls;
        EXPECT_TRUE(build);
    }));
    drain(); // old completion must leave the new pending job alone
    EXPECT_EQ(cache->stats().jobs, 1u);
    const auto beforeJoin = cache->stats();
    ASSERT_TRUE(cache->request(in, 0, 100, &otherConsumer, [&](auto build, auto) {
        ++otherCalls;
        EXPECT_TRUE(build);
    }));
    EXPECT_EQ(cache->stats().builds, beforeJoin.builds);
    EXPECT_EQ(cache->stats().sharedBuilds, beforeJoin.sharedBuilds + 1);
    runFirst();
    drain();
    EXPECT_EQ(otherCalls, 1);
    EXPECT_EQ(oldCalls, 0);
    EXPECT_EQ(newCalls, 1);
    EXPECT_EQ(cache->stats().jobs, 0u);
}

TEST_F(SourceController, CompletedBuildCancelledBeforeDeliveryRemainsReusable) {
    QObject consumer;
    auto in = input();
    const auto key = in.key;
    int completions = 0;
    ASSERT_TRUE(cache->request(std::move(in), 0, 100, &consumer, [&](auto, auto) { ++completions; }));
    runFirst(); // every build phase finished; delivery is still queued
    cache->cancelRequests(&consumer);
    cache->cancelRequests(&consumer); // cancellation counts jobs, never repeated calls
    drain();
    EXPECT_EQ(completions, 0);
    EXPECT_EQ(cache->stats().queuedCancels, 0u);
    EXPECT_EQ(cache->stats().runningCancels, 1u);
    EXPECT_EQ(cache->stats().jobs, 0u);
    EXPECT_EQ(cache->stats().reservedBytes, 0u);
    EXPECT_EQ(cache->committedCpuBytes(), 0u);
    EXPECT_EQ(cache->stats().failures, 0u);
    EXPECT_EQ(cache->stats().entries, 1u);
    auto held = cache->find(key);
    ASSERT_TRUE(held); // a quick return can take the completed LRU entry
    cache->setMaxBytes(0);
    EXPECT_EQ(cache->stats().entries, 0u);
    EXPECT_EQ(cache->find(key), held); // still shared through the weak live registry
    EXPECT_EQ(cache->stats().builds, 1u);
}

TEST_F(SourceController, QueuedCancellationReleasesChunkBodiesAndNotifiesCapacity) {
    QObject consumer;
    auto in = input();
    std::weak_ptr<const StoredChunk> chunk = in.chunks.front();
    int completions = 0, capacitySignals = 0;
    ASSERT_TRUE(cache->request(std::move(in), 0, 100, &consumer, [&](auto, auto) { ++completions; }));
    store.clear(); // the queued job is now the sole owner of the body
    drain();
    ASSERT_FALSE(chunk.expired());
    QObject::connect(cache.get(), &SpanSourceCache::capacityFreed, &consumer, [&] { ++capacitySignals; });
    cache->cancelRequests(&consumer);
    EXPECT_TRUE(chunk.expired()); // must release now, without running its tombstone
    EXPECT_EQ(cache->stats().jobs, 0u);
    EXPECT_EQ(cache->committedCpuBytes(), 0u);
    EXPECT_EQ(cache->stats().queuedCancels, 1u);
    EXPECT_EQ(cache->stats().runningCancels, 0u);
    cache->cancelRequests(&consumer);
    drain();
    EXPECT_EQ(capacitySignals, 1);
    EXPECT_EQ(cache->stats().queuedCancels, 1u);
    runFirst();
    drain();
    EXPECT_EQ(completions, 0);
    EXPECT_EQ(capacitySignals, 1); // no second release from the tombstone
}

TEST_F(SourceController, QueuedCancellationRetriesAnotherChartRefusedByAdmission) {
    makeCache(256ull << 20, 1);
    auto &a = chart();
    view(a);
    answerAll();
    ASSERT_EQ(cache->stats().jobs, 1u);
    auto &b = chart();
    b.setView("BTC-USD", kMinuteMs, double(epoch + 20 * tileMs), double(epoch + 21 * tileMs));
    answerAll(); // all B inputs present, but A owns the single admission
    ASSERT_EQ(cache->stats().builds, 1u);
    ASSERT_FALSE(visibleComplete(*b.latestSnapshot()));
    const auto reconciles = b.stats().reconciles;
    a.setView("", 0, 0, 0); // cancels queued A; no worker completion to wake B
    ASSERT_EQ(cache->stats().jobs, 0u);
    drain();
    EXPECT_GT(b.stats().reconciles, reconciles);
    EXPECT_EQ(cache->stats().jobs, 1u);
    EXPECT_EQ(cache->stats().builds, 2u);
    settle();
    EXPECT_TRUE(visibleComplete(*b.latestSnapshot()));
}

TEST_F(SourceController, CompletionCanRemoveAnotherWaiterReentrantly) {
    QObject a, b;
    auto in = input();
    int calledA = 0, calledB = 0;
    ASSERT_TRUE(cache->request(in, 0, 100, &a, [&](auto, auto) {
        ++calledA;
        cache->cancelRequests(&b);
    }));
    ASSERT_TRUE(cache->request(in, 0, 100, &b, [&](auto, auto) { ++calledB; }));
    runFirst();
    drain();
    EXPECT_EQ(calledA, 1);
    EXPECT_EQ(calledB, 0);
    EXPECT_EQ(cache->stats().reservedBytes, 0u);
}

TEST_F(SourceController, CancelledQueuedClosuresOutliveControllerAndCache) {
    int started = 0;
    beforeBuild = [&] { ++started; };
    view(chart());
    answerAll();
    ASSERT_FALSE(jobs.empty());
    charts.clear();
    EXPECT_EQ(cache->stats().jobs, 0u);
    EXPECT_EQ(cache->committedCpuBytes(), 0u);
    cache.reset();
    while (!jobs.empty()) runFirst(); // no dereference of the captured, destroyed cache
    drain();
    EXPECT_EQ(started, 0);
    beforeBuild = {};
}

TEST_F(SourceController, PanKeepsStillNeededPendingKeys) {
    auto &a = chart();
    view(a);
    answerAll();
    const auto admitted = cache->stats().builds;
    // Same tile, different view bounds: all pending keys are still needed.
    a.setView("BTC-USD", kMinuteMs, double(epoch + kMinuteMs), double(epoch + tileMs - kMinuteMs));
    drain();
    EXPECT_EQ(cache->stats().builds, admitted);
    EXPECT_EQ(cache->stats().jobs, admitted);
    settle();
    EXPECT_EQ(cache->stats().builds, 10u); // five spans, two sources; none rebuilt
    EXPECT_TRUE(visibleComplete(*a.latestSnapshot()));
}

TEST_F(SourceController, OlderSerialBuildWaitersAreRemoved) {
    auto &a = chart();
    view(a, kMinuteMs);
    // Chunks arrive; the 1m builds are queued but not run.
    for (int i = 0; i < 20; ++i) {
        drain();
        if (answered == transport.requests.size()) break;
        while (answered < transport.requests.size()) {
            const auto request = transport.requests[answered++];
            for (size_t k = 0; k < request.starts.size(); ++k) transport.reply(request.id, body(request.key(k)));
        }
    }
    ASSERT_FALSE(jobs.empty());
    view(a, 5 * kMinuteMs); // new serial
    drain();
    const auto serial = a.latestSnapshot()->serial;
    settle();
    EXPECT_EQ(a.stats().staleResults, 0u);
    const auto snapshot = a.latestSnapshot();
    EXPECT_EQ(snapshot->serial, serial);
    EXPECT_EQ(snapshot->tfMs, 5 * kMinuteMs);
    for (const auto &span : snapshot->spans) EXPECT_EQ(span.id.tfMs, 5 * kMinuteMs);
    EXPECT_TRUE(visibleComplete(*snapshot));
}

TEST_F(SourceController, BuildSupersededByARevisionIsDroppedForTheNewerOne) {
    makeCache(256ull << 20, 64); // room to queue the rebuild next to the first build
    auto &a = chart();
    view(a);
    // Answer every chunk; keep the builds queued.
    for (int i = 0; i < 20; ++i) {
        drain();
        if (answered == transport.requests.size()) break;
        while (answered < transport.requests.size()) {
            const auto request = transport.requests[answered++];
            for (size_t k = 0; k < request.starts.size(); ++k) transport.reply(request.id, body(request.key(k)));
        }
    }
    ASSERT_FALSE(jobs.empty());
    const auto serial = a.latestSnapshot() ? a.latestSnapshot()->serial : 0;
    // Revise a chunk of the visible span while its first build is queued.
    const auto visible = tiles::tileOfBucket(epoch / kMinuteMs);
    const ChunkKey key{"BTC-USD", std::string(kChunkSources[0].id), kMinuteMs, epoch / kHourMs * kHourMs};
    const auto revised = body(key, 2);
    ASSERT_TRUE(store.put(key, std::shared_ptr<const SparseColumns>(revised, &revised->columns), revised->state,
                          revised->contentHash));
    settle();
    EXPECT_EQ(a.stats().staleResults, 0u);
    const auto snapshot = a.latestSnapshot();
    EXPECT_EQ(snapshot->serial, serial);
    const auto generation = store.generationOf(key);
    bool checked = false;
    for (const auto &span : snapshot->spans) {
        EXPECT_TRUE(span.complete);
        if (span.id.tile != visible) continue;
        for (const auto &source : span.sources)
            for (const auto &g : source.build->key.generations)
                if (g.source == key.source && g.startMs == key.startMs) {
                    EXPECT_EQ(g.generation, generation);
                    checked = true;
                }
    }
    EXPECT_TRUE(checked);
}

TEST_F(SourceController, BudgetsAreConfigurableAndATinyCpuTierKeepsOnlyTheView) {
    HeatmapBudgets budgets;
    budgets.cpuCeiling = 1;
    EXPECT_FALSE(HeatmapSourceController::applyBudgets(budgets, store, *cache));
    budgets.cpuCeiling = 1ull << 30;
    budgets.spanSources = 1;
    EXPECT_TRUE(HeatmapSourceController::applyBudgets(budgets, store, *cache));
    EXPECT_EQ(store.stats().maxBytes, budgets.decodedChunks);
    EXPECT_EQ(cache->maxBytes(), 1u);
    auto &a = chart();
    auto &b = chart();
    view(a);
    view(b);
    settle();
    // Visible spans always enter; prefetch has no CPU room. One shared build.
    EXPECT_EQ(cache->stats().builds, 2u);
    EXPECT_EQ(a.latestSnapshot()->spans.size(), 1u);
    EXPECT_EQ(builds(*a.latestSnapshot()), builds(*b.latestSnapshot()));
    size_t claimed = 0;
    for (const auto *build : builds(*a.latestSnapshot())) claimed += build->bytes;
    EXPECT_EQ(cache->stats().claimedBytes, claimed); // counted once for two charts
}

// A decoded budget smaller than one chunk must not refetch forever.
TEST_F(SourceController, ChunksLargerThanTheDecodedBudgetMakeProgressAcrossWaves) {
    store.setMaxBytes(1);
    auto &a = chart();
    view(a);
    settle();
    std::set<std::tuple<std::string, int64_t, int64_t>> unique;
    for (const auto &key : requestedKeys()) unique.emplace(key.source, key.levelMs, key.startMs);
    // Each wave releases sealed inputs. Hour chunks straddling two 64-minute
    // spans can be fetched again when the next span enters, at most once per
    // consumer span. Keeping them for every deferred span defeats the bound.
    EXPECT_EQ(unique.size(), 12u);
    EXPECT_EQ(requestedKeys().size(), 18u);
    EXPECT_EQ(store.stats().loads, 18u);
    for (const auto &key : requestedKeys()) {
        const auto keys = requestedKeys();
        EXPECT_LE(std::count(keys.begin(), keys.end(), key), 2);
    }
    ASSERT_EQ(a.latestSnapshot()->spans.size(), 5u);
    for (const auto &span : a.latestSnapshot()->spans) EXPECT_TRUE(span.complete);
    charts.clear(); // no chart wants them: the budget applies again
    drain();
    EXPECT_EQ(store.stats().entries, 0u);
}

// A cancelled old-serial rebuild is requested afresh on return.
TEST_F(SourceController, ReturningToATimeframeRestartsACancelledRebuild) {
    auto &a = chart();
    view(a, kMinuteMs);
    settle();
    const SpanSnapshot *visible = nullptr;
    for (const auto &span : a.latestSnapshot()->spans)
        if (span.rank.tier == SpanTier::Visible) visible = &span;
    ASSERT_TRUE(visible);
    const auto g = visible->sources[0].build->key.generations.front();
    const ChunkKey key{g.symbol, g.source, g.levelMs, g.startMs};
    revise(store, key, 2);
    drain();
    ASSERT_FALSE(jobs.empty()); // the rebuild is queued
    view(a, 5 * kMinuteMs);
    settle(); // the old-serial rebuild is cancelled; built content stays retained
    EXPECT_EQ(a.stats().staleResults, 0u);
    view(a, kMinuteMs);
    settle();
    bool checked = false;
    for (const auto &span : a.latestSnapshot()->spans) {
        if (span.rank.tier != SpanTier::Visible) continue;
        EXPECT_TRUE(span.complete);
        for (const auto &source : span.sources)
            for (const auto &gen : source.build->key.generations)
                if (gen.source == key.source && gen.startMs == key.startMs) {
                    EXPECT_EQ(gen.generation, store.generationOf(key));
                    checked = true;
                }
    }
    EXPECT_TRUE(checked);
}

// Claimed images are bounded by the CPU tier across charts.
TEST_F(SourceController, CpuTierDropsTheLowestRanksAcrossCharts) {
    size_t spanBytes = 0; // CPU size of one 1m span (both sources), measured
    {
        auto &x = chart();
        view(x);
        settle();
        for (const auto &span : x.latestSnapshot()->spans)
            if (span.rank.tier == SpanTier::Visible)
                for (const auto &source : span.sources) spanBytes += source.build->bytes;
    }
    charts.clear();
    ASSERT_GT(spanBytes, 0u);
    makeCache(spanBytes * 7 / 2); // room for 3.5 spans; no size hints yet
    // 1-byte estimates: admission cannot foresee the real size.
    auto &a = chart(320ull << 20, 1);
    auto &b = chart(320ull << 20, 1);
    view(a);
    view(b);
    settle();
    const auto stats = cache->stats();
    EXPECT_LE(stats.claimedBytes, cache->maxBytes());
    EXPECT_LE(size_t(stats.liveBytes), cache->maxBytes());
    EXPECT_GT(stats.pressureDrops, 0u);
    for (auto *c : {&a, &b}) {
        const auto snapshot = c->latestSnapshot();
        ASSERT_EQ(snapshot->spans.size(), 3u);
        EXPECT_TRUE(visibleComplete(*snapshot));
        for (const auto &span : snapshot->spans)
            if (span.rank.tier != SpanTier::Visible) EXPECT_EQ(span.rank, (SpanRank{SpanTier::Prefetch, 1}));
    }
    // Stable: size hints now keep the dropped spans out.
    const auto built = cache->stats().builds;
    a.setGpuBudget(320ull << 20);
    b.setGpuBudget(320ull << 20);
    settle();
    EXPECT_EQ(cache->stats().builds, built);
}

// Uploaded images are released and rebuilt after loss.
TEST_F(SourceController, UploadedImagesAreReleasedAndRebuiltAfterGpuLoss) {
    auto &a = chart();
    view(a);
    settle();
    EXPECT_GT(cache->stats().claimedBytes, 0u);
    EXPECT_EQ(upload(a, 1ull << 30), 10u);
    for (const auto &span : a.latestSnapshot()->spans) {
        EXPECT_TRUE(span.complete);
        for (const auto &source : span.sources) {
            ASSERT_TRUE(source.build);
            EXPECT_FALSE(source.build->gpu); // the node draws its resident copy
        }
    }
    EXPECT_EQ(cache->stats().claimedBytes, 0u);
    EXPECT_EQ(a.stats().releasedImages, 10u);
    EXPECT_EQ(cache->stats().liveBytes, 0) << "no image stays after the upload (the LRU is not shrunk)";
    const auto requests = requestedKeys().size();
    const auto built = cache->stats().builds;
    a.capacity()->report(1ull << 30, {}, true); // QRhi lost
    a.pollCapacity();
    settle();
    EXPECT_EQ(cache->stats().builds, built + 10);
    EXPECT_EQ(requestedKeys().size(), requests); // rebuilt from local chunks
    for (const auto &span : a.latestSnapshot()->spans)
        for (const auto &source : span.sources) EXPECT_TRUE(source.build && source.build->gpu);
}

// a full node (no credit) still admits prefetch on the side the view moves
// to, by evicting strictly lower-ranked prefetch left behind (the node frees
// what the snapshot stops listing). Without it the stale side kept the cap full.
TEST_F(SourceController, CreditBlockedPrefetchEvictsLowerRankedPrefetchAfterAPan) {
    constexpr size_t estimate = 1024; // below one real build: one victim makes room
    auto &a = chart(1ull << 30, estimate);
    view(a);
    settle();
    const int64_t visible = tiles::tileOfBucket(epoch / kMinuteMs);
    ASSERT_EQ(a.latestSnapshot()->spans.size(), 5u);
    upload(a, 0); // everything resident, the node full
    settle();
    // Pan two tiles left: the old visible tile is right-side prefetch at distance 2.
    a.setView("BTC-USD", kMinuteMs, double(epoch - 2 * tileMs), double(epoch - tileMs));
    settle();
    std::map<int64_t, SpanRank> ranks;
    for (const auto &span : a.latestSnapshot()->spans) ranks[span.id.tile] = span.rank;
    EXPECT_TRUE(ranks.contains(visible - 3)) << "left prefetch at distance 1 admitted";
    EXPECT_FALSE(ranks.contains(visible)) << "right prefetch at distance 2 made room";
    EXPECT_TRUE(ranks.contains(visible - 1)) << "equal rank on the right is never evicted";
    EXPECT_GT(a.stats().evictions, 0u);
}

// a source the node reports missing (its GPU cap
// evicted it after the upload, or a new node never held it) is rebuilt from the
// local chunks when the image was released; the others are untouched.
TEST_F(SourceController, MissingSourcesAreRebuiltFromLocalChunks) {
    auto &a = chart();
    view(a);
    settle();
    ASSERT_EQ(upload(a, 1ull << 30), 10u);
    const auto released = a.latestSnapshot();
    const SpanSourceKey *missing = nullptr;
    for (const auto &span : released->spans)
        if (span.rank.tier == SpanTier::Visible) missing = &span.sources.front().build->key;
    ASSERT_TRUE(missing);
    const SpanSourceKey key = *missing;
    const auto requests = requestedKeys().size();
    const auto built = cache->stats().builds;
    a.capacity()->report(1ull << 30, {}, false, {key});
    a.pollCapacity();
    settle();
    EXPECT_EQ(cache->stats().builds, built + 1) << "only the missing source rebuilt";
    EXPECT_EQ(requestedKeys().size(), requests) << "from local chunks";
    size_t withImage = 0;
    for (const auto &span : a.latestSnapshot()->spans)
        for (const auto &source : span.sources) {
            ASSERT_TRUE(source.build);
            if (source.build->gpu) {
                ++withImage;
                EXPECT_EQ(source.build->key, key);
            }
        }
    EXPECT_EQ(withImage, 1u);
}

// A build whose worker finished just before its consumer cancelled it is
// delivered after a same-key replacement was built, delivered and uploaded (two
// pool workers: the replacement's delivery overtakes it). The late build is
// redundant: it must not re-enter the LRU (a CPU image a node already uploaded)
// nor replace the replacement in the live registry.
class DeliverFirst final : public QObject {
public:
    std::function<void()> before;
    bool eventFilter(QObject *, QEvent *event) override {
        if (event->type() == QEvent::MetaCall && before) std::exchange(before, nullptr)();
        return false;
    }
};
TEST_F(SourceController, LateCancelledBuildDoesNotReAddAnUploadedImage) {
    QObject consumer, replacementConsumer;
    auto in = input();
    const auto key = in.key;
    SpanSourceBuildPtr replacement;
    int oldCalls = 0;
    ASSERT_TRUE(cache->request(in, 0, 100, &consumer, [&](auto, auto) { ++oldCalls; }));
    runFirst(); // the first build finished on its worker; its delivery is queued
    cache->cancelRequests(&consumer);
    DeliverFirst filter;
    filter.before = [&] {
        ASSERT_TRUE(cache->request(in, 0, 100, &replacementConsumer,
                                   [&](auto build, auto) { replacement = build; }));
        runFirst();
        QCoreApplication::sendPostedEvents(cache.get(), QEvent::MetaCall);
        ASSERT_TRUE(replacement);
        cache->released(key); // the node uploaded the replacement
    };
    cache->installEventFilter(&filter);
    drain();
    cache->removeEventFilter(&filter);
    ASSERT_TRUE(replacement);
    EXPECT_EQ(oldCalls, 0);
    EXPECT_EQ(cache->stats().runningCancels, 1u);
    EXPECT_EQ(cache->stats().builds, 2u);
    EXPECT_EQ(cache->stats().failures, 0u);
    EXPECT_EQ(cache->stats().jobs, 0u);
    EXPECT_EQ(cache->stats().reservedBytes, 0u);
    EXPECT_EQ(cache->stats().entries, 0u) << "the late image re-entered the LRU";
    EXPECT_EQ(cache->stats().bytes, 0u);
    EXPECT_EQ(cache->find(key), replacement) << "the live registry still shares the uploaded build";
}

// Once the node reports a source uploaded, nothing on the CPU keeps its image:
// not the slot, not the snapshot, not the span-source LRU. Every image still alive is
// claimed, and the ledger covers what is pinned: claims, reservations and the
// wanted decoded chunks. Before the fix the LRU kept every uploaded image as an
// unclaimed entry (up to the 256 MiB tier) that no ledger counted.
TEST_F(SourceController, UploadedImagesLeaveTheCacheAndTheLedgerCoversWhatStaysPinned) {
    auto &a = chart();
    view(a);
    settle();
    auto covered = [&] {
        const auto s = cache->stats();
        EXPECT_LE(s.liveBytes, int64_t(s.claimedBytes)) << "every image alive is claimed";
        EXPECT_GE(cache->committedCpuBytes(), s.claimedBytes + s.reservedBytes + store.stats().wantedBytes)
            << "the ledger covers claims, reservations and wanted chunks";
    };
    covered();
    EXPECT_GT(cache->stats().liveBytes, 0);
    EXPECT_EQ(upload(a, 1ull << 30), 10u);
    settle();
    const auto s = cache->stats();
    EXPECT_EQ(s.liveBytes, 0) << "uploaded images are gone from the CPU";
    EXPECT_EQ(s.bytes, 0u) << "the LRU keeps no uploaded image";
    EXPECT_EQ(s.claimedBytes, 0u);
    covered();
    // A second chart on the same view still shares one build per source while
    // both hold it, and releases it after its own upload.
    auto &b = chart();
    view(b);
    settle();
    EXPECT_GT(cache->stats().liveBytes, 0) << "rebuilt for the chart that has not uploaded";
    covered();
    upload(b, 1ull << 30);
    settle();
    EXPECT_EQ(cache->stats().liveBytes, 0);
    covered();
}

// A key two charts claim. Once one chart's node uploaded it, the LRU
// never keeps it, whether the other chart uploads later or closes first; its
// own reference keeps the image only while it needs it. No cache shrinking.
TEST_F(SourceController, ASharedImageUploadedByOneChartDiesWhenTheOtherLetsGo) {
    for (const bool otherUploads : {false, true}) {
        SCOPED_TRACE(otherUploads ? "the other chart uploads later" : "the other chart closes first");
        auto &a = chart();
        auto &b = chart();
        view(a);
        view(b);
        settle();
        ASSERT_GT(cache->stats().liveBytes, 0);
        EXPECT_EQ(cache->stats().builds % 10, 0u) << "one shared build per source";
        upload(a, 1ull << 30);
        settle();
        EXPECT_GT(cache->stats().liveBytes, 0) << "B still needs the image for its own upload";
        if (otherUploads) {
            upload(b, 1ull << 30);
            settle();
        } else {
            charts.pop_back(); // B closes before its upload
            drain();
            settle();
        }
        EXPECT_EQ(cache->stats().liveBytes, 0) << "the uploaded image is gone";
        EXPECT_EQ(cache->stats().bytes, 0u) << "and not in the LRU";
        charts.clear();
        drain();
    }
}

// Surviving slots take their new ranks before admission.
TEST_F(SourceController, NewlyVisibleSlotsAreNotEvictedWhenTheViewExpands) {
    constexpr size_t estimate = 64 * 1024, span = 2 * estimate, need = span + (span + 9) / 10;
    // Room for the visible span and four prefetch spans, by estimate.
    auto &a = chart(4 * span + need, estimate);
    view(a);
    drain(); // nothing answered or built: all sizes are estimates
    ASSERT_EQ(a.latestSnapshot()->spans.size(), 5u);
    const int64_t t = tiles::tileOfBucket(epoch / kMinuteMs);
    // The view grows left to four tiles: t-2 and t-1 become visible, t-3 is new.
    a.setView("BTC-USD", kMinuteMs, double(tiles::tileStartMs(t - 3, kMinuteMs)), double(tiles::tileEndMs(t, kMinuteMs)));
    drain();
    EXPECT_EQ(a.stats().evictions, 1u); // only t+2, the farthest prefetch
    std::map<int64_t, SpanRank> ranks;
    for (const auto &s : a.latestSnapshot()->spans) ranks[s.id.tile] = s.rank;
    // Visible spans rank by distance from the centre tile (t - 1).
    constexpr auto V = SpanTier::Visible;
    EXPECT_EQ(ranks, (std::map<int64_t, SpanRank>{{t - 3, {V, 2}}, {t - 2, {V, 1}}, {t - 1, {V, 0}}, {t, {V, 1}},
                                                   {t + 1, {SpanTier::Prefetch, 1}}}));
}

TEST_F(SourceController, DemotedFallbackIsEvictableInTheSameReconcile) {
    size_t oneMinute = 0, fiveMinute = 0; // GPU sizes of the visible spans, measured
    {
        auto &x = chart();
        view(x, kMinuteMs);
        settle();
        oneMinute = visibleUploadBytes(*x.latestSnapshot());
        view(x, 5 * kMinuteMs);
        settle();
        fiveMinute = visibleUploadBytes(*x.latestSnapshot());
    }
    charts.clear();
    makeCache(); // no size hints: the 5m prefetch is estimated
    constexpr size_t estimate = 1u << 20;
    const size_t need = 2 * estimate + (2 * estimate + 9) / 10;
    auto &a = chart(320ull << 20, estimate);
    a.capacity()->reportFree(1ull << 40);
    a.pollCapacity();
    view(a, kMinuteMs);
    settle();
    // Room for the 5m view and one prefetch span, but not also the 1m fallback.
    a.setGpuBudget(fiveMinute + need + oneMinute / 2);
    view(a, 5 * kMinuteMs);
    settle();
    bool prefetch = false;
    for (const auto &span : a.latestSnapshot()->spans) {
        EXPECT_EQ(span.id.tfMs, 5 * kMinuteMs) << spanTierName(span.rank.tier);
        prefetch = prefetch || span.rank.tier == SpanTier::Prefetch;
    }
    EXPECT_TRUE(prefetch);
    EXPECT_GE(a.stats().evictions, 1u);
}

// Hour chunks only inside the advertised hour interval (a backfill in progress).
TEST_F(SourceController, HourChunksStartWhereHourRollupsStart) {
    const int64_t day = (availableStart / kDayMs + 1) * kDayMs; // first day start after the oldest minute
    hourOldest = day + kDayMs;
    transport.push(availability(day + 3 * kDayMs, hourOldest, day + 2 * kDayMs));
    drain();
    auto &a = chart();
    a.setView("BTC-USD", kHourMs, double(day), double(day + 2 * kDayMs));
    settle();
    size_t hours = 0;
    for (const auto &key : requestedKeys())
        if (key.levelMs == kHourMs) {
            ++hours;
            EXPECT_GE(key.startMs, day + kDayMs);
        }
    EXPECT_GT(hours, 0u);
    // The day before the interval composes from minutes: its hours are data,
    // not recorder gaps.
    bool checked = false;
    for (const auto &column : a.latestSnapshot()->resolution.columns)
        if (column.startMs == day + 2 * kHourMs)
            for (const auto &source : column.sources)
                if (coarse(source.source)) {
                    EXPECT_EQ(source.state, BucketState::Present);
                    checked = true;
                }
    EXPECT_TRUE(checked);
}

// Builds smaller than their estimates return credit at once.
TEST_F(SourceController, SmallerBuildsReturnCreditWithoutANewNodeReport) {
    constexpr size_t estimate = 64 * 1024, span = 2 * estimate, need = span + (span + 9) / 10;
    auto &a = chart(64ull << 20, estimate);
    // One report: the view's estimate plus just under one prefetch span.
    a.capacity()->reportFree(span + need - 1);
    a.pollCapacity();
    const auto epochNow = a.capacity()->capacityEpoch.load();
    view(a);
    drain();
    EXPECT_EQ(a.latestSnapshot()->spans.size(), 1u);
    settle(); // real builds are far smaller than the estimates
    EXPECT_EQ(a.latestSnapshot()->spans.size(), 5u);
    EXPECT_EQ(a.capacity()->capacityEpoch.load(), epochNow);
}

// A refused replacement must not let the obsolete build publish.
TEST_F(SourceController, SupersededQueuedBuildReleasesAdmissionForItsReplacement) {
    makeCache(256ull << 20, 1);
    auto &a = chart();
    view(a);
    answerAll();
    ASSERT_EQ(jobs.size(), 1u); // the view's first source (queue of one)
    const ChunkKey key{"BTC-USD", std::string(kChunkSources[0].id), kMinuteMs, epoch / kHourMs * kHourMs};
    revise(store, key, 2);
    drain();
    ASSERT_EQ(cache->stats().jobs, 1u); // the replacement took the released admission slot
    ASSERT_EQ(jobs.size(), 2u); // old executor closure is an inert tombstone
    auto job = std::move(jobs.front());
    jobs.pop_front();
    job();
    drain();
    EXPECT_EQ(a.stats().staleResults, 0u);
    for (const auto &span : a.latestSnapshot()->spans)
        for (const auto &source : span.sources)
            if (source.build)
                for (const auto &g : source.build->key.generations)
                    if (g.source == key.source && g.startMs == key.startMs)
                        EXPECT_EQ(g.generation, store.generationOf(key));
    settle();
    EXPECT_TRUE(visibleComplete(*a.latestSnapshot()));
}

// Default pool path: controllers and the cache go away with builds in flight.
TEST_F(SourceController, DestructionWithBuildsInFlightOnTheRealPool) {
    struct Gate {
        std::mutex mutex;
        std::condition_variable changed;
        bool open = false;
        int entered = 0;
    } gate;
    auto waitEntered = [&] {
        std::unique_lock lock(gate.mutex);
        gate.changed.wait(lock, [&] { return gate.entered > 0; });
    };
    auto open = [&](bool value) {
        {
            std::scoped_lock lock(gate.mutex);
            gate.open = value;
            gate.entered = 0;
        }
        gate.changed.notify_all();
    };
    SpanSourceCache::Options options; // no executor: the cache's QThreadPool
    options.beforeBuild = [&] {
        std::unique_lock lock(gate.mutex);
        ++gate.entered;
        gate.changed.notify_all();
        gate.changed.wait(lock, [&] { return gate.open; });
    };
    cache = std::make_unique<SpanSourceCache>(options);
    // 1. Controllers destroyed while builds run; completions arrive afterwards.
    view(chart());
    view(chart());
    answerAll();
    waitEntered();
    charts.clear();
    open(true);
    {
        // Completions arrive as queued calls; the watchdog only guards a deadlock.
        QEventLoop loop;
        QTimer watchdog;
        watchdog.setSingleShot(true);
        QObject::connect(&watchdog, &QTimer::timeout, &loop, &QEventLoop::quit);
        QObject::connect(cache.get(), &SpanSourceCache::settled, &loop, [&] {
            if (!cache->stats().jobs) loop.quit();
        });
        watchdog.start(10'000);
        if (cache->stats().jobs) loop.exec();
    }
    ASSERT_EQ(cache->stats().jobs, 0u);
    EXPECT_EQ(cache->stats().claimedBytes, 0u);
    // 2. The cache destroyed right after its builds are released.
    open(false);
    store.clear();
    auto &c = chart();
    c.setView("BTC-USD", kMinuteMs, double(epoch + 20 * tileMs), double(epoch + 21 * tileMs));
    answerAll();
    waitEntered();
    charts.clear();
    open(true);
    cache.reset(); // joins the pool; completions queued for it are discarded
    drain();
    SUCCEED();
}

// The process-wide CPU ceiling refuses the farthest visible spans.
TEST_F(SourceController, CpuCeilingRefusesTheFarthestVisibleSpansAcrossCharts) {
    size_t spanBytes = 0; // CPU size of one built 1m span's images, measured
    {
        auto &x = chart();
        view(x);
        settle();
        for (const auto &span : x.latestSnapshot()->spans)
            if (span.rank.tier == SpanTier::Visible)
                for (const auto &source : span.sources) spanBytes += source.build->bytes;
    }
    charts.clear();
    makeCache();
    const size_t ceiling = 9 * spanBytes + spanBytes / 2;
    cache->setCpuCeiling(ceiling);
    auto &a = chart(320ull << 20, spanBytes);
    view(a);
    settle();
    auto &b = chart(320ull << 20, spanBytes);
    // A wide view: eight tiles.
    b.setView("BTC-USD", kMinuteMs, double(epoch + 12 * tileMs), double(epoch + 20 * tileMs));
    settle();
    EXPECT_LE(cache->committedCpuBytes(), ceiling);
    EXPECT_LE(store.stats().wantedBytes + cache->pinnedBytes(), ceiling);
    EXPECT_TRUE(visibleComplete(*a.latestSnapshot()));
    const auto snapshot = b.latestSnapshot();
    ASSERT_FALSE(snapshot->refused.empty());
    EXPECT_GT(snapshot->refusedBytes, 0u);
    EXPECT_EQ(b.stats().refused, snapshot->refused.size());
    const int64_t centre = tiles::tileOfBucket((epoch + 16 * tileMs) / kMinuteMs);
    int64_t farthestAdmitted = -1;
    size_t visible = 0;
    for (const auto &span : snapshot->spans)
        if (span.rank.tier == SpanTier::Visible) {
            ++visible;
            EXPECT_TRUE(span.complete);
            farthestAdmitted = std::max(farthestAdmitted, std::abs(span.id.tile - centre));
        }
    EXPECT_GE(visible, 1u);
    EXPECT_EQ(visible + snapshot->refused.size(), 8u);
    for (const auto &id : snapshot->refused) EXPECT_GE(std::abs(id.tile - centre), farthestAdmitted) << id.tile;
}

TEST_F(SourceController, LabelTierCancelsActiveQueryBeforeRefusingVisibleSpans) {
    auto &a = chart();
    a.setView("BTC-USD", kMinuteMs, double(epoch), double(epoch + 3*tileMs));
    settle();
    const auto picture = a.latestSnapshot();
    ASSERT_TRUE(visibleComplete(*picture));
    auto *query = a.cellQuery();
    LabelRequest request{1, picture->version, 0, kMinuteMs, 500, 100, epoch/kMinuteMs, 0, 64, 40, "BTC"};
    query->requestLabels(request, picture);
    settle();
    ASSERT_NE(query->latestLabels(), nullptr);
    ++request.serial;
    query->requestLabels(request, picture); // a queued/running job retains its own scratch charge
    ASSERT_EQ(jobs.size(), 1u);
    const auto before = cache->committedCpuBytes();
    size_t optionalBytes = 0;
    for (const auto *build : builds(*picture, SpanTier::Prefetch)) optionalBytes += build->bytes;
    for (const auto *build : builds(*picture, SpanTier::RecentTf)) optionalBytes += build->bytes;
    // Queue the plan before budgetsChanged's queued optional-query handler:
    // otherwise that handler masks incorrect refusal ordering in the controller.
    a.setView("BTC-USD", kMinuteMs, double(epoch)+1, double(epoch+3*tileMs)-1);
    cache->setCpuCeiling(before - optionalBytes - 1);
    QCoreApplication::sendPostedEvents(&a, QEvent::MetaCall);
    EXPECT_EQ(query->latestLabels(), nullptr) << "the controller must synchronously cancel the label tier";
    const auto after = a.latestSnapshot();
    EXPECT_TRUE(after->refused.empty());
    EXPECT_EQ(builds(*after, SpanTier::Visible), builds(*picture, SpanTier::Visible));
    EXPECT_LE(cache->committedCpuBytes(), cache->cpuCeiling());
    EXPECT_GE(cache->committedCpuBytes(), 64ull << 20) << "do not uncharge the still-running job";
    settle();
    EXPECT_EQ(query->latestLabels(), nullptr) << "the cancelled completion cannot publish";
}

TEST_F(SourceController, ASpanLargerThanTheWholeCeilingIsAdmittedAlone) {
    cache->setCpuCeiling(1);
    auto &a = chart();
    a.setView("BTC-USD", kMinuteMs, double(epoch - tileMs), double(epoch + 2 * tileMs)); // three tiles
    settle();
    const auto snapshot = a.latestSnapshot();
    ASSERT_EQ(snapshot->spans.size(), 1u);
    EXPECT_TRUE(snapshot->spans[0].complete);
    EXPECT_EQ(snapshot->spans[0].id.tile, tiles::tileOfBucket(epoch / kMinuteMs)); // the centre
    EXPECT_EQ(snapshot->refused.size(), 2u);
    EXPECT_GT(a.stats().refusals, 0u);
}

// Decoded chunks stay wanted only while a build needs them.
TEST_F(SourceController, BuiltSpansUnwantTheirSealedChunksAndGpuLossWantsThemAgain) {
    auto &a = chart();
    view(a);
    answerAll(); // chunks in, builds queued
    EXPECT_GT(store.stats().wantedBytes, 0u);
    settle();
    EXPECT_EQ(store.stats().wantedBytes, 0u); // all built; the test chunks are sealed
    EXPECT_EQ(upload(a, 1ull << 30), 10u);
    store.setMaxBytes(1); // unwanted chunks are evictable now
    EXPECT_EQ(store.stats().entries, 0u);
    const auto requests = requestedKeys().size();
    a.capacity()->report(1ull << 30, {}, true); // GPU loss
    a.pollCapacity();
    drain();
    EXPECT_GT(requestedKeys().size(), requests); // wanted again, refetched
    settle();
    for (const auto &span : a.latestSnapshot()->spans)
        for (const auto &source : span.sources) EXPECT_TRUE(source.build && source.build->gpu);
    EXPECT_EQ(store.stats().wantedBytes, 0u);
}

// A source made ready from the cache after demand was computed must not leave
// its chunks wanted (one more reconcile follows a cache hit).
// Uploaded images leave the LRU, so GPU loss rebuilds them from local chunks.
TEST_F(SourceController, LossRebuildsFromLocalChunksAndLeavesNothingWanted) {
    auto &a = chart();
    view(a);
    settle();
    upload(a, 1ull << 30); // images released, and gone from the LRU
    const auto built = cache->stats().builds;
    const auto requests = requestedKeys().size();
    a.capacity()->report(1ull << 30, {}, true);
    a.pollCapacity();
    settle();
    EXPECT_EQ(cache->stats().builds, built + 10);
    EXPECT_EQ(requestedKeys().size(), requests) << "from local chunks";
    for (const auto &span : a.latestSnapshot()->spans)
        for (const auto &source : span.sources) EXPECT_TRUE(source.build && source.build->gpu);
    EXPECT_EQ(store.stats().wantedBytes, 0u);
}

// A GPU loss rebuilds the drawn fallback, drops recent-tf.
TEST_F(SourceController, GpuLossRebuildsFallbackAndDropsReleasedRecentTimeframe) {
    auto &a = chart();
    view(a, kMinuteMs);
    settle();
    upload(a, 1ull << 30);
    view(a, 5 * kMinuteMs);
    drain(); // the 5m view is still loading: 1m is the fallback
    a.capacity()->report(1ull << 30, {}, true);
    a.pollCapacity();
    drain();
    // Run only the queued builds; the 5m chunks stay unanswered.
    while (!jobs.empty()) {
        auto job = std::move(jobs.front());
        jobs.pop_front();
        job();
        drain();
    }
    bool fallback = false;
    for (const auto &span : a.latestSnapshot()->spans) {
        if (span.id.tfMs != kMinuteMs) continue;
        EXPECT_EQ(span.rank.tier, SpanTier::Fallback);
        fallback = true;
        for (const auto &source : span.sources) EXPECT_TRUE(source.build && source.build->gpu);
    }
    EXPECT_TRUE(fallback);
    // The 5m view completes (1m becomes recent-tf); after uploads and another
    // loss, released recent-tf retention is dropped rather than rebuilt.
    settle();
    upload(a, 1ull << 30);
    a.capacity()->report(1ull << 30, {}, true);
    a.pollCapacity();
    settle();
    for (const auto &span : a.latestSnapshot()->spans) {
        EXPECT_EQ(span.id.tfMs, 5 * kMinuteMs);
        for (const auto &source : span.sources) EXPECT_TRUE(source.build && source.build->gpu);
    }
}

// An availability advance invalidates the build in flight.
TEST_F(SourceController, PlanChangeInvalidatesABuildInFlightBeforeItsNewChunkArrives) {
    const int64_t h0 = epoch / kHourMs * kHourMs;
    transport.push(availability(h0 + kHourMs));
    drain();
    auto &a = chart();
    view(a);
    answerAll(); // builds for the old plan are queued, not run
    ASSERT_FALSE(jobs.empty());
    transport.push(availability(h0 + 2 * kHourMs)); // the visible span now needs chunk h0 + 1h
    drain();
    const auto newChunk = std::find_if(transport.requests.begin() + long(answered), transport.requests.end(),
                                       [&](const auto &r) { return r.starts.front() == h0 + kHourMs; });
    ASSERT_NE(newChunk, transport.requests.end()); // requested, deliberately unanswered
    while (!jobs.empty()) {
        auto job = std::move(jobs.front());
        jobs.pop_front();
        job();
        drain();
    }
    for (const auto &span : a.latestSnapshot()->spans)
        if (span.rank.tier == SpanTier::Visible) EXPECT_FALSE(span.complete) << "an obsolete plan built as current";
    EXPECT_EQ(a.stats().staleResults, 0u);
    settle();
    EXPECT_TRUE(visibleComplete(*a.latestSnapshot()));
}

// Freed CPU wakes another chart suppressed for CPU room.
TEST_F(SourceController, FreedCpuCapacityWakesASuppressedChart) {
    auto &a = chart();
    view(a);
    settle();
    size_t spanBytes = 0;
    for (const auto &span : a.latestSnapshot()->spans)
        if (span.rank.tier == SpanTier::Visible)
            for (const auto &source : span.sources) spanBytes += source.build->bytes;
    cache->setMaxBytes(6 * spanBytes + spanBytes / 2); // A's five spans plus B's view
    step();
    auto &b = chart(320ull << 20, spanBytes / 2);
    b.setView("BTC-USD", kMinuteMs, double(epoch + 20 * tileMs), double(epoch + 21 * tileMs));
    settle();
    ASSERT_EQ(b.latestSnapshot()->spans.size(), 1u); // prefetch suppressed by A's claims
    const auto *bPtr = &b;
    charts.erase(charts.begin()); // A closes; nothing else happens
    settle();
    EXPECT_EQ(bPtr->latestSnapshot()->spans.size(), 5u);
}

// Queued work releases immediately, but a cancelled worker remains in the
// ledger until it returns and its owner-thread acknowledgement is delivered.
TEST_F(SourceController, RunningBuildsOfAClosedChartStayInTheLedger) {
    view(chart());
    answerAll();
    ASSERT_FALSE(jobs.empty());
    HeatmapSourceController *b = nullptr;
    uint64_t reconciles = 0;
    beforeBuild = [&] {
        charts.clear();
        EXPECT_EQ(cache->stats().jobs, 1u); // only this genuinely started job
        EXPECT_GT(cache->stats().reservedBytes, 0u);
        EXPECT_GT(cache->committedCpuBytes(), cache->stats().reservedBytes);
        drain(); // deliver all releases from A's queued cancels before B exists
        const size_t jobBytes = cache->committedCpuBytes();
        cache->setCpuCeiling(jobBytes); // no room beside the cancelled running job
        HeatmapSourceController::Options options;
        options.sourceEstimateBytes = 1;
        options.chunkEstimateBytes = 1; // B alone fits easily after A acknowledges
        options.capacityPollMs = 0;
        charts.push_back(std::make_unique<HeatmapSourceController>(store, fetcher, *cache, options));
        b = charts.back().get();
        b->setView("BTC-USD", kMinuteMs, double(epoch + 19 * tileMs), double(epoch + 22 * tileMs));
        drain();
        EXPECT_EQ(b->latestSnapshot()->refused.size(), 2u); // only its keeper fits
        EXPECT_GE(cache->committedCpuBytes(), jobBytes);
        reconciles = b->stats().reconciles;
    };
    runFirst();
    EXPECT_EQ(cache->stats().jobs, 1u); // acknowledgement still queued
    beforeBuild = {};
    drain(); // running completion releases capacity and wakes B without another input
    ASSERT_NE(b, nullptr);
    EXPECT_GT(b->stats().reconciles, reconciles);
    EXPECT_TRUE(b->latestSnapshot()->refused.empty());
    EXPECT_EQ(cache->stats().jobs, 0u); // B's distant chunks remain unanswered
    charts.clear();
    EXPECT_EQ(cache->committedCpuBytes(), 0u);
    settle(); // cancelled executor closures are safe no-ops
}

// Final round P1: a chart pushed over by another chart's keeper sheds its own
// lower-rank work (global relief), never below its keeper.
TEST_F(SourceController, OverCeilingMakesEarlierChartsShedDownToTheirKeepers) {
    auto &a = chart();
    view(a);
    settle();
    size_t spanBytes = 0;
    for (const auto &span : a.latestSnapshot()->spans)
        if (span.rank.tier == SpanTier::Visible)
            for (const auto &source : span.sources) spanBytes += source.build->bytes;
    const size_t ceiling = 5 * spanBytes + spanBytes / 2;
    cache->setCpuCeiling(ceiling);
    step();
    ASSERT_EQ(a.latestSnapshot()->spans.size(), 5u); // A fits with its prefetch
    auto &b = chart(320ull << 20, spanBytes / 2);
    b.setView("BTC-USD", kMinuteMs, double(epoch + 20 * tileMs), double(epoch + 21 * tileMs));
    settle();
    EXPECT_LE(cache->committedCpuBytes(), ceiling);
    EXPECT_LE(store.stats().wantedBytes + cache->pinnedBytes(), ceiling);
    EXPECT_LT(a.latestSnapshot()->spans.size(), 5u); // A shed prefetch
    EXPECT_TRUE(visibleComplete(*a.latestSnapshot()));
    EXPECT_TRUE(visibleComplete(*b.latestSnapshot()));
}

// Final round P2: a reset leaves no phantom commitment or refusal.
TEST_F(SourceController, ResetClearsTheLedgerAndTheRefusals) {
    cache->setCpuCeiling(1);
    auto &a = chart();
    a.setView("BTC-USD", kMinuteMs, double(epoch - tileMs), double(epoch + 2 * tileMs));
    settle();
    ASSERT_EQ(a.latestSnapshot()->refused.size(), 2u);
    ASSERT_GT(cache->committedCpuBytes(), 0u);
    a.setView("", 0, 0, 0); // no chart content
    drain();
    EXPECT_EQ(cache->committedCpuBytes(), 0u);
    EXPECT_TRUE(a.latestSnapshot()->refused.empty());
    EXPECT_EQ(a.stats().refused, 0u);
}

// Final round P2: a newly required chunk changes the build identity at once.
TEST_F(SourceController, ABackfilledChunkChangesTheBuildIdentityBeforeItArrives) {
    const int64_t h0 = epoch / kHourMs * kHourMs;
    // The coarse source's hour level starts long before, so the span's bounds
    // never move; only its minute history is backfilled.
    auto minutesFrom = [&](int64_t oldest) {
        auto a = availability(availableEnd, availableStart - 2 * kDayMs, availableStart);
        for (auto &source : a.sources)
            if (coarse(source.id))
                for (auto &level : source.levels)
                    if (level.levelMs == kMinuteMs) level.oldestMs = oldest;
        return a;
    };
    transport.push(minutesFrom(h0 + kHourMs));
    drain();
    auto &a = chart();
    view(a);
    answerAll(); // the visible coarse source builds from chunk h0 + 1h (queued)
    ASSERT_FALSE(jobs.empty());
    transport.push(minutesFrom(availableStart)); // backfill adds chunk h0
    drain();
    const auto held = std::find_if(transport.requests.begin() + long(answered), transport.requests.end(),
                                   [&](const auto &r) { return coarse(r.source) && r.starts.front() == h0; });
    ASSERT_NE(held, transport.requests.end()); // requested, deliberately unanswered
    while (!jobs.empty()) {
        auto job = std::move(jobs.front());
        jobs.pop_front();
        job();
        drain();
    }
    for (const auto &span : a.latestSnapshot()->spans)
        if (span.rank.tier == SpanTier::Visible) EXPECT_FALSE(span.complete) << "the old plan published as complete";
    settle();
    EXPECT_TRUE(visibleComplete(*a.latestSnapshot()));
}

// Last round A: dropping pending spans that share chunks never raises the total
// (queued jobs release their keys; shared keys keep their measured size).
TEST_F(SourceController, DroppingPendingSpansThatShareChunksNeverRaisesTheTotal) {
    makeCache(256ull << 20, 64); // every build is a queued job
    auto &a = chart();
    view(a);
    answerAll();
    ASSERT_EQ(jobs.size(), 2u);
    runFirst();
    runFirst();
    answerAll(); // next wave is optional and can shed while the built keeper remains
    ASSERT_EQ(cache->stats().jobs, 2u);
    const size_t before = cache->committedCpuBytes();
    cache->setCpuCeiling(before - 1); // force shedding
    drain();
    EXPECT_LT(a.latestSnapshot()->spans.size(), 5u); // cancellation frees enough before reaching the keeper
    EXPECT_FALSE(a.latestSnapshot()->spans.empty());
    EXPECT_LE(cache->committedCpuBytes(), cache->cpuCeiling());
    EXPECT_LT(cache->committedCpuBytes(), before);
}

// Last round A: a job and a surviving span that share chunks count them once.
TEST_F(SourceController, AJobAndASpanSharingChunksCountThemOnce) {
    makeCache(256ull << 20, 64);
    view(chart());
    answerAll();
    ASSERT_EQ(jobs.size(), 2u);
    const size_t firstChartAndJobs = cache->committedCpuBytes();
    ASSERT_GT(firstChartAndJobs, 0u);
    view(chart()); // same chunks: second chart joins, neither the chunks nor jobs count twice
    drain();
    EXPECT_EQ(cache->stats().jobs, 2u);
    EXPECT_EQ(cache->committedCpuBytes(), firstChartAndJobs);
}

// Last round B: a keeper whose jobs exist before its commit still makes the
// other charts shed.
TEST_F(SourceController, AKeeperWithJobsBeforeItsCommitStillMakesOthersShed) {
    auto &a = chart();
    view(a);
    settle();
    size_t spanBytes = 0;
    for (const auto &span : a.latestSnapshot()->spans)
        if (span.rank.tier == SpanTier::Visible)
            for (const auto &source : span.sources) spanBytes += source.build->bytes;
    const int64_t far = epoch + 20 * tileMs;
    {   // Warm B's chunks in the store (not its builds): its first pass requests jobs.
        auto &x = chart();
        x.setView("BTC-USD", kMinuteMs, double(far), double(far + tileMs));
        settle();
    }
    charts.pop_back();
    drain();
    cache->setMaxBytes(0); // no cached builds for B
    cache->setMaxBytes(256ull << 20);
    const size_t ceiling = 5 * spanBytes + spanBytes / 2;
    cache->setCpuCeiling(ceiling);
    step();
    ASSERT_EQ(a.latestSnapshot()->spans.size(), 5u);
    auto &b = chart(320ull << 20, spanBytes / 2);
    b.setView("BTC-USD", kMinuteMs, double(far), double(far + tileMs));
    settle();
    EXPECT_LT(a.latestSnapshot()->spans.size(), 5u); // A shed
    EXPECT_LE(cache->committedCpuBytes(), ceiling);
    EXPECT_TRUE(visibleComplete(*a.latestSnapshot()));
    EXPECT_TRUE(visibleComplete(*b.latestSnapshot()));
}

// Last round C: clearing failures does not change the plan identity.
TEST_F(SourceController, ClearedFailuresKeepThePlanAndTheBuild) {
    const int64_t h0 = epoch / kHourMs * kHourMs;
    const ChunkKey failing{"BTC-USD", std::string(kChunkSources[0].id), kMinuteMs, h0};
    auto &a = chart();
    view(a);
    for (int i = 0; i < 1000; ++i) { // answer everything; the failing chunk errors
        drain();
        if (answered == transport.requests.size()) break;
        while (answered < transport.requests.size()) {
            const auto request = transport.requests[answered++];
            for (size_t k = 0; k < request.starts.size(); ++k) {
                if (request.key(k) == failing) transport.error(request.id, request.key(k), QStringLiteral("build_failed"));
                else transport.reply(request.id, body(request.key(k)));
            }
        }
    }
    settle();
    const SpanSnapshot *visible = nullptr;
    for (const auto &span : a.latestSnapshot()->spans)
        if (span.rank.tier == SpanTier::Visible) visible = &span;
    ASSERT_TRUE(visible && visible->complete); // built without the failed chunk
    std::vector<const SpanSourceBuild *> built;
    for (const auto &source : visible->sources) {
        built.push_back(source.build.get());
        for (const auto &g : source.build->key.generations)
            EXPECT_FALSE(g.source == failing.source && g.startMs == failing.startMs); // really left out
    }
    const size_t requestsBefore = transport.requests.size();
    const auto builds = cache->stats().builds;
    transport.push(availability()); // clears the controller's failures; same plan
    drain();
    for (const auto &span : a.latestSnapshot()->spans) {
        if (span.rank.tier != SpanTier::Visible) continue;
        EXPECT_TRUE(span.complete) << "clearing failures invalidated the build";
        for (size_t i = 0; i < span.sources.size(); ++i) EXPECT_EQ(span.sources[i].build.get(), built[i]);
    }
    EXPECT_EQ(cache->stats().builds, builds);
    EXPECT_TRUE(jobs.empty());
    // The failure retry is separate: the chunk is requested again.
    bool retried = false;
    for (size_t r = requestsBefore; r < transport.requests.size(); ++r)
        for (size_t k = 0; k < transport.requests[r].starts.size(); ++k)
            retried = retried || transport.requests[r].key(k) == failing;
    EXPECT_TRUE(retried);
}

// Two CPU-suppressed charts share pending chunks with different size hints:
// the ledger must settle, not bounce between the hints forever.
TEST_F(SourceController, SharedPendingChunksWithDifferentHintsSettle) {
    auto &a = chart();
    view(a);
    settle(); // A measured its chunks: its hints are their real (small) sizes
    upload(a, 1ull << 30);
    store.setMaxBytes(1); // the (unwanted, sealed) chunks leave the store
    ASSERT_EQ(store.stats().entries, 0u);
    a.capacity()->report(1ull << 30, {}, true); // GPU loss: A wants its chunks again
    a.pollCapacity();
    auto &b = chart(); // the same view without hints: 4 MiB estimates
    view(b);
    cache->setCpuCeiling(1); // both shed down to their keepers (CPU-suppressed)
    for (int i = 0; i < 5; ++i) drain(); // the chunk requests stay unanswered
    ASSERT_GT(transport.requests.size(), answered);
    const auto ra = a.stats().reconciles, rb = b.stats().reconciles;
    for (int i = 0; i < 5; ++i) drain();
    EXPECT_EQ(a.stats().reconciles, ra);
    EXPECT_EQ(b.stats().reconciles, rb);
}

// Compare every byte submitted to the GPU, plus its scalar interpretation.
// GpuSource::id is a process-unique allocation identity, not upload content.
void sameGpuSource(const gpu::GpuSource &a, const gpu::GpuSource &b) {
    EXPECT_EQ(a.symbol, b.symbol);
    EXPECT_EQ(a.layer, b.layer);
    EXPECT_EQ(a.tfMs, b.tfMs);
    EXPECT_EQ(a.firstBucket, b.firstBucket);
    EXPECT_EQ(a.availableFirstBucket, b.availableFirstBucket);
    EXPECT_EQ(a.availableEndBucket, b.availableEndBucket);
    EXPECT_EQ(a.clipPriceLo, b.clipPriceLo);
    EXPECT_EQ(a.clipPriceHi, b.clipPriceHi);
    EXPECT_EQ(a.priceScale, b.priceScale);
    EXPECT_EQ(a.ticks, b.ticks);
    EXPECT_EQ(a.bucketSlots, b.bucketSlots);
    EXPECT_EQ(a.columnGroups, b.columnGroups);
    ASSERT_EQ(a.groups.size(), b.groups.size());
    EXPECT_EQ(std::memcmp(a.groups.data(), b.groups.data(), a.groups.size() * sizeof(gpu::GroupMeta)), 0);
    EXPECT_EQ(a.runs, b.runs);
    EXPECT_EQ(a.rowIndex, b.rowIndex);
    EXPECT_EQ(a.entries, b.entries);
    EXPECT_EQ(a.wide, b.wide);
    EXPECT_EQ(a.entryCount, b.entryCount);
    EXPECT_EQ(a.entryPageShift, b.entryPageShift);
    EXPECT_TRUE(a.coveredPriceLo == b.coveredPriceLo || (std::isnan(a.coveredPriceLo) && std::isnan(b.coveredPriceLo)));
    EXPECT_TRUE(a.coveredPriceHi == b.coveredPriceHi || (std::isnan(a.coveredPriceHi) && std::isnan(b.coveredPriceHi)));
    EXPECT_EQ(a.bytes(), b.bytes());
}

TEST_F(SourceController, IncrementalHoursMatchAllAtOnceGpuBytesWithGapsAndOpenTail) {
    for (const auto tf : {5 * kMinuteMs, 15 * kMinuteMs}) for (bool wide : {false, true})
        for (bool missingTail : {false, true}) {
            SCOPED_TRACE(tf);
            SCOPED_TRACE(wide);
            SCOPED_TRACE(missingTail);
            store.clear();
            SpanSourceInput all;
            all.key = {{"BTC-USD", tf, tiles::tileOfBucket(epoch / tf)}, std::string(kChunkSources[0].id)};
            const auto start = all.key.span.startMs(), end = all.key.span.endMs();
            all.key.availableStartMs = start;
            all.key.availableEndMs = end - 7 * kMinuteMs;
            int hour = 0;
            for (auto t = start / kHourMs * kHourMs; t < end; t += kHourMs, ++hour) {
                if (hour == 2) continue; // a failed/missing scan must stay loading
                ChunkKey key{"BTC-USD", all.key.source, kMinuteMs, t};
                auto frame = std::make_shared<ChunkFrame>(*body(key));
                const auto cutoff = std::min(t + kHourMs, all.key.availableEndMs);
                frame->state = {cutoff == t + kHourMs, cutoff, 1};
                frame->columns.scannedRanges = {{t, cutoff}};
                std::erase_if(frame->columns.columns, [&](const auto &c) {
                    return c.bucketStartMs >= cutoff || (hour == 1 && c.bucketStartMs < t + tf);
                }); // scanned gap with no columns
                for (auto &column : frame->columns.columns) {
                    auto &n = column.native.front();
                    const auto minute = (column.bucketStartMs - t) / kMinuteMs;
                    n.entries[0].code = recording::encodeSize(1.001 + double(minute % 7) / 11.0);
                    const uint32_t row = wide ? 70000 : 7;
                    n.entries.push_back({row | (1u << 31), recording::encodeSize(3.007 + double(minute % 3) / 7.0)});
                    n.entryCoveredMs = {uint64_t(kMinuteMs), uint64_t(kMinuteMs / 2)};
                    n.coverage[0] = {{n.baseRow, n.baseRow + row, uint64_t(kMinuteMs)}};
                    n.coverage[1] = {{n.baseRow, n.baseRow + row, uint64_t(kMinuteMs / 2)}};
                    if (minute % 3 == 1) n.grid.configHash = 2; // mixed native groups
                }
                auto chunk = store.put(key, std::shared_ptr<const SparseColumns>(frame, &frame->columns),
                                       frame->state, 1);
                ASSERT_TRUE(chunk);
                all.chunks.push_back(chunk);
                all.key.generations.push_back({key.symbol, key.source, key.levelMs, key.startMs,
                                               chunk->generation, chunk->sealed});
            }
            const auto reference = buildSpanSource(all);
            ASSERT_TRUE(reference && reference->gpu);
            SpanSourceBuildPtr prefix;
            for (size_t i = 0; i < all.chunks.size(); ++i) {
                SpanSourceInput next;
                next.key = all.key;
                next.key.generations.resize(i + 1);
                next.key.progressEndMs = i + 1 == all.chunks.size() && !missingTail
                    ? 0 : all.chunks[i]->key.startMs + kHourMs;
                next.chunks = {all.chunks[i]};
                next.prefix = prefix;
                prefix = buildSpanSource(next);
                ASSERT_TRUE(prefix);
                if (next.key.progressEndMs) {
                    EXPECT_FALSE(prefix->gpu);
                    ASSERT_EQ(prefix->pieces.size(), i + 1);
                    for (const auto &column : prefix->pieces.back()->columns)
                        for (const auto &native : column.native) EXPECT_FALSE(native.numerators.empty());
                }
            }
            if (missingTail) prefix = buildSpanSource({all.key, {}, prefix});
            ASSERT_TRUE(prefix->gpu);
            EXPECT_EQ(prefix->key, reference->key);
            EXPECT_EQ(prefix->completeEndMs, reference->completeEndMs);
            EXPECT_EQ(prefix->commonUnits, reference->commonUnits);
            EXPECT_EQ(prefix->resolution, reference->resolution);
            sameGpuSource(*prefix->gpu, *reference->gpu);
        }
}

// Restrict availability to exactly one 16-hour tile, avoiding prefetch and live
// demand in the instrumented working-set checks.
ChunkAvailability historyAvailability(const std::string &symbol, int64_t start, int spans = 1) {
    auto a = availability();
    a.symbol = symbol;
    for (auto &source : a.sources)
        source.levels = {{kMinuteMs, kHourMs, start + spans * 16 * kHourMs, start, start + spans * 16 * kHourMs}};
    return a;
}

ChunkFramePtr studyBody(const ChunkKey &key, bool eth = false) {
    auto frame = std::make_shared<ChunkFrame>(*body(key));
    // BTC: ~0.91 MB near + ~8.60 MB deep per hour, ~152 MB per tile.
    // ETH: ~44.7 MB decoded across sixteen hours, before its ~4.9 MB image.
    const uint32_t entries = eth ? (coarse(key.source) ? 4600 : 1150) : (coarse(key.source) ? 17900 : 1900);
    for (auto &column : frame->columns.columns) {
        auto &n = column.native.front();
        n.baseRow = 0;
        n.entries.clear();
        n.entries.reserve(entries);
        for (uint32_t row = 0; row < entries; ++row) n.entries.push_back({row, recording::encodeSize(2.01)});
        n.coverage[0] = {{0, entries - 1, uint64_t(kMinuteMs)}};
        n.coverage[1] = n.coverage[0];
    }
    return frame;
}

TEST_F(SourceController, IncrementalHistoryPinsTwoHoursWithLookAheadAndSharesProgressAcrossCharts) {
    constexpr auto tf = 15 * kMinuteMs;
    const auto start = epoch / (64 * tf) * (64 * tf);
    transport.push(historyAvailability("BTC-USD", start));
    store.setMaxBytes(1); // each released hour must actually become evictable
    auto &a = chart(320ull << 20, 8ull << 20, 1);
    auto &b = chart(320ull << 20, 8ull << 20, 1);
    a.setView("BTC-USD", tf, double(start), double(start + 16 * kHourMs));
    size_t peak = 0;
    std::vector<std::weak_ptr<const SparseColumns>> bodies;
    for (int round = 0; round < 80; ++round) {
        if (round == 3) b.setView("BTC-USD", tf, double(start), double(start + 16 * kHourMs));
        drain();
        while (answered < transport.requests.size()) {
            const auto request = transport.requests[answered++];
            for (size_t i = 0; i < request.starts.size(); ++i) {
                auto frame = studyBody(request.key(i));
                bodies.emplace_back(std::shared_ptr<const SparseColumns>(frame, &frame->columns));
                transport.reply(request.id, std::move(frame));
            }
        }
        drain();
        peak = std::max(peak, store.stats().wantedBytes);
        EXPECT_GE(cache->committedCpuBytes(), store.stats().wantedBytes + cache->pinnedBytes());
        EXPECT_LE(store.stats().wantedBytes, 20ull << 20);
        while (!jobs.empty()) runFirst();
        drain();
        if (round >= 3 && visibleComplete(*a.latestSnapshot()) && visibleComplete(*b.latestSnapshot())) break;
    }
    EXPECT_GT(peak, 18ull << 20);
    EXPECT_LE(peak, 20ull << 20);
    EXPECT_TRUE(visibleComplete(*a.latestSnapshot()));
    EXPECT_TRUE(visibleComplete(*b.latestSnapshot()));
    EXPECT_EQ(builds(*a.latestSnapshot()), builds(*b.latestSnapshot()));
    EXPECT_EQ(cache->stats().builds, 32u); // two sources, sixteen shared hour jobs
    EXPECT_EQ(requestedKeys().size(), 32u);
    EXPECT_EQ(store.stats().wantedBytes, 0u);
    EXPECT_EQ(store.stats().entries, 0u);
    for (const auto &weak : bodies) EXPECT_TRUE(weak.expired());
}

TEST_F(SourceController, IncrementalCancellationKeepsPrefixAndInputChargedUntilAcknowledged) {
    constexpr auto tf = 15 * kMinuteMs;
    const auto start = epoch / (64 * tf) * (64 * tf);
    transport.push(historyAvailability("BTC-USD", start));
    store.setMaxBytes(1);
    auto &a = chart(320ull << 20, 65536, 1);
    a.setView("BTC-USD", tf, double(start), double(start + 16 * kHourMs));
    answerAll();
    ASSERT_EQ(jobs.size(), 2u);
    runFirst();
    runFirst();
    drain(); // prefixes exist, next hour is requested
    answerAll();
    ASSERT_GT(cache->stats().claimedBytes, 0u);
    std::vector<std::weak_ptr<const StoredChunk>> pinned;
    size_t during = 0;
    beforeBuild = [&] {
        for (const auto &k : requestedKeys()) if (auto chunk = store.cached(k)) pinned.push_back(chunk);
        a.suspend("BTC-USD", tf);
        during = cache->committedCpuBytes();
        EXPECT_GT(during, 0u);
        EXPECT_GT(cache->stats().claimedBytes, 0u); // the running job owns its prefix
        EXPECT_TRUE(std::any_of(pinned.begin(), pinned.end(), [](const auto &p) { return !p.expired(); }));
    };
    runFirst();
    beforeBuild = {};
    EXPECT_EQ(cache->committedCpuBytes(), during);
    for (const auto &p : pinned) EXPECT_TRUE(p.expired());
    drain();
    while (!jobs.empty()) runFirst(); // cancelled queued closures
    EXPECT_EQ(cache->stats().jobs, 0u);
    EXPECT_EQ(cache->stats().claimedBytes, 0u);
    EXPECT_EQ(cache->stats().reservedBytes, 0u);
    EXPECT_EQ(cache->committedCpuBytes(), 0u);
    EXPECT_EQ(store.stats().wantedBytes, 0u);
}

TEST_F(SourceController, IncrementalOpenHourRevisionRebuildsWithEvictedSealedInputs) {
    constexpr auto tf = 15 * kMinuteMs;
    const auto start = epoch / (64 * tf) * (64 * tf);
    transport.push(historyAvailability("BTC-USD", start));
    store.setMaxBytes(1);
    auto &a = chart(320ull << 20, 65536, 1);
    a.setView("BTC-USD", tf, double(start), double(start + 16 * kHourMs));
    const ChunkKey open{"BTC-USD", std::string(kChunkSources[0].id), kMinuteMs, start + 15 * kHourMs};
    for (int round = 0; round < 80; ++round) {
        drain();
        while (answered < transport.requests.size()) {
            const auto request = transport.requests[answered++];
            for (size_t i = 0; i < request.starts.size(); ++i) {
                auto frame = std::make_shared<ChunkFrame>(*body(request.key(i)));
                if (frame->key == open) frame->state.sealed = false;
                transport.reply(request.id, frame);
            }
        }
        drain();
        while (!jobs.empty()) runFirst();
        drain();
        if (visibleComplete(*a.latestSnapshot())) break;
    }
    ASSERT_TRUE(visibleComplete(*a.latestSnapshot()));
    ASSERT_TRUE(store.cached(open));
    EXPECT_EQ(store.stats().entries, 1u);
    const auto before = a.latestSnapshot();
    const auto revision = std::make_shared<ChunkFrame>(*body(open, 2));
    revision->state.sealed = false;
    store.put(open, std::shared_ptr<const SparseColumns>(revision, &revision->columns), revision->state, 2);
    settle();
    ASSERT_TRUE(visibleComplete(*a.latestSnapshot()));
    EXPECT_NE(spanContentId(before->spans.front()), spanContentId(a.latestSnapshot()->spans.front()));
    EXPECT_EQ(store.stats().entries, 1u);
    EXPECT_GT(store.stats().wantedBytes, 0u);
}

TEST_F(SourceController, ColdEthHistoryFitsAndWavesBoundProjectedCommitment) {
    constexpr auto tf = 15 * kMinuteMs;
    const auto start = epoch / (64 * tf) * (64 * tf);
    transport.push(historyAvailability("ETH-USD", start, 8));
    cache->setCpuCeiling(64ull << 20); // the study's ~47 MiB tile fits; 144 MiB does not
    auto &a = chart(320ull << 20, 8ull << 20, 1);
    a.setView("ETH-USD", tf, double(start), double(start + 8 * 16 * kHourMs));
    drain();
    EXPECT_TRUE(a.latestSnapshot()->refused.empty());
    EXPECT_LE(cache->committedCpuBytes(), 48ull << 20); // two sources: two hours + prefix + image each
    EXPECT_EQ(a.latestSnapshot()->spans.size(), 8u);
    size_t peak = cache->committedCpuBytes();
    for (int round = 0; round < 160; ++round) {
        drain();
        while (answered < transport.requests.size()) {
            const auto request = transport.requests[answered++];
            for (size_t i = 0; i < request.starts.size(); ++i) transport.reply(request.id, studyBody(request.key(i), true));
        }
        drain();
        peak = std::max(peak, cache->committedCpuBytes());
        EXPECT_TRUE(a.latestSnapshot()->refused.empty());
        EXPECT_LE(store.stats().wantedBytes, 6ull << 20);
        while (!jobs.empty()) runFirst();
        drain();
        // Upload promptly: only one span's construction should be projected at
        // once, regardless of the width of the view.
        std::vector<SpanSourceKey> uploaded;
        for (const auto &span : a.latestSnapshot()->spans)
            for (const auto &source : span.sources)
                if (source.build && source.build->gpu) uploaded.push_back(source.build->key);
        a.capacity()->report(320ull << 20, std::move(uploaded));
        a.pollCapacity();
        if (visibleComplete(*a.latestSnapshot())) break;
    }
    EXPECT_TRUE(visibleComplete(*a.latestSnapshot()));
    EXPECT_LE(peak, 48ull << 20);
    const ChunkKey unseen{"ETH-USD", std::string(kChunkSources[1].id), kMinuteMs, start - kHourMs};
    EXPECT_GT(store.estimatedBytes(unseen), 0u);
    EXPECT_LT(store.estimatedBytes(unseen), 3ull << 20);
    EXPECT_EQ(store.estimatedBytes({"BTC-USD", unseen.source, unseen.levelMs, unseen.startMs}), 0u);
}


TEST_F(SourceController, HistoryEstimatesLearnBySymbolSourceAndLevelButChargeLargerArrivals) {
    const ChunkKey known{"ETH-USD", std::string(kChunkSources[1].id), kMinuteMs, epoch / kHourMs * kHourMs};
    const auto frame = studyBody(known, true);
    const auto chunk = store.put(known, std::shared_ptr<const SparseColumns>(frame, &frame->columns), frame->state, 1);
    ASSERT_TRUE(chunk);
    const ChunkKey unseen{known.symbol, known.source, known.levelMs, known.startMs + kHourMs};
    EXPECT_EQ(store.estimatedBytes(unseen), chunk->bytes);
    EXPECT_EQ(store.estimatedBytes({known.symbol, known.source, kHourMs, unseen.startMs}), 0u);
    EXPECT_EQ(store.estimatedBytes({"BTC-USD", known.source, known.levelMs, unseen.startMs}), 0u);
    QObject consumer;
    ASSERT_TRUE(cache->tryCommitQuery(&consumer, {{unseen, store.estimatedBytes(unseen), false}}, 0));
    const auto largerFrame = studyBody(unseen);
    const auto larger = store.put(unseen, std::shared_ptr<const SparseColumns>(largerFrame, &largerFrame->columns),
                                  largerFrame->state, 1);
    ASSERT_GT(larger->bytes, chunk->bytes);
    ASSERT_TRUE(cache->tryCommitQuery(&consumer, {{unseen, larger->bytes, true}}, 0));
    EXPECT_EQ(cache->committedCpuBytes(), larger->bytes);
    QObject otherConsumer;
    ASSERT_TRUE(cache->tryCommitQuery(&otherConsumer, {{unseen, chunk->bytes, true}}, 0));
    EXPECT_EQ(cache->committedCpuBytes(), larger->bytes) << "a smaller revision cannot uncharge a larger held input";
    cache->releaseQuery(&otherConsumer);
    cache->releaseQuery(&consumer);
    EXPECT_EQ(cache->committedCpuBytes(), 0u);
    auto in = input();
    const auto key = in.key;
    SpanSourceBuildPtr built;
    ASSERT_TRUE(cache->request(std::move(in), 0, 1, &consumer, [&](auto b, auto) { built = std::move(b); }));
    runFirst();
    drain();
    ASSERT_TRUE(built);
    const SpanId next{key.span.symbol, key.span.tfMs, key.span.tile + 1};
    EXPECT_EQ(cache->hint(next, key.source, true).bytes, built->bytes);
    EXPECT_EQ(cache->hint(next, key.source).uploadBytes, 0u); // GPU credit keeps per-span estimates
    EXPECT_EQ(cache->hint({"ETH-USD", next.tfMs, next.tile}, key.source, true).bytes, 0u);
}


TEST_F(SourceController, FailedChunkWaveDoesNotBlockTheNextVisibleSpan) {
    auto &a = chart(320ull << 20, 65536, 1);
    a.setView("BTC-USD", kMinuteMs, double(epoch), double(epoch + 8 * tileMs));
    drain();
    ASSERT_FALSE(transport.requests.empty());
    const auto firstWave = transport.requests;
    answered = firstWave.size();
    for (const auto &request : firstWave)
        for (size_t i = 0; i < request.starts.size(); ++i)
            transport.error(request.id, request.key(i), QStringLiteral("build_failed"));
    drain();
    EXPECT_GT(transport.requests.size(), answered) << "an exhausted wave must yield to later spans";
    settle();
    EXPECT_FALSE(builds(*a.latestSnapshot(), SpanTier::Visible).empty());
}


TEST_F(SourceController, RandomizedHourlyCompositionMatchesWholeSpan) {
    std::mt19937_64 rng(20261213);
    auto pick = [&](uint64_t n) { return n ? rng() % n : 0; };
    uint64_t hash = 100;
    int compared = 0, skipped = 0;
    constexpr int gen = 63;
    for (int iter = 0; iter < 400; ++iter)
        for (const int64_t tf : {2 * kMinuteMs, 3 * kMinuteMs, 5 * kMinuteMs, 10 * kMinuteMs, 15 * kMinuteMs,
                                 20 * kMinuteMs, 30 * kMinuteMs, kHourMs}) {
            SCOPED_TRACE(iter);
            SCOPED_TRACE(tf);
            store.clear();
            const bool isCoarse = pick(2);
            const std::string source(isCoarse ? kChunkSources.back().id : kChunkSources.front().id);
            SpanSourceInput all;
            all.key = {{"BTC-USD", tf, tiles::tileOfBucket(epoch / tf) + int64_t(pick(5))}, source};
            const auto start = all.key.span.startMs(), end = all.key.span.endMs();
            all.key.availableStartMs = start + int64_t(pick(3)) * 7 * kMinuteMs;
            all.key.availableEndMs = end - int64_t(pick(3)) * 11 * kMinuteMs;
            std::vector<int64_t> hours;
            for (auto t = recording::floorDiv(start, kHourMs) * kHourMs; t < end; t += kHourMs) hours.push_back(t);
            if (hours.size() > 8 && pick(2)) hours.resize(4 + pick(5)); // keep runtime bounded sometimes
            std::vector<std::shared_ptr<const StoredChunk>> perHour(hours.size());
            for (size_t h = 0; h < hours.size(); ++h) {
                const auto t = hours[h];
                if (pick(8) == 0) continue; // failed hour
                ChunkKey key{"BTC-USD", source, kMinuteMs, t};
                auto frame = std::make_shared<ChunkFrame>(*body(key));
                // random scanned minutes, coalesced, non-adjacent
                std::vector<bool> scanned(60, true);
                const int mode = (gen & 32) ? int(pick(4)) : 0;
                if (mode == 1) for (int m = 0; m < 60; ++m) scanned[m] = pick(10) != 0;
                if (mode == 2) { const int a = int(pick(60)), b = int(pick(60)); for (int m = std::min(a, b); m <= std::max(a, b); ++m) scanned[m] = false; }
                int cutoffMin = 60;
                const bool open = h + 1 == hours.size() && pick(2);
                if (open) { cutoffMin = int(pick(60)); for (int m = cutoffMin; m < 60; ++m) scanned[m] = false; }
                frame->columns.scannedRanges.clear();
                for (int m = 0; m < 60; ++m) if (scanned[m]) {
                    const auto ms = t + m * kMinuteMs;
                    if (!frame->columns.scannedRanges.empty() && frame->columns.scannedRanges.back().endMs == ms)
                        frame->columns.scannedRanges.back().endMs = ms + kMinuteMs;
                    else frame->columns.scannedRanges.push_back({ms, ms + kMinuteMs});
                }
                frame->state = {!open, open ? t + cutoffMin * kMinuteMs : t + kHourMs, 1};
                std::erase_if(frame->columns.columns, [&](const auto &c) {
                    const int m = int((c.bucketStartMs - t) / kMinuteMs);
                    return !scanned[m] || pick(9) == 0; // scanned recorder gap
                });
                for (auto &column : frame->columns.columns) {
                    auto &n = column.native.front();
                    const bool wideRows = (gen & 1) && pick(6) == 0;
                    const uint32_t rows = wideRows ? 70000 : 40;
                    n.coverage[0] = {{n.baseRow, n.baseRow + rows, uint64_t(kMinuteMs)}};
                    n.coverage[1] = n.coverage[0];
                    n.entries.clear();
                    n.entryCoveredMs.clear();
                    uint32_t row = 0;
                    const int count = 1 + int(pick(6));
                    for (int e = 0; e < count; ++e) {
                        row += uint32_t(pick(wideRows ? 20000 : 6));
                        if (row > rows) break;
                        const bool bid = pick(2), both = pick(3) == 0;
                        if (bid || both) n.entries.push_back({row, recording::encodeSize(0.5 + double(pick(100000)) / 997.0)});
                        if (!bid || both) n.entries.push_back({row | (1u << 31), recording::encodeSize(0.5 + double(pick(100000)) / 991.0)});
                        ++row;
                    }
                    if ((gen & 2) && pick(3) == 0) { // partially covered runs / entries
                        n.coverage[1] = {{n.baseRow, n.baseRow + rows / 2, uint64_t(kMinuteMs)},
                                         {n.baseRow + rows / 2 + 2, n.baseRow + rows, uint64_t(kMinuteMs / 3)}};
                        for (size_t e = 0; e < n.entries.size(); ++e)
                            n.entryCoveredMs.push_back(n.entries[e].isAsk() ? uint64_t(kMinuteMs / 3) : uint64_t(kMinuteMs));
                    }
                    if ((gen & 4) && pick(5) == 0) { // partial minute
                        const uint64_t obs = 1000 * (1 + pick(59));
                        column.observedMs = obs;
                        column.flags |= recording::kPartial;
                        n.observedMs = obs;
                        for (auto &side : n.coverage) for (auto &run : side) run.coveredMs = std::min(run.coveredMs, obs);
                        for (auto &c : n.entryCoveredMs) c = std::min(c, obs);
                    } else if ((gen & 8) && pick(5) == 0) { // two native constituents, split time
                        auto second = n;
                        n.observedMs = 20000; second.observedMs = 40000;
                        for (auto *x : {&n, &second}) {
                            for (auto &side : x->coverage) for (auto &run : side) run.coveredMs = std::min(run.coveredMs, x->observedMs);
                            for (auto &c : x->entryCoveredMs) c = std::min(c, x->observedMs);
                        }
                        if (pick(2)) second.grid.configHash = 7;
                        else { second.grid.rowTickUnits *= 2; second.baseRow /= 2; for (auto &side : second.coverage) for (auto &run : side) { run.lo = second.baseRow; run.hi = second.baseRow + 20; }
                               second.coverage[1].resize(1); second.entries.resize(std::min<size_t>(second.entries.size(), 1)); second.entryCoveredMs.resize(std::min<size_t>(second.entryCoveredMs.size(), second.entries.size()));
                               if (!second.entries.empty()) second.entries[0].rowSide &= (1u << 31) | 0xf; }
                        column.native.push_back(std::move(second));
                    }
                    if ((gen & 16) && pick(4) == 0) column.native.front().grid.configHash = 2;
                }
                std::shared_ptr<const StoredChunk> chunk;
                try {
                    chunk = store.put(key, std::shared_ptr<const SparseColumns>(frame, &frame->columns), frame->state, ++hash);
                } catch (const std::exception &e) { ADD_FAILURE() << "generator made invalid chunk: " << e.what(); continue; }
                ASSERT_TRUE(chunk);
                perHour[h] = chunk;
                all.chunks.push_back(chunk);
                all.key.generations.push_back({key.symbol, key.source, key.levelMs, key.startMs, chunk->generation, chunk->sealed});
            }
            std::sort(all.key.generations.begin(), all.key.generations.end());
            SpanSourceBuildPtr reference;
            std::string refError;
            try { reference = buildSpanSource(all); } catch (const std::exception &e) { refError = e.what(); }
            SpanSourceBuildPtr prefix;
            std::string incError;
            try {
                SpanSourceKey key = all.key;
                key.generations.clear();
                for (size_t h = 0; h < hours.size(); ++h) {
                    SpanSourceInput next;
                    if (perHour[h]) {
                        const auto &k = perHour[h]->key;
                        key.generations.push_back({k.symbol, k.source, k.levelMs, k.startMs, perHour[h]->generation, perHour[h]->sealed});
                        next.chunks = {perHour[h]};
                    }
                    key.progressEndMs = h + 1 == hours.size() ? 0 : hours[h] + kHourMs;
                    std::sort(key.generations.begin(), key.generations.end());
                    next.key = key;
                    next.prefix = prefix;
                    prefix = buildSpanSource(next);
                    if (!prefix) break;
                }
            } catch (const std::exception &e) { incError = e.what(); }
            if (!refError.empty() || !incError.empty()) {
                EXPECT_EQ(refError, incError);
                ++skipped;
                continue;
            }
            ASSERT_TRUE(reference && reference->gpu);
            ASSERT_TRUE(prefix && prefix->gpu);
            EXPECT_EQ(prefix->key, reference->key);
            EXPECT_EQ(prefix->completeEndMs, reference->completeEndMs);
            EXPECT_EQ(prefix->commonUnits, reference->commonUnits);
            EXPECT_EQ(prefix->localThroughMs, reference->localThroughMs);
            EXPECT_EQ(prefix->uploadBytes, reference->uploadBytes);
            EXPECT_EQ(prefix->bytes, reference->bytes);
            EXPECT_TRUE(prefix->resolution == reference->resolution);
            sameGpuSource(*prefix->gpu, *reference->gpu);
            ++compared;
            if (::testing::Test::HasFailure()) return;
        }
    std::printf("REVIEW identity: compared=%d skipped=%d\n", compared, skipped);
    EXPECT_GT(compared, 2000);
}

TEST_F(SourceController, CpuCeilingBelowPrefixPeakRefusesWithoutRestarting) {
    constexpr auto tf = 15 * kMinuteMs;
    const auto start = epoch / (64 * tf) * (64 * tf);
    transport.push(historyAvailability("BTC-USD", start, 2));
    store.setMaxBytes(1);
    auto &a = chart(320ull << 20, 8ull << 20, 1);
    a.setView("BTC-USD", tf, double(start), double(start + 32 * kHourMs));
    auto round = [&] {
        drain();
        while (answered < transport.requests.size()) {
            const auto request = transport.requests[answered++];
            for (size_t i = 0; i < request.starts.size(); ++i) transport.reply(request.id, studyBody(request.key(i)));
        }
        drain();
        while (!jobs.empty()) runFirst();
        drain();
    };
    auto completeSpans = [&] {
        size_t n = 0;
        for (const auto &span : a.latestSnapshot()->spans) n += span.complete;
        return n;
    };
    size_t peakFree = 0;
    int r = 0;
    for (; r < 400 && cache->stats().builds < 40; ++r) { round(); peakFree = std::max(peakFree, cache->committedCpuBytes()); }
    const size_t c0 = cache->committedCpuBytes();
    std::printf("REVIEW livelock: rounds=%d builds=%llu committed=%zu complete=%zu spans=%zu peak=%zu\n", r,
                (unsigned long long)cache->stats().builds, c0, completeSpans(), a.latestSnapshot()->spans.size(), peakFree);
    ASSERT_EQ(completeSpans(), 1u);
    cache->setCpuCeiling(56ull << 20); // above initial work, below the full prefix + image + look-ahead peak
    const auto b0 = cache->stats().builds;
    const auto q0 = requestedKeys().size();
    const auto f0 = a.stats().refusals;
    for (int i = 0; i < 1500; ++i) round();
    std::printf("REVIEW livelock after ceiling: builds+=%llu chunkRequests+=%zu refusals+=%llu complete=%zu committed=%zu ceiling=%zu\n",
                (unsigned long long)(cache->stats().builds - b0), requestedKeys().size() - q0,
                (unsigned long long)(a.stats().refusals - f0), completeSpans(), cache->committedCpuBytes(), cache->cpuCeiling());
    EXPECT_LT(cache->stats().builds - b0, 64u) << "refused span keeps rebuilding its prefix";
    EXPECT_EQ(completeSpans(), 1u);
    EXPECT_FALSE(a.latestSnapshot()->refused.empty());
    cache->setCpuCeiling(320ull << 20);
    for (int i = 0; i < 40 && completeSpans() != 2; ++i) round();
    EXPECT_EQ(completeSpans(), 2u);
}

TEST_F(SourceController, RetainedUnreadySourceDoesNotBuildThePreviousTimeframe) {
    constexpr auto tf = 15 * kMinuteMs;
    const auto start = epoch / (64 * tf) * (64 * tf);
    transport.push(historyAvailability("BTC-USD", start));
    auto &a = chart(320ull << 20, 65536, 1);
    a.setView("BTC-USD", tf, double(start), double(start + 16 * kHourMs));
    const std::string first(kChunkSources[0].id);
    std::vector<std::pair<quint64, ChunkKey>> held;
    auto round = [&](bool all) {
        drain();
        while (answered < transport.requests.size()) {
            const auto request = transport.requests[answered++];
            for (size_t i = 0; i < request.starts.size(); ++i) {
                if (all || request.key(i).source == first) transport.reply(request.id, body(request.key(i)));
                else held.emplace_back(request.id, request.key(i));
            }
        }
        if (all) { for (auto &[id, key] : held) transport.reply(id, body(key)); held.clear(); }
        drain();
        while (!jobs.empty()) runFirst();
        drain();
    };
    auto oldTfBuilt = [&] {
        size_t n = 0;
        for (const auto &span : a.latestSnapshot()->spans)
            if (span.id.tfMs == tf) for (const auto &source : span.sources) n += bool(source.build);
        return n;
    };
    for (int i = 0; i < 60; ++i) round(false);
    ASSERT_EQ(oldTfBuilt(), 1u); // one source ready, the other never answered
    const auto buildsBefore = cache->stats().builds;
    a.setView("BTC-USD", 5 * kMinuteMs, double(start), double(start + 16 * kHourMs));
    for (int i = 0; i < 400; ++i) round(true);
    size_t fiveMin = 0;
    for (const auto &span : a.latestSnapshot()->spans) if (span.id.tfMs == 5 * kMinuteMs) ++fiveMin;
    std::printf("REVIEW retained: oldTfBuiltSources=%zu builds+=%llu fiveMinSpans=%zu visibleComplete=%d\n", oldTfBuilt(),
                (unsigned long long)(cache->stats().builds - buildsBefore), fiveMin, int(visibleComplete(*a.latestSnapshot())));
    EXPECT_EQ(oldTfBuilt(), 1u) << "main never builds a retained (previous-tf) source that was not ready";
}


TEST_F(SourceController, HistoryLookAheadKeepsFourFetchesInFlightAndChargesBothHours) {
    constexpr auto tf = 15 * kMinuteMs;
    const auto start = epoch / (64 * tf) * (64 * tf);
    transport.push(historyAvailability("BTC-USD", start));
    auto &a = chart();
    a.setView("BTC-USD", tf, double(start), double(start + 16 * kHourMs));
    drain();
    EXPECT_EQ(fetcher.stats().inFlightChunks, 4u);
    const auto keys = requestedKeys();
    ASSERT_EQ(keys.size(), 4u);
    for (const auto &source : kChunkSources) {
        EXPECT_EQ(std::count(keys.begin(), keys.end(), ChunkKey{"BTC-USD", std::string(source.id), kMinuteMs, start}), 1);
        EXPECT_EQ(std::count(keys.begin(), keys.end(), ChunkKey{"BTC-USD", std::string(source.id), kMinuteMs, start + kHourMs}), 1);
    }
    EXPECT_GE(cache->committedCpuBytes(), 4 * HeatmapSourceController::Options{}.chunkEstimateBytes);
    EXPECT_EQ(cache->stats().inputBytes, 4 * HeatmapSourceController::Options{}.chunkEstimateBytes);
}

TEST_F(SourceController, IncrementalFailedInputArrivalInvalidatesTheFinishedSource) {
    constexpr auto tf = 15 * kMinuteMs;
    const auto start = epoch / (64 * tf) * (64 * tf);
    transport.push(historyAvailability("BTC-USD", start));
    auto &a = chart();
    a.setView("BTC-USD", tf, double(start), double(start + 16 * kHourMs));
    const ChunkKey missing{"BTC-USD", std::string(kChunkSources[0].id), kMinuteMs, start};
    drain();
    for (const auto &request : transport.requests) for (size_t i = 0; i < request.starts.size(); ++i)
        if (request.key(i) == missing) transport.error(request.id, missing, QStringLiteral("build_failed"));
    // Mark this request answered here; answer its siblings normally.
    while (answered < transport.requests.size()) {
        const auto request = transport.requests[answered++];
        for (size_t i = 0; i < request.starts.size(); ++i)
            if (request.key(i) != missing) transport.reply(request.id, body(request.key(i)));
    }
    settle();
    ASSERT_TRUE(visibleComplete(*a.latestSnapshot()));
    const auto before = a.latestSnapshot();
    revise(store, missing, 1);
    // First arrival has no revision signal; the next view reconciliation sees it.
    a.setView("BTC-USD", tf, double(start + 1), double(start + 16 * kHourMs - 1));
    settle();
    EXPECT_NE(spanContentId(before->spans.front()), spanContentId(a.latestSnapshot()->spans.front()));
    for (const auto &source : a.latestSnapshot()->spans.front().sources) if (source.source == missing.source) {
        ASSERT_TRUE(source.build);
        EXPECT_TRUE(std::any_of(source.build->key.generations.begin(), source.build->key.generations.end(),
            [&](const auto &g) { return g.startMs == missing.startMs && g.generation == store.generationOf(missing); }));
    }
}

TEST_F(SourceController, RevisionDiscardsAStalePrefixBeforeContinuingHistory) {
    constexpr auto tf = 15 * kMinuteMs;
    const auto start = epoch / (64 * tf) * (64 * tf);
    transport.push(historyAvailability("BTC-USD", start));
    auto &a = chart();
    a.setView("BTC-USD", tf, double(start), double(start + 16 * kHourMs));
    answerAll();
    ASSERT_EQ(jobs.size(), 2u);
    runFirst();
    runFirst();
    drain(); // both one-hour prefixes exist; the next hour is queued
    const ChunkKey revised{"BTC-USD", std::string(kChunkSources[0].id), kMinuteMs, start};
    revise(store, revised, 2);
    settle();
    ASSERT_TRUE(visibleComplete(*a.latestSnapshot()));
    // One old hour and its queued successor can be discarded. Composing the
    // other fourteen stale hours and then starting over is not a valid reset.
    EXPECT_LE(cache->stats().builds, 34u);
    for (const auto &source : a.latestSnapshot()->spans.front().sources) if (source.source == revised.source) {
        ASSERT_TRUE(source.build);
        EXPECT_EQ(source.build->key.generations.front().generation, store.generationOf(revised));
    }
}

TEST_F(SourceController, EmptyFinalHourPreservesThePrefixLocalCutoffAndEmptyGpuBounds) {
    auto in = input();
    in.key.span.tfMs = 15 * kMinuteMs;
    in.key.span.tile = tiles::tileOfBucket(epoch / in.key.span.tfMs);
    in.key.availableStartMs = in.key.span.startMs();
    in.key.availableEndMs = in.key.span.endMs();
    const ChunkKey key{in.key.span.symbol, in.key.source, kMinuteMs, in.key.span.startMs()};
    auto frame = std::make_shared<ChunkFrame>(*body(key));
    frame->columns.columns.clear();
    frame->columns.scannedRanges = {{key.startMs, key.startMs + 7 * kMinuteMs}};
    frame->state = {false, key.startMs + 7 * kMinuteMs, 1};
    const auto chunk = store.put(key, std::shared_ptr<const SparseColumns>(frame, &frame->columns), frame->state, 7);
    in.chunks = {chunk};
    in.key.generations = {{key.symbol, key.source, key.levelMs, key.startMs, chunk->generation, false}};
    const auto reference = buildSpanSource(in);
    in.key.progressEndMs = key.startMs + kHourMs;
    const auto prefix = buildSpanSource(in);
    in.key.progressEndMs = 0;
    in.chunks.clear();
    in.prefix = prefix;
    const auto final = buildSpanSource(in);
    ASSERT_TRUE(final && reference && final->gpu && reference->gpu);
    EXPECT_EQ(final->localThroughMs, frame->state.committedThroughMs);
    EXPECT_EQ(final->localThroughMs, reference->localThroughMs);
    EXPECT_EQ(final->completeEndMs, reference->completeEndMs);
    EXPECT_EQ(final->resolution, reference->resolution);
    sameGpuSource(*final->gpu, *reference->gpu);
}

TEST_F(SourceController, ControllerProjectsLearnedChunkAndSourceSizes) {
    constexpr auto tf = 15 * kMinuteMs;
    const auto start = epoch / (64 * tf) * (64 * tf);
    transport.push(historyAvailability("BTC-USD", start));
    QObject consumer;
    for (const auto &source : kChunkSources) {
        const ChunkKey key{"BTC-USD", std::string(source.id), kMinuteMs, start - kHourMs};
        revise(store, key, 1);
        const auto chunk = store.cached(key);
        SpanSourceInput in;
        in.key = {{key.symbol, tf, tiles::tileOfBucket(start / tf) - 1}, key.source};
        in.key.availableStartMs = in.key.span.startMs();
        in.key.availableEndMs = in.key.span.endMs();
        in.key.generations = {{key.symbol, key.source, key.levelMs, key.startMs, chunk->generation, true}};
        in.chunks = {chunk};
        ASSERT_TRUE(cache->request(std::move(in), 0, 1, &consumer, [](auto, auto) {}));
        runFirst();
        drain();
    }
    auto &a = chart(320ull << 20, 8ull << 20);
    a.setView("BTC-USD", tf, double(start), double(start + 16 * kHourMs));
    drain();
    // Only the unmeasured prefixes use the cold 8 MiB/source allowance.
    // Either ignoring source or chunk measurements adds about 16 MiB here.
    EXPECT_GT(cache->committedCpuBytes(), 16ull << 20);
    EXPECT_LT(cache->committedCpuBytes(), 17ull << 20);
    EXPECT_LT(cache->stats().inputBytes, 1ull << 20);
}

TEST_F(SourceController, SourceEstimateKeepsTheLargestOfEightRecentBuilds) {
    QObject consumer;
    SpanSourceBuildPtr largest;
    for (int i = 0; i < 9; ++i) {
        auto in = input();
        in.key.span.tile += i;
        if (i == 0) {
            const auto frame = studyBody(in.chunks.front()->key);
            in.chunks = {store.put(frame->key, std::shared_ptr<const SparseColumns>(frame, &frame->columns), frame->state, 9)};
            in.key.generations.front().generation = in.chunks.front()->generation;
        }
        SpanSourceBuildPtr built;
        ASSERT_TRUE(cache->request(in, 0, 1, &consumer, [&](auto b, auto) { built = std::move(b); }));
        runFirst();
        drain();
        ASSERT_TRUE(built);
        if (!largest) largest = built;
        const SpanId unseen{in.key.span.symbol, in.key.span.tfMs, in.key.span.tile + 100};
        if (i < 8) EXPECT_EQ(cache->hint(unseen, in.key.source, true).bytes, largest->bytes);
        else EXPECT_LT(cache->hint(unseen, in.key.source, true).bytes, largest->bytes);
    }
}

TEST_F(SourceController, DeferringAPendingWaveCancelsItAndReturningRequeuesIt) {
    auto &a = chart();
    view(a);
    answerAll();
    ASSERT_EQ(cache->stats().jobs, 2u);
    a.setView("BTC-USD", kMinuteMs, double(epoch + tileMs), double(epoch + 2 * tileMs));
    answerAll();
    EXPECT_EQ(cache->stats().queuedCancels, 2u);
    EXPECT_EQ(cache->stats().jobs, 2u);
    view(a);
    answerAll();
    EXPECT_EQ(cache->stats().queuedCancels, 4u);
    EXPECT_EQ(cache->stats().jobs, 2u);
    settle();
    EXPECT_TRUE(visibleComplete(*a.latestSnapshot()));
}

TEST_F(SourceController, RetainedReadySourcesReleaseOpenInputsAndDoNotRetryMissingHours) {
    constexpr auto tf = 15 * kMinuteMs;
    const auto start = epoch / (64 * tf) * (64 * tf);
    transport.push(historyAvailability("BTC-USD", start, 4));
    auto &a = chart();
    a.setView("BTC-USD", tf, double(start), double(start + 16 * kHourMs));
    const ChunkKey missing{"BTC-USD", std::string(kChunkSources[0].id), kMinuteMs, start};
    const ChunkKey open{missing.symbol, missing.source, missing.levelMs, start + 15 * kHourMs};
    drain();
    for (int round = 0; round < 40 && !visibleComplete(*a.latestSnapshot()); ++round) {
        drain();
        while (answered < transport.requests.size()) {
            const auto request = transport.requests[answered++];
            for (size_t i = 0; i < request.starts.size(); ++i) {
                const auto key = request.key(i);
                if (key == missing) transport.error(request.id, key, QStringLiteral("build_failed"));
                else {
                    auto frame = std::make_shared<ChunkFrame>(*body(key));
                    if (key == open) frame->state.sealed = false;
                    transport.reply(request.id, std::move(frame));
                }
            }
        }
        drain();
        while (!jobs.empty()) runFirst();
        drain();
    }
    ASSERT_TRUE(visibleComplete(*a.latestSnapshot()));
    ASSERT_TRUE(store.cached(open));
    const size_t requestsBefore = transport.requests.size();
    // Reconnect/availability clears the failed-input set; a retained source
    // must not retry that missing hour, or retain its old open hour.
    transport.push(historyAvailability("BTC-USD", start, 4));
    a.setView("BTC-USD", 5 * kMinuteMs, double(start + 32 * kHourMs), double(start + 33 * kHourMs));
    drain();
    store.setMaxBytes(1);
    EXPECT_FALSE(store.cached(open));
    for (size_t r = requestsBefore; r < transport.requests.size(); ++r)
        for (size_t i = 0; i < transport.requests[r].starts.size(); ++i)
            EXPECT_NE(transport.requests[r].key(i), missing);
}

} // namespace
