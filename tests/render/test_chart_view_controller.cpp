#include "chart/core/ChartViewController.hpp"
#include "chart/core/PublishedFrame.hpp"

#include <gtest/gtest.h>
#include <cmath>
#include <vector>

namespace {

struct FakeEnvironment final : chart::IChartEnvironment, chart::ITickOracle {
    int64_t predictTickUnits(const heatmap::gpu::ViewWindow&) const override { return 0; }

    bool isAttached = true;
    mutable int limitsReads = 0;
    mutable int recentMidReads = 0;
    double mid = 103.0;

    bool attached() const override { return isAttached; }
    chart::SurfaceFacts surface() const override { return {}; }
    double tick = 0.0;
    double drawnTick() const override { return tick; }
    double priceScale() const override { return 0.0; }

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
    std::vector<double> references;
    void setView(const heatmap::gpu::ViewWindow&, bool) override { ++setViewCalls; }
    void setReferencePrice(double price) override { references.push_back(price); }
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
    EXPECT_TRUE(sink.references.empty());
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

// The price limits (PriceCameraLimits): at least four rows of the finest offered preset, and
// only the prices the chart can compute and draw.
TEST(PriceCameraLimits, FourFinestRowsAndTheRepresentablePrices) {
    EXPECT_DOUBLE_EQ(chart::minPriceSpan(0.25), 1.0);
    EXPECT_EQ(chart::minPriceSpan(0), 0) << "no data yet";
    EXPECT_EQ(chart::minPriceSpan(std::nan("")), 0);
    for (const auto& [tick, scale] : {std::pair{1.0, 100.0}, {1e-9, 1e10}, {0.25, 4.0}}) {
        const double most = chart::maxPriceMagnitude(tick, scale);
        EXPECT_LT(3 * most / tick, 0x1p31 / 20) << "the GPU grid's int32 rows, its margin and a finer native tick";
        EXPECT_GT(most, 3000 * 1e4 * tick / 10) << "thousands of prices of ten thousand rows";
        EXPECT_TRUE(chart::representablePriceWindow(-most, most, most));
        EXPECT_FALSE(chart::representablePriceWindow(0, most * 1.001, most));
    }
    EXPECT_DOUBLE_EQ(chart::maxPriceMagnitude(1e-9, 1e6), 0x1p25 / 1e6) << "a row is at least one price unit";
    EXPECT_EQ(chart::maxPriceMagnitude(0, 100), chart::kMaxPrice) << "no grid";
    // One device pixel of the widest window without a grid is still a tick of the ladder.
    EXPECT_GE(double(heatmap::presetLadderUnits().back()), 2 * chart::kMaxPrice / 100);
    const double most = chart::maxPriceMagnitude(1, 100);
    EXPECT_TRUE(chart::representablePriceWindow(-0.04, 0.08, most));
    EXPECT_TRUE(chart::representablePriceWindow(-2, -1, most));
    EXPECT_TRUE(chart::representablePriceWindow(99'999.99, 100'000.01, most));
    EXPECT_FALSE(chart::representablePriceWindow(1, 1, most));
    EXPECT_FALSE(chart::representablePriceWindow(2, 1, most));
    EXPECT_FALSE(chart::representablePriceWindow(100'000, std::nextafter(100'000, 200'000), most));
}

// The limits the controller installs read neither the tick nor the price.
TEST(PriceCameraLimits, TheControllerLimitsIgnoreTheTickAndThePrice) {
    FakeEnvironment environment;
    FakeSink sink;
    chart::PublishedFrame published;
    chart::ChartViewController controller(environment, sink, environment, published);
    auto& view = *controller.viewPtr();
    for (const double mid : {0.07, 97'000.0}) {
        controller.session().bookMid = mid;
        for (const double tick : {0.0, 0.01, 1.0, 25.0}) {
            environment.tick = tick;
            controller.applyGpuLimits();
            EXPECT_DOUBLE_EQ(view.minPriceSpan(), 1.0) << tick;
            view.setViewport(100, 200, -1e6, 8e6);
            EXPECT_DOUBLE_EQ(view.getMinPrice(), -1e6) << mid;
            EXPECT_DOUBLE_EQ(view.getMaxPrice(), 8e6) << mid;
        }
    }
}

// The reference price of the heatmap's default tick: none while the window is another symbol's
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

// The controller gives the heatmap that price; the resting view stays where it is.
TEST(PriceCameraLimits, TheHeatmapGetsTheReferencePrice) {
    FakeEnvironment environment;
    FakeSink sink;
    chart::PublishedFrame published;
    chart::ChartViewController controller(environment, sink, environment, published);
    controller.viewPtr()->setViewport(100, 200, 10.0, 20.0);
    controller.applyGpuLimits();
    controller.session().lastTrade = 600;
    controller.applyGpuLimits();
    controller.session().bookMid = 97'000;
    controller.applyGpuLimits();
    controller.flags().reseedPrice = true;
    controller.applyGpuLimits();
    // The recording's recent mid, the last trade, the book mid, a pending symbol switch.
    EXPECT_EQ(sink.references, (std::vector<double>{103, 600, 97'000, 0}));
    EXPECT_EQ(controller.viewPtr()->getMinPrice(), 10);
    EXPECT_EQ(controller.viewPtr()->getMaxPrice(), 20);
}

} // namespace
