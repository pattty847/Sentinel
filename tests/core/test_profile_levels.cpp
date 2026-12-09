#include "ProfileTestHelpers.hpp"
#include "profile/ProfileLevels.hpp"
#include <gtest/gtest.h>
#include <limits>
#include <map>

using namespace profile_test;

namespace {
constexpr int64_t P = DefaultPeriodLen;
// One 15-minute slab: `trades` maps a minute index to the rows it traded (low to high);
// every minute has state `state` unless `states` overrides it by index.
// Source rows are prices in `tick` dollars (the profile grid's rows are $1).
Slab periodSlab(int64_t start, const std::map<int, std::vector<PrintRow>>& trades,
                MinuteState state = MinuteState::Complete, const std::map<int, MinuteState>& states = {},
                double tick = 1) {
    std::vector<sentinel::flow::FlowBar> bars;
    bars.reserve(trades.size());
    auto input = minutes(start, P, state);
    for (const auto& [index, s] : states) input[size_t(index)].state = s;
    for (const auto& [index, rows] : trades) {
        bars.push_back(bar(start + index * MinuteMs, rows, 0, tick));
        input[size_t(index)].bar = &bars.back();
    }
    return buildSlab({grid(), start, P}, input, 0);
}
// Row 100's POC is $100.5 (its centre): twice that in price units ($1 = 100 units).
constexpr int64_t Poc100 = 20100;
std::vector<TimelinePeriod> timeline(const std::vector<Slab>& slabs) {
    std::vector<TimelinePeriod> out;
    for (const auto& s : slabs) out.push_back({s.data().key.periodStart, s.data().key.periodLen, &s});
    return out;
}
} // namespace

TEST(ProfileLevels, LineEndsAtTheFirstMinuteWhoseRangeTouchesTheRow) {
    // Later periods trade above row 100 until minute 7 of the third, whose range [95, 101]
    // covers it; a later touch must not move the end.
    const std::vector<Slab> later{periodSlab(P, {{0, {{110, 1}}}, {9, {{120, 1}}}}),
                                  periodSlab(2 * P, {{3, {{105, 1}}}, {7, {{95, 1}, {101, 1}}}, {8, {{100, 1}}}})};
    const auto run = revisit(100, Poc100, P, timeline(later));
    EXPECT_EQ(run, (LevelRun{100, Poc100, P, 2 * P + 7 * MinuteMs, LevelEnd::Touched}));
    // A minute's range is its low-to-high span: a print below and above with nothing at the
    // row still touches it.
    const std::vector<Slab> straddle{periodSlab(P, {{4, {{98, 1}, {103, 1}}}})};
    EXPECT_EQ(revisit(100, Poc100, P, timeline(straddle)).toMs, P + 4 * MinuteMs);
}

TEST(ProfileLevels, NeverRevisitedRunsOpenToTheEndOfKnownData) {
    const std::vector<Slab> later{periodSlab(P, {{0, {{110, 1}}}}), periodSlab(2 * P, {{14, {{111, 1}}}})};
    EXPECT_EQ(revisit(100, Poc100, P, timeline(later)), (LevelRun{100, Poc100, P, 3 * P, LevelEnd::Open}));
    // The live edge: trailing live minutes without data yet end the known stretch.
    const std::vector<Slab> live{periodSlab(P, {{0, {{110, 1}}}, {1, {{111, 1}}}}, MinuteState::Live)};
    EXPECT_EQ(revisit(100, Poc100, P, timeline(live)), (LevelRun{100, Poc100, P, P + 2 * MinuteMs, LevelEnd::Open}));
    EXPECT_EQ(revisit(100, Poc100, P, {}), (LevelRun{100, Poc100, P, P, LevelEnd::Open}));
}

