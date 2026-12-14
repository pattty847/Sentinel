#include "chart/core/ChartViewController.hpp"
#include "chart/core/FrameProducer.hpp"
#include "chart/core/FrameAck.hpp"
#include "chart/core/PublishedFrame.hpp"
#include "render/FrameContextBuilder.hpp"
#include <QDateTime>
#include <gtest/gtest.h>
#include <cstdlib>
#include <new>
#include <utility>

namespace {
thread_local bool countAllocations = false;
thread_local size_t allocations = 0;
}
void* operator new(std::size_t size) {
    if (countAllocations) ++allocations;
    if (void* p = std::malloc(size ? size : 1)) return p;
    throw std::bad_alloc();
}
void* operator new[](std::size_t size) { return ::operator new(size); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }

struct TickFake : chart::ITickAuthority {
    double tick = 2;
    double tickAfterChoice = 0;
    int chooses = 0, notes = 0;
    mutable int reads = 0;
    int row = 0, col = 0;
    double continuousRow = 0;
    heatmap::gpu::ViewWindow chosen{};
    void chooseTickForView(const heatmap::gpu::ViewWindow& view) override {
        ++chooses;
        chosen = view;
        if (tickAfterChoice > 0) tick = tickAfterChoice;
    }
    double tickPrice() const override { ++reads; return tick; }
    void noteRaster(int r, int c, double continuous) override { ++notes; row = r; col = c; continuousRow = continuous; }
};

namespace {
struct Environment final : chart::IChartEnvironment, chart::ITickOracle, chart::IHeatmapViewSink {
    bool isAttached = true;
    mutable heatmap::gpu::ViewWindow predictedView{};
    bool attached() const override { return isAttached; }
    chart::SurfaceFacts surface() const override { return {100, 80, 2}; }
    double drawnTick() const override { return 2; }
    double priceScale() const override { return 100; }

    bool priceScaleCurrent() const override { return true; }
    chart::SpanLimits limits() const override { return {}; }
    int64_t liveAnchorMs() const override { return 0; }
    int64_t liveOpenEndMs() const override { return 0; }
    int64_t oldestAvailableMs() const override { return 0; }
    double recentMidPrice() const override { return 0; }
    std::optional<heatmap::gpu::ViewWindow> restView() const override { return std::nullopt; }
    int64_t predictTickUnits(const heatmap::gpu::ViewWindow& view) const override {
        predictedView = view;
        return 400;
    }

