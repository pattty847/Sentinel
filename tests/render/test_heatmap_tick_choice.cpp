// The production tick chooser (HeatmapGpuLayer::chooseTickForView, with the real
// HeatmapSourceController behind it) over the synthetic HMC2 recording: its cost per
// changed view (the DISABLED_ benchmark, run alone through the build queue) and its
// allocation rule on the render path (CONTRIBUTING.md "Hot paths"), for the main
// chart's layer and for the lab's LabItem (its updatePaintNode, called directly: no
// window, so no scene graph renders the node).
//
// Benchmark: test_heatmap_tick_choice --gtest_also_run_disabled_tests
//            --gtest_filter='HeatmapTickChoice.DISABLED_*'
#include "SyntheticHmc2Fixture.hpp"
#include "heatmap/HeatmapSpanPlanner.hpp"
#include "lab/LabData.hpp"
#include "lab/LabItem.hpp"
#include "render/ChartRaster.hpp"
#include "render/heatmap/HeatmapGpuLayer.hpp"
#include <QGuiApplication>
#include <QElapsedTimer>
#include <QEventLoop>
#include <gtest/gtest.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <set>
#include <vector>
#include <tuple>

namespace {
thread_local bool gCount = false;
thread_local size_t gAllocations = 0, gBytes = 0;
} // namespace
void *operator new(std::size_t n) {
    if (gCount) ++gAllocations, gBytes += n;
    if (void *p = std::malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}
void *operator new[](std::size_t n) { return ::operator new(n); }
void operator delete(void *p) noexcept { std::free(p); }
void operator delete[](void *p) noexcept { std::free(p); }
void operator delete(void *p, std::size_t) noexcept { std::free(p); }
void operator delete[](void *p, std::size_t) noexcept { std::free(p); }

namespace {
using namespace synthetic_hmc2;
using heatmap::gpu::ViewWindow;
constexpr int64_t kDays = 3;

struct Scenario {
    const char *name;
    int64_t tfMs;
    ViewWindow start;
    double panPricePerStep; // the time step is tf / 7 (every view is a new one)
};
// 1m: a two-hour window over $600 (beyond the near band) and over $100 (near the
// mid, where more finer candidates are tried before one builds). 15m: 2.25 days.
const Scenario kScenarios[] = {
    {"1m 2h wide", minute, {double(epoch + 24 * kHourMs), double(epoch + 26 * kHourMs), 99'850, 100'450}, 0.37},
    {"1m 2h narrow", minute, {double(epoch + 24 * kHourMs), double(epoch + 26 * kHourMs), 100'050, 100'150}, 0.05},
    {"15m 2.25d", 15 * minute, {double(epoch + 4 * kHourMs), double(epoch + 58 * kHourMs), 99'500, 100'800}, 0.37},
};

std::vector<ViewWindow> panViews(const Scenario &s, int n) {
    std::vector<ViewWindow> out;
    for (int k = 0; k < n; ++k) {
        const double dt = double(s.tfMs) / 7 * k, dp = s.panPricePerStep * k;
        out.push_back({s.start.timeLoMs + dt, s.start.timeHiMs + dt, s.start.priceLo + dp, s.start.priceHi + dp});
    }
    return out;
}
// Price zoom about the centre: out by `factor` per step for n/2 steps, then back in.
std::vector<ViewWindow> zoomViews(const Scenario &s, int n, double factor) {
    std::vector<ViewWindow> out;
    const double centre = (s.start.priceLo + s.start.priceHi) / 2, half = (s.start.priceHi - s.start.priceLo) / 2;
    for (int k = 0; k < n; ++k) {
        const double h = half * std::pow(factor, k < n / 2 ? k : n - k);
        out.push_back({s.start.timeLoMs, s.start.timeHiMs, centre - h, centre + h});
    }
    return out;
}
ViewWindow extent(const std::vector<ViewWindow> &views) {
    ViewWindow e = views.front();
    for (const auto &v : views) {
        e.timeLoMs = std::min(e.timeLoMs, v.timeLoMs), e.timeHiMs = std::max(e.timeHiMs, v.timeHiMs);
        e.priceLo = std::min(e.priceLo, v.priceLo), e.priceHi = std::max(e.priceHi, v.priceHi);
    }
    return e;
}

// A layer on the lab service with every column of `views` loaded and the data path quiet.
class LoadedLayer {
public:
    heatmap::gpu::HeatmapGpuLayer layer;
    LoadedLayer(int64_t tfMs, const std::vector<ViewWindow> &views) : tfMs_(tfMs), extent_(extent(views)) {
        layer.setSymbol("BTC-USD");
        layer.setTimeframeMs(tfMs);
        layer.setSurface(1500, 800, 1);
        layer.setView(extent_, true);
        layer.setReferencePrice(100'000);
        layer.setService(&lab::LabData::instance().service());
        layer.setActive(true);
    }
    ~LoadedLayer() { layer.setService(nullptr); }
    // Columns of the extent with a present source in the summary the chooser reads.
    size_t presentColumns() const {
        const auto snapshot = layer.snapshot();
        if (!snapshot || snapshot->tfMs != tfMs_) return 0;
        const auto latest = layer.controller() ? layer.controller()->latestResolution() : nullptr;
        const auto &summary = latest && latest->tfMs == tfMs_ ? *latest : snapshot->resolution;
        size_t n = 0;
        for (const auto &c : summary.columns) {
            if (double(c.startMs) < extent_.timeLoMs - tfMs_ || double(c.startMs) >= extent_.timeHiMs) continue;
            for (const auto &source : c.sources)
                if (source.state == heatmap::BucketState::Present) { ++n; break; }
        }
        return n;
    }
    size_t expectedColumns() const {
        const int64_t lo = int64_t(std::floor(extent_.timeLoMs / double(tfMs_))) * tfMs_;
        return size_t((int64_t(std::ceil(extent_.timeHiMs / double(tfMs_))) * tfMs_ - lo) / tfMs_);
    }
    // Loads, then waits until no new snapshot arrived for 500 ms (the tick commits too).
    bool settle() {
        QElapsedTimer total;
        total.start();
        const void *last = nullptr;
        QElapsedTimer quiet;
        quiet.start();
        while (total.elapsed() < 60'000) {
            layer.chooseTickForView(extent_);
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            const void *now = layer.controller() ? layer.controller()->latestSnapshot().get() : nullptr;
            if (now != last) last = now, quiet.restart();
            if (presentColumns() >= expectedColumns() && quiet.elapsed() > 500) return true;
        }
        return false;
    }

private:
    int64_t tfMs_;
    ViewWindow extent_;
};

struct Sample {
    double us = 0;
    size_t allocations = 0, bytes = 0;
};
Sample timedChoice(heatmap::gpu::HeatmapGpuLayer &layer, const ViewWindow &view) {
    gAllocations = gBytes = 0;
    gCount = true;
    const auto t0 = std::chrono::steady_clock::now();
    layer.chooseTickForView(view);
    const auto t1 = std::chrono::steady_clock::now();
    gCount = false;
    return {std::chrono::duration<double, std::micro>(t1 - t0).count(), gAllocations, gBytes};
}
double quantile(std::vector<double> v, double q) {
    std::sort(v.begin(), v.end());
    return v[std::min(v.size() - 1, size_t(q * double(v.size() - 1) + 0.5))];
}
void report(const char *scenario, const char *motion, const char *mode, const char *cache,
            const std::vector<Sample> &samples) {
    std::vector<double> us;
    double allocations = 0, bytes = 0;
    size_t maxAllocations = 0;
    for (const auto &s : samples) {
        us.push_back(s.us);
        allocations += double(s.allocations), bytes += double(s.bytes);
        maxAllocations = std::max(maxAllocations, s.allocations);
    }
    const double n = double(samples.size());
    std::printf("TICK_BENCH | %-12s | %-4s | %-6s | %-4s | n=%3zu | allocs/call %8.1f (max %5zu) | bytes/call %9.0f | "
                "median %8.2f us | p99 %8.2f us | max %8.2f us\n",
                scenario, motion, mode, cache, samples.size(), allocations / n, maxAllocations, bytes / n,
                quantile(us, 0.5), quantile(us, 0.99), quantile(us, 1.0));
}
} // namespace

// The render path's rule with the real tick authority: once the scratch has grown,
// a changed view (pan, price zoom inside the hysteresis band) allocates nothing.
// The tick stays put, so no proposal is queued (a tick change posts one event).
TEST(HeatmapTickChoice, ChangedViewsAllocateNothingAfterWarmUp) {
    for (const auto &scenario : kScenarios) {
        auto views = panViews(scenario, 100);
        const auto zoom = zoomViews(scenario, 60, 1.001);
        views.insert(views.end(), zoom.begin(), zoom.end());
        LoadedLayer loaded(scenario.tfMs, views);
        ASSERT_TRUE(loaded.settle()) << scenario.name;
        for (const auto &v : views) loaded.layer.chooseTickForView(v); // warm-up: the scratch grows
        QCoreApplication::processEvents(QEventLoop::AllEvents, 200);   // the startup tick commits
        const int64_t tick = loaded.layer.tickUnits();
        ASSERT_GT(tick, 0) << scenario.name;
        size_t allocations = 0, bytes = 0;
        for (const auto &v : views) {
            const auto sample = timedChoice(loaded.layer, v);
            allocations += sample.allocations, bytes += sample.bytes;
            ASSERT_EQ(loaded.layer.predictTickUnits(v), tick) << scenario.name;
        }
        EXPECT_EQ(allocations, 0u) << scenario.name << ": " << bytes << " bytes over " << views.size() << " views";
        std::printf("%s: %zu allocations over %zu changed views, tick %lld\n", scenario.name, allocations,
                    views.size(), (long long)tick);
    }
}

// The lab chart chooses its tick in LabItem::updatePaintNode (GUI thread blocked):
// after warm-up a changed view allocates nothing there either. The first call
// creates the node; later calls only refill its frame.
class LabProbe : public lab::LabItem {
public:
    QSGNode *paint(QSGNode *old) { return updatePaintNode(old, nullptr); }
};
TEST(HeatmapTickChoice, LabItemChangedViewsAllocateNothingAfterWarmUp) {
    const auto &scenario = kScenarios[0];
    auto views = panViews(scenario, 100);
    const auto zoom = zoomViews(scenario, 60, 1.001);
    views.insert(views.end(), zoom.begin(), zoom.end());
    LabProbe item;
    item.setSize({1500, 800});
    item.setInitialView(extent(views));
    item.loadReal(int(kDays * 24));
    QElapsedTimer total;
    total.start();
    QSGNode *node = nullptr;
    auto loaded = [&] {
        const auto snapshot = item.snapshot();
        size_t n = 0;
        if (snapshot && snapshot->tfMs == scenario.tfMs)
            for (const auto &c : snapshot->resolution.columns)
                if (double(c.startMs) >= extent(views).timeLoMs - double(minute) &&
                    double(c.startMs) < extent(views).timeHiMs)
                    for (const auto &source : c.sources)
                        if (source.state == heatmap::BucketState::Present) { ++n; break; }
        const auto e = extent(views);
        return n >= size_t(std::ceil(e.timeHiMs / double(minute)) - std::floor(e.timeLoMs / double(minute)));
    };
    while (!(loaded() && item.tickUnits() > 0) && total.elapsed() < 60'000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        node = item.paint(node);
    }
    ASSERT_TRUE(loaded() && item.tickUnits() > 0);
    for (const auto &v : views) item.setView(v), node = item.paint(node); // warm-up: the scratch grows
    QCoreApplication::processEvents(QEventLoop::AllEvents, 100);
    const int64_t tick = item.tickUnits();
    size_t allocations = 0, bytes = 0;
    for (const auto &v : views) {
        item.setView(v); // posts the view to the controller (allocates; not the render path)
        gAllocations = gBytes = 0;
        gCount = true;
        node = item.paint(node);
        gCount = false;
        allocations += gAllocations, bytes += gBytes;
        ASSERT_EQ(item.tickUnits(), tick);
    }
    EXPECT_EQ(allocations, 0u) << bytes << " bytes over " << views.size() << " views";
    std::printf("lab item: %zu allocations over %zu changed views, tick %lld\n", allocations, views.size(),
                (long long)tick);
    delete node;
}

// An unrelated memory update keeps the reference default; a remembered choice wins.
TEST(HeatmapTickChoice, TickMemoryUpdateKeepsTheReferenceDefault) {
    const auto &scenario = kScenarios[0];
    LoadedLayer loaded(scenario.tfMs, {scenario.start});
    auto &layer = loaded.layer;
    ASSERT_TRUE(loaded.settle());
    QCoreApplication::processEvents(QEventLoop::AllEvents, 200); // the startup tick commits
    const int64_t tick = layer.tickUnits();
    ASSERT_GT(tick, 0);
    auto settings = layer.settings();

    layer.setSettings(settings);
    ASSERT_TRUE(layer.manualTickLocked());
    ASSERT_EQ(layer.manualTickUnits(), tick);
    const ViewWindow zoomed{scenario.start.timeLoMs, scenario.start.timeHiMs, 100'095, 100'105};
    ASSERT_EQ(layer.predictTickUnits(zoomed), tick);

    heatmap::ManualTickMemory other;
    ASSERT_TRUE(other.set("ETH-USD", scenario.tfMs, 500));
    layer.setTickMemory(other);
    EXPECT_TRUE(layer.manualTickLocked()) << "the memory update unlocked the drawn tick";
    EXPECT_EQ(layer.manualTickUnits(), tick);
    EXPECT_EQ(layer.predictTickUnits(zoomed), tick);

    const int64_t remembered = tick == 500 ? 1000 : 500;
    heatmap::ManualTickMemory named = other;
    ASSERT_TRUE(named.set("BTC-USD", scenario.tfMs, remembered));
    layer.setTickMemory(named);
    EXPECT_TRUE(layer.manualTickLocked());
    EXPECT_EQ(layer.manualTickUnits(), remembered);
}

// The tick call sites agree, and no resting tick draws rows under one device pixel:
// the render-time chooser (chooseTickForView, committed), the zoom ladder's prediction
// (predictTickUnits). Over a price zoom from $8 to about $80,000 at dpr 1 and 2,
// the Manual tick is the finest preset.
TEST(HeatmapTickChoice, TheCallSitesAgreeAndNoTickDrawsUnderOnePixel) {
    const auto &scenario = kScenarios[1];
    const double centre = (scenario.start.priceLo + scenario.start.priceHi) / 2;
    std::vector<ViewWindow> views;
    for (double span = 8; span < 80'000; span *= 1.13)
        views.push_back({scenario.start.timeLoMs, scenario.start.timeHiMs, centre - span / 2, centre + span / 2});
    LoadedLayer loaded(scenario.tfMs, views);
    ASSERT_TRUE(loaded.settle());
    auto &layer = loaded.layer;
    ASSERT_FALSE(layer.offeredTickUnits().empty());
    const int64_t finest = layer.offeredTickUnits().front();
    for (const double dpr : {1.0, 2.0}) {
        SCOPED_TRACE(testing::Message() << "Manual dpr " << dpr);
        auto settings = layer.settings();
        settings.manualTick = finest;
        layer.setSettings(settings, true);
        layer.setSurface(1500, 800, dpr);
        const double heightDev = 800 * dpr, scale = layer.priceScale();
        for (int pass = 0; pass < 2; ++pass) // out, then back in
            for (size_t i = 0; i < views.size(); ++i) {
                const auto &v = views[pass ? views.size() - 1 - i : i];
                for (int k = 0; k < 3; ++k) {
                    layer.chooseTickForView(v);
                    QCoreApplication::processEvents(QEventLoop::AllEvents, 5); // the commit
                }
                const int64_t tick = layer.tickUnits();
                ASSERT_GT(tick, 0);
                const double rows = double(tick) * heightDev / ((v.priceHi - v.priceLo) * scale);
                EXPECT_GE(rows, 1.0 - 1e-9) << "span " << v.priceHi - v.priceLo << " tick " << tick;
                EXPECT_EQ(layer.predictTickUnits(v), tick) << "span " << v.priceHi - v.priceLo;
                EXPECT_EQ(layer.manualTickUnits(), finest) << "the Manual choice stays";
            }
    }
    // Lifecycle states in Manual (dpr 2): from the finest view, the stored window widens while
    // no snapshot of the symbol and timeframe is chosen from yet (a timeframe switch pending;
    // a symbol switch with a carried window, before the price view is known and after),
    // and over empty history (time before the loaded data). The chooser and the predictor
    // agree and draw rows of at least one device px (no tick: the camera draws rows of one
    // device px of the stored span).
    const double heightDev = 1600;
    auto drawnRows = [&](int64_t tick, const ViewWindow &v) {
        return tick > 0 ? double(tick) * heightDev / ((v.priceHi - v.priceLo) * layer.priceScale()) : 1.0;
    };
    auto settleOn = [&](const ViewWindow &v) {
        for (int k = 0; k < 3; ++k) {
            layer.chooseTickForView(v);
            QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        }
    };
    const ViewWindow wide{scenario.start.timeLoMs, scenario.start.timeHiMs, centre - 20'000, centre + 20'000};
    auto expectDrawable = [&](const ViewWindow &v, const char *state) {
        SCOPED_TRACE(state);
        EXPECT_GE(drawnRows(layer.predictTickUnits(v), v), 1.0 - 1e-9) << "the prediction";
        settleOn(v);
        const int64_t tick = layer.tickUnits();
        EXPECT_GE(drawnRows(tick, v), 1.0 - 1e-9) << "the committed tick " << tick;
        EXPECT_EQ(layer.predictTickUnits(v), tick);
    };
    auto fine = [&] {
        layer.setView(views.front(), true);
        settleOn(views.front());
        return layer.tickUnits();
    };
    ASSERT_GT(fine(), 0);
    layer.setTimeframeMs(5 * minute);
    expectDrawable(wide, "timeframe switch pending");
    layer.setTimeframeMs(scenario.tfMs);
    ASSERT_TRUE(loaded.settle());
    ASSERT_GT(fine(), 0);
    layer.setSymbol("ETH-USD");
    EXPECT_GE(drawnRows(layer.predictTickUnits(wide), wide), 1.0 - 1e-9) << "symbol switch, price unknown";
    layer.setView(wide, true);
    expectDrawable(wide, "symbol switch, carried window");
    layer.setSymbol("BTC-USD");
    layer.setReferencePrice(100'000);
    ASSERT_TRUE(loaded.settle());
    ASSERT_GT(fine(), 0);
    const double before = 30 * kDays * kHourMs; // empty history: before the loaded data
    const ViewWindow empty{wide.timeLoMs - before, wide.timeHiMs - before, wide.priceLo, wide.priceHi};
    layer.setView(empty, true);
    expectDrawable(empty, "empty history");
}

// One source's minute columns on a native grid of `tick` units over the price units
// [lo, end), for [t0, t1).
heatmap::SparseColumns bandColumns(int64_t tick, int64_t lo, int64_t end, int64_t t0, int64_t t1) {
    heatmap::SparseColumns out{"BTC-USD", "test", minute, t0, t1, {}, {}};
    out.scannedRanges = {{t0, t1}};
    for (int64_t t = t0; t < t1; t += minute) {
        heatmap::NativeColumn n;
        n.grid = {1, tick, 100};
        n.observedMs = uint64_t(minute);
        n.coverage[0] = {{lo / tick, end / tick - 1, uint64_t(minute)}};
        n.coverage[1] = n.coverage[0];
        out.columns.push_back({t, uint64_t(minute), 0, {n}});
    }
    return out;
}

TEST(HeatmapTickChoice, ManualDollarRowsReachOneLogicalPixelAndCueAtTheDeviceFloor) {
    const int64_t t0 = epoch, t1 = epoch + 3 * minute;
    auto history = std::make_shared<heatmap::SpanSet>();
    history->version = 1; history->symbol = "BTC-USD"; history->tfMs = minute;
    history->priceScale = 100; history->priceScaleKnown = true;
    history->resolution = heatmap::summarizeResolution(
        bandColumns(100, 9'000'000, 11'000'000, t0, t1), "history", minute, t0, t1);
    auto summary = std::make_shared<heatmap::ResolutionSummary>(history->resolution);
    for (double dpr : {1., 1.1, 2.}) {
        SCOPED_TRACE(dpr);
        heatmap::gpu::HeatmapGpuLayer layer;
        layer.setSymbol("BTC-USD"); layer.setTimeframeMs(minute); layer.setSurface(1500, 400, dpr);
        auto settings = layer.settings(); settings.manualTick = 100; layer.setSettings(settings, true);
        auto choose = [&](double span, int64_t expected, bool cue) {
            const ViewWindow view{double(t0), double(t1), 100'000 - span / 2, 100'000 + span / 2};
            layer.chooseTickForTest(history, summary, view);
            QCoreApplication::processEvents();
            EXPECT_EQ(layer.tickUnits(), expected);
            EXPECT_EQ(layer.predictTickUnits(view), expected);
            EXPECT_EQ(layer.manualTickUnits(), 100);
            EXPECT_EQ(layer.resolutionIndicator().contains("rows are too thin at this zoom"), cue);
        };
        choose(200, 100, false); // clear the coarser-tick hysteresis
        choose(400, 100, false); // exactly one logical pixel: $1 must still draw
        choose(400 * dpr, 100, false); // existing finer device-pixel boundary on Retina
        choose(400 * dpr * 1.01, 200, true);
        choose(400 * dpr / 1.24, 200, true); // retain the warning until the return margin
        choose(400 * dpr / 1.25, 100, false);
    }
}

// The resolution indicator reports the chooser's own decision over the merged (history
// and live) summary: Manual $1 at $1,000 over 400 px draws $5. With $1 history over
// [$99,000, $101,000) only, $5 keeps every $1 row: the notice says the rows are too thin.
// When the newest (live) column holds only the band [$99,996, $100,004), no preset with
// rows of 1 px keeps it ($5 is on its grid): the notice adds that the $1 data veils at $5.
TEST(HeatmapTickChoice, TheIndicatorReportsTheChoosersDecisionOverTheMergedSummary) {
    heatmap::gpu::HeatmapGpuLayer layer;
    layer.setSymbol("BTC-USD");
    layer.setTimeframeMs(minute);
    layer.setSurface(1500, 400, 1);
    auto settings = layer.settings();

    settings.manualTick = 100;
    layer.setSettings(settings, true);
    ASSERT_TRUE(layer.manualTickLocked());
    const int64_t t0 = epoch, t1 = epoch + 3 * minute;
    const ViewWindow view{double(t0), double(t1), 99'500, 100'500};
    auto history = std::make_shared<heatmap::SpanSet>();
    history->version = 1;
    history->symbol = "BTC-USD";
    history->tfMs = minute;
    history->priceScale = 100;
    history->priceScaleKnown = true;
    history->resolution = heatmap::summarizeResolution(bandColumns(100, 9'900'000, 10'100'000, t0, t1 - minute),
                                                       "any.history", minute, t0, t1 - minute);
    auto plain = std::make_shared<heatmap::ResolutionSummary>(history->resolution);
    layer.chooseTickForTest(history, plain, view);
    QCoreApplication::processEvents(); // the notice's queued commit
    EXPECT_EQ(layer.tickUnits(), 500);
    QString text = layer.resolutionIndicator();
    EXPECT_TRUE(text.contains("rows are too thin at this zoom")) << text.toStdString();
    EXPECT_FALSE(text.contains("veiled at")) << text.toStdString();
    auto merged = std::make_shared<heatmap::ResolutionSummary>(history->resolution);
    heatmap::mergeResolution(*merged, heatmap::summarizeResolution(bandColumns(100, 9'999'600, 10'000'400, t1 - minute, t1),
                                                                   "any.live", minute, t1 - minute, t1));
    layer.chooseTickForTest(history, merged, view);
    QCoreApplication::processEvents();
    EXPECT_EQ(layer.tickUnits(), 500) << "$5 on the $1 grid";
    text = layer.resolutionIndicator();
    EXPECT_TRUE(text.contains("rows are too thin at this zoom")) << text.toStdString();
    EXPECT_TRUE(text.contains("data in view is veiled at")) << text.toStdString();
}

// The default must come from the latched reference, not the initial camera's zoom.
TEST(HeatmapTickChoice, FreshSymbolAndTimeframeUseTheReferencePreset) {
    heatmap::gpu::HeatmapGpuLayer layer;
    layer.setSurface(800, 800, 1);
    for (const auto &[symbol, price, native, expected] : {
             std::tuple{"BTC-USD", 46'500.0, int64_t(100), int64_t(500)},
             std::tuple{"ETH-USD", 3'500.0, int64_t(5), int64_t(100)},
             std::tuple{"COARSE-USD", 46'500.0, int64_t(1000), int64_t(1000)}}) {
        layer.setSymbol(symbol);
        for (const int64_t tf : {minute, 5 * minute}) {
            layer.setTimeframeMs(tf);
            auto snapshot = std::make_shared<heatmap::SpanSet>();
            snapshot->version = uint64_t(tf);
            snapshot->symbol = symbol;
            snapshot->tfMs = tf;
            snapshot->priceScale = 100;
            snapshot->priceScaleKnown = true;
            snapshot->resolution = {tf, 100, {{epoch, {{"test", heatmap::BucketState::Present,
                                                       {native}, native, {{0, 100'000'000}}}}}}};
            const ViewWindow view{double(epoch), double(epoch + tf), price - 10, price + 10};
            if (tf == minute) {
                layer.chooseTickForTest(snapshot, {}, view);
                EXPECT_EQ(layer.tickUnits(), 0) << "no reference price: wait instead of choosing from zoom";
            }
            if (std::string_view(symbol) == "BTC-USD" && tf == minute) {
                auto coarse = std::make_shared<heatmap::SpanSet>(*snapshot);
                auto &source = coarse->resolution.columns.front().sources.front();
                source.nativeTicks = {1000};
                source.commonUnits = 1000;
                layer.chooseTickForTest(coarse, {}, view);
                layer.setReferencePrice(price);
                EXPECT_EQ(layer.manualTickUnits(), 1000) << "only the coarse source has arrived";
            }
            layer.setReferencePrice(price);
            // The second timeframe has live resolution only: the menu and default
            // must use the merged summary even before history builds.
            auto merged = std::make_shared<heatmap::ResolutionSummary>(snapshot->resolution);
            if (tf == 5 * minute) snapshot->resolution.columns.clear();
            layer.chooseTickForTest(snapshot, merged, view);
            EXPECT_EQ(layer.manualTickUnits(), expected) << symbol << " tf=" << tf;
            EXPECT_TRUE(layer.tickSuggested());
            EXPECT_EQ(layer.tickUnits(), expected) << "draws at the reference preset at this zoom";
            const auto offered = layer.offeredTickUnits();
            EXPECT_NE(std::find(offered.begin(), offered.end(), expected), offered.end());
            layer.setReferencePrice(price * 10);
            EXPECT_EQ(layer.manualTickUnits(), expected) << "the reference is latched per symbol";
        }
    }
}

TEST(HeatmapTickChoice, RememberedManualTickWinsOverReferenceDefault) {
    heatmap::gpu::HeatmapGpuLayer layer;
    layer.setSymbol("BTC-USD");
    layer.setSurface(800, 800, 1);
    heatmap::ManualTickMemory memory;
    ASSERT_TRUE(memory.set("BTC-USD", minute, 200));
    ASSERT_TRUE(memory.set("BTC-USD", 5 * minute, 1000));
    layer.setTickMemory(memory);
    layer.setReferencePrice(46'500);
    for (const auto &[tf, expected] : {std::pair{minute, int64_t(200)}, std::pair{5 * minute, int64_t(1000)}}) {
        layer.setTimeframeMs(tf);
        auto snapshot = std::make_shared<heatmap::SpanSet>();
        snapshot->symbol = "BTC-USD";
        snapshot->tfMs = tf;
        snapshot->priceScale = 100;
        snapshot->priceScaleKnown = true;
        snapshot->resolution = {tf, 100, {{epoch, {{"test", heatmap::BucketState::Present,
                                                   {100}, 100, {{0, 100'000'000}}}}}}};
        layer.chooseTickForTest(snapshot, {}, {double(epoch), double(epoch + tf), 46'490, 46'510});
        EXPECT_EQ(layer.manualTickUnits(), expected);
        EXPECT_EQ(layer.tickUnits(), expected);
        EXPECT_FALSE(layer.tickSuggested());
    }
}

TEST(HeatmapTickChoice, SavedEthOneHourTickSurvivesFilteredPresetRefresh) {
    heatmap::gpu::HeatmapGpuLayer layer;
    layer.setSymbol("ETH-USD");
    layer.setTimeframeMs(heatmap::kHourMs);
    layer.setSurface(800, 800, 1);
    heatmap::ManualTickMemory memory;
    ASSERT_TRUE(memory.set("ETH-USD", heatmap::kHourMs, 250));
    layer.setTickMemory(memory); // restoreTick loads the saved $2.50
    layer.setReferencePrice(3'500); // a default would otherwise choose an allowed tick
    auto snapshot = std::make_shared<heatmap::SpanSet>();
    snapshot->symbol = "ETH-USD";
    snapshot->tfMs = heatmap::kHourMs;
    snapshot->priceScale = 100;
    snapshot->priceScaleKnown = true;
    snapshot->resolution = {heatmap::kHourMs, 100, {{epoch, {{"test", heatmap::BucketState::Present,
        {10}, 10, {{0, 100'000'000}}}}}}};
    layer.chooseTickForTest(snapshot, {}, {double(epoch), double(epoch + heatmap::kHourMs), 3'490, 3'510});
    EXPECT_EQ(layer.manualTickUnits(), 250);
    EXPECT_EQ(layer.tickUnits(), 250);
    EXPECT_TRUE(layer.manualTickBuildable());
    const auto offered = layer.offeredTickUnits();
    EXPECT_FALSE(offered.empty());
    EXPECT_EQ(std::find(offered.begin(), offered.end(), 250), offered.end());
    EXPECT_EQ(layer.state().value("manualTickUnits").toInteger(), 250);
}

TEST(HeatmapTickChoice, EmptyTemporaryMenuFallsBackToBuildablePresets) {
    heatmap::gpu::HeatmapGpuLayer layer;
    layer.setSymbol("ETH-USD");
    layer.setTimeframeMs(heatmap::kHourMs);
    layer.setSurface(800, 800, 1);
    layer.setReferencePrice(3'500);
    auto snapshot = std::make_shared<heatmap::SpanSet>();
    snapshot->symbol = "ETH-USD";
    snapshot->tfMs = heatmap::kHourMs;
    snapshot->priceScale = 100;
    snapshot->priceScaleKnown = true;
    snapshot->resolution = {heatmap::kHourMs, 100, {{epoch, {{"test", heatmap::BucketState::Present,
        {25'000}, 25'000, {{0, 100'000'000}}}}}}};
    layer.chooseTickForTest(snapshot, {}, {double(epoch), double(epoch + heatmap::kHourMs), 3'000, 4'000});
    const auto offered = layer.offeredTickUnits();
    ASSERT_FALSE(offered.empty());
    EXPECT_EQ(offered.front(), 25'000);
    EXPECT_EQ(layer.manualTickUnits(), 25'000);
    EXPECT_TRUE(layer.manualTickBuildable());
}

// Repeated live notifications of one immutable resolution must not rebuild the
// preset menu. A finer source arriving later must still replace a coarse default.
TEST(HeatmapTickChoice, PresetsReuseResolutionAndStillResolveLateData) {
    heatmap::gpu::HeatmapGpuLayer layer;
    layer.setSymbol("BTC-USD");
    layer.setTimeframeMs(minute);
    layer.setSurface(800, 800, 1);
    layer.setReferencePrice(46'500);
    auto snapshot = std::make_shared<heatmap::SpanSet>();
    snapshot->symbol = "BTC-USD";
    snapshot->tfMs = minute;
    snapshot->priceScale = 100;
    snapshot->priceScaleKnown = true;
    auto summary = std::make_shared<heatmap::ResolutionSummary>(heatmap::ResolutionSummary{
        minute, 100, {{epoch, {{"live", heatmap::BucketState::Present, {1000}, 1000, {{0, 100'000'000}}}}}}});
    const ViewWindow view{double(epoch), double(epoch + minute), 46'490, 46'510};
    layer.chooseTickForTest(snapshot, summary, view);
    ASSERT_EQ(layer.manualTickUnits(), 1000);
    QCoreApplication::processEvents();
    gAllocations = gBytes = 0;
    gCount = true;
    for (int i = 0; i < 100; ++i) layer.chooseTickForTest(snapshot, summary, view);
    gCount = false;
    EXPECT_EQ(gAllocations, 0u) << "unchanged resolution rebuilt presets";
    auto finer = std::make_shared<heatmap::ResolutionSummary>(*summary);
    finer->columns.front().sources.front().nativeTicks = {100};
    finer->columns.front().sources.front().commonUnits = 100;
    layer.chooseTickForTest(snapshot, finer, view);
    EXPECT_EQ(layer.manualTickUnits(), 500);
    EXPECT_EQ(layer.tickUnits(), 500);
}

TEST(HeatmapTickChoice, LateDefaultTieChoosesTheFinerPreset) {
    heatmap::gpu::HeatmapGpuLayer layer;
    layer.setSymbol("TIE-USD");
    layer.setTimeframeMs(minute);
    layer.setSurface(800, 800, 1);
    layer.setReferencePrice(46'500); // $5 * 75 price units/$ = 375, midway between 250 and 500
    auto snapshot = std::make_shared<heatmap::SpanSet>();
    snapshot->symbol = "TIE-USD";
    snapshot->tfMs = minute;
    snapshot->priceScale = 75;
    snapshot->priceScaleKnown = true;
    snapshot->resolution = {minute, 75, {{epoch, {{"coarse", heatmap::BucketState::Present,
                                                  {500}, 500, {{0, 100'000'000}}}}}}};
    const ViewWindow view{double(epoch), double(epoch + minute), 46'490, 46'510};
    layer.chooseTickForTest(snapshot, {}, view);
    ASSERT_EQ(layer.manualTickUnits(), 500);
    auto finer = std::make_shared<heatmap::ResolutionSummary>(snapshot->resolution);
    finer->columns.front().sources.front().nativeTicks = {250};
    finer->columns.front().sources.front().commonUnits = 250;
    layer.chooseTickForTest(snapshot, finer, view);
    EXPECT_EQ(layer.manualTickUnits(), 250);
    EXPECT_EQ(layer.tickUnits(), 250);
    heatmap::gpu::HeatmapGpuLayer fresh;
    fresh.setSymbol("TIE-USD");
    fresh.setTimeframeMs(minute);
    fresh.setSurface(800, 800, 1);
    fresh.setReferencePrice(46'500);
    fresh.chooseTickForTest(snapshot, finer, view);
    EXPECT_EQ(fresh.tickUnits(), 250) << "the same tie rule on first resolution";
}

TEST(HeatmapTickChoice, DISABLED_ChangedViewCost) {
    constexpr int kViews = 300;
    for (const auto &scenario : kScenarios) {
        const auto pan = panViews(scenario, kViews), zoom = zoomViews(scenario, kViews, 1.01);
        auto all = pan;
        all.insert(all.end(), zoom.begin(), zoom.end());
        LoadedLayer loaded(scenario.tfMs, all);
        ASSERT_TRUE(loaded.settle()) << scenario.name << " columns " << loaded.presentColumns() << "/"
                                     << loaded.expectedColumns();
        std::printf("TICK_BENCH %s: %zu columns loaded, %zu in the first view\n", scenario.name,
                    loaded.presentColumns(),
                    size_t((scenario.start.timeHiMs - scenario.start.timeLoMs) / double(scenario.tfMs)));
        for (const int64_t preset : {100, 1000}) {
            {
                auto settings = loaded.layer.settings();

                settings.manualTick = preset;
                loaded.layer.setSettings(settings, true);
                QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
            }
            for (const auto *views : {&pan, &zoom}) {
                for (const auto &v : *views) loaded.layer.chooseTickForView(v); // warm pass
                std::vector<Sample> miss, hit;
                std::set<int64_t> ticks;
                for (const auto &v : *views) {
                    miss.push_back(timedChoice(loaded.layer, v));
                    hit.push_back(timedChoice(loaded.layer, v));
                    ticks.insert(loaded.layer.predictTickUnits(v));
                }
                const char *motion = views == &pan ? "pan" : "zoom";
                const char *mode = "Manual";
                report(scenario.name, motion, mode, "miss", miss);
                report(scenario.name, motion, mode, "hit", hit);
                std::printf("TICK_BENCH   distinct ticks over the %s: %zu\n", motion, ticks.size());
                QCoreApplication::processEvents(QEventLoop::AllEvents, 50); // queued proposals
            }
        }
    }
}

int main(int argc, char **argv) {
    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")) qputenv("QT_QPA_PLATFORM", "offscreen");
    // The recording outlives the application: LabData shuts down (and its transport
    // stops polling availability) when the application is destroyed.
    QTemporaryDir fixture;
    QGuiApplication app(argc, argv);
    ::testing::InitGoogleTest(&argc, argv);
    writeRecording(fixture, kDays * 24 * 60);
    lab::LabData::configure(fixture.path().toStdString(), epoch + kDays * 24 * kHourMs);
    return RUN_ALL_TESTS();
}