TEST(ProfileLevels, DataGapsAreUnresolvedNeverNaked) {
    // Unrecorded minutes before any touch: the line stops at the first of them, even though a
    // later minute touches the row (the gap may have touched it first).
    const std::vector<Slab> hole{periodSlab(P, {{0, {{110, 1}}}, {9, {{100, 1}, {101, 1}}}}, MinuteState::Complete,
                                            {{4, MinuteState::Unrecorded}})};
    EXPECT_EQ(revisit(100, Poc100, P, timeline(hole)), (LevelRun{100, Poc100, P, P + 4 * MinuteMs, LevelEnd::Unresolved}));
    // A partially recorded minute with no recorded trade is unknown; one with trades counts by
    // its recorded range (a miss passes, a hit is a touch).
    const std::vector<Slab> partial{periodSlab(P, {{2, {{110, 1}}}}, MinuteState::Complete,
                                               {{2, MinuteState::Partial}, {6, MinuteState::Partial}})};
    EXPECT_EQ(revisit(100, Poc100, P, timeline(partial)), (LevelRun{100, Poc100, P, P + 6 * MinuteMs, LevelEnd::Unresolved}));
    const std::vector<Slab> partialHit{periodSlab(P, {{2, {{100, 1}, {101, 1}}}}, MinuteState::Complete, {{2, MinuteState::Partial}})};
    EXPECT_EQ(revisit(100, Poc100, P, timeline(partialHit)).end, LevelEnd::Touched);
    // An unloaded stretch (live minutes without data) followed by data is a gap, not quiet.
    const std::vector<Slab> unloaded{periodSlab(P, {}, MinuteState::Live), periodSlab(2 * P, {{0, {{110, 1}}}})};
    EXPECT_EQ(revisit(100, Poc100, P, timeline(unloaded)), (LevelRun{100, Poc100, P, P, LevelEnd::Unresolved}));
    // A period nothing is held for, or a hole between periods, is unknown at its start.
    const std::vector<Slab> first{periodSlab(P, {{0, {{110, 1}}}})}, third{periodSlab(3 * P, {{0, {{100, 1}}}})};
    std::vector<TimelinePeriod> missing{{P, P, &first[0]}, {2 * P, P, nullptr}, {3 * P, P, &third[0]}};
    EXPECT_EQ(revisit(100, Poc100, P, missing), (LevelRun{100, Poc100, P, 2 * P, LevelEnd::Unresolved}));
    missing.erase(missing.begin() + 1);
    EXPECT_EQ(revisit(100, Poc100, P, missing), (LevelRun{100, Poc100, P, 2 * P, LevelEnd::Unresolved}));
}

TEST(ProfileLevels, ScanStartsAtTheProfileEndAndSkipsEarlierPeriods) {
    // The timeline may include the profile's own periods; only minutes from fromMs on count.
    const std::vector<Slab> slabs{periodSlab(0, {{0, {{100, 1}}}}), periodSlab(P, {{0, {{100, 1}}}}),
                                  periodSlab(2 * P, {{5, {{100, 1}, {101, 1}}}})};
    EXPECT_EQ(revisit(100, Poc100, 2 * P, timeline(slabs)).toMs, 2 * P + 5 * MinuteMs);
}

TEST(ProfileLevels, TimeAndVolumeLevelsAreScannedSeparately) {
    // Time POC 100 (three periods), Volume POC 104 (one heavy print); later trading reaches
    // 104 first and 100 only later, so each measure's line ends at its own minute.
    std::vector<Slab> slabs{slab(0, {{100, 1, 0}}), slab(P, {{100, 0, 1}}), slab(2 * P, {{100, 1, 0}, {104, 100, 0}})};
    const auto profile = foldValues(grid(), {0, 3 * P}, slabs);
    const auto time = statistics(profile, Measure::Time), volume = statistics(profile, Measure::Volume);
    ASSERT_EQ(time.valueArea->poc, 100);
    ASSERT_EQ(volume.valueArea->poc, 104);
    const std::vector<Slab> later{periodSlab(3 * P, {{2, {{104, 1}, {105, 1}}}, {11, {{99, 1}, {101, 1}}}})};
    const auto t = nakedLevels(time, 100, 3 * P, timeline(later)), v = nakedLevels(volume, 100, 3 * P, timeline(later));
    EXPECT_EQ(t.poc, (LevelRun{100, Poc100, 3 * P, 3 * P + 11 * MinuteMs, LevelEnd::Touched}));
    EXPECT_EQ(v.poc, (LevelRun{104, 20900, 3 * P, 3 * P + 2 * MinuteMs, LevelEnd::Touched}));
    ASSERT_TRUE(t.vah && t.val);
    EXPECT_EQ(t.vah->row, time.valueArea->highRow);
    EXPECT_EQ(t.val->row, time.valueArea->lowRow);
    EXPECT_EQ(nakedLevels(Statistics{}, 100, 0, timeline(later)), NakedLevels{}) << "no value area, no levels";
}

