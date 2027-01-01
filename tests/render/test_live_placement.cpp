#include "chart/core/LivePlacement.hpp"
#include "chart/core/ChartViewController.hpp"
#include "chart/core/PublishedFrame.hpp"
#include <gtest/gtest.h>
#include <limits>
#include <utility>
#include <vector>

namespace {
struct Environment final : chart::IChartEnvironment, chart::ITickOracle, chart::IHeatmapViewSink {
    chart::SurfaceFacts size{800, 400, 1};
    int64_t anchor = 10000;
    int syncs = 0;
    bool attached() const override { return true; }
    chart::SurfaceFacts surface() const override { return size; }
    double drawnTick() const override { return 1; }
    double priceScale() const override { return 1; }

    bool priceScaleCurrent() const override { return true; }
    chart::SpanLimits limits() const override { return {}; }
    int64_t liveAnchorMs() const override { return anchor; }
    int64_t liveOpenEndMs() const override { return anchor; }
    int64_t bookEnd = 0;
    int64_t openBookEndMs() const override { return bookEnd; }
    int64_t oldestAvailableMs() const override { return 0; }
    double recentMidPrice() const override { return 100; }
    std::optional<heatmap::gpu::ViewWindow> restView() const override { return std::nullopt; }
    int64_t predictTickUnits(const heatmap::gpu::ViewWindow&) const override { return 1; }

