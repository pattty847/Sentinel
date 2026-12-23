#include "chart/core/ChartViewController.hpp"
#include "chart/core/FrameProducer.hpp"
#include "chart/core/FrameAck.hpp"
#include "chart/core/PublishedFrame.hpp"
#include "render/FrameContextBuilder.hpp"
#include <QDateTime>
#include <gtest/gtest.h>
#include <algorithm>
#include <map>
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

// The candle buffer as the shell exposes it: bars by start time, a live update replacing
// its bucket and announcing [start, end) the way CandleSeriesBuffer::candlesDirty does.
struct CandleFake final : chart::ICandleSource {
    std::map<std::pair<QString, int64_t>, std::vector<chart::CandleBar>> series;
    void visibleBars(const QString& symbol, int64_t tf, int64_t start, int64_t end,
                     std::vector<chart::CandleBar>& out) const override {
        out.clear();
        const auto it = series.find({symbol, tf});
        if (it == series.end()) return;
        for (const auto& bar : it->second)
            if (bar.timeStartMs >= start && bar.timeStartMs <= end) out.push_back(bar);
    }
    int64_t oldestTimeMs(const QString&, int64_t) const override { return 0; }
    bool newestBar(const QString& symbol, int64_t tf, chart::CandleBar& out) const override {
        const auto it = series.find({symbol, tf});
        if (it == series.end() || it->second.empty()) return false;
        out = *std::max_element(it->second.begin(), it->second.end(),
                                [](const auto& a, const auto& b) { return a.timeStartMs < b.timeStartMs; });
        return true;
    }
};

// The server's two streams for one chart: the forming candle (TimeframeAggregator: its close
// is the last trade DELIVERED to the open bucket; a trade after the watermark closed the
// bucket is refused) and the trade broadcast, the candle message first. Every produced
// frame's line must equal the forming candle's close once one exists.
struct LineFromCandleTest : FrameProducerTest {
    CandleFake candles;
    int64_t seq = 0;
    void SetUp() override {
        FrameProducerTest::SetUp();
        controller.session().setSymbol("BTC-USD");
        controller.setCandleSource(&candles);
    }
    // A live (seq > 0) or history (seq 0) bar of the chart's timeframe, as CandleSeriesBuffer applies it.
    void candle(int64_t startMs, double close, bool live = true, const char* symbol = "BTC-USD") {
        const int64_t tf = controller.session().timeframeMs;
        chart::CandleBar bar;
        bar.timeStartMs = startMs;
        bar.timeEndMs = startMs + tf;
        bar.open = bar.high = bar.low = bar.close = close;
        bar.seq = live ? ++seq : 0;
        auto& bars = candles.series[{QString::fromLatin1(symbol), tf}];
        auto it = std::find_if(bars.begin(), bars.end(), [&](const auto& b) { return b.timeStartMs == startMs; });
        if (it != bars.end()) *it = bar;
        else bars.push_back(bar);
        controller.candlesDirty(symbol, tf, startMs, startMs + tf);
    }
    void trade(double price, int64_t ms) { controller.livePlacement().onTrade("BTC-USD", price, ms); }
    double line() {
        inputs = capture();
        return produce().linePrice;
    }
    // Candle first, then its trade, a frame between each (the client's extra queued hop).
    void fill(int64_t bucket, double price, int64_t ms) {
        candle(bucket, price);
        EXPECT_DOUBLE_EQ(line(), price) << "the frame after the candle update";
        trade(price, ms);
        EXPECT_DOUBLE_EQ(line(), price) << "the frame after its trade";
    }
};

TEST_F(LineFromCandleTest, ASweepOfOneExchangeMsEndsOnTheCandleClose) {
    fill(1500, 100.0, 1510);
    for (const double price : {100.5, 101.0, 101.5}) fill(1500, price, 1550); // one ms
    EXPECT_DOUBLE_EQ(line(), 101.5);
}

// Review 2: fills 902, 903, 901 of one ms delivered in that order to an open bucket. The
// server's close is the last delivered (901), whatever the ids say; the line follows it.
TEST_F(LineFromCandleTest, AnOpenBucketClosesOnTheLastDeliveredFill) {
    fill(1500, 100.0, 1510);
    fill(1500, 101.0, 1550); // 902
    fill(1500, 101.5, 1550); // 903
    fill(1500, 100.5, 1550); // 901, delivered last
    EXPECT_DOUBLE_EQ(line(), 100.5);
}