    void setView(const heatmap::gpu::ViewWindow&, bool) override {}
};

struct FrameProducerTest : testing::Test {
    Environment environment;
    chart::PublishedFrame published;
    chart::ChartViewController controller{environment, environment, environment, published};
    int64_t now = 1'796'083'201'875;
    std::function<int64_t()> clock = [this] { return now; };
    TickFake ticks;
    chart::FrameInputs inputs;
    chart::FrameProducer producer;
    void SetUp() override {
        controller.session().timeframeMs = 100;
        controller.viewPtr()->setAutoPriceScale(false);
        controller.viewPtr()->setViewportSize(100, 80);
        controller.viewPtr()->setViewport(1000, 2000, 100, 140);
        inputs = capture();
    }
    chart::FrameInputs capture() {
        return controller.frameInputs({0, 0, 100, 80}, 2, controller.session().timeframeMs, clock, {true, true, true});
    }
    chart::ChartFrame produce() { return producer.produce(inputs, ticks, published); }
};

TEST(FrameContextBuilder, EpochClockSetsPresentationWithoutData) {
    constexpr int64_t minute = 60'000, start = 1'796'083'200'000;
    const auto before = QDateTime::currentMSecsSinceEpoch();
    const auto wallFrame = FrameContextBuilder::build({}, 1, minute, {}, nullptr, {});
    const auto after = QDateTime::currentMSecsSinceEpoch();
    EXPECT_GE(wallFrame.presentationTimeMs, before);
    EXPECT_LE(wallFrame.presentationTimeMs, after);
    int64_t now = start + 2 * minute - 1;
    int reads = 0;
    const std::function<int64_t()> clock = [&] { ++reads; return now; };
    const auto capture = [&](int64_t tf) {
        return FrameContextBuilder::build({}, 1, tf, clock, nullptr, {});
    };
    auto frame = capture(minute);
    EXPECT_EQ(reads, 1) << "one clock sample supplies all frame times";
    EXPECT_EQ(frame.presentationTimeMs, now);
    ++now;
    frame = capture(minute);
    EXPECT_EQ(frame.presentationTimeMs, now);
    frame = capture(5 * minute);
    EXPECT_EQ(frame.time.activeTimeframeMs, 5 * minute);
    // A corrected wall clock is sampled afresh; there is no elapsed-time extrapolation.
    now = start + 17;
    frame = capture(minute);
    EXPECT_EQ(frame.presentationTimeMs, now);
    now = -1;
    frame = capture(minute);
    EXPECT_EQ(frame.presentationTimeMs, -1);
    frame = capture(0);
    EXPECT_EQ(frame.presentationTimeMs, -1);
}

TEST_F(FrameProducerTest, CapturedInputsSurviveGuiMutation) {
    controller.viewPtr()->setViewport(3000, 5000, 200, 280);
    controller.session().timeframeMs = 500;
    controller.glide().gesture = controller.glide().gestureTime = true;
    const auto frame = produce();
    EXPECT_EQ(frame.context.viewport.timeStart, 1000);
    EXPECT_DOUBLE_EQ(frame.context.viewport.price.min, 100);
    EXPECT_DOUBLE_EQ(frame.context.raster.drawnStartMs, 1000);
    EXPECT_DOUBLE_EQ(frame.context.raster.drawnEndMs, 2000);
    EXPECT_DOUBLE_EQ(frame.context.raster.drawnMinPrice, 100);
    EXPECT_DOUBLE_EQ(frame.context.raster.drawnMaxPrice, 140);
    EXPECT_DOUBLE_EQ(frame.context.raster.tfMs, 100);
    EXPECT_FALSE(frame.context.raster.free);
    EXPECT_DOUBLE_EQ(frame.coverageGamma, 0);
    EXPECT_FALSE(frame.binView);
}

TEST_F(FrameProducerTest, LinePriceIsTheNewestAcceptedTradeCapturedPerFrame) {
    controller.session().setSymbol("BTC-USD");
    auto& live = controller.livePlacement();
    EXPECT_DOUBLE_EQ(produce().linePrice, 0) << "no trade yet: no price line";
    live.onTrade("BTC-USD", 120, 1000);
    inputs = capture();
    live.onTrade("BTC-USD", 99, 3000); // after capture: the next frame's
    EXPECT_DOUBLE_EQ(produce().linePrice, 120);
    inputs = capture();
    EXPECT_DOUBLE_EQ(produce().linePrice, 99);
    live.onTrade("BTC-USD", 150, 2000); // older than the 3000 trade (a replay or late delivery)
    EXPECT_DOUBLE_EQ(controller.session().lastTrade, 150) << "the price policies' value is unchanged";
    inputs = capture();
    EXPECT_DOUBLE_EQ(produce().linePrice, 99) << "an older trade never moves the line";
    live.onTrade("ETH-USD", 3000, 4000); // another symbol
    inputs = capture();
    EXPECT_DOUBLE_EQ(produce().linePrice, 99);
    controller.session().setSymbol("ETH-USD");
    inputs = capture();
    EXPECT_DOUBLE_EQ(produce().linePrice, 0) << "a new symbol draws no line until its own first trade";
}

TEST_F(FrameProducerTest, AReplayDeliveredOldestToNewestEndsAtTheNewest) {
    controller.session().setSymbol("BTC-USD");
    auto& live = controller.livePlacement();
    live.onTrade("BTC-USD", 100, 5000);
    for (const auto& [price, ms] : {std::pair{90.0, 2000}, {91.0, 3000}, {92.0, 4000}}) live.onTrade("BTC-USD", price, ms);
    inputs = capture();
    EXPECT_DOUBLE_EQ(produce().linePrice, 100) << "a gap fill older than the live tip";
    for (const auto& [price, ms] : {std::pair{101.0, 6000}, {102.0, 7000}, {103.0, 8000}}) live.onTrade("BTC-USD", price, ms);
    inputs = capture();
    EXPECT_DOUBLE_EQ(produce().linePrice, 103);
}

// One sweep's fills share an exchange ms (the wire's microseconds parse to whole ms) and
// the server's candle closes at the last of them: the line ends there too, ordered by the
// exchange's trade id, not by arrival.
TEST_F(FrameProducerTest, ASweepWithOneExchangeTimeEndsAtItsLastFillLikeTheCandle) {
    controller.session().setSymbol("BTC-USD");
    auto& live = controller.livePlacement();
    live.onTrade("BTC-USD", 100, 1000, "900");
    for (const auto& [price, id] : {std::pair{100.5, "901"}, {101.0, "902"}, {101.5, "903"}})
        live.onTrade("BTC-USD", price, 1500, id);
    inputs = capture();
    EXPECT_DOUBLE_EQ(produce().linePrice, 101.5) << "the candle's close after the sweep";
    EXPECT_EQ(controller.session().lastTradeMs, 1500);
    EXPECT_EQ(controller.session().lastTradeOrder, 903u);
    live.onTrade("BTC-USD", 99, 1499, "904"); // older exchange time: never moves the line
    inputs = capture();
    EXPECT_DOUBLE_EQ(produce().linePrice, 101.5);
}

// Review 2026-12-14: the watermark closed the 1500 bucket at 101.5; an earlier fill of
// that ms arrives late. The server's candle refuses it, so the line must too.
TEST_F(FrameProducerTest, ALateEarlierFillOfTheSameMsNeverMovesTheLine) {
    controller.session().setSymbol("BTC-USD");
    auto& live = controller.livePlacement();
    live.onTrade("BTC-USD", 101.0, 1500, "902");
    live.onTrade("BTC-USD", 101.5, 1500, "903");
    live.onTrade("BTC-USD", 100.5, 1500, "901");
    inputs = capture();
    EXPECT_DOUBLE_EQ(produce().linePrice, 101.5);
    EXPECT_EQ(controller.session().lastTradeOrder, 903u);
}

TEST_F(FrameProducerTest, ADuplicateOfTheLastTradeMovesNothing) {
    controller.session().setSymbol("BTC-USD");
    auto& live = controller.livePlacement();
    live.onTrade("BTC-USD", 101.5, 1500, "903");
    live.onTrade("BTC-USD", 101.0, 1500, "903"); // the same trade id again (a resend)
    inputs = capture();
    EXPECT_DOUBLE_EQ(produce().linePrice, 101.5);
    EXPECT_EQ(controller.session().lastTradeMs, 1500);
    EXPECT_EQ(controller.session().lastTradeOrder, 903u);
}

// Without a usable trade id the order inside one ms is unknown: the strict rule holds.
TEST_F(FrameProducerTest, AnEqualTimeWithoutATradeIdIsRejected) {
    controller.session().setSymbol("BTC-USD");
    auto& live = controller.livePlacement();
    live.onTrade("BTC-USD", 101.5, 1500, "903");
    live.onTrade("BTC-USD", 100.0, 1500);        // no id
    live.onTrade("BTC-USD", 100.5, 1500, "x9");  // not a number
    inputs = capture();
    EXPECT_DOUBLE_EQ(produce().linePrice, 101.5);
    live.onTrade("BTC-USD", 102.0, 2000); // no id, newer time: accepted
    live.onTrade("BTC-USD", 102.5, 2000, "905"); // the last accepted has no id: rejected
    inputs = capture();
    EXPECT_DOUBLE_EQ(produce().linePrice, 102.0);
    EXPECT_EQ(controller.session().lastTradeOrder, 0u);
}

TEST_F(FrameProducerTest, ASymbolSwitchClearsTheTimeAndIdPair) {
    controller.session().setSymbol("BTC-USD");
    controller.livePlacement().onTrade("BTC-USD", 101.5, 1500, "903");
    controller.session().setSymbol("ETH-USD");
    EXPECT_EQ(controller.session().lastTradeMs, 0);
    EXPECT_EQ(controller.session().lastTradeOrder, 0u);
    controller.livePlacement().onTrade("ETH-USD", 3000, 1500, "12");
    inputs = capture();
    EXPECT_DOUBLE_EQ(produce().linePrice, 3000);
    controller.livePlacement().onTrade("ETH-USD", 3001, 1500, "13");
    inputs = capture();
    EXPECT_DOUBLE_EQ(produce().linePrice, 3001) << "the new symbol's ids order from scratch";
}

// Decision (conductor, 2026-12-03): the line stays at its price across a disconnect and
// reconnect, like the last candle's close, and moves with the first newer trade. There is
// no connection tracking for the line; do not add a hide-on-reconnect.
TEST_F(FrameProducerTest, TheLineKeepsItsPriceAcrossADisconnectAndReconnect) {
    controller.session().setSymbol("BTC-USD");
    controller.livePlacement().onTrade("BTC-USD", 123.5, 1000);
    // Disconnect, outage, reconnect of the held symbol: the chart session is untouched and
    // a replayed pre-outage trade is older than the last one.
    controller.livePlacement().onTrade("BTC-USD", 120, 900);
    inputs = capture();
    EXPECT_DOUBLE_EQ(produce().linePrice, 123.5);
    controller.livePlacement().onTrade("BTC-USD", 124, 2000);
    inputs = capture();
    EXPECT_DOUBLE_EQ(produce().linePrice, 124);
}

TEST_F(FrameProducerTest, FixedMappingPublicationAndSurfaceAnnouncements) {
    ticks.tick = 1;
    ticks.tickAfterChoice = 2;
    auto frame = produce();
    ticks.tickAfterChoice = 0;
    ASSERT_TRUE(frame.ready);
    ASSERT_TRUE(frame.drawHeatmap);
    EXPECT_TRUE(frame.rasterChanged);
    EXPECT_EQ(published.step(), (chart_raster::RasterStep{8, 20, false, 2, 8}));
    EXPECT_EQ(ticks.chooses, 1);
    EXPECT_EQ(ticks.reads, 1);
    EXPECT_EQ(ticks.notes, 1);
    EXPECT_DOUBLE_EQ(ticks.chosen.timeLoMs, 1000);
    EXPECT_DOUBLE_EQ(ticks.chosen.timeHiMs, 2000);
    EXPECT_DOUBLE_EQ(ticks.chosen.priceLo, 100);
    EXPECT_DOUBLE_EQ(ticks.chosen.priceHi, 140);
    EXPECT_EQ(ticks.row, 8);
    EXPECT_EQ(ticks.col, 20);
    EXPECT_DOUBLE_EQ(ticks.continuousRow, 8);
    const auto context = published.current();
    EXPECT_EQ(context.surfaceBounds, QRectF(0, 0, 100, 80));
    EXPECT_DOUBLE_EQ(context.surfaceDpr, 2);
    EXPECT_EQ(context.activeTimeframeMs, 100);
    EXPECT_TRUE(context.viewportValid);
    EXPECT_EQ(context.viewportTimeStart, 1000);
    EXPECT_EQ(context.viewportTimeEnd, 2000);
    EXPECT_DOUBLE_EQ(context.viewportMinPrice, 100);
    EXPECT_DOUBLE_EQ(context.viewportMaxPrice, 140);
    EXPECT_DOUBLE_EQ(context.mapping.viewStartMs, 1000);
    EXPECT_DOUBLE_EQ(context.mapping.viewEndMs, 2000);
    EXPECT_DOUBLE_EQ(context.mapping.viewMinPrice, 100);
    EXPECT_DOUBLE_EQ(context.mapping.viewMaxPrice, 140);
    EXPECT_DOUBLE_EQ(context.raster.drawnStartMs, 1000);
    EXPECT_FALSE(produce().rasterChanged);
    ticks.tick = 4;
    EXPECT_TRUE(produce().rasterChanged);
    EXPECT_EQ(published.step(), (chart_raster::RasterStep{16, 20, false, 4, 16}));
    EXPECT_FALSE(produce().rasterChanged);
    inputs.camera.raster.dpr = 1;
    EXPECT_TRUE(produce().rasterChanged);
    EXPECT_FALSE(produce().rasterChanged);
    inputs.camera.raster.itemWidthLogical = 101;
    EXPECT_TRUE(produce().rasterChanged);
}

TEST_F(FrameProducerTest, ContinuousDragChoosesTickBeforeRasterAlsoWithTheHeatmapHidden) {
    controller.viewPtr()->handlePanStart({0, 0});
    controller.viewPtr()->handlePanMove({2.75, -1.25});
    inputs = capture();
    auto frame = produce();
    EXPECT_DOUBLE_EQ(ticks.chosen.timeLoMs, 972.5);
    EXPECT_DOUBLE_EQ(ticks.chosen.priceLo, 99.375);
    EXPECT_DOUBLE_EQ(frame.context.raster.drawnStartMs, 970);
    EXPECT_DOUBLE_EQ(frame.context.raster.drawnMinPrice, 99.25);
    EXPECT_EQ(published.current().viewportPanVisualOffset, QPointF(2.75, -1.25));
    EXPECT_TRUE(published.current().viewportDragging);
    inputs.context.overlays.heatmap = false;
    inputs.context.overlays.footprint = false;
    EXPECT_FALSE(produce().drawHeatmap) << "a hidden heatmap draws nothing";
    EXPECT_EQ(ticks.chooses, 2) << "but the frame still chooses the tick for the dragged view";
    EXPECT_DOUBLE_EQ(ticks.chosen.timeLoMs, 972.5);
    EXPECT_EQ(ticks.reads, 2);
    EXPECT_EQ(ticks.notes, 2);
}

// Every layer and the axes map through the raster camera at the drawn tick, and the zoom
// ladder aims at the tick the chooser predicts: every valid view chooses it, whatever
// layers are on. The footprint (W-0160) and the ladder strip (W-0177) bin on it; with only
// the market profile or candles on, nothing else keeps it current, and a zoom out drew
// one-pixel rows of the last chooser's tick (less than the stored view).
TEST_F(FrameProducerTest, EveryValidViewChoosesTheTickWhateverLayersAreOn) {
    using Overlays = FrameContext::OverlayActivationSet;
    const struct {
        const char* name;
        Overlays overlays;
    } cases[] = {
        {"heatmap", {true, false, 0}},
        {"footprint without the heatmap", {false, true, 0}},
        {"no primary layer with the ladder strip", {false, false, 64}},
        {"candles only", {false, false, 0}},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(c.name);
        inputs.context.overlays = c.overlays;
        ticks = {};
        ticks.tick = 1;
        ticks.tickAfterChoice = 4;
        const auto frame = produce();
        EXPECT_EQ(frame.drawHeatmap, c.overlays.heatmap);
        EXPECT_EQ(ticks.chooses, 1);
        EXPECT_DOUBLE_EQ(ticks.chosen.priceLo, 100);
        EXPECT_DOUBLE_EQ(ticks.chosen.priceHi, 140);
        EXPECT_DOUBLE_EQ(frame.context.raster.tick, 4) << "the raster uses this frame's choice";
        inputs.context.viewport.valid = false;
        produce();
        EXPECT_EQ(ticks.chooses, 1) << "an invalid view chooses nothing";
        inputs.context.viewport.valid = true;
    }
}

TEST_F(FrameProducerTest, InvalidCameraDoesNotChangeStepOrAnnounce) {
    produce();
    inputs.camera.raster = {};
    inputs.context.viewport.valid = false;
    const auto frame = produce();
    EXPECT_FALSE(frame.context.raster.valid);
    EXPECT_FALSE(frame.drawHeatmap);
    EXPECT_FALSE(frame.rasterChanged);
    EXPECT_EQ(published.step(), (chart_raster::RasterStep{8, 20, false, 2, 8}));
    EXPECT_EQ(ticks.notes, 1);
    EXPECT_FALSE(published.current().viewportValid);
}

TEST_F(FrameProducerTest, ProduceAllocatesNothing) {
    allocations = 0;
    countAllocations = true;
    produce();
    produce();
    ticks.tick = 4;
    produce();
    countAllocations = false;
    EXPECT_EQ(allocations, 0u);
    std::printf("produce allocation count: %zu (first, unchanged, tick change)\n", allocations);
}

// Lock to mid: the spring's frame (advance, write through setViewport) allocates
// nothing once the view exists (probes off).
TEST(MidLockAllocation, AdvanceAllocatesNothing) {
    Environment env;
    chart::PublishedFrame published;
    chart::ChartViewController controller{env, env, env, published};
    auto& view = *controller.viewPtr();
    controller.session().symbol = "TEST";
    view.setViewportSize(100, 80);
    view.setViewport(0, 100000, 50, 150);
    controller.flags().markPriceKnown();
    controller.midLock().setEnabled(true);
    controller.livePlacement().setLiveBookTop(199.5, 200.5);
    qint64 now = 0;
    controller.advanceFrame(now += 16); // first frame outside the count
    ASSERT_TRUE(controller.framePending());
    allocations = 0;
    countAllocations = true;
    int frames = 0;
    while (controller.framePending() && frames < 200) {
        controller.advanceFrame(now += 16);
        controller.livePlacement().setLiveBookTop(199.5, 200.5); // book updates while moving
        ++frames;
    }
    countAllocations = false;
    EXPECT_EQ(allocations, 0u);
    EXPECT_EQ((view.getMinPrice() + view.getMaxPrice()) * 0.5, 200.0);
    std::printf("mid lock advance allocation count: %zu over %d frames\n", allocations, frames);
}

// A frame reports the revision of the camera it draws: a manual zoom after the last
// Agent API control is the frame's revision, not the control's.
TEST_F(FrameProducerTest, AFrameCarriesTheRevisionOfTheCameraItDraws) {
    auto& view = *controller.viewPtr();
    chart::FrameAck ack;
    ack.setAgentControlRevision(1, 1);
    controller.zoom().zoomStoredView(2, 50, 40, true, true); // a wheel click, no control
    const auto zoomed = view.getViewportVersion();
    ASSERT_NE(view.getVisibleTimeEnd() - view.getVisibleTimeStart(), 1000);
    inputs = capture();
    FrameContext frame = produce().context;
    ack.stamp(frame);
    EXPECT_EQ(frame.viewportVersion, zoomed);
    EXPECT_EQ(frame.viewport.price.revision, zoomed);
}

// A resize changes the surface, not the camera: the next frame reports the same revision.
TEST_F(FrameProducerTest, AResizedFrameKeepsTheCameraRevision) {
    auto& view = *controller.viewPtr();
    const auto revision = view.getViewportVersion();
    view.setViewportSize(160, 120);
    inputs = controller.frameInputs({0, 0, 160, 120}, 2, controller.session().timeframeMs, clock, {true, true, true});
    const FrameContext frame = produce().context;
    EXPECT_EQ(frame.viewportVersion, revision);
    EXPECT_EQ(view.getViewportVersion(), revision);
}

TEST(FrameAckTest, ControlsSubmissionAndRenderedIdsStaySeparate) {
    chart::FrameAck ack;
    FrameContext frame;
    frame.viewportVersion = 5; // the captured camera's: stamping leaves it
    ack.setAgentControlRevision(7, 8);
    ack.stamp(frame);
    EXPECT_EQ(frame.controlRevision, 7);
    EXPECT_EQ(frame.selectionEpoch, 8);
    EXPECT_EQ(frame.viewportVersion, 5);
    EXPECT_EQ(frame.frameId, 1);
    ack.submitted(frame);
    ack.setAgentControlRevision(17, 18);
    EXPECT_EQ(ack.renderedControlRevision(), 0);
    EXPECT_EQ(ack.renderedFrameId(), 0);
    ack.rendered();
    EXPECT_EQ(ack.renderedControlRevision(), 7);
    EXPECT_EQ(ack.renderedFrameId(), 1);
    ack.stamp(frame);
    EXPECT_EQ(frame.controlRevision, 17);
    EXPECT_EQ(frame.selectionEpoch, 18);
    EXPECT_EQ(frame.viewportVersion, 5);
    EXPECT_EQ(frame.frameId, 2);
    ack.rendered();
    EXPECT_EQ(ack.renderedFrameId(), 1);
    ack.submitted(frame);
    ack.rendered();
    EXPECT_EQ(ack.renderedControlRevision(), 17);
    EXPECT_EQ(ack.renderedFrameId(), 2);
}
} // namespace