TEST(ProfileLevels, TouchIsTheDrawnPriceInsideTheMinutesExactRangeNotTheRow) {
    // Source prices in 50-cent steps inside $1 profile rows. Row 100: POC $100.50, VAH (top
    // edge) $101.00, VAL (bottom edge) $100.00.
    EXPECT_EQ(levelPrice2(Level::Poc, 100, 100), 20100);
    EXPECT_EQ(levelPrice2(Level::Vah, 100, 100), 20200);
    EXPECT_EQ(levelPrice2(Level::Val, 100, 100), 20000);
    const auto scan = [](Level level, const std::vector<Slab>& slabs) {
        return revisit(100, levelPrice2(level, 100, 100), P, timeline(slabs));
    };
    // $100.00 is in row 100 but below its centre: no POC touch; $100.50 exactly is one.
    const std::vector<Slab> inRow{periodSlab(P, {{1, {{200, 1}}}, {6, {{201, 1}}}}, MinuteState::Complete, {}, 0.5)};
    EXPECT_EQ(scan(Level::Poc, inRow).toMs, P + 6 * MinuteMs) << "inside the row but off the price is no touch";
    // VAH $101.00 traded exactly, alone in a complete slab whose rows are all row 101: the
    // whole-slab skip uses the same price test, so the edge touch is found.
    const std::vector<Slab> vahEdge{periodSlab(P, {{3, {{202, 1}}}}, MinuteState::Complete, {}, 0.5)};
    EXPECT_EQ(scan(Level::Vah, vahEdge), (LevelRun{100, 20200, P, P + 3 * MinuteMs, LevelEnd::Touched}));
    // VAL $100.00 is touched by a minute whose high is exactly $100.00 (row 100's low edge),
    // and not by one wholly above it inside the row.
    const std::vector<Slab> valEdge{periodSlab(P, {{2, {{201, 1}}}, {4, {{198, 1}, {200, 1}}}}, MinuteState::Complete, {}, 0.5)};
    EXPECT_EQ(scan(Level::Val, valEdge).toMs, P + 4 * MinuteMs);
    // POC low edge: a minute whose low is exactly $100.50 touches.
    const std::vector<Slab> pocLow{periodSlab(P, {{5, {{201, 1}, {210, 1}}}}, MinuteState::Complete, {}, 0.5)};
    EXPECT_EQ(scan(Level::Poc, pocLow).toMs, P + 5 * MinuteMs);
    // A complete slab trading only $100.00-$100.49 (all row 100) is skipped whole for the POC.
    const std::vector<Slab> below{periodSlab(P, {{0, {{200, 1}}}}, MinuteState::Complete, {}, 0.5)};
    EXPECT_EQ(scan(Level::Poc, below), (LevelRun{100, 20100, P, 2 * P, LevelEnd::Open}));
}

TEST(ProfileLevels, PriceContainmentIsExactAtTheInt64Limits) {
    constexpr auto Max = std::numeric_limits<int64_t>::max();
    // Doubling the high passes INT64_MAX; the price is still inside the range.
    EXPECT_TRUE(containsPrice(PriceRange{1, Max / 2 + 10}, 100));
    EXPECT_TRUE(containsPrice(PriceRange{Max / 2, Max}, Max - 1));
    EXPECT_FALSE(containsPrice(PriceRange{Max / 2 + 10, Max}, Max)) << "twice the low is above every int64";
    EXPECT_TRUE(containsPrice(PriceRange{-5, -5}, -10)) << "negative prices: the same halving";
    EXPECT_FALSE(containsPrice(PriceRange{-5, -5}, -9));
    EXPECT_TRUE(containsPrice(PriceRange{-5, -4}, -9)) << "a centre between two units";
    EXPECT_FALSE(containsPrice(std::nullopt, 0));
}
