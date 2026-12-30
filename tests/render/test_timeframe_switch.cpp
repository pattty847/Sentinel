#include "chart/core/LivePlacement.hpp"
#include "render/ChartRaster.hpp"
#include "servermodel/RecordingCodec.hpp"
#include <gtest/gtest.h>
#include <cmath>
#include "chart/core/TimeframeSwitch.hpp"

namespace {
chart::TimeframeSwitchInputs inputs() {
    chart::TimeframeSwitchInputs in;
    in.previousTfMs = 1000; in.nextTfMs = 2000;
    in.oldStart = 0; in.oldEnd = 10000; in.previousLiveEndMs = 5000; in.nextLiveEndMs = 6000;
    in.keepColumns = true;
    in.nominalLiveEnd = [](int64_t) { return 8000; };
    in.restAt = [](int64_t end, int64_t span) {
        chart_raster::RasterInputs r;
        r.timeStart = end - span; r.timeEnd = end;
        r.minPrice = 90; r.maxPrice = 110; r.tfMs = 2000; r.tick = 1;
        r.itemWidthLogical = 800; r.itemHeightLogical = 400; r.anchorFracX = 1;
        return chart_raster::computeRaster(r, {});
    };
    in.drawnBefore = in.restAt(10000, 20000);
    in.drawnBefore.tfMs = 1000;
    in.drawnBefore.leftF = 0;
    return in;
}
TEST(TimeframeSwitchPlan, NoOpAndIneligible) {
    auto in = inputs(); in.nextTfMs = in.previousTfMs;
    EXPECT_FALSE(chart::planTimeframeSwitch(in).apply);
    in.nextTfMs = 2000; in.keepColumns = false;
    EXPECT_FALSE(chart::planTimeframeSwitch(in).apply);
}
TEST(TimeframeSwitchPlan, ManualDrawnAndStoredFractions) {
    auto in = inputs();
    auto p = chart::planTimeframeSwitch(in);
    EXPECT_EQ(p.start, -4000); EXPECT_EQ(p.end, 16000);
    EXPECT_DOUBLE_EQ(p.anchorFracX, .45);
    in.drawnBefore.leftF = 80; // Now drawn at .35 although stored fraction is .45.
    p = chart::planTimeframeSwitch(in);
    EXPECT_EQ(p.start, -2000); EXPECT_EQ(p.end, 18000);
    EXPECT_DOUBLE_EQ(p.anchorFracX, 1.0 - .65);
    in.drawnBefore.valid = false;
    p = chart::planTimeframeSwitch(in);
    EXPECT_EQ(p.end, 16000);
    in.previousLiveEndMs = 20000;
    EXPECT_EQ(chart::planTimeframeSwitch(in).end, 10000);
    in.drawnBefore.valid = true;
    EXPECT_EQ(chart::planTimeframeSwitch(in).end, 10000);
}
TEST(TimeframeSwitchPlan, FollowExactPixelsAndCandidateSearch) {
    auto in = inputs(); in.following = true;
    auto p = chart::planTimeframeSwitch(in);
    ASSERT_TRUE(p.followPadding);
    EXPECT_EQ(p.start, -4000); EXPECT_EQ(p.end, 16000);
    EXPECT_EQ(p.followPadding->padMs, 10000);
    auto rest = in.restAt;
    in.restAt = [rest](int64_t end, int64_t span) {
        auto c = rest(end, span);
        if (end == 16000) c.valid = false;
        return c;
    };
    p = chart::planTimeframeSwitch(in);
    EXPECT_EQ(p.end, 15999); // e fails, e - 1 matches the drawn whole pixel.
    in.restAt = [rest](int64_t end, int64_t span) {
        auto c = rest(end, span);
        if (end == 16000 || end == 15999) c.valid = false;
        return c;
    };
    EXPECT_EQ(chart::planTimeframeSwitch(in).end, 16001);
}
TEST(TimeframeSwitchPlan, FollowCapsAndInvalidProbes) {
    auto in = inputs(); in.following = true; in.maxTimeSpanMs = 5000.9;
    auto p = chart::planTimeframeSwitch(in);
    EXPECT_EQ(p.start, 3000); EXPECT_EQ(p.end, 8000); EXPECT_FALSE(p.followPadding);
    in.maxTimeSpanMs = 0;
    in.restAt = [](int64_t, int64_t) { return chart_raster::RasterCamera{}; };
    EXPECT_EQ(chart::planTimeframeSwitch(in).end, 8000);
    in.drawnBefore.valid = false;
    EXPECT_EQ(chart::planTimeframeSwitch(in).end, 8000);
    in.nominalLiveEnd = [](int64_t) { return 0; };
    EXPECT_EQ(chart::planTimeframeSwitch(in).end, 10000);
    in.maxTimeSpanMs = .5;
    p = chart::planTimeframeSwitch(in);
    EXPECT_EQ(p.end - p.start, 1);
}
} // namespace