// Review 2: the watermark closed the bucket at 903's 101.5; a same-ms fill 904 at 102 arrives
// after it. The server refuses it from the candle (no update) but still broadcasts the trade.
TEST_F(LineFromCandleTest, AFillAfterTheBucketClosedNeverMovesTheLine) {
    fill(1500, 100.5, 1550); // 901
    fill(1500, 101.5, 1550); // 903
    candle(1500, 101.5); // the closed bar
    trade(102.0, 1550); // 904: no candle update
    EXPECT_DOUBLE_EQ(line(), 101.5);
    trade(102.5, 1650); // a newer ms whose candle update has not arrived yet
    EXPECT_DOUBLE_EQ(line(), 101.5) << "a trade never leads the forming candle";
    candle(1600, 102.5);
    EXPECT_DOUBLE_EQ(line(), 102.5);
}

TEST_F(LineFromCandleTest, ACandleUpdateBeforeOrAfterItsTradeDrawsTheCandleClose) {
    fill(1500, 100.0, 1510);
    candle(1500, 105.0); // before its trade
    EXPECT_DOUBLE_EQ(line(), 105.0);
    trade(105.0, 1520);
    EXPECT_DOUBLE_EQ(line(), 105.0);
    trade(106.0, 1530); // before its candle update (a throttled one)
    EXPECT_DOUBLE_EQ(line(), 105.0);
    candle(1500, 106.0);
    EXPECT_DOUBLE_EQ(line(), 106.0);
    candle(1400, 90.0); // a late update of an older bucket
    EXPECT_DOUBLE_EQ(line(), 106.0);
}

// Before the stream's first live candle the line is the newest trade (strict exchange-time
// order, main's rule); a history page is not a forming candle.
TEST_F(LineFromCandleTest, WithoutALiveCandleTheNewestTradeDraws) {
    trade(100.0, 1510);
    EXPECT_DOUBLE_EQ(line(), 100.0);
    trade(99.0, 1510); // equal time: rejected
    trade(98.0, 1400); // older: rejected
    EXPECT_DOUBLE_EQ(line(), 100.0);
    candle(1500, 80.0, false); // history page
    EXPECT_DOUBLE_EQ(line(), 100.0);
    candle(1500, 101.0);
    EXPECT_DOUBLE_EQ(line(), 101.0);
}

TEST_F(LineFromCandleTest, ASymbolSwitchLeavesNoCloseOfThePreviousStream) {
    fill(1500, 101.5, 1550);
    controller.session().setSymbol("ETH-USD");
    EXPECT_DOUBLE_EQ(line(), 0) << "no line until the new symbol's first trade or candle";
    candle(1500, 102.0, true, "BTC-USD"); // a late update of the old stream
    EXPECT_DOUBLE_EQ(line(), 0);
    controller.livePlacement().onTrade("ETH-USD", 3000, 1560);
    EXPECT_DOUBLE_EQ(line(), 3000);
    candle(1500, 3001, true, "ETH-USD");
    EXPECT_DOUBLE_EQ(line(), 3001);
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

TEST_F(FrameProducerTest, AnnouncesATickReplacingAnEqualPixelIntervalAndACachedTimeframe) {
    ticks.tick = 0;
    controller.session().timeframeMs = 1000;
    controller.viewPtr()->setViewport(0, 10000, 100, 140);
    inputs = capture();
    inputs.context.overlays.heatmap = false;
    const auto before = produce().context.raster;
    ASSERT_TRUE(before.valid);
    EXPECT_FALSE(before.tickSupplied);
    ASSERT_EQ(before.tick, .25);
    EXPECT_FALSE(produce().rasterChanged);
    ticks.tick = before.tick;
    EXPECT_TRUE(produce().rasterChanged);
    EXPECT_FALSE(produce().rasterChanged);
    EXPECT_EQ(published.current().raster.topF, before.topF);
    EXPECT_TRUE(published.current().raster.tickSupplied);
    EXPECT_EQ(published.current().mapping.tickSize, before.tick);
    ticks.tick = 0;
    EXPECT_TRUE(produce().rasterChanged);
    controller.session().timeframeMs = 60000;
    controller.viewPtr()->setViewport(0, 600000, 100, 140);
    inputs = capture();
    const auto minute = produce();
    EXPECT_FALSE(minute.context.raster.tickSupplied);
    EXPECT_EQ(minute.context.raster.colPxF, before.colPxF);
    EXPECT_EQ(minute.context.raster.tick, before.tick);
    EXPECT_TRUE(minute.rasterChanged);
    EXPECT_FALSE(produce().rasterChanged);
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
