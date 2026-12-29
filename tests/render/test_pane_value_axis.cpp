// PaneValueAxis (chart/core): an indicator pane's held range, graduated ticks and cursor sample.
#include "chart/core/PaneValueAxis.hpp"
#include <gtest/gtest.h>
#include <string>
#include <vector>
using namespace chart;
namespace {
PaneValueAxis drawn(double min, double max) {
    PaneValueAxis axis;
    axis.publish({{min, max}, 20, 120});
    return axis;
}
std::vector<std::string> labels(double min, double max, double spacing = 24) {
    const auto ticks = PaneTicks::of({{min, max}, 0, 100}, spacing);
    std::vector<std::string> out;
    for (int i = 0; i < ticks.count; ++i) {
        char text[24];
        ticks.format(ticks.values[size_t(i)], text);
        out.emplace_back(text);
    }
    return out;
}
struct Point { int64_t timeMs; double value; };
using Labels = std::vector<std::string>;
} // namespace

TEST(PaneValueAxis, FollowsTheFitUntilADragHoldsTheRangeAndResetReleasesIt) {
    auto axis = drawn(0, 100);
    EXPECT_EQ(axis.range({-5, 7}).min, -5);
    ASSERT_TRUE(axis.begin(70));
    EXPECT_FALSE(axis.drag(72)) << "jitter";
    EXPECT_TRUE(axis.automatic());
    EXPECT_FALSE(axis.drag(80)) << "the drag starts here, without a jump";
    ASSERT_TRUE(axis.drag(180));
    axis.end();
    const auto held = axis.range({-5, 7});
    EXPECT_NEAR(held.max - held.min, 100 * std::exp(1.0), 1e-9);
    EXPECT_NEAR(PaneValueMap({held, 20, 120}).y(50), 70, 1e-9) << "the pressed value keeps its row";
    EXPECT_EQ(axis.range({1000, 2000}).max, held.max) << "new data does not move a held range";
    EXPECT_TRUE(axis.reset());
    EXPECT_EQ(axis.range({1000, 2000}).max, 2000);
    EXPECT_FALSE(axis.reset());
}
TEST(PaneValueAxis, RefusesAGestureWithoutADrawnMapAndStaysFiniteAtTheLimits) {
    PaneValueAxis empty;
    EXPECT_FALSE(empty.begin(50));
    EXPECT_FALSE(empty.drag(90));
    for (const double to : {1e6, -1e6}) {
        auto axis = drawn(-3, 9);
        for (int i = 0; i < 50; ++i) {
            ASSERT_TRUE(axis.begin(50));
            axis.drag(to / 2); axis.drag(to); axis.end();
            const auto range = axis.range({0, 1});
            ASSERT_TRUE(range.valid());
            axis.publish({range, 20, 120});
        }
    }
}
TEST(PaneValueAxis, VolumeScalesFromZeroHoldsItsCeilingAndRestoresZoomAgainstFreshData) {
    PaneValueAxis axis;
    axis.publish(axis.volumeMap(500, 1, 81));
    ASSERT_TRUE(axis.begin(28, true));
    EXPECT_FALSE(axis.drag(31));
    ASSERT_TRUE(axis.drag(71));
    axis.end();
    auto held = axis.volumeMap(1500, 1, 151);
    EXPECT_EQ(held.range.min, 0);
    EXPECT_NEAR(held.range.max, 500 * std::exp(.4), 1e-9);
    EXPECT_EQ(held.y(0), 151);
    const auto saved = axis.remembered(true);
    EXPECT_NEAR(saved.max, held.range.max / 1500., 1e-9);
    axis.restore(saved, true);
    EXPECT_FALSE(axis.automatic());
    EXPECT_FALSE(axis.begin(30)) << "a stale map must not start a drag";
    EXPECT_FALSE(axis.volumeMap(0, 1, 81).valid());
    const auto restored = axis.volumeMap(6, 1, 81);
    EXPECT_EQ(restored.range.min, 0);
    EXPECT_NEAR(restored.range.max, 6 * saved.max, 1e-9);
    EXPECT_EQ(axis.volumeMap(1, 1, 81).range, restored.range);
    EXPECT_TRUE(axis.reset());
    EXPECT_EQ(axis.volumeMap(2, 1, 81).range.max, 2);
}
TEST(PaneValueAxis, KeyboardScalingCompoundsBeforeAnotherFrameWithoutSharingAnotherPanesRange) {
    auto rsi = drawn(0, 100), volume = drawn(0, 100), cvd = drawn(-7, 9);
    ASSERT_TRUE(rsi.step(true));
    ASSERT_TRUE(rsi.step(true));
    ASSERT_TRUE(volume.step(true, true));
    EXPECT_EQ(rsi.range({}), (PaneValueRange{18, 82}));
    EXPECT_EQ(volume.range({}), (PaneValueRange{0, 80}));
    EXPECT_TRUE(cvd.automatic());
    EXPECT_TRUE(rsi.step(false));
    EXPECT_EQ(rsi.range({}), (PaneValueRange{10, 90}));
    rsi.restore(rsi.remembered(false), false);
    EXPECT_EQ(rsi.range({}), (PaneValueRange{10, 90}));
    EXPECT_FALSE(rsi.step(true)) << "restored camera waits for a valid frame";
}
TEST(PaneValueAxis, InvalidOrExtremeMemoriesReturnToAutoInsteadOfStrandingAnEmptyPane) {
    auto axis = drawn(0, 100);
    for (const auto saved : {PaneValueRange{NAN, 1}, {0, INFINITY}, {0, 0}, {0, .01}, {1, 2}, {0, 1000}}) {
        axis.restore(saved, true);
        EXPECT_TRUE(axis.automatic());
        EXPECT_EQ(axis.volumeMap(4, 1, 81).range.max, 4);
    }
    for (const auto saved : {PaneValueRange{-30, -1}, {0, INFINITY}, {100, 131}, {0, .01}, {-200, 219},
                             {-200, .2}, {99.9, 315}}) {
        axis.restore(saved, false);
        EXPECT_TRUE(axis.automatic());
    }
}
TEST(PaneValueAxis, ExtremeZoomIsUsableForInspectionButNeverSavedAsAStartupRange) {
    PaneValueAxis volume;
    volume.publish(volume.volumeMap(1000, 1, 65));
    auto rsi = drawn(0, 100);
    for (int i = 0; i < 16; ++i) {
        ASSERT_TRUE(volume.step(false, true));
        ASSERT_TRUE(rsi.step(true));
    }
    EXPECT_FALSE(volume.automatic());
    EXPECT_FALSE(rsi.automatic());
    EXPECT_FALSE(volume.remembered(true).valid());
    EXPECT_FALSE(rsi.remembered(false).valid());
}
TEST(PaneTicks, OneAxisUsesOneUnitAndEnoughDecimalsToTellNeighboursApart) {
    EXPECT_EQ(labels(-117, 0), (Labels{"-100", "-50", "0"}));
    EXPECT_EQ(labels(-99, 25.2, 20), (Labels{"-75", "-50", "-25", "0", "25"}));
    EXPECT_EQ(labels(0, 1), (Labels{"0", "0.25", "0.50", "0.75", "1.00"}));
    EXPECT_EQ(labels(0, 10'000), (Labels{"0", "2.5k", "5.0k", "7.5k", "10.0k"}));
    EXPECT_EQ(labels(87'120, 87'128), (Labels{"87120", "87122", "87124", "87126", "87128"})) << "not five times 87.1k";
    EXPECT_EQ(labels(30, 70, 40), (Labels{"40", "60"})) << "a bounded oscillator";
}
TEST(PaneTicks, VolumeFitsMoreGraduationsWhenTheEndpointsHideTheScale) {
    const PaneValueMap compact{{0, 105}, 1, 84};
    const auto ticks = PaneTicks::forVolume(compact, 17, 2);
    EXPECT_EQ(ticks.step, 25);
    ASSERT_GE(ticks.count, 4);
    for (size_t i = 1; i <= 3; ++i) {
        const double y = compact.y(ticks.values[i]);
        EXPECT_GE(y, compact.top + 8.5);
        EXPECT_LE(y, compact.bottom - 8.5);
        EXPECT_GE(compact.y(ticks.values[i - 1]) - y, 19);
    }
    const PaneValueMap tall{{0, 105}, 1, 201};
    EXPECT_EQ(PaneTicks::forVolume(tall, 17, 2).step, PaneTicks::of(tall, 17 * PaneTicks::kSpacingRows).step);
    EXPECT_EQ(PaneTicks::forVolume({}, 17, 2).count, 0);
}
TEST(PaneTicks, InvalidMapsHaveNoTicks) {
    EXPECT_TRUE(labels(5, 5).empty());
    EXPECT_TRUE(labels(NAN, 1).empty());
    EXPECT_TRUE(labels(0, 1, 0).empty());
}
TEST(PaneTicks, AFixedLevelReplacesTheTicksThatWouldTouchItsLabel) {
    const PaneValueMap map{{0, 100}, 0, 100};
    auto ticks = PaneTicks::of(map, 24); // 0 25 50 75 100
    ticks.include(30, map, 17);
    ticks.include(70, map, 17);
    ASSERT_EQ(ticks.count, 5);
    EXPECT_EQ((std::vector<double>(ticks.values.begin(), ticks.values.begin() + 5)), (std::vector<double>{0, 30, 50, 70, 100}));
    ticks.include(130, map, 17);
    EXPECT_EQ(ticks.count, 5) << "outside the range";
}
TEST(PaneSample, ABarWithoutAValueIsABarButNoSample) {
    const std::vector<Point> points{{1000, NAN}, {2000, 2}};
    EXPECT_EQ(paneBarAt(points, 2, 1500, 1000), 0);
    EXPECT_EQ(paneSampleAt(points, 2, 1500, 1000), -1);
    EXPECT_EQ(paneBarAt(points, 2, 3000, 1000), -1);
}
TEST(PaneSample, OnlyTheBarHoldingTheTimeAnswers) {
    const std::vector<Point> points{{1000, 1}, {2000, 2}, {5000, 5}, {6000, NAN}};
    const auto at = [&](double t) { return paneSampleAt(points, 4, t, 1000); };
    EXPECT_EQ(at(999), -1);
    EXPECT_EQ(at(1000), 0);
    EXPECT_EQ(at(2999.9), 1);
    EXPECT_EQ(at(3000), -1) << "a gap is not its neighbour";
    EXPECT_EQ(at(4999), -1);
    EXPECT_EQ(at(5000), 2);
    EXPECT_EQ(at(6500), -1) << "no finite value";
    EXPECT_EQ(at(7000), -1) << "the future";
    EXPECT_EQ(paneSampleAt(points, 0, 1500, 1000), -1);
}

TEST(PaneValueAxis, LevelBandIsClippedByTheDrawnRangeBeforeProjection) {
    const auto band = [](double low, double high) {
        return PaneValueMap{{low, high}, 22, 122}.band(30, 70);
    };
    const auto fixed = band(0, 100);
    ASSERT_TRUE(fixed);
    EXPECT_DOUBLE_EQ(fixed->top, 52);
    EXPECT_DOUBLE_EQ(fixed->bottom, 92);
    const auto bottom = band(50, 90);
    ASSERT_TRUE(bottom);
    EXPECT_DOUBLE_EQ(bottom->top, 72);
    EXPECT_DOUBLE_EQ(bottom->bottom, 122);
    const auto top = band(10, 50);
    ASSERT_TRUE(top);
    EXPECT_DOUBLE_EQ(top->top, 22);
    EXPECT_DOUBLE_EQ(top->bottom, 72);
    const auto filled = band(40, 60);
    ASSERT_TRUE(filled);
    EXPECT_DOUBLE_EQ(filled->top, 22);
    EXPECT_DOUBLE_EQ(filled->bottom, 122);
    EXPECT_FALSE(band(70, 100));
    EXPECT_FALSE(band(-10, 30));
    EXPECT_FALSE(band(40, 40));
}
