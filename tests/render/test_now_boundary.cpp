// The timer that takes the live book out of a bucket when the market's time passes its end
// (HeatmapGpuLayer::scheduleBoundary). Deadlines are read back; where delivery is claimed, a
// real QTimer delivers it, on short buckets.
#include "render/heatmap/HeatmapGpuLayer.hpp"
#include <QCoreApplication>
#include <QElapsedTimer>
#include <gtest/gtest.h>

namespace {
using namespace heatmap::gpu;
constexpr int64_t kMinute = 60'000, M = 1'000'000 * kMinute;

struct NowBoundary : testing::Test {
    HeatmapGpuLayer layer;
    int64_t local = M + 30'000;
    int frames = 0;
    void SetUp() override {
        layer.setMarketClockForTest([this] { return local; });
        layer.setSymbol("BTC-USD");
        layer.setTimeframeMs(kMinute);
        layer.setActive(true);
        QObject::connect(&layer, &HeatmapGpuLayer::frameRequested, &layer, [this] { ++frames; });
    }
    void hold(int64_t tfMs, const char* symbol = "BTC-USD") {
        auto live = std::make_shared<heatmap::LiveSnapshot>();
        live->symbol = symbol;
        live->tfMs = tfMs;
        layer.setDrawnLiveForTest(live);
        layer.scheduleBoundary();
    }
    auto boundary() const { return layer.boundaryForTest(); }
    template <class Done> static bool spin(int ms, Done done) {
        QElapsedTimer t;
        t.start();
        while (t.elapsed() < ms) {
            QCoreApplication::processEvents(QEventLoop::WaitForMoreEvents, 2);
            if (done()) return true;
        }
        return done();
    }
};

TEST_F(NowBoundary, LateTradeCannotSwallowAnOverdueWithdrawal) {
    hold(kMinute);
    layer.noteMarketTime(local);
    frames = 0;
    local = M + kMinute + 1; // advance without dispatching Qt events
    EXPECT_FALSE(layer.noteMarketTime(M + kMinute - 1));
    EXPECT_EQ(frames, 1);
    EXPECT_EQ(boundary().localMs, M + 2 * kMinute);
    layer.noteMarketTime(M + kMinute - 1);
    EXPECT_EQ(frames, 1);
}
TEST_F(NowBoundary, RunsOnlyWhileAnAverageOfThisSymbolIsHeld) {
    layer.scheduleBoundary();
    EXPECT_FALSE(boundary().active);
    hold(kMinute);
    EXPECT_TRUE(boundary().active);
    EXPECT_EQ(boundary().localMs, M + kMinute);
    hold(kMinute, "ETH-USD");
    EXPECT_FALSE(boundary().active);
    hold(kMinute);
    layer.setActive(false);
    layer.scheduleBoundary();
    EXPECT_FALSE(boundary().active);
}
TEST_F(NowBoundary, TradesInsideTheBucketDoNotTouchTheTimer) {
    QElapsedTimer real;
    real.start();
    layer.setMarketClockForTest([&] { return local + real.elapsed(); });
    hold(kMinute);
    const auto before = boundary().starts;
    for (int i = 0; i < 10; ++i) {
        for (int n = 0; n < 100; ++n) layer.noteMarketTime(local + real.elapsed() - 50);
        spin(20, [] { return false; });
    }
    layer.noteMarketTime(M - 5'000); // late
    EXPECT_EQ(boundary().starts, before);
    EXPECT_EQ(boundary().localMs, M + kMinute);
}
TEST_F(NowBoundary, ALearnedOffsetMovesTheDeadlineForward) {
    hold(kMinute);
    const auto before = boundary().starts;
    layer.noteMarketTime(local + 3'000);
    EXPECT_EQ(boundary().localMs, M + 57'000);
    EXPECT_EQ(boundary().starts, before + 1);
    layer.noteMarketTime(local + 2'000); // proves less
    EXPECT_EQ(boundary().starts, before + 1);
}
TEST_F(NowBoundary, AnEventMoreThanFiveSecondsAheadIsIgnored) {
    hold(kMinute);
    EXPECT_FALSE(layer.noteMarketTime(local + 6'000));
    EXPECT_EQ(boundary().localMs, M + kMinute);
    EXPECT_TRUE(layer.noteMarketTime(local + 5'000)) << "the limit itself is accepted";
    EXPECT_EQ(boundary().localMs, M + 55'000);
}
TEST_F(NowBoundary, AfterAClockStepTheNextEventCorrectsTheTimer) {
    hold(kMinute);
    const auto before = boundary().starts;
    local = M + 59'900; // stepped forward: the timer still has 30 s to run
    layer.noteMarketTime(local - 10);
    EXPECT_EQ(boundary().starts, before + 1);
    local = M + kMinute;
    EXPECT_TRUE(spin(2'000, [&] { return frames > 0; }));
}
TEST_F(NowBoundary, ASymbolChangeForgetsTheOffsetAndTheTimer) {
    hold(kMinute);
    layer.noteMarketTime(local + 3'000);
    layer.setSymbol("ETH-USD");
    EXPECT_FALSE(boundary().active) << "the held average is the old symbol's";
    hold(kMinute, "ETH-USD");
    EXPECT_EQ(boundary().localMs, M + kMinute) << "no offset carried over";
}
TEST_F(NowBoundary, FollowsTheDrawnAveragesTimeframe) {
    hold(kMinute);
    hold(5 * kMinute);
    const int64_t five = (M / (5 * kMinute) + 1) * 5 * kMinute;
    EXPECT_EQ(boundary().localMs, five);
    layer.setTimeframeMs(15 * kMinute); // the five-minute picture is still the drawn one
    EXPECT_EQ(boundary().localMs, five);
}
TEST_F(NowBoundary, ConsecutiveBoundariesAreDeliveredWithNoOtherEvent) {
    QElapsedTimer real;
    real.start();
    layer.setMarketClockForTest([&] { return M + real.elapsed(); });
    hold(200);
    const auto before = boundary().starts;
    for (int n = 1; n <= 4; ++n) {
        ASSERT_TRUE(spin(2'000, [&] { return frames >= n; })) << "boundary " << n;
        EXPECT_GE(real.elapsed(), 200 * n) << "never before the boundary";
    }
    EXPECT_LE(boundary().starts - before, 8u) << "one start a boundary, plus early firings";
}
TEST_F(NowBoundary, AClockThatHasNotArrivedAsksForNoFrameAndDoesNotSpin) {
    local = M + kMinute - 40; // frozen 40 ms short
    hold(kMinute);
    const auto before = boundary().starts;
    spin(400, [] { return false; });
    EXPECT_EQ(frames, 0);
    EXPECT_TRUE(boundary().active);
    EXPECT_GE(boundary().starts - before, 2u);
    EXPECT_LE(boundary().starts - before, 11u);
    local = M + kMinute;
    EXPECT_TRUE(spin(1'000, [&] { return frames > 0; }));
}
// Below one minute there is no average: the book itself keeps the timer, one bucket after another.
TEST_F(NowBoundary, BelowAMinuteTheBookDrivesItWhileItsBucketIsInView) {
    bool held = true;
    int moved = 0;
    layer.setNowBook([] { return std::make_shared<const NowBook>(); }, [&] { return held; });
    QObject::connect(&layer, &HeatmapGpuLayer::openBucketMoved, &layer, [&] { ++moved; });
    layer.setTimeframeMs(1'000);
    layer.setView({double(local - 10'000), double(local + 2'000), 1, 2}, true);
    EXPECT_FALSE(boundary().active) << "nothing dated yet";
    EXPECT_EQ(layer.openBookEndMs(), 0);
    layer.noteMarketTime(local);
    EXPECT_EQ(boundary().localMs, local + 1'000);
    EXPECT_EQ(layer.openBookEndMs(), local + 1'000);
    frames = 0;
    local += 1'000; // the bucket ends and the next event finds the timer overdue
    layer.noteMarketTime(local - 1);
    EXPECT_EQ(moved, 1);
    EXPECT_EQ(frames, 1);
    EXPECT_EQ(boundary().localMs, local + 1'000);
    layer.setView({double(local - 10'000), double(local - 1'000), 1, 2}, true);
    EXPECT_FALSE(boundary().active) << "scrolled back: nothing to redraw";
    layer.setView({double(local - 10'000), double(local + 2'000), 1, 2}, true);
    EXPECT_TRUE(boundary().active);
    held = false; // disconnect
    layer.scheduleBoundary();
    EXPECT_FALSE(boundary().active);
    EXPECT_EQ(layer.openBookEndMs(), 0);
    held = true;
    layer.setTimeframeMs(kMinute);
    EXPECT_FALSE(boundary().active) << "from 1m up the average drives it";
    EXPECT_EQ(layer.openBookEndMs(), 0);
}
} // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
