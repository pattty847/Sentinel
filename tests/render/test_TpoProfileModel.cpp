#include <gtest/gtest.h>

#include "render/TpoProfileModel.hpp"
#include "render/TpoHistoryPager.hpp"
#include "render/TpoStreamState.hpp"
#include "servermodel/SessionManager.hpp"

#include <QByteArray>

using namespace tpo;

namespace {
constexpr int64_t kMin = 60'000;
constexpr int64_t kDay = 86'400'000;
// 2026-09-29 00:00 UTC (a Tuesday).
constexpr int64_t kDayStart = 20'725LL * kDay;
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

TEST(TpoProfileModel, LayoutNamesRoundTrip) {
    EXPECT_EQ(parseLayout("split", Layout::Collapsed), Layout::Split);
    EXPECT_EQ(parseLayout("bogus", Layout::Collapsed), Layout::Collapsed);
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

TEST(TpoProfileModel, PeriodResolutionKeepsServerBudgets) {
    const int h24 = parseSessionType("h24", -1);
    const int ny = parseSessionType("ny", -1);
    const int m1 = parseSessionType("m1", -1);
    EXPECT_EQ(h24, 4);
    EXPECT_EQ(m1, static_cast<int>(SessionManager::SessionType::M1));
    EXPECT_EQ(resolvePeriodMs(h24, 30 * kMin), 30 * kMin);
    EXPECT_EQ(resolvePeriodMs(h24, 1440 * kMin), 1440 * kMin);
    // NY is 9 hours: 2h does not divide it, fall back to 1h.
    EXPECT_EQ(resolvePeriodMs(ny, 120 * kMin), 60 * kMin);
    // A month of 15m periods exceeds 2048 columns: fall back to the smallest valid bracket.
    EXPECT_EQ(resolvePeriodMs(m1, 15 * kMin), 30 * kMin);
    EXPECT_EQ(resolvePeriodMs(m1, 7 * kMin), 30 * kMin);
    EXPECT_EQ(resolvePeriodMs(m1, 1440 * kMin), 1440 * kMin);
}

TEST(TpoProfileModel, HistoryPagesCoverCurrentAndWholePreviousSessionsNewestFirst) {
    const int h24 = 4;
    const int64_t now = kDayStart + 5 * 3600'000 + 12 * kMin;  // 05:12 UTC
    auto pages = historyPages(h24, 30 * kMin, now, 3, 6);
    ASSERT_EQ(pages.size(), 3u);
    EXPECT_EQ(pages[0].endMs, kDayStart + 5 * 3600'000);  // completed periods only
    EXPECT_EQ(pages[0].count, 10);
    EXPECT_EQ(pages[1].endMs, kDayStart);
    EXPECT_EQ(pages[1].count, 48);
    EXPECT_EQ(pages[2].endMs, kDayStart - kDay);

    // A month at 30m is paged in <= 7-day windows (336 periods each).
    const int m1 = static_cast<int>(SessionManager::SessionType::M1);
    const auto month = SessionManager::sessionContaining(now, SessionManager::SessionType::M1);
    EXPECT_EQ(historyPageBudget(m1, 30 * kMin, 1), 5);  // 31 days / 7 days
    EXPECT_EQ(historyPageBudget(m1, 30 * kMin, 3), 15);
    EXPECT_EQ(historyPageBudget(m1, 15 * kMin, 8), 48);
    EXPECT_EQ(historyPageBudget(m1, kMin, 2), kMaxHistoryPages);
    EXPECT_EQ(historyPageBudget(h24, 30 * kMin, 5), 5);
    pages = historyPages(m1, 30 * kMin, now, 3, historyPageBudget(m1, 30 * kMin, 3));
    ASSERT_FALSE(pages.empty());
    int64_t covered = 0;
    int64_t oldestStart = pages.front().endMs;
    for (const auto& page : pages) {
        EXPECT_LE(page.count * 30 * kMin, 7 * kDay);
        EXPECT_LE(page.count, 512);
        covered += page.count * 30 * kMin;
        oldestStart = std::min(oldestStart, page.endMs - page.count * 30 * kMin);
    }
    // All three months are covered end to end: the current one up to now, then two whole months.
    const auto previous = SessionManager::sessionContaining(month.startMs - 1, SessionManager::SessionType::M1);
    const auto third = SessionManager::sessionContaining(previous.startMs - 1, SessionManager::SessionType::M1);
    EXPECT_EQ(oldestStart, third.startMs);
    EXPECT_EQ(covered, pages.front().endMs - third.startMs);
}

TEST(TpoHistoryPager, PacesOnePageAtATimeAndDedupesTheSameSelection) {
    HistoryPager pager;
    const HistoryPager::Selection sel{"BTC-USD", 30 * kMin, 4, 3};
    const std::vector<HistoryPage> pages{{3000, 10}, {2000, 48}, {1000, 48}};
    auto first = pager.start(sel, pages, 0);
    ASSERT_TRUE(first);
    EXPECT_EQ(first->endMs, 3000);
    EXPECT_EQ(first->requestId, "tpo-1-0");
    EXPECT_EQ(pager.pending(), 2);
    // Re-enabling the layer with the same selection does not restart or add requests.
    EXPECT_FALSE(pager.start(sel, pages, 10));
    EXPECT_EQ(pager.generation(), 1u);
    // A reply for another id (stale) does not advance; the matching one does.
    EXPECT_FALSE(pager.onChunk("BTC-USD", "tpo-0-3", 30 * kMin, 4, 20));
    auto second = pager.onChunk("BTC-USD", "tpo-1-0", 30 * kMin, 4, 20);
    ASSERT_TRUE(second);
    EXPECT_EQ(second->endMs, 2000);
    // An error skips the page; a timeout abandons a silent one.
    auto third = pager.onError(second->requestId, 30);
    ASSERT_TRUE(third);
    EXPECT_EQ(third->endMs, 1000);
    EXPECT_FALSE(pager.onTick(30 + HistoryPager::kTimeoutMs - 1));
    EXPECT_FALSE(pager.onTick(30 + HistoryPager::kTimeoutMs));  // queue empty: nothing next
    EXPECT_FALSE(pager.busy());
    EXPECT_EQ(pager.failures(), 2);
}

TEST(TpoHistoryPager, NewSelectionStartsNewGenerationCancelsTheOldPageAndRequiresIds) {
    HistoryPager pager;
    auto a = pager.start({"BTC-USD", 30 * kMin, 4, 3}, {{3000, 10}, {2000, 48}}, 0);
    ASSERT_TRUE(a);
    EXPECT_TRUE(pager.takeAbandoned().empty());
    auto b = pager.start({"ETH-USD", 30 * kMin, 5, 3}, {{9000, 336}}, 5);
    ASSERT_TRUE(b);
    EXPECT_EQ(b->requestId, "tpo-2-0");
    // The superseded page is reported (with its own symbol) so the server job is cancelled.
    const auto abandoned = pager.takeAbandoned();
    ASSERT_EQ(abandoned.size(), 1u);
    EXPECT_EQ(abandoned[0].requestId, a->requestId);
    EXPECT_EQ(abandoned[0].symbol, "BTC-USD");
    EXPECT_FALSE(pager.onChunk("BTC-USD", a->requestId, 30 * kMin, 4, 6));
    // No id, or the right id for the wrong selection, never completes a page.
    EXPECT_FALSE(pager.onChunk("ETH-USD", "", 30 * kMin, 5, 7));
    EXPECT_FALSE(pager.onChunk("ETH-USD", b->requestId, 30 * kMin, 4, 7));
    EXPECT_TRUE(pager.busy());
    EXPECT_FALSE(pager.onChunk("ETH-USD", b->requestId, 30 * kMin, 5, 8));  // last page: nothing next
    EXPECT_FALSE(pager.busy());
    // A timed-out page is also reported for cancellation.
    pager.start({"ETH-USD", 30 * kMin, 5, 3}, {{9000, 336}}, 9);
    EXPECT_FALSE(pager.onTick(9 + HistoryPager::kTimeoutMs));
    ASSERT_EQ(pager.takeAbandoned().size(), 1u);
    pager.cancel();
    EXPECT_FALSE(pager.busy());
}

TEST(TpoStreamStateSessions, KeepsRecentSessionsAndTagsUploads) {
    TpoStreamState state;
    state.setSessionType(4);
    state.setMaxSessions(2);
    const QByteArray col(8, 'A');
    ASSERT_TRUE(state.ingestSlice(kDayStart - kDay, kDayStart - kDay + 30 * kMin, 30 * kMin, 48, 8, col));
    ASSERT_TRUE(state.ingestSlice(kDayStart + 60 * kMin, kDayStart + 90 * kMin, 30 * kMin, 48, 8, col));
    std::vector<TpoStreamState::PendingUpload> uploads;
    state.takePendingUploads(uploads);
    ASSERT_EQ(uploads.size(), 2u);
    EXPECT_EQ(uploads[1].sessionStartMs, kDayStart);
    EXPECT_EQ(uploads[1].x, 2);
    EXPECT_EQ(uploads[1].periods, 48);
    EXPECT_EQ(state.snapshot().sessions, 2);
    // A third, newer session evicts the oldest; an older one is refused while full.
    ASSERT_TRUE(state.ingestSlice(kDayStart + kDay, kDayStart + kDay + 30 * kMin, 30 * kMin, 48, 8, col));
    EXPECT_EQ(state.snapshot().sessions, 2);
    EXPECT_FALSE(state.ingestSlice(kDayStart - kDay, kDayStart - kDay + 30 * kMin, 30 * kMin, 48, 8, col));
    // Identical data is not re-uploaded; an empty refresh never erases rows.
    state.takePendingUploads(uploads);
    EXPECT_TRUE(state.ingestSlice(kDayStart + kDay, kDayStart + kDay + 30 * kMin, 30 * kMin, 48, 8, col));
    EXPECT_FALSE(state.ingestSlice(kDayStart + kDay, kDayStart + kDay + 30 * kMin, 30 * kMin, 48, 8, QByteArray(8, '\0')));
    state.takePendingUploads(uploads);
    EXPECT_TRUE(uploads.empty());
}
