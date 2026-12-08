#include <gtest/gtest.h>

#include "render/TpoProfileModel.hpp"

using namespace tpo;

namespace {
constexpr int64_t kMin = 60'000;
} // namespace

TEST(TpoProfileModel, LettersRunUpperThenLowerThenRepeat) {
    EXPECT_EQ(letterForPeriod(0), 'A');
    EXPECT_EQ(letterForPeriod(25), 'Z');
    EXPECT_EQ(letterForPeriod(26), 'a');
    EXPECT_EQ(letterForPeriod(51), 'z');
    EXPECT_EQ(letterForPeriod(52), 'A');
}

TEST(TpoProfileModel, RowGroupIsSmallestOneTwoFiveStepThatReachesTarget) {
    std::vector<int> seq{1};
    while (seq.size() < 10) seq.push_back(nextRowGroup(seq.back()));
    EXPECT_EQ(seq, (std::vector<int>{1, 2, 5, 10, 20, 25, 50, 100, 200, 250}));
    EXPECT_EQ(rowGroupFor(20.0, 14.0), 1);
    EXPECT_EQ(rowGroupFor(8.0, 14.0), 2);
    EXPECT_EQ(rowGroupFor(3.0, 14.0), 5);
    EXPECT_EQ(rowGroupFor(1.0, 14.0), 20);
    EXPECT_EQ(rowGroupFor(0.1, 14.0), 200);
    EXPECT_EQ(rowGroupFor(0.6, 14.0), 25);
    EXPECT_EQ(rowGroupFor(0.0, 14.0), 1);
}

TEST(TpoProfileModel, ValueAreaStartsAtPocAndAddsLargerPairs) {
    // Rows ascending in price. POC = row 3 (count 6). Total 20, 70% = 14.
    const std::vector<int> counts{1, 2, 3, 6, 4, 2, 1, 1};
    const auto va = computeValueArea(counts);
    ASSERT_TRUE(va.valid());
    EXPECT_EQ(va.poc, 3);
    // Up pair (4+2=6) beats down pair (3+2=5): add rows 4,5 -> 12. Then down pair
    // (3+2=5) beats up (1+1=2): add rows 2,1 -> 17 >= 14.
    EXPECT_EQ(va.high, 5);
    EXPECT_EQ(va.low, 1);
    EXPECT_FALSE(va.contains(0));
    EXPECT_FALSE(va.contains(6));
}

TEST(TpoProfileModel, PocTieResolvesToProfileCentre) {
    const std::vector<int> counts{5, 1, 5, 1, 5};
    EXPECT_EQ(computeValueArea(counts).poc, 2);
    EXPECT_FALSE(computeValueArea(std::vector<int>{0, 0}).valid());
}

TEST(TpoProfileModel, ProfileRowsGroupBaseRowsOnAbsolutePriceAndCountPeriodsOnce) {
    // topAbs = 100: base row i covers absolute low index 99 - i.
    std::vector<std::vector<int>> rowsByPeriod(3);
    rowsByPeriod[0] = {0, 1, 2};   // L = 99, 98, 97
    rowsByPeriod[1] = {1, 2, 3};   // L = 98, 97, 96
    rowsByPeriod[2] = {3};         // L = 96
    ProfileRows profile;
    profile.build(rowsByPeriod, 100, 1);
    ASSERT_EQ(profile.rows(), 4);
    EXPECT_EQ(profile.minGroup(), 96);
    EXPECT_EQ(profile.count(0), 2);  // L=96: periods 1, 2
    EXPECT_EQ(profile.count(3), 1);  // L=99: period 0
    EXPECT_EQ(profile.totalTpos(), 7);
    EXPECT_TRUE(profile.has(0, 2));
    EXPECT_FALSE(profile.has(3, 1));

    // Group of 2: G = floor(L/2) -> 48 {96,97}, 49 {98,99}. Each period counts once per row.
    profile.build(rowsByPeriod, 100, 2);
    ASSERT_EQ(profile.rows(), 2);
    EXPECT_EQ(profile.minGroup(), 48);
    EXPECT_EQ(profile.count(0), 3);  // periods 0 (97), 1 (96,97), 2 (96)
    EXPECT_EQ(profile.count(1), 2);  // periods 0, 1
    std::vector<int> order;
    profile.forEachPeriod(0, [&](int p) { order.push_back(p); });
    EXPECT_EQ(order, (std::vector<int>{0, 1, 2}));
    EXPECT_EQ(profile.valueArea().poc, 0);
}

