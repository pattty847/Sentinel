#include "ProfileTestHelpers.hpp"
#include <gtest/gtest.h>

using namespace profile_test;

TEST(ProfileStatistics, TimeAndVolumeChooseDifferentPocsOnTheSameAccumulators) {
    std::vector<Slab> slabs{slab(0, {{100, 1, 0}}), slab(DefaultPeriodLen, {{100, 0, 1}}),
                            slab(2 * DefaultPeriodLen, {{100, 1, 0}, {104, 100, 0}})};
    const auto p = foldValues(grid(), {0, 3 * DefaultPeriodLen}, slabs);
    const auto before = p.data();
    const auto time = statistics(p, Measure::Time), volume = statistics(p, Measure::Volume);
    ASSERT_TRUE(time.valueArea);
    ASSERT_TRUE(volume.valueArea);
    EXPECT_EQ(time.valueArea->poc, 100);
    EXPECT_EQ(volume.valueArea->poc, 104);
    EXPECT_EQ(time.total, 7);
    EXPECT_EQ(volume.total, 103);
    EXPECT_EQ(p.data(), before) << "switching measure must only rerun statistics";
}

TEST(ProfileStatistics, ValueAreaStartsAtPocAndAddsLargerPairs) {
    // Port of TpoProfileModel.ValueAreaStartsAtPocAndAddsLargerPairs.
    const auto p = weighted({1, 2, 3, 6, 4, 2, 1, 1});
    for (const auto measure : {Measure::Time, Measure::Volume}) {
        const auto stats = statistics(p, measure);
        EXPECT_EQ(stats.total, 20);
        EXPECT_EQ(stats.valueArea, (ValueArea{103, 101, 105}));
        EXPECT_EQ(stats.extremes, (RowRange{100, 107}));
    }
}

TEST(ProfileStatistics, PocTiesResolveToCentreThenLowerPrice) {
    // Port of TpoProfileModel.PocTieResolvesToProfileCentre.
    for (const auto measure : {Measure::Time, Measure::Volume}) {
        EXPECT_EQ(statistics(weighted({5, 1, 5, 1, 5}), measure).valueArea->poc, 102);
        EXPECT_EQ(statistics(weighted({5, 1, 1, 5}), measure).valueArea->poc, 100);
        EXPECT_FALSE(statistics(weighted({0, 0}), measure).valueArea);
    }
}

TEST(ProfileStatistics, EqualValueAreaPairsGrowTowardCentreThenLowerPrice) {
    // POC at 4, equal pair masses 2+2. Centre=3: down is nearer, unlike legacy up-ties.
    for (const auto measure : {Measure::Time, Measure::Volume}) {
        EXPECT_EQ(statistics(weighted({1, 1, 2, 2, 6, 2, 2}), measure).valueArea,
                  (ValueArea{104, 102, 106}));
        // This target is reached after the first tied pair, so choosing up is observable.
        EXPECT_EQ(statistics(weighted({1, 1, 2, 2, 10, 2, 2}), measure).valueArea,
                  (ValueArea{104, 102, 104}));
        EXPECT_EQ(statistics(weighted({1, 2, 2, 10, 2, 2}), measure).valueArea,
                  (ValueArea{103, 101, 103}));
        EXPECT_EQ(statistics(weighted({2, 2, 10, 2, 2, 1}), measure).valueArea,
                  (ValueArea{102, 102, 104}));
        EXPECT_EQ(statistics(weighted({2, 2, 10, 2, 2}), measure).valueArea,
                  (ValueArea{102, 100, 102}));
    }
}

