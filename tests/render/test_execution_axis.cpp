// Tick candles' axis and the chart policies on it: slots, times behind positions, label
// spacing, and how the view opens, follows, stays put and returns. No Quick or GPU.
#include "chart/core/ChartViewController.hpp"
#include "chart/core/PublishedFrame.hpp"
#include "datasources/CandleSeriesBuffer.hpp"
#include "chart/shell/CandleBufferSource.hpp"
#include <gtest/gtest.h>

namespace {
using Axis = chart::ExecutionAxis;
const QString kTicks = QStringLiteral("TICK:BTC-USD");

struct Environment final : chart::IChartEnvironment, chart::ITickOracle, chart::IHeatmapViewSink {
    chart::SurfaceFacts size{1000, 400, 1};
    bool attached() const override { return true; }
    chart::SurfaceFacts surface() const override { return size; }
    double drawnTick() const override { return 1; }
    double priceScale() const override { return 1; }
    bool priceScaleCurrent() const override { return true; }
    chart::SpanLimits limits() const override { return {}; }
    int64_t liveAnchorMs() const override { return 0; }
    int64_t liveOpenEndMs() const override { return 0; }
    int64_t oldestAvailableMs() const override { return 0; }
    double recentMidPrice() const override { return 0; }
    std::optional<heatmap::gpu::ViewWindow> restView() const override { return std::nullopt; }
    int64_t predictTickUnits(const heatmap::gpu::ViewWindow&) const override { return 1; }
    void setView(const heatmap::gpu::ViewWindow&, bool) override {}
};

CandleSeriesBuffer::CandleBar candle(int64_t size, int64_t index, bool closed = true) {
    CandleSeriesBuffer::CandleBar bar;
    bar.timeStartMs = index * Axis::interval(size);
    bar.timeEndMs = bar.timeStartMs + Axis::interval(size);
    bar.open = 100; bar.high = 103; bar.low = 99; bar.close = 101; bar.volume = 1;
    bar.isClosed = closed;
    bar.exchangeMs = 1'797'552'000'000 + index * size; // one execution per millisecond
    return bar;
}

struct ExecutionAxisView : testing::Test {
    Environment env;
    chart::PublishedFrame published;
    chart::ChartViewController c{env, env, env, published};
    GridViewState& view = *c.viewPtr();
    CandleSeriesBuffer buffer;
    chart::CandleBufferSource source;
    // Candles [first, last], the last one forming.
    void show(int64_t size, int64_t first, int64_t last) {
        std::vector<CandleSeriesBuffer::CandleBar> bars;
        for (int64_t i = first; i <= last; ++i) bars.push_back(candle(size, i, i < last));
        buffer.replaceObserved(kTicks, Axis::interval(size), std::move(bars));
    }
    void SetUp() override {
        view.setViewportSize(1000, 400);
        view.setAutoPriceScale(false);
        view.enableAutoScroll(true);
        c.session().setSymbol(kTicks);
        c.session().timeframeMs = Axis::interval(100);
        c.session().timeframeChosen = true;
        source.setBuffer(&buffer);
        c.setCandleSource(&source);
        QObject::connect(&buffer, &CandleSeriesBuffer::candlesDirty, &c,
                         [this](const QString& s, int64_t tf, qint64 a, qint64 b) { c.candlesDirty(s, tf, a, b); });
    }
    int64_t start() const { return view.getVisibleTimeStart(); }
    int64_t end() const { return view.getVisibleTimeEnd(); }
    // Whole candles of `size` between the view's start and the newest candle's slot.
    int64_t closedInView(int64_t size, int64_t newest) const {
        return newest - (start() + Axis::interval(size) - 1) / Axis::interval(size);
    }
};

TEST(ExecutionAxis, SlotsFollowTheVerifiedRankAndEveryCandleHasTheSameWidth) {
    EXPECT_EQ(Axis::intervals(), (std::vector<int64_t>{100'000, 250'000, 1'000'000}));
    EXPECT_EQ(Axis::slotStart(10'000'037, 100), 10'000'000 * Axis::kUnitsPerExecution);
    EXPECT_EQ(Axis::slotStart(10'000'037, 250), 10'000'000 * Axis::kUnitsPerExecution);
    EXPECT_EQ(Axis::slotStart(10'000'999, 1000), 10'000'000 * Axis::kUnitsPerExecution);
    EXPECT_EQ(Axis::slotStart(10'001'000, 1000), 10'001'000 * Axis::kUnitsPerExecution);
}

TEST(ExecutionAxis, OnlyAPositionInsideACandleHasATime) {
    chart::ExecutionClock clock{true, 100'000, {{200'000, 50}, {300'000, 40}, {500'000, 70}}};
    EXPECT_FALSE(clock.at(199'999));
    EXPECT_EQ(clock.at(200'000), 50);
    EXPECT_EQ(clock.at(399'999), 40);
    EXPECT_FALSE(clock.at(400'000)) << "an absent candle has no invented time";
    EXPECT_EQ(clock.at(599'999), 70);
    EXPECT_FALSE(clock.at(600'000)) << "nothing after the newest candle";
    EXPECT_EQ(clock.range(), (std::pair<int64_t, int64_t>{40, 70}));
    clock.active = false;
    EXPECT_FALSE(clock.at(200'000));
}

TEST(ExecutionAxis, LabelStepsAreNiceCandleCounts) {
    EXPECT_EQ(Axis::labelStep(150, 150), 1);
    EXPECT_EQ(Axis::labelStep(100, 150), 2);
    EXPECT_EQ(Axis::labelStep(5, 150), 50);
    EXPECT_EQ(Axis::labelStep(4.9, 150), 50);
    EXPECT_EQ(Axis::labelStep(1, 150), 200);
    EXPECT_EQ(Axis::labelStep(0, 150), 0);
}

TEST_F(ExecutionAxisView, ClockIsReadOnlyForTheExecutionAxis) {
    show(100, 10, 20);
    chart::ExecutionClock clock;
    c.captureExecutionClock(12 * 100'000, 15 * 100'000, clock);
    ASSERT_TRUE(clock.active);
    ASSERT_EQ(clock.candles.size(), 5u); // 11..15: the edges' neighbours cost one candle
    EXPECT_EQ(clock.at(13 * 100'000 + 5), candle(100, 13).exchangeMs);
    c.session().setSymbol("BTC-USD");
    c.captureExecutionClock(0, 1'000'000, clock);
    EXPECT_FALSE(clock.active);
    EXPECT_TRUE(clock.candles.empty());
}

TEST_F(ExecutionAxisView, OpensOnTwoHundredClosedCandlesAndTheFormingOne) {
    for (const double dpr : {1., 2.}) {
        for (const double width : {150., 600., 985., 1523., 2400.}) {
            env.size = {width, 400, dpr};
            for (const int64_t size : Axis::kCandleSizes) {
                c.session().timeframeMs = Axis::interval(size);
                const double candles = double(c.livePlacement().gpuInitialSpanMs(width)) / double(Axis::interval(size));
                EXPECT_GE(candles, 201 / 0.92) << width;
                EXPECT_LE(candles, 440) << width;
                const double px = width * dpr / candles;
                if (width * dpr >= 219) EXPECT_NEAR(px, std::round(px), 1e-3) << "whole device pixels per candle";
            }
        }
    }
}

TEST_F(ExecutionAxisView, FirstCandlesPlaceTheNewestAtTheRight) {
    show(100, 1000, 2000);
    EXPECT_GE(closedInView(100, 2000), 200);
    EXPECT_LE(closedInView(100, 2000), 235);
    EXPECT_GT(end(), 2001 * 100'000);
    EXPECT_LT(end(), 2025 * 100'000);
}

TEST_F(ExecutionAxisView, FollowMovesOnlyWhenACandleOpens) {
    show(100, 1000, 2000);
    const auto before = start();
    auto forming = candle(100, 2000, false);
    forming.high = 120;
    ASSERT_TRUE(buffer.extendObserved(kTicks, 100'000, {forming}));
    EXPECT_EQ(start(), before) << "more executions in the open candle";
    ASSERT_TRUE(buffer.extendObserved(kTicks, 100'000, {candle(100, 2000), candle(100, 2001), candle(100, 2002, false)}));
    EXPECT_EQ(start(), before + 2 * 100'000);
}

TEST_F(ExecutionAxisView, ADetachedViewKeepsItsExecutionsUntilReturnToLatest) {
    show(100, 1000, 2000);
    view.enableAutoScroll(false);
    view.setViewport(1200 * 100'000, 1400 * 100'000, 90, 110);
    ASSERT_TRUE(buffer.extendObserved(kTicks, 100'000, {candle(100, 2000), candle(100, 2001, false)}));
    EXPECT_EQ(start(), 1200 * 100'000);
    EXPECT_EQ(end(), 1400 * 100'000);
    // The same executions regroup at another size: the right edge stays on its execution.
    c.setTimeframe(Axis::interval(250));
    show(250, 400, 800);
    EXPECT_EQ(end(), 1400 * 100'000);
    EXPECT_EQ(end() - start(), 200 * Axis::interval(250)) << "columns keep their width";
    c.setTimeframe(Axis::interval(100));
    show(100, 1000, 2001);
    EXPECT_EQ(end(), 1400 * 100'000);
    c.livePlacement().enableAutoScroll(true);
    EXPECT_GT(end(), 2002 * 100'000);
    const auto followed = end();
    ASSERT_TRUE(buffer.extendObserved(kTicks, 100'000, {candle(100, 2001), candle(100, 2002, false)}));
    EXPECT_EQ(end(), followed + 100'000);
}

TEST_F(ExecutionAxisView, AFollowingViewReturnsToTheNewestCandleAfterASizeChange) {
    show(100, 1000, 2000);
    c.setTimeframe(Axis::interval(1000));
    show(1000, 100, 200);
    EXPECT_GT(end(), 201 * Axis::interval(1000));
    EXPECT_LT(end(), 225 * Axis::interval(1000));
}

// The clock-axis rules stay: an equity's new interval still returns to the newest bar.
TEST_F(ExecutionAxisView, EquitiesStillReturnToLatestOnAnIntervalChange) {
    constexpr int64_t day = 86'400'000;
    c.session().setSymbol("EQ:AAPL");
    c.session().timeframeMs = day;
    EXPECT_EQ(c.livePlacement().gpuInitialSpanMs(800), 100 * day);
    view.setViewport(10 * day, 20 * day, 90, 110);
    view.enableAutoScroll(false);
    buffer.replaceObserved("EQ:AAPL", day, {{99 * day, 100 * day, 100, 101, 99, 100, 1}});
    EXPECT_GT(end(), 100 * day);
}

TEST(CandleSeriesBufferObserved, GrowsAtTheEndAndRefusesAnythingElse) {
    CandleSeriesBuffer buffer;
    const int64_t tf = 100'000;
    EXPECT_FALSE(buffer.extendObserved(kTicks, tf, {}));
    buffer.replaceObserved(kTicks, tf, {candle(100, 10), candle(100, 11, false)});
    EXPECT_FALSE(buffer.extendObserved(kTicks, tf, {candle(100, 10)})) << "an older candle";
    EXPECT_FALSE(buffer.extendObserved(kTicks, tf, {candle(100, 12), candle(100, 12)})) << "a repeated candle";
    auto closed = candle(100, 11);
    closed.close = 102;
    ASSERT_TRUE(buffer.extendObserved(kTicks, tf, {closed, candle(100, 12, false)}));
    std::vector<CandleSeriesBuffer::CandleBar> bars;
    ASSERT_TRUE(buffer.getVisibleSlice(kTicks, tf, 0, 100 * tf, bars));
    ASSERT_EQ(bars.size(), 3u);
    EXPECT_EQ(bars[1].close, 102);
    EXPECT_TRUE(bars[1].isClosed);
    EXPECT_EQ(bars[2].timeStartMs, 12 * tf);
    buffer.applyUpdate("BTC-USD", 1000, candle(1, 5), 1, false);
    EXPECT_FALSE(buffer.extendObserved("BTC-USD", 1000, {candle(1, 6)})) << "a live ring keeps its capacity";
    std::vector<CandleSeriesBuffer::CandleBar> full;
    for (int64_t i = 0; i < int64_t(CandleSeriesBuffer::maxObservedBars); ++i) full.push_back(candle(100, i + 1));
    const auto next = candle(100, int64_t(full.size()) + 1);
    buffer.replaceObserved(kTicks, tf, std::move(full));
    EXPECT_FALSE(buffer.extendObserved(kTicks, tf, {next})) << "bounded";
}
} // namespace