TEST(TpoProfileModel, ProfileRowsHandleMoreThanSixtyFourPeriods) {
    std::vector<std::vector<int>> rowsByPeriod(200);
    rowsByPeriod[0] = {5};
    rowsByPeriod[130] = {5};
    rowsByPeriod[199] = {5, 6};
    ProfileRows profile;
    profile.build(rowsByPeriod, 50, 1);
    ASSERT_EQ(profile.rows(), 2);
    std::vector<int> order;
    profile.forEachPeriod(1, [&](int p) { order.push_back(p); });  // L = 44
    EXPECT_EQ(order, (std::vector<int>{0, 130, 199}));
    EXPECT_EQ(profile.maxCount(), 3);
}

TEST(TpoProfileModel, InitialBalanceIsTheFirstHourOrNothing) {
    EXPECT_EQ(initialBalancePeriods(30 * kMin), 2);
    EXPECT_EQ(initialBalancePeriods(15 * kMin), 4);
    EXPECT_EQ(initialBalancePeriods(60 * kMin), 1);
    EXPECT_EQ(initialBalancePeriods(4 * 60 * kMin), 0);  // a bracket longer than the first hour: no IB
    EXPECT_EQ(initialBalancePeriods(24 * 60 * kMin), 0);
    EXPECT_EQ(initialBalancePeriods(45 * kMin), 0);      // does not split the hour
    EXPECT_EQ(initialBalancePeriods(0), 0);
    std::vector<std::vector<int>> rowsByPeriod{{4, 5}, {3}, {0, 9}};
    ProfileRows profile;
    profile.build(rowsByPeriod, 100, 1, initialBalancePeriods(4 * 60 * kMin));
    EXPECT_FALSE(profile.initialBalance().valid());
    EXPECT_EQ(levelLines(profile, presetStyle(Preset::Letters)).count, 3) << "POC, VAH and VAL only";
}

TEST(TpoProfileModel, InitialBalanceUsesPriceLevelsNotDisplayRows) {
    // topAbs = 100: base row i is L = 99 - i. Periods 0-1 form the IB: L 94..96.
    std::vector<std::vector<int>> rowsByPeriod{{4, 5}, {3}, {0, 9}, {6}};
    const StyleModel style = presetStyle(Preset::Letters);
    std::vector<double> ibh, ibl;
    for (const int group : {1, 2, 5}) {
        ProfileRows profile;
        profile.build(rowsByPeriod, 100, group, 2);
        ASSERT_TRUE(profile.initialBalance().valid()) << group;
        EXPECT_EQ(profile.initialBalance().lowAbs, 94) << group;
        EXPECT_EQ(profile.initialBalance().highAbs, 96) << group;
        const auto lines = levelLines(profile, style);
        ASSERT_EQ(lines.count, 5);
        ASSERT_EQ(lines.lines[3].level, Level::Ibh);
        ibh.push_back(lines.lines[3].ticks);
        ibl.push_back(lines.lines[4].ticks);
    }
    // Zoom (row grouping) never moves IBH/IBL: the top of L=96 and the bottom of L=94.
    EXPECT_EQ(ibh, (std::vector<double>{97.0, 97.0, 97.0}));
    EXPECT_EQ(ibl, (std::vector<double>{94.0, 94.0, 94.0}));
}