    void setView(const heatmap::gpu::ViewWindow&, bool) override { ++syncs; }
};
using Placement = chart::LivePlacement;
struct Timer final : chart::ILivePlacementTimer {
    bool active = false;
    int interval = 0;
    std::function<void()> fire;
    void setInterval(int ms) override { interval = ms; }
    bool isActive() const override { return active; }
    void start() override { active = true; }
    void stop() override { active = false; }
};
struct LivePlacementTest : testing::Test {
    Environment env;
    chart::PublishedFrame published;
    chart::ChartViewController controller{env, env, env, published};
    Placement& live = controller.livePlacement();
    Timer* timer = nullptr;
    GridViewState& view = *controller.viewPtr();
    std::vector<std::string> events;
    void SetUp() override {
        controller.session().symbol = "TEST";
        controller.session().timeframeMs = 1000;
        controller.session().lastTradeMs = 9999;
        view.setViewportSize(800, 400);
        view.setAutoPriceScale(false);
        live.setTimingForTest([] { return 10000; }, [this](std::function<void()> timeout) {
            auto owned = std::make_unique<Timer>();
            timer = owned.get();
            timer->fire = std::move(timeout);
            return owned;
        });
        QObject::connect(&live, &Placement::liveRenderTick, &live, [this] { events.push_back("tick"); }, Qt::DirectConnection);
        QObject::connect(&live, &Placement::updateRequested, &live, [this] { events.push_back("update"); }, Qt::DirectConnection);
        QObject::connect(&live, &Placement::autoScrollEnabledChanged, &live, [this] { events.push_back("changed"); }, Qt::DirectConnection);
    }
    void window(qint64 start, qint64 end) {
        EXPECT_EQ(view.getVisibleTimeStart(), start);
        EXPECT_EQ(view.getVisibleTimeEnd(), end);
    }
};
TEST_F(LivePlacementTest, FollowTarget) {
    view.setViewport(1000, 11000, 90, 110);
    view.enableAutoScroll(true);
    controller.session().lastTradeMs = 11999;
    live.followGpuLiveTo(12000);
    window(3000, 13000);
    EXPECT_EQ(events, (std::vector<std::string>{"tick"}));
    controller.session().lastTradeMs = 10999;
    live.followGpuLiveTo(11000); // never step backwards
    window(3000, 13000);
    view.enableAutoScroll(false);
    controller.session().lastTradeMs = 19999;
    live.followGpuLiveTo(20000);
    window(3000, 13000);
    EXPECT_EQ(events.size(), 1);
}
TEST_F(LivePlacementTest, SeedViewport) {
    live.seedGpuViewport(99, 101);
    window(-82000, 18000);
    EXPECT_DOUBLE_EQ(view.getMinPrice(), 100 - 102.4 * .5);
    EXPECT_DOUBLE_EQ(view.getMaxPrice(), 100 + 102.4 * .5);
    EXPECT_TRUE(controller.flags().priceKnown);
    EXPECT_TRUE(controller.flags().pristine);
    EXPECT_FALSE(controller.flags().reseedPrice);
    EXPECT_EQ(env.syncs, 1);
    EXPECT_EQ(events, (std::vector<std::string>{"update"}));
    live.seedGpuViewport(199, 201);
    EXPECT_EQ(events.size(), 1);
}
TEST_F(LivePlacementTest, ReturnToLive) {
    view.setViewport(30000, 40000, 90, 110);
    view.setRasterAnchor(.3, .7);
    live.returnGpuToLive();
    window(1000, 11000);
    EXPECT_DOUBLE_EQ(view.rasterAnchor().fracX, 1);
    EXPECT_DOUBLE_EQ(view.rasterAnchor().fracY, .7);
    EXPECT_EQ(env.syncs, 1);
    EXPECT_EQ(events, (std::vector<std::string>{"tick"}));
}
TEST_F(LivePlacementTest, BootstrapTimeView) {
    live.bootstrapGpuTimeView();
    window(-82000, 18000);
    EXPECT_FALSE(controller.flags().priceKnown);
    EXPECT_TRUE(controller.flags().pristine);
    EXPECT_EQ(view.getMinPrice(), 0);
    EXPECT_EQ(view.getMaxPrice(), 1);
    EXPECT_EQ(env.syncs, 1);
    live.bootstrapGpuTimeView();
    EXPECT_EQ(env.syncs, 1);
}
TEST_F(LivePlacementTest, BootstrapTimer) {
    controller.session().timeframeMs = 60000;
    env.anchor = 0;
    live.bootstrapGpuTimeView();
    ASSERT_NE(timer, nullptr);
    EXPECT_EQ(timer->interval, 50);
    EXPECT_TRUE(timer->active);
    EXPECT_FALSE(view.isTimeWindowValid());
    auto* firstTimer = timer;
    live.bootstrapGpuTimeView();
    EXPECT_EQ(timer, firstTimer);
    env.anchor = 10001;
    timer->fire();
    window(-5460000, 540000);
    EXPECT_FALSE(timer->active);
}
TEST_F(LivePlacementTest, InitialSpan) {
    EXPECT_EQ(live.gpuInitialSpanMs(800), 100000);
    EXPECT_EQ(live.gpuInitialSpanMs(0), 100000);
    EXPECT_EQ(live.gpuInitialSpanMs(1), 16000);
    controller.initialViewSettings().columnPx = 10;
    EXPECT_EQ(live.gpuInitialSpanMs(999), 99000);
}
TEST_F(LivePlacementTest, FollowPadding) {
    view.setViewport(1000, 11000, 90, 110);
    view.enableAutoScroll(true);
    live.followPadding() = Placement::FollowPadding{4000, 1000, 11000, 1000, view.placementVersion()};
    env.anchor = 12000;
    controller.session().lastTradeMs = 11999;
    live.followGpuLive();
    window(6000, 16000);
    EXPECT_EQ(live.followPadding()->startMs, 6000);
    EXPECT_EQ(live.followPadding()->endMs, 16000);
    view.setViewport(6000, 16000, 90, 110); // explicit placement invalidates retained padding
    controller.session().lastTradeMs = 17999;
    live.followGpuLiveTo(18000);
    window(9000, 19000);
}
TEST_F(LivePlacementTest, BelowAMinuteAFollowedViewKeepsTheOpenBucketInViewWithoutATrade) {
    view.setViewport(1000, 11000, 90, 110);
    view.enableAutoScroll(true);
    controller.session().lastTradeMs = 9999; // the trade's bucket ends at 10000
    live.followGpuLive();
    const auto still = view.getVisibleTimeEnd();
    env.bookEnd = 15000;
    controller.commands().onOpenBucketMoved();
    EXPECT_EQ(view.getVisibleTimeEnd(), still + 5000);
    view.enableAutoScroll(false);
    env.bookEnd = 20000;
    controller.commands().onOpenBucketMoved();
    EXPECT_EQ(view.getVisibleTimeEnd(), still + 5000) << "a panned view stays";
}
TEST_F(LivePlacementTest, TradeAndBookSeed) {
    live.onTrade("OTHER", 500, 10000);
    EXPECT_FALSE(view.isTimeWindowValid());
    live.onTrade("TEST", 100, 9999);
    EXPECT_EQ(controller.session().lastTrade, 100);
    EXPECT_DOUBLE_EQ(view.getMinPrice(), 48.8);
    live.setLiveBookTop(199, 201);
    EXPECT_EQ(controller.session().bookMid, 200);
    EXPECT_DOUBLE_EQ(view.getMinPrice(), 48.8); // only the first price seeds
    controller.flags().reseedPrice = true;
    live.setLiveBookTop(299, 301);
    EXPECT_DOUBLE_EQ(view.getMinPrice(), 248.8);
    live.onTrade("TEST", std::numeric_limits<double>::quiet_NaN(), 20000);
    EXPECT_EQ(controller.session().lastTrade, 100);
}
// A non-finite or crossed book top neither seeds nor consumes a symbol switch's pending
// carry: the viewport, the reseed state and the carry wait for a valid top.
TEST_F(LivePlacementTest, ANonFiniteTopKeepsThePendingCarryAndReseed) {
    view.setViewport(1000, 11000, 90, 110);
    controller.flags().markPriceKnown();
    controller.flags().reseedPrice = true; // a symbol switch
    controller.priceFitter().priceCarry() = chart::PriceFitter::PriceCarry{0.02, 0.25};
    const auto version = view.getViewportVersion();
    constexpr double nan = std::numeric_limits<double>::quiet_NaN(), inf = std::numeric_limits<double>::infinity();
    for (const auto& [bid, ask] : std::vector<std::pair<double, double>>{{nan, 1}, {1, nan}, {inf, inf}, {201, 199}}) {
        live.setLiveBookTop(bid, ask);
        EXPECT_EQ(view.getViewportVersion(), version) << bid << " " << ask;
        EXPECT_TRUE(controller.flags().reseedPrice);
        ASSERT_TRUE(controller.priceFitter().priceCarry().has_value()) << "the carry is still pending";
        EXPECT_EQ(controller.session().bookMid, 0.0);
    }
    EXPECT_DOUBLE_EQ(view.getMinPrice(), 90);
    live.setLiveBookTop(199, 201);
    EXPECT_FALSE(controller.flags().reseedPrice);
    EXPECT_NE(view.getViewportVersion(), version);
    EXPECT_NEAR(view.getMaxPrice() - view.getMinPrice(), 4.0, 1e-9) << "the carried span ratio at mid 200";
    EXPECT_NEAR(view.getMinPrice(), 199.0, 1e-9);
}
// An equity's weekly window ends months ahead. Scaled to a pair's hours it holds no data, and
// follow-live never steps back: the pair is placed at the clock, before its live edge is known.
struct PairAfterWeeklyEquity : LivePlacementTest, testing::WithParamInterface<bool> {};
TEST_P(PairAfterWeeklyEquity, IsPlacedAtTheClock) {
    constexpr int64_t hour = 3600000, week = 604800000, now = 1798128349265;
    const bool follow = GetParam();
    const auto shows = [&](int64_t time) {
        return view.getVisibleTimeStart() < time && time < view.getVisibleTimeEnd();
    };
    live.setTimingForTest([] { return now; }, {});
    env.anchor = 0; // the pair's availability has not arrived
    controller.session().setSymbol("EQ:S");
    controller.session().timeframeMs = week;
    view.setViewport(1744790335584, 1813318827840, 31, 37);
    view.enableAutoScroll(follow);
    controller.session().setSymbol("ETH-USD");
    controller.flags().reseedPrice = true;
    controller.symbolSwitched();
    controller.setTimeframe(hour);
    window(1812910920148, 1813318827840); // the inherited end: 25 weeks ahead
    const int64_t span = view.getVisibleTimeEnd() - view.getVisibleTimeStart();
    live.placeAtClock();
    EXPECT_TRUE(shows(now));
    EXPECT_EQ(view.getVisibleTimeEnd() - view.getVisibleTimeStart(), span);
    EXPECT_EQ(view.isAutoScrollEnabled(), follow);
    EXPECT_DOUBLE_EQ(view.rasterAnchor().fracX, 1);
    const auto end = view.getVisibleTimeEnd();
    live.setLiveBookTop(1572.7, 1572.9);
    env.anchor = now;
    live.followGpuLive();
    EXPECT_EQ(view.getVisibleTimeEnd(), end) << "the live edge arrives where the clock put it";
    controller.session().setSymbol("BTC-USD");
    controller.symbolSwitched();
    EXPECT_EQ(view.getVisibleTimeEnd(), end) << "a pair keeps the previous pair's window";
    for (const int64_t tf : {int64_t(900000), int64_t(60000), 4 * hour, 24 * hour, hour}) {
        controller.setTimeframe(tf);
        EXPECT_TRUE(shows(now)) << tf;
    }
}
INSTANTIATE_TEST_SUITE_P(Follow, PairAfterWeeklyEquity, testing::Bool());
TEST_F(LivePlacementTest, PlaceAtClockBelowOneMinuteNeedsNoTrade) {
    controller.session().setSymbol("ETH-USD");
    live.placeAtClock();
    EXPECT_FALSE(view.isTimeWindowValid()) << "no window yet: the first seed places it";
    view.setViewport(900000, 1000000, 90, 110);
    live.placeAtClock();
    window(-81000, 19000); // the bucket holding 10000 ends at 11000, then 8% of the span
}
TEST_F(LivePlacementTest, PristineResize) {
    live.seedGpuViewport(99, 101);
    live.resize(400);
    window(-32000, 18000);
    controller.flags().pristine = false;
    live.resize(100);
    window(-32000, 18000);
}
TEST_F(LivePlacementTest, EnableAutoScroll) {
    view.setViewport(30000, 40000, 90, 110);
    live.enableAutoScroll(true);
    window(1000, 11000);
    EXPECT_TRUE(view.isAutoScrollEnabled());
    EXPECT_EQ(events, (std::vector<std::string>{"tick", "update", "changed"}));
    events.clear();
    live.enableAutoScroll(false);
    EXPECT_FALSE(view.isAutoScrollEnabled());
    EXPECT_EQ(events, (std::vector<std::string>{"update", "changed"}));
}
TEST_F(LivePlacementTest, SeedMatchesFollowAtBucketBoundary) {
    live.seedGpuViewport(99, 101);
    const qint64 seedEnd = view.getVisibleTimeEnd();
    const qint64 span = live.gpuInitialSpanMs(800);
    view.setViewport(-span, 0, 90, 110);
    view.enableAutoScroll(true);
    controller.session().lastTradeMs = 9999;
    live.followGpuLiveTo(10000);
    EXPECT_EQ(seedEnd, view.getVisibleTimeEnd());
    EXPECT_EQ(seedEnd, 18000);
}
TEST_F(LivePlacementTest, BootstrapMatchesFollowAtBucketBoundary) {
    live.bootstrapGpuTimeView();
    const qint64 bootstrapEnd = view.getVisibleTimeEnd();
    const qint64 span = live.gpuInitialSpanMs(800);
    view.setViewport(-span, 0, 90, 110);
    view.enableAutoScroll(true);
    live.followGpuLiveTo(env.anchor);
    EXPECT_EQ(bootstrapEnd, view.getVisibleTimeEnd());
}
TEST_F(LivePlacementTest, NonBoundarySeedAndBootstrapAreUnchanged) {
    controller.session().lastTradeMs = 10000;
    live.setTimingForTest([] { return 10001; }, {});
    live.seedGpuViewport(99, 101);
    window(-81000, 19000);
    chart::ChartViewController bootstrap{env, env, env, published};
    bootstrap.session().symbol = "TEST";
    bootstrap.session().timeframeMs = 1000;
    bootstrap.session().lastTradeMs = 10000;
    env.anchor = 10001;
    bootstrap.livePlacement().bootstrapGpuTimeView();
    EXPECT_EQ(bootstrap.viewPtr()->getVisibleTimeStart(), -81000);
    EXPECT_EQ(bootstrap.viewPtr()->getVisibleTimeEnd(), 19000);
}
TEST_F(LivePlacementTest, LiveEndHelpers) {
    EXPECT_EQ(Placement::liveEndCeil(10000, 1000), 10000);
    EXPECT_EQ(Placement::liveEndCeil(10001, 1000), 11000);
    EXPECT_EQ(Placement::liveEndCeil(-1000, 1000), -1000);
    EXPECT_EQ(Placement::liveEndCeil(-1001, 1000), -1000);
}
} // namespace

