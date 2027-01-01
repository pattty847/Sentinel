#include "../servermodel/FakeChunkTransport.hpp"
#include "HeatmapNodeFixtures.hpp"
#include "UnifiedGridRenderer.h"
#include "chart/core/ChartFrame.hpp"
#include "chart/core/PriceCameraLimits.hpp"
#include "chart/layers/HeatmapLayer.hpp"
#include "chart/layers/RenderSequence.hpp"
#include "chart/shell/HeatmapChartPort.hpp"
#include "render/ChartTextRenderer.hpp"
#include "render/ChartTextAtlas.hpp"
#include "render/heatmap/HeatmapGpuLayer.hpp"
#include <QGuiApplication>
#include <QEvent>
#include <QElapsedTimer>
#include <QSGOpacityNode>
#include <gtest/gtest.h>
#include <array>
#include <deque>
#include <limits>
#include <semaphore>

namespace {
using namespace heatmap;
using namespace heatmap::gpu;
constexpr int64_t start = nodefx::kEpoch / kHourMs * kHourMs;
constexpr int64_t end = start + kHourMs;
const ViewWindow narrow{double(start + 10 * kMinuteMs), double(start + 20 * kMinuteMs), 100'000, 100'010};
const nodefx::Shape shape{99'980, 100'040, 99'980, 100'040, 100'000, false};
void drain() { for (int i = 0; i < 24; ++i) QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall); }
void seed(ChunkStore &store) {
    for (const auto &source : {nodefx::kCoarse, nodefx::kFine}) {
        auto columns = std::make_shared<const SparseColumns>(nodefx::minuteColumns(source, start, end, 1, shape));
        store.put({"BTC-USD", source, kMinuteMs, start}, columns, {true, end, 1}, 1);
    }
}

TEST(HeatmapDensity, LazySubmissionRunsOnlyAfterAdmissionAndGateOpening) {
    struct Gate {
        double value = 1;
        double opacity() const { return value; }
        void setOpacity(double v) { value = v; }
    } gate;
    int frame = 0, created = 0;
    bool admitted = false;
    const auto prepare = [&](int&) { return admitted; };
    const auto submit = [&](int&&) { EXPECT_EQ(gate.opacity(), 1); ++created; };
    for (int i = 0; i < 20; ++i)
        EXPECT_FALSE(chart::prepareHeatmap(true, true, prepare, gate, submit, frame));
    EXPECT_EQ(created, 0); EXPECT_EQ(gate.opacity(), 0);
    admitted = true;
    EXPECT_TRUE(chart::prepareHeatmap(true, true, prepare, gate, submit, frame));
    EXPECT_EQ(created, 1);
}

class DensityController : public testing::Test {
protected:
    ChunkStore store;
    FakeChunkTransport transport;
    ChunkFetcher fetcher{store, transport};
    std::deque<std::function<void()>> jobs;
    std::function<void()> beforeBuild;
    std::unique_ptr<SpanSourceCache> cache;
    std::vector<std::unique_ptr<HeatmapSourceController>> charts;
    void SetUp() override {
        seed(store);
        SpanSourceCache::Options options;
        options.executor = [this](auto job, int) { jobs.push_back(std::move(job)); };
        options.beforeBuild = [this] { if (beforeBuild) beforeBuild(); };
        cache = std::make_unique<SpanSourceCache>(options);
        transport.goOnline(); transport.push(nodefx::availability(start, end)); drain();
    }
    void TearDown() override { charts.clear(); jobs.clear(); cache.reset(); drain(); }
    HeatmapSourceController &chart() {
        HeatmapSourceController::Options options;
        options.capacityPollMs = 0;
        options.liveCoalesceMs = 0;
        options.nowMs = [] { return int64_t(10'000); };
        charts.push_back(std::make_unique<HeatmapSourceController>(store, fetcher, *cache, options));
        return *charts.back();
    }
    void view(HeatmapSourceController &c) { c.setView("BTC-USD", kMinuteMs, narrow.timeLoMs, narrow.timeHiMs); }
    void finish() {
        for (int i = 0; i < 50; ++i) {
            drain();
            if (jobs.empty()) return;
            auto batch = std::move(jobs); jobs.clear();
            for (auto &job : batch) job();
        }
        FAIL() << "jobs did not drain";
    }
};
TEST_F(DensityController, QueuedReconcileAndNotificationsCannotResurrectSuspension) {
    auto &c = chart();
    view(c); // reconcile queued but not executed
    c.suspend("BTC-USD", kMinuteMs);
    drain();
    ASSERT_TRUE(c.latestSnapshot());
    EXPECT_TRUE(c.latestSnapshot()->suspended);
    EXPECT_TRUE(c.latestSnapshot()->spans.empty());
    EXPECT_TRUE(jobs.empty());
    EXPECT_EQ(c.stats().reconciles, 0u);
    const auto serial = c.latestSnapshot()->serial;
    EXPECT_FALSE(c.admitsLabels(serial));
    for (int i = 0; i < 3; ++i) {
        c.capacity()->report(320ull << 20, {}, true); c.pollCapacity();
        emit cache->capacityFreed(); emit cache->settled(); emit cache->budgetsChanged();
        emit fetcher.chunkRevised({"BTC-USD", nodefx::kFine, kMinuteMs, start}, 2);
        transport.push(nodefx::availability(start, end));
        emit fetcher.liveChanged("BTC-USD");
        drain();
    }
    EXPECT_TRUE(jobs.empty());
    EXPECT_EQ(c.stats().reconciles, 0u);
    EXPECT_TRUE(transport.requests.empty());
    EXPECT_TRUE(transport.liveRequests.empty());
    EXPECT_EQ(c.stats().committedBytes, 0u);
    EXPECT_EQ(c.stats().refused, 0u);
    view(c); // exactly the pre-suspension view must resume
    finish();
    ASSERT_FALSE(c.latestSnapshot()->spans.empty());
    EXPECT_FALSE(c.latestSnapshot()->suspended);
    EXPECT_TRUE(c.admitsLabels(c.latestSnapshot()->serial));
}
TEST_F(DensityController, LateHistoryResponsesWarmSharedCacheWithoutNewDemand) {
    store.clear(); drain();
    auto &c = chart(); view(c); drain();
    ASSERT_FALSE(transport.requests.empty());
    const auto sent = transport.requests;
    c.suspend("BTC-USD", kMinuteMs);
    const auto reconciles = c.stats().reconciles;
    for (const auto &request : sent)
        for (size_t i = 0; i < request.starts.size(); ++i)
            transport.reply(request.id, nodefx::chunkFrame(request.key(i), 1, shape));
    drain();
    EXPECT_EQ(transport.requests.size(), sent.size());
    EXPECT_EQ(c.stats().reconciles, reconciles);
    EXPECT_TRUE(c.latestSnapshot()->spans.empty());
    EXPECT_EQ(cache->stats().builds, 0u);
    EXPECT_GT(store.stats().entries, 0u) << "shared decoded data survives release of this chart's interest";
    view(c); finish();
    EXPECT_GT(cache->stats().builds, 0u);
    EXPECT_EQ(transport.requests.size(), sent.size());
}

TEST_F(DensityController, CancelsQueuedBuildsAndRetainsRunningChargesUntilDrain) {
    auto &c = chart(); view(c); drain();
    ASSERT_GT(cache->stats().jobs, 0u);
    c.suspend("BTC-USD", kMinuteMs);
    EXPECT_GT(cache->stats().queuedCancels, 0u);
    EXPECT_EQ(cache->stats().jobs, 0u);
    EXPECT_EQ(cache->committedCpuBytes(), 0u);
    finish();
    view(c); drain();
    ASSERT_FALSE(jobs.empty());
    bool entered = false;
    beforeBuild = [&] {
        entered = true;
        c.suspend("BTC-USD", kMinuteMs);
        EXPECT_GT(cache->stats().runningCancels, 0u);
        EXPECT_GT(cache->committedCpuBytes(), 0u) << "the running job still owns its reservation";
        EXPECT_EQ(c.stats().committedBytes, 0u);
    };
    finish();
    EXPECT_TRUE(entered);
    EXPECT_EQ(cache->committedCpuBytes(), 0u);
    EXPECT_TRUE(c.latestSnapshot()->spans.empty());
}
TEST_F(DensityController, SharedBuildAndLiveInterestSurviveOneChartLeaving) {
    auto &a = chart(), &b = chart();
    view(a); view(b); drain();
    ASSERT_GT(cache->stats().sharedBuilds, 0u);
    const auto pending = cache->stats().jobs;
    a.suspend("BTC-USD", kMinuteMs);
    EXPECT_EQ(cache->stats().jobs, pending);
    finish();
    EXPECT_TRUE(a.latestSnapshot()->spans.empty());
    ASSERT_FALSE(b.latestSnapshot()->spans.empty());
    EXPECT_TRUE(b.latestSnapshot()->spans.front().complete);
    // The window overlaps the current live bucket: no historical-pan grace on suspension.
    a.setView("BTC-USD", kMinuteMs, end - kMinuteMs, end + kMinuteMs);
    b.setView("BTC-USD", kMinuteMs, end - kMinuteMs, end + kMinuteMs);
    drain();
    ASSERT_FALSE(transport.liveRequests.empty());
    const auto unsubscribes = transport.liveUnsubscribes.size();
    a.suspend("BTC-USD", kMinuteMs); drain();
    EXPECT_EQ(transport.liveUnsubscribes.size(), unsubscribes);
    b.suspend("BTC-USD", kMinuteMs); drain();
    EXPECT_EQ(transport.liveUnsubscribes.size(), unsubscribes + 1);
    EXPECT_FALSE(a.latestLive()); EXPECT_FALSE(b.latestLive());
    const auto subscriptions = transport.liveRequests.size();
    a.setView("BTC-USD", kMinuteMs, end - kMinuteMs, end + kMinuteMs); drain();
    EXPECT_GT(transport.liveRequests.size(), subscriptions);
}
TEST_F(DensityController, LateLiveCompositionCannotPublishOrResubscribe) {
    auto &c = chart();
    c.setView("BTC-USD", kMinuteMs, end - kMinuteMs, end + kMinuteMs);
    finish();
    ASSERT_FALSE(transport.liveRequests.empty());
    for (const auto &source : {nodefx::kCoarse, nodefx::kFine}) {
        auto tail = std::make_shared<ChunkFrame>();
        tail->kind = ChunkKind::LiveColumn;
        tail->key = {"BTC-USD", source, kMinuteMs, end};
        tail->state = {false, end, 1};
        tail->columns = nodefx::minuteColumns(source, end, end + kMinuteMs, 1, shape);
        transport.replyLive(transport.liveRequests.back().id, tail);
    }
    drain();
    ASSERT_FALSE(jobs.empty()) << "live composition must be outstanding before suspension";
    const auto published = c.stats().livePublications;
    const auto subscribed = transport.liveRequests.size();
    c.suspend("BTC-USD", kMinuteMs);
    EXPECT_GT(cache->committedCpuBytes(), 0u) << "live worker retains its charge until completion";
    finish();
    EXPECT_EQ(c.stats().livePublications, published);
    EXPECT_GT(c.stats().liveStaleResults, 0u);
    EXPECT_EQ(cache->committedCpuBytes(), 0u);
    EXPECT_FALSE(c.latestLive());
    emit fetcher.liveChanged("BTC-USD"); drain();
    c.capacity()->report(320ull << 20, {}, true); c.pollCapacity(); drain();
    EXPECT_EQ(transport.liveRequests.size(), subscribed);
    EXPECT_TRUE(jobs.empty());
}

TEST_F(DensityController, SuspendedIdentityChangesForgetRefusalsAndOldLabelSerials) {
    auto &c = chart(); view(c); finish();
    const auto old = c.latestSnapshot()->serial;
    c.suspend("BTC-USD", kHourMs);
    c.suspend("ETH-USD", kHourMs);
    drain();
    const auto set = c.latestSnapshot();
    EXPECT_EQ(set->symbol, "ETH-USD"); EXPECT_EQ(set->tfMs, kHourMs);
    EXPECT_FALSE(set->priceScaleKnown);
    EXPECT_TRUE(set->spans.empty()); EXPECT_TRUE(set->refused.empty());
    EXPECT_FALSE(c.admitsLabels(old));
    EXPECT_EQ(c.stats().committedBytes, 0u);
    auto available = nodefx::availability(start, end);
    available.symbol = "ETH-USD";
    available.sources.front().latestGrid->priceScale = 1000;
    transport.push(available); drain();
    EXPECT_TRUE(c.latestSnapshot()->priceScaleKnown);
    EXPECT_EQ(c.latestSnapshot()->priceScale, 1000);
    EXPECT_TRUE(c.latestSnapshot()->spans.empty());
    EXPECT_FALSE(c.admitsLabels(c.latestSnapshot()->serial));
}

class DensityLayer : public testing::Test {
protected:
    FakeChunkTransport *transport = nullptr;
    HeatmapDataService service{[this](QObject *) { return transport = new FakeChunkTransport; }};
    chart::HeatmapLayer layer;
    HeatmapGpuLayer *gpu = nullptr;
    std::unique_ptr<QSGNode> root;
    ChartTextRenderer text;
    ChartTextAtlas atlas;
    chart::ChartFrame frame;
    void SetUp() override {
        layer.initialize(); gpu = layer.gpu.get();
        gpu->setService(&service); gpu->setActive(true); gpu->setSymbol("BTC-USD");
        gpu->setSurface(640, 320, 1);
        HeatmapChartSettings settings; settings.manualTick = 100; settings.extendHeatmap = true;
        gpu->setSettings(settings, true);
        gpu->setView(narrow, true);
        service.onData([&] { seed(service.store()); transport->goOnline(); transport->push(nodefx::availability(start, end)); });
        root.reset(layer.createContainer());
        frame.drawHeatmap = true;
        frame.context.surfaceBounds = {0, 0, 640, 320};
        ASSERT_TRUE(wait([&] {
            const auto set = gpu->snapshot();
            size_t pending = 0;
            service.onData([&] { pending = service.cache()->stats().jobs; });
            return pending == 0 && set && !set->spans.empty() &&
                std::all_of(set->spans.begin(), set->spans.end(), [](const auto &span) { return span.complete; });
        }));
    }
    void TearDown() override { root.reset(); layer.onRootRebuilt(); gpu->setService(nullptr); drain(); }
    void sync() {
        for (int i = 0; i < 4; ++i) {
            service.onData([] { drain(); }); drain();
        }
        gpu->chooseTickForView(narrow); drain();
    }
    template<class Predicate> bool wait(Predicate done) {
        QElapsedTimer timeout; timeout.start();
        while (timeout.elapsed() < 10'000) { sync(); if (done()) return true; }
        return false;
    }
    void draw(ViewWindow view = narrow) {
        auto &cam = frame.context.raster;
        cam.valid = true; cam.drawnStartMs = view.timeLoMs; cam.drawnEndMs = view.timeHiMs;
        cam.drawnMinPrice = view.priceLo; cam.drawnMaxPrice = view.priceHi;
        chart::LayerNodeContext context{nullptr, root.get(), text, atlas, false};
        layer.updateNodes(frame, context); layer.submitLabels(frame, context);
    }
    HeatmapSourceController::Stats stats() {
        HeatmapSourceController::Stats out;
        service.onData([&] { out = gpu->controller()->stats(); }); return out;
    }
};
TEST_F(DensityLayer, ResizeAndRepeatedWidePansStopDemandThenResume) {
    const ViewWindow boundary{narrow.timeLoMs, narrow.timeLoMs + 640 * kMinuteMs, narrow.priceLo, narrow.priceHi};
    gpu->setView(boundary, true); sync();
    EXPECT_FALSE(gpu->densitySuspended());
    gpu->setSurface(638, 320, 2); sync();
    ASSERT_TRUE(gpu->densitySuspended());
    ASSERT_TRUE(gpu->snapshot()->spans.empty());
    EXPECT_FALSE(gpu->settled());
    const auto before = stats();
    for (int i = 0; i < 10; ++i) {
        auto pan = boundary; pan.timeLoMs += i * kMinuteMs / 4; pan.timeHiMs += i * kMinuteMs / 4;
        gpu->setView(pan, true); sync();
        EXPECT_EQ(stats().reconciles, before.reconciles);
        EXPECT_EQ(stats().publications, before.publications) << "one suspension command per identity";
        EXPECT_EQ(stats().committedBytes, 0u);
    }
    gpu->setView(boundary, true);
    gpu->setSurface(640, 320, 1.1); sync();
    EXPECT_FALSE(gpu->densitySuspended());
    EXPECT_GT(stats().reconciles, before.reconciles);
    EXPECT_FALSE(gpu->snapshot()->suspended);
    // Hide independently: visibility cannot leave an old source envelope admitted.
    frame.drawHeatmap = false; gpu->setSurface(638, 320, 1); draw(boundary); sync();
    EXPECT_TRUE(gpu->densitySuspended()); EXPECT_FALSE(root->firstChild());
    gpu->setSurface(640, 320, 1); sync();
    EXPECT_FALSE(gpu->densitySuspended());
}
TEST_F(DensityLayer, FrameOnlyRejectionsKeepResidencyWithoutDrawingOrScheduling) {
    EXPECT_FALSE(root->firstChild()) << "container creation is lazy";
    draw(); ASSERT_TRUE(root->firstChild());
    const auto child = root->firstChild();
    gpu->tileStatsPtr()->residentBytes = 1234;
    const auto capacity = gpu->controller()->capacity()->capacityEpoch.load();
    const auto set = gpu->snapshot();
    auto wide = narrow; wide.timeHiMs = wide.timeLoMs + 641 * kMinuteMs;
    HeatmapTileNode::Frame rejected;
    rejected.spans = set; rejected.extendLive = true;
    EXPECT_FALSE(gpu->prepareFrame(rejected, frame.context.surfaceBounds, wide));
    EXPECT_FALSE(rejected.spans); EXPECT_FALSE(rejected.extendLive);
    draw(wide); EXPECT_EQ(root->firstChild(), child); EXPECT_EQ(static_cast<QSGOpacityNode*>(root.get())->opacity(), 0);
    EXPECT_TRUE(layer.labelGlyphs().empty());
    EXPECT_FALSE(gpu->labelsPending());
    EXPECT_EQ(gpu->tileStats().drawnTfMs.load(), 0);
    EXPECT_EQ(gpu->tileStats().extendBucket.load(), -1);
    EXPECT_EQ(gpu->tileStats().residentBytes.load(), 1234u);
    EXPECT_EQ(gpu->controller()->capacity()->capacityEpoch.load(), capacity);
    unsigned frames = 0, labels = 0;
    layer.queueUpdate = [&] { ++frames; }; layer.queueLabelCheck = [&] { ++labels; };
    for (int i = 0; i < 20; ++i) { draw(wide); layer.afterRendering(); EXPECT_EQ(root->firstChild(), child); EXPECT_EQ(static_cast<QSGOpacityNode*>(root.get())->opacity(), 0); }
    gpu->tileStatsPtr()->wantsFrame = true; layer.afterRendering();
    EXPECT_EQ(frames, 0u); EXPECT_EQ(labels, 0u);
    draw(); ASSERT_TRUE(root->firstChild());
    // Each window passes on its own, but their displaced union exceeds density.
    const ViewWindow displaced{narrow.timeLoMs + 635 * kMinuteMs, narrow.timeHiMs + 635 * kMinuteMs,
                               narrow.priceLo, narrow.priceHi};
    ASSERT_LT(displaced.timeHiMs - displaced.timeLoMs, heatmap::maxTimeSpanMs(640, kMinuteMs));
    frame.binView = chart::BinView{displaced.timeLoMs, displaced.timeHiMs, displaced.priceLo, displaced.priceHi};
    draw(); EXPECT_EQ(root->firstChild(), child); EXPECT_EQ(static_cast<QSGOpacityNode*>(root.get())->opacity(), 0);
    frame.binView = chart::BinView{wide.timeLoMs, wide.timeHiMs, wide.priceLo, wide.priceHi};
    draw(); EXPECT_EQ(root->firstChild(), child); EXPECT_EQ(static_cast<QSGOpacityNode*>(root.get())->opacity(), 0);
    frame.binView->timeLo = std::numeric_limits<double>::quiet_NaN();
    draw(); EXPECT_EQ(root->firstChild(), child); EXPECT_EQ(static_cast<QSGOpacityNode*>(root.get())->opacity(), 0);
    frame.binView.reset(); draw(); ASSERT_TRUE(root->firstChild());
    draw(); EXPECT_EQ(root->firstChild(), child);
    EXPECT_EQ(static_cast<QSGOpacityNode*>(root.get())->opacity(), 1);
}
TEST_F(DensityLayer, ResumeCannotSubmitOrSettleTheSuspendedPublication) {
    draw();
    auto wide = narrow; wide.timeHiMs = wide.timeLoMs + 8192 * kMinuteMs;
    gpu->setView(wide, true); sync(); draw(wide);
    ASSERT_TRUE(gpu->snapshot()->suspended);
    ASSERT_FALSE(root->firstChild());

    // The GUI can resume and render before the owner-thread command is delivered.
    std::binary_semaphore entered{0}, release{0};
    QMetaObject::invokeMethod(gpu->controller(), [&] { entered.release(); release.acquire(); }, Qt::QueuedConnection);
    entered.acquire();
    gpu->setView(narrow, true);
    draw();
    EXPECT_FALSE(gpu->densitySuspended());
    EXPECT_FALSE(root->firstChild()) << "an empty suspended publication is not a resumed tile frame";
    HeatmapTileNode::Frame pending;
    pending.spans = gpu->snapshot(); pending.extendLive = true;
    EXPECT_FALSE(gpu->prepareFrame(pending, frame.context.surfaceBounds, narrow));
    EXPECT_FALSE(pending.spans); EXPECT_FALSE(pending.extendLive);
    // An empty tile can report complete: that must not certify source resumption.
    auto stats = gpu->tileStatsPtr();
    stats->complete = true; stats->drawnTfMs = kMinuteMs; stats->drawnTickUnits = gpu->tickUnits();
    EXPECT_FALSE(gpu->settled());
    release.release();

    ASSERT_TRUE(wait([&] { return gpu->snapshot() && !gpu->snapshot()->suspended && !gpu->snapshot()->spans.empty(); }));
    draw();
    EXPECT_TRUE(root->firstChild());
    EXPECT_TRUE(gpu->prepareFrame(pending, frame.context.surfaceBounds, narrow));
    ASSERT_TRUE(pending.spans);
    EXPECT_FALSE(pending.spans->suspended);
}
TEST_F(DensityLayer, StoredLimitIsExactAndDprNeverChangesAdmission) {
    for (double width : {1059., 1059.5, 1920., 2561.}) for (double dpr : {1., 1.1, 2.}) {
        SCOPED_TRACE(testing::Message() << width << '/' << dpr);
        gpu->setSurface(width, 320, dpr);
        auto view = narrow;
        const auto limit = int64_t(width * kMinuteMs);
        ASSERT_EQ(heatmap::maxTimeSpanMs(width, kMinuteMs), double(limit));
        view.timeHiMs = view.timeLoMs + limit;
        gpu->setView(view, true); sync();
        EXPECT_FALSE(gpu->densitySuspended());
        draw(view); ASSERT_TRUE(root->firstChild());
        gpu->setSurface(width, 0, dpr);
        EXPECT_FALSE(gpu->densitySuspended()) << "source density depends only on logical width and stored span";
        gpu->setSurface(width, 320, dpr);
        ++view.timeHiMs;
        gpu->setView(view, true); sync(); draw(view);
        EXPECT_TRUE(gpu->densitySuspended()); EXPECT_FALSE(root->firstChild());
        // Reentry has no hysteresis; pans never change the span comparison.
        for (int phase : {0, 1, 15000, 59999}) {
            view.timeLoMs = narrow.timeLoMs + phase;
            view.timeHiMs = view.timeLoMs + limit;
            gpu->setView(view, true); sync(); draw(view);
            EXPECT_FALSE(gpu->densitySuspended()); EXPECT_TRUE(root->firstChild());
        }
    }
}

TEST(HeatmapDensity, UninitializedLayerCanUpdateAndSubmitLabels) {
    chart::HeatmapLayer layer;
    std::unique_ptr<QSGNode> root(layer.createContainer());
    chart::ChartFrame frame;
    frame.drawHeatmap = true;
    ChartTextRenderer text;
    ChartTextAtlas atlas;
    chart::LayerNodeContext context{nullptr, root.get(), text, atlas, false};
    layer.updateNodes(frame, context);
    layer.submitLabels(frame, context);
    layer.afterRendering();
    EXPECT_FALSE(root->firstChild());
}
TEST_F(DensityLayer, SourceAndFrameUseTheItemsLogicalWidth) {
    gpu->setSurface(1920, 320, 1.1);
    auto view = narrow;
    view.timeHiMs = view.timeLoMs + 1920 * kMinuteMs;
    gpu->setView(view, true); sync();
    EXPECT_FALSE(gpu->densitySuspended());
    // Rounded raster bounds are geometry, never the logical density input.
    frame.context.surfaceBounds.setWidth(std::nextafter(1920., 0.));
    draw(view); ASSERT_TRUE(root->firstChild());
    frame.context.surfaceBounds.setWidth(1800);
    draw(view);
    EXPECT_EQ(static_cast<QSGOpacityNode*>(root.get())->opacity(), 1);
    EXPECT_FALSE(gpu->densitySuspended());
}
TEST_F(DensityLayer, FrameUnionUsesOnlyTheSmallNumericalAllowance) {
    auto edge = narrow;
    const double limit = heatmap::maxTimeSpanMs(640, kMinuteMs);
    edge.timeLoMs = 0; edge.timeHiMs = limit;
    gpu->setView(edge, true);
    EXPECT_TRUE(gpu->admitFrame(frame.context.surfaceBounds, edge));
    auto bin = edge; bin.timeHiMs = limit * (1 + 0.5e-9);
    EXPECT_TRUE(gpu->admitFrame(frame.context.surfaceBounds, edge, bin));
    bin.timeHiMs = limit * (1 + 2e-9);
    EXPECT_FALSE(gpu->admitFrame(frame.context.surfaceBounds, edge, bin));
    edge.timeHiMs = limit + 1;
    gpu->setView(edge, true);
    EXPECT_TRUE(gpu->densitySuspended());
    EXPECT_FALSE(gpu->admitFrame(frame.context.surfaceBounds, narrow));
}
TEST_F(DensityLayer, RetainedScalarsAreInvisibleAfterResumeOrDeactivation) {
    const double mid = gpu->recentMidPrice(), tick = gpu->finestOfferedTick();
    ASSERT_GT(mid, 0); ASSERT_GT(tick, 0);
    auto wide = narrow; wide.timeHiMs = wide.timeLoMs + 8192 * kMinuteMs;
    gpu->setView(wide, true); sync();
    EXPECT_EQ(gpu->recentMidPrice(), mid);
    EXPECT_EQ(gpu->finestOfferedTick(), tick);
    // Clear the current grid while suspended, keeping only the retained scalars.
    gpu->setTimeframeMs(kHourMs);
    gpu->setView({wide.timeLoMs, wide.timeLoMs + 8192.0 * kHourMs, wide.priceLo, wide.priceHi}, true);
    sync();
    gpu->setView(narrow, true); // no data-thread delivery yet
    ASSERT_FALSE(gpu->densitySuspended());
    EXPECT_EQ(gpu->recentMidPrice(), 0);
    EXPECT_EQ(gpu->finestOfferedTick(), 0);
    gpu->setActive(false);
    EXPECT_EQ(gpu->recentMidPrice(), 0);
    EXPECT_EQ(gpu->finestOfferedTick(), 0);
}

TEST_F(DensityLayer, SuspensionKeepsPriceLimitsAndAcceptsNewSymbolGridMetadata) {
    const double mid = gpu->recentMidPrice(), tick = gpu->finestOfferedTick();
    ASSERT_GT(mid, 0); ASSERT_GT(tick, 0);
    const double least = chart::minPriceSpan(tick);
    auto wide = narrow; wide.timeHiMs = wide.timeLoMs + 8192 * kMinuteMs;
    gpu->setView(wide, true); sync();
    ASSERT_TRUE(gpu->snapshot()->spans.empty());
    EXPECT_EQ(gpu->recentMidPrice(), mid);
    EXPECT_EQ(chart::minPriceSpan(gpu->finestOfferedTick()), least);
    gpu->setTimeframeMs(kHourMs);
    wide.timeHiMs = wide.timeLoMs + 8192.0 * kHourMs;
    gpu->setView(wide, true); sync();
    EXPECT_EQ(gpu->recentMidPrice(), mid); EXPECT_EQ(gpu->finestOfferedTick(), tick);
    gpu->setSymbol("ETH-USD"); sync();
    EXPECT_EQ(gpu->finestOfferedTick(), 0) << "a symbol switch clears both retained scalars";
    EXPECT_EQ(gpu->recentMidPrice(), 0) << "the old mid must not seed a different symbol";
    const auto jobs = stats().reconciles;
    auto available = nodefx::availability(start, end); available.symbol = "ETH-USD";
    for (auto &source : available.sources) {
        source.latestGrid->rowTickUnits = 25;
        source.latestGrid->priceScale = 100;
    }
    service.onData([&] { transport->push(available); }); sync();
    EXPECT_TRUE(gpu->densitySuspended()); EXPECT_TRUE(gpu->snapshot()->spans.empty());
    EXPECT_DOUBLE_EQ(gpu->finestOfferedTick(), .25);
    EXPECT_EQ(gpu->recentMidPrice(), 0) << "new grid metadata must not revive the previous symbol's retained mid";
    // A grid-only change at the same scale must publish fresh scalar metadata.
    for (auto &source : available.sources) source.latestGrid->rowTickUnits = 50;
    service.onData([&] { transport->push(available); }); sync();
    EXPECT_DOUBLE_EQ(gpu->finestOfferedTick(), .5);
    EXPECT_EQ(stats().reconciles, jobs);
}

// The chart's price range follows the finest row held: columns of an older, finer grid count,
// the finest tick a mixed column builds does not.
TEST(HeatmapChartPort, TheFinestNativeTickCountsEveryGridOfTheSnapshot) {
    SpanSet set;
    set.priceScale = set.resolution.priceScale = 100;
    EXPECT_EQ(chart::finestNativeTick(set), 0) << "no grid known";
    set.finestAvailableTick = .5;
    EXPECT_DOUBLE_EQ(chart::finestNativeTick(set), .5) << "no column yet: the recorder's grids";
    SourceResolution coarse, mixed;
    coarse.nativeTicks = {200};
    mixed.nativeTicks = {2, 50};
    mixed.commonUnits = 50;
    set.resolution.columns = {{0, {coarse}}, {kMinuteMs, {coarse, mixed}}};
    EXPECT_DOUBLE_EQ(chart::finestNativeTick(set), .02);
    set.resolution.columns.pop_back();
    EXPECT_DOUBLE_EQ(chart::finestNativeTick(set), .5) << "the recorder's grid is finer than the columns";
    set.finestAvailableTick = 0;
    EXPECT_DOUBLE_EQ(chart::finestNativeTick(set), 2);
}

TEST(HeatmapNotices, OnlyMarketPricesCanBeUnknown) {
    const auto unknown = [](double knownLo, double knownHi, double lo, double hi) {
        const auto u = chart::unknownBook(knownLo, knownHi, lo, hi);
        return std::array{u.all, u.above, u.below};
    };
    using Flags = std::array<bool, 3>; // all, above, below
    EXPECT_EQ(unknown(0, 1000, 0, 120), (Flags{false, false, false}));
    EXPECT_EQ(unknown(0, 1000, -40, 120), (Flags{false, false, false})) << "known down to zero is known";
    EXPECT_EQ(unknown(23, 1000, -40, 120), (Flags{false, false, true})) << "0 to 23 really is unknown";
    EXPECT_EQ(unknown(23, 100, -40, 120), (Flags{false, true, true}));
    EXPECT_EQ(unknown(23, 1000, 30, 120), (Flags{false, false, false}));
    EXPECT_EQ(unknown(23, 1000, -40, 20), (Flags{true, false, false}));
    EXPECT_EQ(unknown(23, 100, 200, 300), (Flags{true, false, false}));
    EXPECT_EQ(unknown(100, 0, -40, 120), (Flags{true, false, false})) << "no drawn row is wholly known";
    for (const double hi : {0., -10.}) {
        EXPECT_EQ(unknown(23, 1000, -40, hi), (Flags{false, false, false})) << "nothing can rest there";
        EXPECT_EQ(unknown(100, 0, -40, hi), (Flags{false, false, false}));
    }
}

TEST_F(DensityLayer, SuspendedPauseCueReplacesTickWarningAndNotifiesControls) {
    auto tall = narrow; tall.priceLo = 90'000; tall.priceHi = 110'000;
    gpu->setView(tall, true); gpu->chooseTickForView(tall); drain(); draw(tall);
    ASSERT_GT(gpu->tickUnits(), gpu->manualTickUnits());
    ASSERT_TRUE(gpu->resolutionIndicator().contains("rows are too thin"));
    int notices = 0;
    const auto connection = QObject::connect(gpu, &HeatmapGpuLayer::noticeChanged, gpu, [&] { ++notices; });
    auto wide = tall; wide.timeHiMs = wide.timeLoMs + 8192 * kMinuteMs;
    draw(wide); drain(); // frame-only rejection does not suppress the tick warning
    EXPECT_FALSE(gpu->densitySuspended());
    EXPECT_TRUE(gpu->resolutionIndicator().contains("rows are too thin"));
    EXPECT_EQ(notices, 0);
    draw(tall); drain();
    EXPECT_FALSE(gpu->resolutionIndicator().isEmpty());
    notices = 0;
    gpu->setView(wide, true);
    EXPECT_TRUE(gpu->densitySuspended());
    EXPECT_EQ(gpu->resolutionIndicator(), QStringLiteral("Heatmap paused at this zoom. Zoom in to resume."));
    EXPECT_GT(notices, 0);
    gpu->setView(tall, true);
    EXPECT_FALSE(gpu->densitySuspended());
    EXPECT_NE(gpu->resolutionIndicator(), QStringLiteral("Heatmap paused at this zoom. Zoom in to resume."));
    ASSERT_TRUE(wait([&] { return gpu->snapshot() && !gpu->snapshot()->spans.empty(); }));
    gpu->chooseTickForView(tall); drain(); draw(tall);
    EXPECT_TRUE(gpu->resolutionIndicator().contains("rows are too thin"));
    gpu->setView(wide, true);
    ASSERT_TRUE(gpu->densitySuspended());
    gpu->setTimeframeMs(kHourMs);
    EXPECT_FALSE(gpu->densitySuspended());
    EXPECT_TRUE(gpu->resolutionIndicator().isEmpty());
    gpu->setSymbol("ETH-USD");
    EXPECT_TRUE(gpu->resolutionIndicator().isEmpty());
    gpu->setTimeframeMs(kMinuteMs);
    ASSERT_TRUE(gpu->densitySuspended());
    gpu->setActive(false);
    EXPECT_TRUE(gpu->resolutionIndicator().isEmpty());
    QObject::disconnect(connection);
}
TEST_F(DensityLayer, SuspensionDropsRetainedPictureAndSwitchesIdentity) {
    draw(); sync();
    auto held = gpu->snapshot();
    std::weak_ptr<const SpanSet> old = held;
    held.reset();
    auto wide = narrow; wide.timeHiMs = wide.timeLoMs + 8192 * kMinuteMs;
    gpu->setView(wide, true);
    EXPECT_TRUE(gpu->snapshot()->spans.empty()) << "GUI admission drops payloads before the data command runs";
    draw(wide); sync();
    ASSERT_TRUE(wait([&] { return old.expired(); }))
        << "GUI aliases and the tile frame must release the old picture after outstanding queries drain";
    gpu->setTimeframeMs(kHourMs);
    wide.timeHiMs = wide.timeLoMs + 8192.0 * kHourMs;
    gpu->setView(wide, true); gpu->setSymbol("ETH-USD"); sync();
    EXPECT_TRUE(gpu->densitySuspended());
    EXPECT_EQ(gpu->snapshot()->symbol, "ETH-USD");
    EXPECT_EQ(gpu->snapshot()->tfMs, kHourMs);
    EXPECT_TRUE(gpu->snapshot()->spans.empty()); EXPECT_FALSE(gpu->live());
    gpu->setSymbol("BTC-USD"); gpu->setTimeframeMs(kMinuteMs); gpu->setView(narrow, true);
    ASSERT_TRUE(wait([&] { return gpu->snapshot() && !gpu->snapshot()->suspended && !gpu->snapshot()->spans.empty(); }));
    draw(); EXPECT_TRUE(root->firstChild());
    EXPECT_EQ(gpu->manualTickUnits(), 100);
}
TEST_F(DensityLayer, CachedLabelsAndLateNotificationsCannotSurviveSuspension) {
    ASSERT_TRUE(wait([&] { draw(); return bool(gpu->controller()->cellQuery()->latestLabels()); }));
    auto tileStats = gpu->tileStatsPtr();
    tileStats->drawnTfMs = kMinuteMs; tileStats->drawnTickUnits = gpu->tickUnits();
    ASSERT_TRUE(gpu->labelsForFrame());
    sync();
    const auto request = gpu->postedLabelRequest();
    const auto range = gpu->liquidityRange();
    ASSERT_TRUE(range.valid);
    const auto counts = gpu->labelCounters();
    auto wide = narrow; wide.timeHiMs = wide.timeLoMs + 641 * kMinuteMs;
    // Only 6410 cells: the 16000-cell gate must not mask density rejection.
    gpu->setView(wide, true); draw(wide); sync();
    service.onData([&] {
        emit gpu->controller()->cellQuery()->labelsChanged();
        emit gpu->controller()->cellQuery()->queryFailed("late failure");
    });
    sync();
    EXPECT_FALSE(gpu->labelsForFrame()); EXPECT_FALSE(gpu->labelsPending());
    EXPECT_EQ(gpu->labelSignature(), 0u);
    EXPECT_EQ(gpu->labelCounters().results, counts.results);
    EXPECT_EQ(gpu->labelCounters().failures, counts.failures);
    EXPECT_EQ(gpu->labelCounters().retries, counts.retries);
    EXPECT_EQ(gpu->postedLabelRequest().serial, 0u);
    EXPECT_EQ(gpu->liquidityRange(), range);
    gpu->setView(narrow, true);
    ASSERT_TRUE(wait([&] {
        draw(); const auto labels = gpu->controller()->cellQuery()->latestLabels();
        return labels && labels->key.serial > request.serial;
    }));
    EXPECT_TRUE(root->firstChild());
}

TEST_F(DensityLayer, QueuedLabelsCheckGenerationAndControllerSerialBeforeStarting) {
    // Hold the data loop so the request is posted before rejection but executes after it.
    std::binary_semaphore entered{0}, release{0};
    QMetaObject::invokeMethod(gpu->controller(), [&] { entered.release(); release.acquire(); }, Qt::QueuedConnection);
    entered.acquire();
    draw();
    const auto serial = gpu->postedLabelRequest().serial;
    size_t jobsAfterRequest = SIZE_MAX;
    QMetaObject::invokeMethod(gpu->controller(), [&] { jobsAfterRequest = service.cache()->stats().jobs; }, Qt::QueuedConnection);
    auto wide = narrow; wide.timeHiMs = wide.timeLoMs + 641 * kMinuteMs;
    draw(wide); // source stays admitted: only the label generation can reject the queued request
    release.release(); sync();
    EXPECT_GT(serial, 0u);
    EXPECT_EQ(jobsAfterRequest, 0u);
    EXPECT_EQ(gpu->postedLabelRequest().serial, 0u);
    EXPECT_FALSE(gpu->labelsForFrame()); EXPECT_FALSE(gpu->labelsPending());
    // An obsolete controller publication is independently rejected, even without a GUI rejection.
    service.onData([&] { gpu->controller()->suspend("BTC-USD", kMinuteMs); });
    draw();
    service.onData([&] { jobsAfterRequest = service.cache()->stats().jobs; });
    EXPECT_EQ(jobsAfterRequest, 0u);
    gpu->setView({narrow.timeLoMs, narrow.timeHiMs + kMinuteMs, narrow.priceLo, narrow.priceHi}, true);
    ASSERT_TRUE(wait([&] { draw(); return bool(gpu->controller()->cellQuery()->latestLabels()); }));
    EXPECT_GT(gpu->postedLabelRequest().serial, serial);
}
TEST(HeatmapDensity, RealPortReleasesTheCameraMaximum) {
    UnifiedGridRenderer item;
    item.setActiveSymbol("BTC-USD");
    auto &gpu = *item.gpuHeatmapLayer();
    chart::HeatmapChartPort port(item, gpu);
    for (double width : {1920., 2560.}) for (double dpr : {1., 1.1, 2.})
        for (int64_t tf : {kMinuteMs, kHourMs}) for (int mask = 0; mask < 8; ++mask) {
            SCOPED_TRACE(testing::Message() << width << '/' << dpr << '/' << tf << '/' << mask);
            item.setSize({width, 400}); gpu.setSurface(width, 400, dpr);
            item.layers()->setHeatmapEnabled(mask & 1);
            item.layers()->setFootprintEnabled(mask & 2);
            item.layers()->setProfilesEnabled(mask & 4);
            item.view()->setTimeframe(int(tf));
            EXPECT_EQ(port.limits().maxTimeMs, 0);
            EXPECT_EQ(port.limits().densityTimeMs, gpu.maxTimeSpanMs());
            EXPECT_EQ(item.getViewState()->maxTimeSpanMs(), 8192.0 * tf);
            item.view()->setViewport(start, start + 8192 * tf, 99'900, 100'100);
            EXPECT_EQ(item.getViewState()->getVisibleTimeEnd() - item.getViewState()->getVisibleTimeStart(), 8192 * tf);
            EXPECT_GT(gpu.maxTimeSpanMs(), 0);
            EXPECT_LT(gpu.maxTimeSpanMs(), item.getViewState()->maxTimeSpanMs());
        }
}
} // namespace
int main(int argc, char **argv) {
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QGuiApplication app(argc, argv);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
