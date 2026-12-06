#include "chart/core/ChartViewController.hpp"
#include "chart/core/PublishedFrame.hpp"

#include <gtest/gtest.h>
#include <cmath>

namespace {

struct FakeEnvironment final : chart::IChartEnvironment, chart::ITickOracle {
    int64_t predictTickUnits(const heatmap::gpu::ViewWindow&) const override { return 0; }
    bool buildsTick(int64_t, const heatmap::gpu::ViewWindow&) const override { return false; }
    int64_t autoTickState() const override { return 0; }
    heatmap::AutoTickParams autoTickParams() const override { return {}; }
    bool setAutoPriceTick(std::optional<int64_t>) override { return false; }

    bool isAttached = true;
    mutable int limitsReads = 0;
    mutable int recentMidReads = 0;
    double mid = 103.0;

    bool attached() const override { return isAttached; }
    chart::SurfaceFacts surface() const override { return {}; }
    double tick = 0.0;
    bool manual = false;
    double drawnTick() const override { return tick; }
    double priceScale() const override { return 0.0; }
    bool manualTick() const override { return manual; }
    double manualTickPrice() const override { return manual ? tick : 0.0; }
    bool hasCurrentResolution() const override { return false; }
    bool priceScaleCurrent() const override { return false; }
    chart::SpanLimits limits() const override {
        ++limitsReads;
        return {5.0, 1000.0, 0.25};
    }
    int64_t liveAnchorMs() const override { return 0; }
    int64_t liveOpenEndMs() const override { return 0; }
    int64_t oldestAvailableMs() const override { return 0; }
    double recentMidPrice() const override {
        ++recentMidReads;
        return mid;
    }
    std::optional<heatmap::gpu::ViewWindow> restView() const override { return std::nullopt; }
};

struct FakeSink final : chart::IHeatmapViewSink {
    int setViewCalls = 0;
    void setView(const heatmap::gpu::ViewWindow&, bool) override { ++setViewCalls; }
};

TEST(ChartViewController, DetachedEnvironmentDoesNotApplyLimitsOrPublishView) {
    FakeEnvironment environment;
    FakeSink sink;
    chart::PublishedFrame published;
    chart::ChartViewController controller(environment, sink, environment, published);
    controller.viewPtr()->setViewport(100, 200, 10.0, 20.0);
    environment.isAttached = false;

    controller.applyGpuLimits();
    controller.syncGpuView();

    EXPECT_EQ(environment.limitsReads, 0);
    EXPECT_EQ(controller.viewPtr()->minTimeSpanMs(), 0.0);
    EXPECT_EQ(controller.viewPtr()->maxTimeSpanMs(), 0.0);
    EXPECT_EQ(sink.setViewCalls, 0);
}

TEST(ChartViewController, LivePriceUsesBookThenTradeThenRecentMidThenDetachedZero) {
    FakeEnvironment environment;
    FakeSink sink;
    chart::PublishedFrame published;
    chart::ChartViewController controller(environment, sink, environment, published);
    controller.session().bookMid = 101.0;
    controller.session().lastTrade = 102.0;

    EXPECT_DOUBLE_EQ(controller.gpuLivePrice(), 101.0);
    controller.session().bookMid = 0.0;
    EXPECT_DOUBLE_EQ(controller.gpuLivePrice(), 102.0);
    EXPECT_EQ(environment.recentMidReads, 0);

    controller.session().lastTrade = 0.0;
    EXPECT_DOUBLE_EQ(controller.gpuLivePrice(), 103.0);
    EXPECT_EQ(environment.recentMidReads, 1);
    environment.isAttached = false;
    EXPECT_DOUBLE_EQ(controller.gpuLivePrice(), 0.0);
    EXPECT_EQ(environment.recentMidReads, 1);
}

// The price zoom limits (PriceCameraLimits): at most twice the price rounded up to a
// power of two, at least four rows of the finest offered preset.
TEST(PriceCameraLimits, TwiceThePowerOfTwoAboveThePriceAndFourFinestRows) {
    EXPECT_DOUBLE_EQ(chart::powerOfTwoAtLeast(100), 128);
    EXPECT_DOUBLE_EQ(chart::powerOfTwoAtLeast(128), 128);
    EXPECT_DOUBLE_EQ(chart::powerOfTwoAtLeast(128.01), 256);
    EXPECT_DOUBLE_EQ(chart::powerOfTwoAtLeast(0.00001), std::ldexp(1.0, -16));
    EXPECT_DOUBLE_EQ(chart::powerOfTwoAtLeast(97'000), 131'072);
    EXPECT_EQ(chart::powerOfTwoAtLeast(0), 0);
    EXPECT_EQ(chart::powerOfTwoAtLeast(-5), 0);
    EXPECT_EQ(chart::priceSpanLimits(0.25, 103), (chart::PriceSpanLimits{1.0, 256.0}));
    EXPECT_EQ(chart::priceSpanLimits(0, 103), (chart::PriceSpanLimits{0, 256.0})) << "no data yet";
    EXPECT_EQ(chart::priceSpanLimits(0.25, 0), (chart::PriceSpanLimits{1.0, 0})) << "no price yet: no limit";
    for (double price = 1; price < 1e6; price *= 1.37) {
        const double maxSpan = chart::priceSpanLimits(0.01, price).maxSpan;
        EXPECT_GE(maxSpan, 2 * price);
        EXPECT_LT(maxSpan, 4 * price);
    }
}

// The limits the controller installs never read the tick or its mode.
TEST(PriceCameraLimits, TheControllerLimitsIgnoreTheTickAndItsMode) {
    FakeEnvironment environment;
    FakeSink sink;
    chart::PublishedFrame published;
    chart::ChartViewController controller(environment, sink, environment, published);
    controller.viewPtr()->setViewport(100, 200, 10.0, 20.0);
    controller.session().bookMid = 97'000;
    for (const bool manual : {false, true})
        for (const double tick : {0.0, 0.01, 1.0, 25.0}) {
            environment.manual = manual;
            environment.tick = tick;
            controller.applyGpuLimits();
            EXPECT_DOUBLE_EQ(controller.viewPtr()->minPriceSpan(), 1.0) << manual << " " << tick;
            EXPECT_DOUBLE_EQ(controller.viewPtr()->maxPriceSpan(), 262'144) << manual << " " << tick;
        }
}

TEST(PriceCameraLimits, TheZeroFloorMovesTheWindowUpWithItsSpan) {
    double lo = -10, hi = 90;
    chart::keepAboveZero(lo, hi);
    EXPECT_EQ(lo, 0);
    EXPECT_EQ(hi, 100);
    lo = 5, hi = 50;
    chart::keepAboveZero(lo, hi);
    EXPECT_EQ(lo, 5);
    EXPECT_EQ(hi, 50);
    lo = -0.000002, hi = 0.000006; // a tiny symbol's units
    chart::keepAboveZero(lo, hi);
    EXPECT_EQ(lo, 0);
    EXPECT_DOUBLE_EQ(hi, 0.000008);
}

// The price that sets the zoom-out limit: none while the window is another symbol's
// (reseed or carry pending), then the book mid, the last trade, the recording's recent
// mid, the newest visible close.
TEST(PriceCameraLimits, TheReferencePriceChain) {
    int recentReads = 0, closeReads = 0;
    auto recent = [&](double v) { return [&recentReads, v] { ++recentReads; return v; }; };
    auto close = [&](double v) { return [&closeReads, v] { ++closeReads; return v; }; };
    EXPECT_EQ(chart::referencePrice({true, false, 101, 102}, recent(103), close(104)), 0) << "reseed pending";
    EXPECT_EQ(chart::referencePrice({false, true, 101, 102}, recent(103), close(104)), 0) << "carry pending";
    EXPECT_EQ(chart::referencePrice({false, false, 101, 102}, recent(103), close(104)), 101) << "book mid";
    EXPECT_EQ(chart::referencePrice({false, false, 0, 102}, recent(103), close(104)), 102) << "last trade";
    EXPECT_EQ(recentReads, 0);
    EXPECT_EQ(chart::referencePrice({false, false, 0, 0}, recent(103), close(104)), 103) << "recording mid";
    EXPECT_EQ(closeReads, 0);
    EXPECT_EQ(chart::referencePrice({false, false, 0, 0}, recent(0), close(104)), 104) << "newest close";
    EXPECT_EQ(chart::referencePrice({false, false, 0, 0}, recent(0), close(0)), 0) << "nothing known";
}

// The controller installs the limit from that chain (book mid 97,000 -> 2 x 131,072; the
// recording mid 103 when no live price -> 2 x 128).
TEST(PriceCameraLimits, TheControllerLimitFollowsTheReferenceChain) {
    FakeEnvironment environment;
    FakeSink sink;
    chart::PublishedFrame published;
    chart::ChartViewController controller(environment, sink, environment, published);
    controller.viewPtr()->setViewport(100, 200, 10.0, 20.0);
    controller.applyGpuLimits();
    EXPECT_DOUBLE_EQ(controller.viewPtr()->maxPriceSpan(), 256) << "the recording's recent mid";
    controller.session().lastTrade = 600;
    controller.applyGpuLimits();
    EXPECT_DOUBLE_EQ(controller.viewPtr()->maxPriceSpan(), 2048) << "the last trade";
    controller.session().bookMid = 97'000;
    controller.applyGpuLimits();
    EXPECT_DOUBLE_EQ(controller.viewPtr()->maxPriceSpan(), 262'144) << "the book mid";
    controller.flags().reseedPrice = true;
    controller.applyGpuLimits();
    EXPECT_DOUBLE_EQ(controller.viewPtr()->maxPriceSpan(), 0) << "a symbol switch pending: no limit";
}

} // namespace
