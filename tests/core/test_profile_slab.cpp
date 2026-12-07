#include "ProfileTestHelpers.hpp"
#include "flow/FlowBarBuilder.hpp"
#include <gtest/gtest.h>
#include <limits>

using namespace profile_test;

TEST(ProfileSlab, DefaultPeriodUsesAbsoluteRowsAndFillsLowToHighOnce) {
    EXPECT_EQ(ProfileSpec{}.periodLen, 15 * MinuteMs);
    auto a = bar(0, {{99, 2, 0}, {103, 0, 3}});
    auto b = bar(MinuteMs, {{99, 4, 0}});
    auto input = minutes(0);
    input[0].bar = &a;
    input[1].bar = &b;
    const auto built = buildSlab({grid(), 0}, input, 17);
    const auto& data = built.data();
    EXPECT_EQ(data.extent, (RowRange{99, 103}));
    EXPECT_EQ(data.occupied, (std::vector<bool>{true, true, true, true, true}));
    EXPECT_EQ(data.buy, (std::vector<int64_t>{6, 0, 0, 0, 0}));
    EXPECT_EQ(data.sell, (std::vector<int64_t>{0, 0, 0, 0, 3}));
    EXPECT_EQ(data.coverage, (Coverage{15, 0, 0}));
    EXPECT_EQ(data.revision, 17u);
    EXPECT_EQ(data.minuteExtremes[1], (RowRange{99, 99}));
    a.rows[0].askVol = 1000;
    EXPECT_EQ(data.buy.front(), 6) << "snapshot must not borrow the source";
}

TEST(ProfileSlab, ScriptedUnknownSidePrintsStayExactlyUnlocated) {
    using namespace sentinel::flow;
    FlowBarBuilder source(MinuteMs, 1, 100, Base, Base);
    for (const auto& trade : std::vector<Trade>{{"100", 1000, 100, 2, Side::Buy},
         {"101", 1000, 101, 3, Side::Buy}, {"102", 2000, 99, 4, Side::Sell},
         {"103", 3000, 103, 5, Side::Unknown}, {"104", MinuteMs + 1, 98, 7, Side::Unknown}})
        ASSERT_EQ(source.add(trade), FlowBarBuilder::AddResult::Accepted);
    const auto bars = source.bars();
    auto input = minutes(0);
    for (const auto& b : bars) input[b.startMs / MinuteMs].bar = &b;
    const auto built = buildSlab({grid(), 0}, input, 1);
    const auto& d = built.data();
    EXPECT_EQ(d.unlocatedVolume, 12 * Base);
    EXPECT_EQ(std::accumulate(d.buy.begin(), d.buy.end(), int64_t{0}), 5 * Base);
    EXPECT_EQ(std::accumulate(d.sell.begin(), d.sell.end(), int64_t{0}), 4 * Base);
    EXPECT_EQ(d.extent, (RowRange{98, 103}));
    EXPECT_TRUE(d.occupied.front());
    EXPECT_EQ(d.buy.front() + d.sell.front(), 0);
    const auto profile = foldValues(grid(), {0, DefaultPeriodLen}, std::span(&built, 1));
    EXPECT_EQ(statistics(profile, Measure::Volume).unlocatedVolume, 12 * Base);
    EXPECT_EQ(statistics(profile, Measure::Volume).total, 9 * Base);
}

TEST(ProfileSlab, OneDollarRowsRebinExactlyToFiveAndTenDollars) {
    const auto source = bar(0, {{99, 2, 1}, {100, 3, 0}, {104, 5, 0}, {105, 0, 7}, {109, 11, 0}, {110, 13, 0}}, 17);
    auto input = minutes(0);
    input[0].bar = &source;
    const auto five = buildSlab({grid(500), 0}, input, 1).data();
    EXPECT_EQ(five.extent, (RowRange{19, 22}));
    EXPECT_EQ(five.buy, (std::vector<int64_t>{2, 8, 11, 13}));
    EXPECT_EQ(five.sell, (std::vector<int64_t>{1, 0, 7, 0}));
    const auto ten = buildSlab({grid(1000), 0}, input, 1).data();
    EXPECT_EQ(ten.extent, (RowRange{9, 11}));
    EXPECT_EQ(ten.buy, (std::vector<int64_t>{2, 19, 13}));
    EXPECT_EQ(ten.sell, (std::vector<int64_t>{1, 7, 0}));
    EXPECT_EQ(five.unlocatedVolume, 17);
    EXPECT_EQ(ten.unlocatedVolume, 17);
}

TEST(ProfileSlab, StraddlingBinIsRefusedWithSourceCoordinatesEvenForUnknownPrint) {
    auto source = bar(0, {{52, 0, 0}}, 7, 2); // [104,106) crosses the $105 boundary.
    auto input = minutes(0);
    input[0].bar = &source;
    try {
        (void)buildSlab({grid(500), 0}, input, 1);
        FAIL() << "a source bin must never be divided";
    } catch (const StraddlingBin& error) {
        EXPECT_EQ(error.minuteStart, 0);
        EXPECT_EQ(error.sourceRow, 52);
        EXPECT_EQ(error.sourceTick, 200);
        EXPECT_NE(std::string(error.what()).find("straddles"), std::string::npos);
    }
    source = bar(0, {{50, 3, 0}}, 0, 2); // [100,102) fits even though 2 does not divide 5.
    EXPECT_NO_THROW(buildSlab({grid(500), 0}, input, 1));
    EXPECT_THROW(buildSlab({grid(100), 0}, input, 1), StraddlingBin);
}