TEST(ProfileStatistics, ValueAreaIncludesGapsAndAnUnpairedEdgeWithoutFloatingPoint) {
    EXPECT_EQ(statistics(weighted({1, 0, 0, 4, 0, 1}), Measure::Time).valueArea,
              (ValueArea{103, 103, 105}));
    // Just above 2^53: ceil(total*0.7) must remain integer-exact.
    const auto s = slab(0, {{100, 6'305'039'478'318'695LL, 0}, {101, 2'702'159'776'422'298LL, 0}});
    const auto p = foldValues(grid(), {0, DefaultPeriodLen}, std::span(&s, 1));
    const auto stats = statistics(p, Measure::Volume);
    EXPECT_EQ(stats.total, 9'007'199'254'740'993LL);
    EXPECT_EQ(stats.valueArea, (ValueArea{100, 100, 101}));
}

TEST(ProfileStatistics, InitialBalanceUsesFirstHourPriceLevels) {
    // Port of TpoProfileModel.InitialBalanceUsesPriceLevelsNotDisplayRows:
    // legacy topAbs=100, rows {4,5}, {3}, {0,9}, {6} => 94..96 in the first hour.
    std::vector<Slab> slabs{slab(0, {{94, 1, 0}, {95, 1, 0}}, 30 * MinuteMs),
        slab(30 * MinuteMs, {{96, 1, 0}}, 30 * MinuteMs),
        slab(HourMs, {{90, 1, 0}, {99, 1, 0}}, 30 * MinuteMs),
        slab(90 * MinuteMs, {{93, 1, 0}}, 30 * MinuteMs)};
    const auto p = foldValues(grid(), {0, 2 * HourMs, 30 * MinuteMs}, slabs);
    for (const auto measure : {Measure::Time, Measure::Volume}) {
        const auto stats = statistics(p, measure);
        EXPECT_EQ(stats.initialBalance, (RowRange{94, 96}));
        EXPECT_EQ(stats.extremes, (RowRange{90, 99}));
    }
}

TEST(ProfileStatistics, InitialBalanceIsExactlyFirstHourForAnyMinutePeriod) {
    // The first-hour rule also works where the old model suppressed IB (45m/4h).
    for (int64_t period : {15 * MinuteMs, 30 * MinuteMs, 45 * MinuteMs, HourMs, 4 * HourMs}) {
        const auto end = period == 4 * HourMs ? period : 3 * HourMs;
        std::vector<sentinel::flow::FlowBar> source{bar(0, {{100, 1, 0}}),
            bar(59 * MinuteMs, {{94, 0, 0}, {106, 0, 0}}, 7),
            bar(HourMs, {{80, 1, 0}, {120, 1, 0}})};
        std::vector<Slab> slabs;
        for (int64_t start = 0; start < end; start += period) {
            auto input = minutes(start, std::min(period, end - start));
            for (const auto& b : source)
                if (b.startMs >= start && b.startMs < start + static_cast<int64_t>(input.size()) * MinuteMs)
                    input[(b.startMs - start) / MinuteMs].bar = &b;
            slabs.push_back(buildSlab({grid(), start, static_cast<int64_t>(input.size()) * MinuteMs}, input, 0));
        }
        const auto p = foldValues(grid(), {0, end, period}, slabs);
        for (const auto measure : {Measure::Time, Measure::Volume})
            EXPECT_EQ(statistics(p, measure).initialBalance, (RowRange{94, 106})) << period;
    }
}

TEST(ProfileStatistics, UnknownOnlyAndEmptyRangesHaveNoVolumePoc) {
    const auto s = slab(0, {{100, 0, 0}, {104, 0, 0}}, DefaultPeriodLen, 7);
    const auto p = foldValues(grid(), {0, DefaultPeriodLen}, std::span(&s, 1));
    const auto v = statistics(p, Measure::Volume);
    EXPECT_FALSE(v.valueArea);
    EXPECT_FALSE(v.extremes);
    EXPECT_EQ(v.initialBalance, (RowRange{100, 104}));
    EXPECT_EQ(v.unlocatedVolume, 7);
    EXPECT_EQ(statistics(p, Measure::Time).valueArea->poc, 102);
    const auto empty = foldValues(grid(), {0, 0}, {});
    EXPECT_FALSE(statistics(empty, Measure::Time).valueArea);
    EXPECT_FALSE(statistics(empty, Measure::Time).initialBalance);
    EXPECT_THROW(statistics(empty, static_cast<Measure>(10)), std::invalid_argument);
}