TEST_F(LivePlacementTest, LiveTenTicksNeverFollowClockBookOrTradeTime) {
    controller.session().setSymbol("TICK:LIVE:BTC-USD");
    controller.session().timeframeMs = 10'000;
    env.bookEnd = env.anchor = 1'880'000'010'000;
    live.bootstrapGpuTimeView();
    EXPECT_FALSE(view.isTimeWindowValid()) << "no exchange IDs have arrived";
    live.setLiveBookTop(95, 105);
    live.onTrade("BTC-USD", 125, 9'999);
    EXPECT_FALSE(controller.session().bookMidValid);
    EXPECT_EQ(controller.gpuLivePrice(), 0);
    EXPECT_EQ(controller.session().lastTradeMs, 0);
    view.setViewport(800'000, 1'000'000, 90, 110);
    view.enableAutoScroll(true);
    controller.session().candleEndMs = 1'100'000;
    live.followGpuLive();
    window(916'000, 1'116'000);
}

// A change between two local series of the held BTC lease keeps the clock
// chart the user came from: the second entry must not save a tick or slot view.
TEST_F(LivePlacementTest, EnteringASecondLiveSeriesKeepsTheOriginalClockView) {
    view.setViewport(2'000'000, 2'600'000, 90, 110);
    view.enableAutoScroll(false);
    controller.session().timeframeMs = 300'000;
    live.enterLiveSeries(10'000); // 5m -> 10T
    EXPECT_EQ(controller.session().timeframeMs, 10'000);
    EXPECT_TRUE(view.isAutoScrollEnabled());
    live.enterLiveSeries(1'000); // 10T -> 1 BTC slots
    EXPECT_EQ(controller.session().timeframeMs, 1'000);
    view.setViewport(4'294'967'296'000, 4'294'967'396'000, 69'000, 71'000);
    live.enterLiveSeries(1'000'000); // 1 BTC -> 1000T
    live.leaveLiveSeries();
    window(2'000'000, 2'600'000);
    EXPECT_FALSE(view.isAutoScrollEnabled());
    EXPECT_DOUBLE_EQ(view.getMinPrice(), 90);
    EXPECT_DOUBLE_EQ(view.getMaxPrice(), 110);
    live.leaveLiveSeries(); // nothing left to restore
    window(2'000'000, 2'600'000);
}

TEST_F(LivePlacementTest, LiveOneBtcNeverFollowsClockBookOrTradeTime) {
    controller.session().setSymbol("TICK:VOLUME:BTC-USD");
    controller.session().timeframeMs = 1'000;
    env.bookEnd = env.anchor = 1'880'000'010'000;
    live.bootstrapGpuTimeView();
    EXPECT_FALSE(view.isTimeWindowValid()) << "no group has arrived";
    live.setLiveBookTop(95, 105);
    live.onTrade("BTC-USD", 125, 9'999);
    EXPECT_FALSE(controller.session().bookMidValid);
    EXPECT_EQ(controller.gpuLivePrice(), 0);
    EXPECT_EQ(controller.linePrice(), 0);
    EXPECT_EQ(controller.session().lastTradeMs, 0);
    view.setViewport(800'000, 1'000'000, 90, 110);
    view.enableAutoScroll(true);
    controller.session().candleEndMs = 1'100'000; // the newest priced slot's end, not a book or clock edge
    live.followGpuLive();
    window(916'000, 1'116'000);
}

// ---- Returning from a local live series, and the first priced 1 BTC groups. ----
#include "chart/core/LiveVolumeMap.hpp"
namespace {
struct VolumeSource final : chart::ICandleSource {
    chart::LiveVolumeMap map;
    void visibleBars(const QString&, int64_t, int64_t, int64_t, std::vector<chart::CandleBar>&) const override {}
    int64_t oldestTimeMs(const QString&, int64_t) const override { return 0; }
    const chart::LiveVolumeMap* volumeMap() const override { return &map; }
    // `count` one-fill 1 BTC groups in one proved hour, ids from 500.
    void show(uint32_t count) {
        using namespace sentinel::marketdata;
        constexpr int64_t hour = 1'577'923'200'000;
        std::vector<VolumeGroup> groups;
        for (uint32_t i = 0; i < count; ++i) {
            VolumeGroup g;
            g.hourMs = hour;
            g.index = i;
            g.fills = 1;
            g.firstId = g.lastId = 500 + i;
            g.firstMs = g.lastMs = hour + 1 + i;
            g.open = g.close = 7'000'000;
            g.high = 7'000'100;
            g.low = 6'999'900;
            g.satoshis = 100'000'000;
            groups.push_back(g);
        }
        VolumeHour h;
        h.hourMs = hour;
        h.state = count ? VolumeHourState::Live : VolumeHourState::Unproved;
        h.groups = count;
        h.firstId = 500;
        h.lastId = 499 + std::max<uint32_t>(count, 1);
        const chart::LiveVolumeMap::Delta delta[] = {{h, false, 0, 0, groups}};
        ASSERT_TRUE(map.apply(delta, true).applied);
    }
};
constexpr int64_t kSlot = chart::LiveVolumeMap::unit;
const QString kVolumeKey = QStringLiteral("TICK:VOLUME:BTC-USD");
} // namespace

TEST_F(LivePlacementTest, ADetachedClockWindowComesBackExactlyAndOnlyForTheSameProduct) {
    controller.session().timeframeMs = 300'000;
    view.setViewport(2'000'000, 2'600'000, 90, 110);
    view.enableAutoScroll(false);
    live.enterLiveSeries(10'000);
    live.enterLiveSeries(1'000);
    view.setViewport(4'294'967'296'000, 4'294'967'396'000, 69'000, 71'000);
    controller.session().timeframeMs = 300'000; // the window returns at the pair's interval
    live.returnFromLiveSeries(true);
    EXPECT_EQ(view.getVisibleTimeStart(), 2'000'000); // both ends of the window the user had chosen
    EXPECT_EQ(view.getVisibleTimeEnd(), 2'600'000);
    EXPECT_FALSE(view.isAutoScrollEnabled());
    const qint64 clockEnd = [&] {
        live.placeAtClock();
        return view.getVisibleTimeEnd();
    }();
    EXPECT_NE(clockEnd, 2'600'000) << "the clock would have put it somewhere else";

    // Another product has no claim on that window: the clock places it.
    view.setViewport(2'000'000, 2'600'000, 90, 110);
    live.enterLiveSeries(1'000);
    controller.session().timeframeMs = 300'000;
    live.returnFromLiveSeries(false);
    EXPECT_EQ(view.getVisibleTimeEnd(), clockEnd);
    EXPECT_EQ(view.getVisibleTimeEnd() - view.getVisibleTimeStart(), 600'000);
    EXPECT_FALSE(view.isAutoScrollEnabled());

    // A followed clock chart goes to the clock again, still following.
    view.enableAutoScroll(true);
    view.setViewport(2'000'000, 2'600'000, 90, 110);
    live.enterLiveSeries(1'000);
    controller.session().timeframeMs = 300'000;
    live.returnFromLiveSeries(true);
    EXPECT_EQ(view.getVisibleTimeEnd(), clockEnd);
    EXPECT_TRUE(view.isAutoScrollEnabled());
    // Nothing saved: the clock places it, as for a pair opened from any other chart.
    view.setViewport(2'000'000, 2'600'000, 90, 110);
    live.returnFromLiveSeries(true);
    EXPECT_EQ(view.getVisibleTimeEnd(), clockEnd);
}

TEST_F(LivePlacementTest, TheFirstPricedOneBtcGroupsPlaceAViewThatStoppedFollowingWhileEmpty) {
    VolumeSource source;
    controller.priceFitter().setCandleSource(&source);
    controller.session().setSymbol(kVolumeKey);
    live.enterLiveSeries(kSlot);
    const qint64 span = view.getVisibleTimeEnd() - view.getVisibleTimeStart();
    ASSERT_EQ(view.getVisibleTimeStart(), 0); // the placeholder, far from any slot
    view.enableAutoScroll(false);             // L is turned off before anything is priced
    source.show(0);
    live.candlesDirty(kVolumeKey, kSlot);
    EXPECT_EQ(view.getVisibleTimeStart(), 0);
    EXPECT_EQ(controller.session().candleEndMs, 0);

    source.show(12);
    live.candlesDirty(kVolumeKey, kSlot);
    const qint64 first = source.map.firstSlot() * kSlot, edge = *source.map.pricedEnd() * kSlot;
    EXPECT_EQ(controller.session().candleEndMs, edge);
    EXPECT_LT(view.getVisibleTimeStart(), edge) << "the view still shows the zero placeholder";
    EXPECT_GT(view.getVisibleTimeEnd(), edge - kSlot);
    EXPECT_GT(view.getVisibleTimeEnd(), first);
    EXPECT_EQ(view.getVisibleTimeEnd() - view.getVisibleTimeStart(), span);
    EXPECT_FALSE(view.isAutoScrollEnabled()) << "placing once is not a return to follow";

    // From here the view is the user's. More groups, an empty series and its
    // recovery all leave a detached window where it is.
    const qint64 start = view.getVisibleTimeStart() - 7 * kSlot, end = view.getVisibleTimeEnd() - 7 * kSlot;
    view.setViewport(start, end, view.getMinPrice(), view.getMaxPrice());
    source.show(40);
    live.candlesDirty(kVolumeKey, kSlot);
    window(start, end);
    source.show(0); // withdrawn: no price now, but the view was positioned
    live.candlesDirty(kVolumeKey, kSlot);
    EXPECT_EQ(controller.session().candleEndMs, 0);
    window(start, end);
    source.show(41);
    live.candlesDirty(kVolumeKey, kSlot);
    window(start, end);
    EXPECT_FALSE(view.isAutoScrollEnabled());
    // A new entry starts again from the placeholder and is placed once more.
    live.enterLiveSeries(kSlot);
    view.enableAutoScroll(false);
    live.candlesDirty(kVolumeKey, kSlot);
    EXPECT_GT(view.getVisibleTimeEnd(), first);
    controller.priceFitter().setCandleSource(nullptr);
}

// Pan keys step by a clock bar. On 1 BTC slots the key is left to the chart's fixed steps.
TEST_F(LivePlacementTest, APanKeyOrAKeyStillHeldNeverMovesOneBtcSlots) {
    auto& keys = controller.keyboardPan();
    controller.session().setSymbol("BTC-USD");
    controller.session().timeframeMs = kSlot;
    view.setViewport(800'000, 1'000'000, 90, 110);
    ASSERT_TRUE(keys.press(Qt::Key_Left, Qt::NoModifier, false)) << "the same key pans the clock chart";
    ASSERT_TRUE(keys.moving());
    controller.session().setSymbol(kVolumeKey);
    view.setViewport(800'000, 1'000'000, 90, 110);
    keys.advance(1'000);
    EXPECT_FALSE(keys.moving());
    EXPECT_FALSE(keys.press(Qt::Key_Left, Qt::NoModifier, false));
    EXPECT_FALSE(keys.press(Qt::Key_D, Qt::ShiftModifier, false));
    EXPECT_FALSE(keys.moving());
    window(800'000, 1'000'000);
}