TEST(TpoProfileModel, FixedLevelsOverrideOwnValueAreaAndNeverMoveWithGrouping) {
    // topAbs = 100: base row i is L = 99 - i. Counts make the model's own POC L=90,
    // while the fixed levels (another measure on the fixed tick) put it at L=95.
    std::vector<std::vector<int>> rowsByPeriod{{9}, {9}, {9}, {4, 5, 6, 7, 8, 9}, {3, 4}};
    FixedLevels fixed;
    fixed.pocAbs = 95; fixed.vaLowAbs = 93; fixed.vaHighAbs = 96;
    fixed.ib.present = true; fixed.ib.lowAbs = 92; fixed.ib.highAbs = 95;
    const StyleModel style = presetStyle(Preset::Letters);
    std::vector<LevelLines> seen;
    for (const int group : {1, 2, 5}) {
        ProfileRows profile;
        profile.build(rowsByPeriod, 100, group, 2);
        ASSERT_EQ(profile.minGroup() + profile.valueArea().poc, floorDiv(90, group)) << group;
        profile.fixLevels(fixed);
        ASSERT_NE(profile.fixedLevels(), nullptr);
        const auto& va = profile.valueArea();
        EXPECT_EQ(profile.minGroup() + va.poc, floorDiv(95, group)) << group;
        EXPECT_EQ(profile.minGroup() + va.low, floorDiv(93, group)) << group;
        EXPECT_EQ(profile.minGroup() + va.high, floorDiv(96, group)) << group;
        EXPECT_EQ(profile.initialBalance().lowAbs, 92);
        EXPECT_EQ(profile.initialBalance().highAbs, 95);
        seen.push_back(levelLines(profile, style));
        profile.build(rowsByPeriod, 100, group, 2);
        EXPECT_EQ(profile.fixedLevels(), nullptr) << "a rebuild forgets the previous levels";
    }
    for (const auto& lines : seen) {
        ASSERT_EQ(lines.count, 5);
        EXPECT_DOUBLE_EQ(lines.lines[0].ticks, 95.5); // centre of the fixed POC row
        EXPECT_DOUBLE_EQ(lines.lines[1].ticks, 97.0); // top of L=96
        EXPECT_DOUBLE_EQ(lines.lines[2].ticks, 93.0); // bottom of L=93
        EXPECT_DOUBLE_EQ(lines.lines[3].ticks, 96.0);
        EXPECT_DOUBLE_EQ(lines.lines[4].ticks, 92.0);
    }
}

TEST(TpoProfileModel, LevelLinesSitOnTheirRowsInPriorityOrder) {
    // L=96..99 with counts 1, 3, 2, 1.
    std::vector<std::vector<int>> rowsByPeriod(3);
    rowsByPeriod[0] = {1, 2};      // L = 98, 97 (the IB with 1 period)
    rowsByPeriod[1] = {0, 1, 2, 3};
    rowsByPeriod[2] = {2};
    ProfileRows profile;
    profile.build(rowsByPeriod, 100, 1, 1);
    const auto& va = profile.valueArea();
    ASSERT_EQ(va.poc, 97 - 96);
    StyleModel style = presetStyle(Preset::Letters);
    auto lines = levelLines(profile, style);
    ASSERT_EQ(lines.count, 5);
    EXPECT_EQ(lines.lines[0].level, Level::Poc);
    EXPECT_DOUBLE_EQ(lines.lines[0].ticks, 97.5);              // centre of L=97
    EXPECT_EQ(lines.lines[1].level, Level::Vah);
    EXPECT_DOUBLE_EQ(lines.lines[1].ticks, 96.0 + va.high + 1);  // top edge
    EXPECT_EQ(lines.lines[2].level, Level::Val);
    EXPECT_DOUBLE_EQ(lines.lines[2].ticks, 96.0 + va.low);       // bottom edge
    EXPECT_EQ(lines.lines[3].level, Level::Ibh);
    EXPECT_DOUBLE_EQ(lines.lines[3].ticks, 99.0);
    EXPECT_EQ(lines.lines[4].level, Level::Ibl);
    EXPECT_DOUBLE_EQ(lines.lines[4].ticks, 97.0);
    style.vah.visible = false;
    style.ibl.visible = false;
    lines = levelLines(profile, style);
    ASSERT_EQ(lines.count, 3);
    EXPECT_EQ(lines.lines[1].level, Level::Val);
    EXPECT_EQ(lines.lines[2].level, Level::Ibh);
}

TEST(TpoProfileModel, TagsDropOverlapsAndLeaveThePlot) {
    const std::array<double, 5> ys{100.0, 110.0, 130.0, 5.0, 0.0};  // VAH overlaps the POC chip (18)
    EXPECT_EQ(placeTags(ys, 4, 18.0, 0.0, 500.0), 0b0101u);  // IBH chip leaves the top
    const std::array<double, 5> shifted{120.0, 130.0, 150.0, 25.0, 0.0};
    EXPECT_EQ(placeTags(shifted, 4, 18.0, 0.0, 500.0), 0b1101u);
    EXPECT_EQ(placeTags(ys, 4, 18.0, 0.0, 120.0), 0b0001u);
}