TEST(TimeframeSwitchPlan, DetachedLiveGridKeepsTheObservedTradeAtItsDrawnFraction) {
    using namespace chart::live_ticks;
    auto in = inputs();
    in.previousTfMs = 10'000;
    in.nextTfMs = 1'000'000;
    in.oldStart = 4'000'000;
    in.oldEnd = 6'000'000;
    in.tradeAnchor = anchor(4'000'000, 6'000'000, 4900);
    const auto plan = chart::planTimeframeSwitch(in);
    ASSERT_TRUE(plan.apply);
    EXPECT_DOUBLE_EQ(plan.anchorFracX, .45);
    EXPECT_EQ(plan.end - plan.start, 200'000'000);
    EXPECT_NEAR(plan.start + plan.anchorFracX * double(plan.end - plan.start), 4'900'000, 1);
    in.maxTimeSpanMs = 1'000'000;
    in.tradeAnchor = anchor(4'200'000, 6'000'000, {});
    const auto bounded = chart::planTimeframeSwitch(in);
    EXPECT_EQ(bounded.start, 4'600'000);
    EXPECT_EQ(bounded.end, 5'600'000);
}

TEST(LiveTickPolicy, PinCountsAlignedBlocksAndAlwaysKeepsTheAnchor) {
    using namespace chart::live_ticks;
    const Range excess{999, 200000};
    EXPECT_EQ(pin(excess, 999), (Range{999, 199999}));
    EXPECT_EQ(pin(excess, 200000), (Range{1000, 200000}));
    const Range exact{999, 199999};
    EXPECT_EQ(pin(exact, 999), exact);
    for (uint64_t id : std::array<uint64_t, 6>{0, 999, 1'000, 123'456'000, lastId - 999, lastId}) {
        const auto demand = pin({0, lastId}, id);
        EXPECT_LE(demand.first, id);
        EXPECT_GE(demand.last, id);
        EXPECT_LE(demand.last / block - demand.first / block + 1, maxBlocks);
    }
}

TEST(LiveTickPolicy, CheckedHalfOpenInverseAtTheLastPermittedPosition) {
    using namespace chart::live_ticks;
    static_assert(lastId == 9'007'151'253'999);
    const double end = double((lastId + 1) * unit);
    EXPECT_EQ(visible(end - 1000, end), (Range{lastId, lastId}));
    EXPECT_EQ(visible(end - 1, end + 30'000), (Range{lastId, lastId}));
    EXPECT_EQ(visible(-9'200, 1'000), (Range{0, 0}));
    EXPECT_EQ(visible(50, 1'000.1), (Range{0, 1}));
    EXPECT_FALSE(visible(end, end + 1));
    EXPECT_FALSE(visible(-1'000, 0));
    EXPECT_FALSE(visible(0, std::numeric_limits<double>::infinity()));
    EXPECT_FALSE(visible(std::numeric_limits<double>::quiet_NaN(), end));
}