TEST(ProfileSlab, FractionalTicksUseIntegerPriceUnitsAtBoundaries) {
    auto source = bar(0, {{99, 1, 0}, {100, 2, 0}, {104, 4, 0}, {105, 8, 0}}, 0, 0.01);
    auto input = minutes(0);
    input[0].bar = &source;
    const auto built = buildSlab({grid(5), 0}, input, 1);
    EXPECT_EQ(built.data().extent, (RowRange{19, 21}));
    EXPECT_EQ(built.data().buy, (std::vector<int64_t>{1, 6, 8}));
}

TEST(ProfileSlab, CoverageDistinguishesEmptyRecordedHoleAndLiveMinutes) {
    auto input = minutes(-DefaultPeriodLen);
    input[1].state = MinuteState::Unrecorded;
    input[2].state = input[3].state = MinuteState::Live;
    const auto built = buildSlab({grid(), -DefaultPeriodLen}, input, 5);
    EXPECT_EQ(built.data().coverage, (Coverage{12, 1, 2}));
    EXPECT_FALSE(built.data().extent);
    EXPECT_TRUE(built.data().buy.empty());
    const auto p = foldValues(grid(), {-DefaultPeriodLen, 0}, std::span(&built, 1));
    const auto stats = statistics(p, Measure::Time);
    EXPECT_TRUE(stats.coverage.hasHoles());
    EXPECT_TRUE(stats.coverage.building());
    EXPECT_FALSE(stats.coverage.isComplete());
    EXPECT_FALSE(stats.valueArea);
    EXPECT_FALSE(stats.initialBalance);
}

TEST(ProfileSlab, RejectsMissingDuplicateSummaryAndIncompatibleMinutes) {
    auto input = minutes(0);
    input.pop_back();
    EXPECT_THROW(buildSlab({grid(), 0}, input, 0), std::invalid_argument);
    input = minutes(0);
    input[1].startMs = 0;
    EXPECT_THROW(buildSlab({grid(), 0}, input, 0), std::invalid_argument);
    input = minutes(0);
    auto source = bar(0, {{100, 1, 0}});
    input[0].bar = &source;
    source.rows.clear();
    EXPECT_THROW(buildSlab({grid(), 0}, input, 0), std::invalid_argument);
    source = bar(0, {{100, 1, 0}});
    source.baseScale = 10;
    EXPECT_THROW(buildSlab({grid(), 0}, input, 0), std::invalid_argument);
    source.baseScale = Base;
    source.priceScale = 10;
    EXPECT_THROW(buildSlab({grid(), 0}, input, 0), std::invalid_argument);
    source.priceScale = 100;
    source.timeframeMs = HourMs;
    EXPECT_THROW(buildSlab({grid(), 0}, input, 0), std::invalid_argument);
    source.timeframeMs = MinuteMs;
    input[0].state = MinuteState::Unrecorded;
    EXPECT_THROW(buildSlab({grid(), 0}, input, 0), std::invalid_argument);
}

TEST(ProfileSlab, RejectsBadTotalsAndIntegerOverflow) {
    auto source = bar(0, {{100, 1, 0}});
    auto input = minutes(0);
    input[0].bar = &source;
    source.buyVol = 2;
    EXPECT_THROW(buildSlab({grid(), 0}, input, 0), std::invalid_argument);
    source.buyVol = 0;
    EXPECT_THROW(buildSlab({grid(), 0}, input, 0), std::invalid_argument);
    source = bar(0, {{100, INT64_MAX, 0}});
    auto second = bar(MinuteMs, {{100, 1, 0}});
    input[1].bar = &second;
    EXPECT_THROW(buildSlab({grid(), 0}, input, 0), std::overflow_error);
    EXPECT_THROW(buildSlab({grid(), INT64_MAX - MinuteMs}, {}, 0), std::overflow_error);
    EXPECT_THROW(buildSlab({grid(0), 0}, input, 0), std::invalid_argument);
}

TEST(ProfileSlab, PartialSealedMinutesRetainVolumeAndMergeCoverage) {
    const auto a = slab(0, {{100, 3, 2}}, DefaultPeriodLen, 0, 1, MinuteState::Partial);
    const auto b = slab(DefaultPeriodLen, {{101, 4, 1}});
    const Slab* pointers[]{&a, &b};
    const auto whole = sentinel::profile::fold(grid(), {0, 2*DefaultPeriodLen}, pointers);
    EXPECT_EQ(whole.data().coverage, (Coverage{15, 0, 0, 15}));
    EXPECT_EQ(statistics(whole, Measure::Volume).total, 10);
    EXPECT_TRUE(whole.data().coverage.hasHoles());
    EXPECT_FALSE(whole.data().coverage.building());
    EXPECT_EQ(whole, merge(sentinel::profile::fold(grid(), {0, DefaultPeriodLen}, pointers),
                           sentinel::profile::fold(grid(), {DefaultPeriodLen, 2*DefaultPeriodLen}, pointers)));
}
