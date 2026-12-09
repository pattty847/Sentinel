#include "ProfileTestHelpers.hpp"
#include "profile/ProfileLevels.hpp"
#include <gtest/gtest.h>
#include <map>

using namespace profile_test;

namespace {
constexpr int64_t P = DefaultPeriodLen;
// One 15-minute slab: `trades` maps a minute index to the rows it traded (low to high);
// every minute has state `state` unless `states` overrides it by index.
Slab periodSlab(int64_t start, const std::map<int, std::vector<PrintRow>>& trades,
                MinuteState state = MinuteState::Complete, const std::map<int, MinuteState>& states = {}) {
    std::vector<sentinel::flow::FlowBar> bars;
    bars.reserve(trades.size());
    auto input = minutes(start, P, state);
    for (const auto& [index, s] : states) input[size_t(index)].state = s;
    for (const auto& [index, rows] : trades) {
        bars.push_back(bar(start + index * MinuteMs, rows));
        input[size_t(index)].bar = &bars.back();
    }
    return buildSlab({grid(), start, P}, input, 0);
}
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
    const auto run = revisit(100, P, timeline(later));
    EXPECT_EQ(run, (LevelRun{100, P, 2 * P + 7 * MinuteMs, LevelEnd::Touched}));
    // A minute's range is its low-to-high span: a print below and above with nothing at the
    // row still touches it.
    const std::vector<Slab> straddle{periodSlab(P, {{4, {{98, 1}, {103, 1}}}})};
    EXPECT_EQ(revisit(100, P, timeline(straddle)).toMs, P + 4 * MinuteMs);
}

TEST(ProfileLevels, NeverRevisitedRunsOpenToTheEndOfKnownData) {
    const std::vector<Slab> later{periodSlab(P, {{0, {{110, 1}}}}), periodSlab(2 * P, {{14, {{111, 1}}}})};
    EXPECT_EQ(revisit(100, P, timeline(later)), (LevelRun{100, P, 3 * P, LevelEnd::Open}));
    // The live edge: trailing live minutes without data yet end the known stretch.
    const std::vector<Slab> live{periodSlab(P, {{0, {{110, 1}}}, {1, {{111, 1}}}}, MinuteState::Live)};
    EXPECT_EQ(revisit(100, P, timeline(live)), (LevelRun{100, P, P + 2 * MinuteMs, LevelEnd::Open}));
    EXPECT_EQ(revisit(100, P, {}), (LevelRun{100, P, P, LevelEnd::Open}));
}

TEST(ProfileLevels, DataGapsAreUnresolvedNeverNaked) {
    // Unrecorded minutes before any touch: the line stops at the first of them, even though a
    // later minute touches the row (the gap may have touched it first).
    const std::vector<Slab> hole{periodSlab(P, {{0, {{110, 1}}}, {9, {{100, 1}}}}, MinuteState::Complete,
                                            {{4, MinuteState::Unrecorded}})};
    EXPECT_EQ(revisit(100, P, timeline(hole)), (LevelRun{100, P, P + 4 * MinuteMs, LevelEnd::Unresolved}));
    // A partially recorded minute with no recorded trade is unknown; one with trades counts by
    // its recorded range (a miss passes, a hit is a touch).
    const std::vector<Slab> partial{periodSlab(P, {{2, {{110, 1}}}}, MinuteState::Complete,
                                               {{2, MinuteState::Partial}, {6, MinuteState::Partial}})};
    EXPECT_EQ(revisit(100, P, timeline(partial)), (LevelRun{100, P, P + 6 * MinuteMs, LevelEnd::Unresolved}));
    const std::vector<Slab> partialHit{periodSlab(P, {{2, {{100, 1}}}}, MinuteState::Complete, {{2, MinuteState::Partial}})};
    EXPECT_EQ(revisit(100, P, timeline(partialHit)).end, LevelEnd::Touched);
    // An unloaded stretch (live minutes without data) followed by data is a gap, not quiet.
    const std::vector<Slab> unloaded{periodSlab(P, {}, MinuteState::Live), periodSlab(2 * P, {{0, {{110, 1}}}})};
    EXPECT_EQ(revisit(100, P, timeline(unloaded)), (LevelRun{100, P, P, LevelEnd::Unresolved}));
    // A period nothing is held for, or a hole between periods, is unknown at its start.
    const std::vector<Slab> first{periodSlab(P, {{0, {{110, 1}}}})}, third{periodSlab(3 * P, {{0, {{100, 1}}}})};
    std::vector<TimelinePeriod> missing{{P, P, &first[0]}, {2 * P, P, nullptr}, {3 * P, P, &third[0]}};
    EXPECT_EQ(revisit(100, P, missing), (LevelRun{100, P, 2 * P, LevelEnd::Unresolved}));
    missing.erase(missing.begin() + 1);
    EXPECT_EQ(revisit(100, P, missing), (LevelRun{100, P, 2 * P, LevelEnd::Unresolved}));
}

TEST(ProfileLevels, ScanStartsAtTheProfileEndAndSkipsEarlierPeriods) {
    // The timeline may include the profile's own periods; only minutes from fromMs on count.
    const std::vector<Slab> slabs{periodSlab(0, {{0, {{100, 1}}}}), periodSlab(P, {{0, {{100, 1}}}}),
                                  periodSlab(2 * P, {{5, {{100, 1}}}})};
    EXPECT_EQ(revisit(100, 2 * P, timeline(slabs)).toMs, 2 * P + 5 * MinuteMs);
}

TEST(ProfileLevels, TimeAndVolumeLevelsAreScannedSeparately) {
    // Time POC 100 (three periods), Volume POC 104 (one heavy print); later trading reaches
    // 104 first and 100 only later, so each measure's line ends at its own minute.
    std::vector<Slab> slabs{slab(0, {{100, 1, 0}}), slab(P, {{100, 0, 1}}), slab(2 * P, {{100, 1, 0}, {104, 100, 0}})};
    const auto profile = foldValues(grid(), {0, 3 * P}, slabs);
    const auto time = statistics(profile, Measure::Time), volume = statistics(profile, Measure::Volume);
    ASSERT_EQ(time.valueArea->poc, 100);
    ASSERT_EQ(volume.valueArea->poc, 104);
    const std::vector<Slab> later{periodSlab(3 * P, {{2, {{104, 1}}}, {11, {{99, 1}, {101, 1}}}})};
    const auto t = nakedLevels(time, 3 * P, timeline(later)), v = nakedLevels(volume, 3 * P, timeline(later));
    EXPECT_EQ(t.poc, (LevelRun{100, 3 * P, 3 * P + 11 * MinuteMs, LevelEnd::Touched}));
    EXPECT_EQ(v.poc, (LevelRun{104, 3 * P, 3 * P + 2 * MinuteMs, LevelEnd::Touched}));
    ASSERT_TRUE(t.vah && t.val);
    EXPECT_EQ(t.vah->row, time.valueArea->highRow);
    EXPECT_EQ(t.val->row, time.valueArea->lowRow);
    EXPECT_EQ(nakedLevels(Statistics{}, 0, timeline(later)), NakedLevels{}) << "no value area, no levels";
}
