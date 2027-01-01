// The live 1 BTC position map and its anchor, pin and notice policy.
// Every hour, group and id here is invented. Nothing reads a feed or a clock.
#include "chart/core/LiveVolumeMap.hpp"
#include "chart/core/LiveVolumePolicy.hpp"
#include "models/ChartInterval.hpp"
#include <gtest/gtest.h>
#include <numeric>

namespace {
using Map = chart::LiveVolumeMap;
using Group = Map::Group;
using Hour = Map::Hour;
using Delta = Map::Delta;
using Kind = Map::Entry::Kind;
using HourState = sentinel::marketdata::VolumeHourState;
using Closed = sentinel::marketdata::VolumeGroupState;
namespace policy = chart::live_volume;
constexpr int64_t hourMs = 3'600'000;
constexpr int64_t midnight = 1'577'923'200'000; // 2020-01-02 00:00 UTC
constexpr int64_t btc = 100'000'000;
constexpr int64_t unit = Map::unit;

int64_t hourAt(int n) { return midnight + n * hourMs; }

Group group(int hour, uint32_t index, uint64_t firstId, uint32_t fills = 1, int64_t satoshis = btc,
            Closed state = Closed::Threshold) {
    Group g;
    g.hourMs = hourAt(hour);
    g.index = index;
    g.fills = fills;
    g.firstId = firstId;
    g.lastId = firstId + fills - 1;
    g.firstMs = g.hourMs + 1 + int64_t(index % 3'000'000);
    g.lastMs = g.firstMs;
    g.open = g.close = 7'000'000 + int64_t(firstId % 5000);
    g.high = g.open + 100;
    g.low = g.open - 100;
    g.satoshis = satoshis;
    g.state = state;
    return g;
}

Hour hour(int n, HourState state, uint64_t firstId, uint64_t lastId, uint32_t groups,
          std::optional<uint64_t> verified = {}) {
    Hour h;
    h.hourMs = hourAt(n);
    h.state = state;
    h.groups = groups;
    h.firstId = firstId;
    h.lastId = lastId;
    h.firstMs = h.hourMs + 1;
    h.verifiedThrough = verified;
    return h;
}

// One-fill 1 BTC groups: group index i holds id firstId + i.
std::vector<Group> singles(int hour, uint64_t firstId, uint32_t from, uint32_t count) {
    std::vector<Group> out;
    out.reserve(count);
    for (uint32_t i = 0; i < count; ++i) out.push_back(group(hour, from + i, firstId + from + i));
    return out;
}

std::vector<uint64_t> firstIds(const Map& map) {
    std::vector<uint64_t> out;
    map.each(map.firstSlot(), map.endSlot(), [&](int64_t, const Group& g) { out.push_back(g.firstId); });
    return out;
}

// What a camera with `pitch` device pixels per slot draws at: x of a point
// `fraction` across the slot, for a left edge at `left` slots.
double xOf(int64_t slot, double fraction, double left, double pitch) { return (double(slot) + fraction - left) * pitch; }

// The anchor example: 200 · 201 · gap · 204-205 · 206, then 202 arrives.
struct AnchorExample {
    std::vector<Group> earlier{group(0, 0, 200), group(0, 1, 201)};
    std::vector<Group> later{group(1, 0, 204, 2), group(1, 1, 206, 1, btc / 2, Closed::Forming)};
    std::vector<Group> repaired{group(0, 2, 202, 1, 122'000'000), group(0, 3, 203)};
    Map map;

    AnchorExample() {
        later[0].firstMs = hourAt(1) + 900; // 205 is stamped before 204: allowed inside one hour
        later[0].lastMs = hourAt(1) + 400;
        const Delta first[] = {
            {hour(0, HourState::Broken, 200, 203, 2, 201), false, 0, 0, earlier},
            {hour(1, HourState::Live, 204, 206, 2, 206), false, 0, 0, later},
        };
        EXPECT_TRUE(map.apply(first, true).applied);
    }
    Map::Outcome repair(std::optional<uint64_t> anchor) {
        const Delta fix[] = {{hour(0, HourState::Complete, 200, 203, 4, 203), false, 0, 2, repaired}};
        return map.apply(fix, false, anchor);
    }
};

TEST(LiveVolumeMap, OneSlotPerGroupAndOneForTheCoalescedBreak) {
    AnchorExample example;
    const auto& map = example.map;
    const int64_t s = map.firstSlot();
    ASSERT_EQ(map.positions(), 5u);
    EXPECT_EQ(map.separators(), 1u);
    EXPECT_EQ(map.at(s).group->firstId, 200u);
    EXPECT_EQ(map.at(s + 1).group->firstId, 201u);
    EXPECT_EQ(map.at(s + 2).kind, Kind::Gap);
    EXPECT_EQ(map.at(s + 2).gap, Map::Gap::Missing);
    EXPECT_EQ(map.at(s + 2).group, nullptr);
    EXPECT_EQ(map.at(s + 3).group->firstId, 204u);
    EXPECT_EQ(map.at(s + 3).group->fills, 2u);
    EXPECT_GT(map.at(s + 3).group->firstMs, map.at(s + 3).group->lastMs); // id order, not time order
    EXPECT_EQ(map.at(s + 4).group->state, Closed::Forming);
    EXPECT_EQ(map.at(s - 1).kind, Kind::Outside);
    EXPECT_EQ(map.at(s + 5).kind, Kind::Outside);
    // Both ids of the two-fill group find it. An unpriced id finds nothing.
    EXPECT_EQ(map.slotOf(204), s + 3);
    EXPECT_EQ(map.slotOf(205), s + 3);
    EXPECT_FALSE(map.slotOf(202));
    EXPECT_FALSE(map.slotOf(203)); // known to the worker, in no priced group
    EXPECT_FALSE(map.slotOf(207));
    EXPECT_EQ(map.pricedEnd(), s + 5);
    EXPECT_EQ(firstIds(map), (std::vector<uint64_t>{200, 201, 204, 206}));
}

TEST(LiveVolumeMap, NothingIsHitThroughASeparatorAtEitherEdgeOrWhenCompressed) {
    AnchorExample example;
    const auto& map = example.map;
    const int64_t gap = map.firstSlot() + 2;
    const auto kindAt = [&](double position) { return map.at(*Map::slotAt(position)).kind; };
    const auto idAt = [&](double position) { return map.at(*Map::slotAt(position)).group->firstId; };
    EXPECT_EQ(idAt(double(gap * unit) - 0.001), 201u);    // just before the left edge
    EXPECT_EQ(kindAt(double(gap * unit)), Kind::Gap);     // on it
    EXPECT_EQ(kindAt(double(gap * unit) + 0.001), Kind::Gap);
    EXPECT_EQ(kindAt(double((gap + 1) * unit) - 0.001), Kind::Gap); // just before the right edge
    EXPECT_EQ(idAt(double((gap + 1) * unit)), 204u);      // on it
    EXPECT_EQ(idAt(double((gap + 1) * unit) + 0.001), 204u);
    // A compressed view reads whole slots: the bars either side, nothing between.
    std::vector<int64_t> drawn;
    map.each(gap - 1, gap + 2, [&](int64_t slot, const Group&) { drawn.push_back(slot); });
    EXPECT_EQ(drawn, (std::vector<int64_t>{gap - 1, gap + 1}));
    EXPECT_EQ(map.gapIn(gap, gap + 1), Map::Gap::Missing);
    EXPECT_FALSE(map.gapIn(map.firstSlot(), gap));
    EXPECT_FALSE(map.gapIn(gap + 1, map.endSlot()));
    // The pointer on the separator anchors the camera to a real group near the
    // middle of the view. It never reports the separator as that group.
    const double start = double(map.firstSlot() * unit), end = double(map.endSlot() * unit);
    const auto held = policy::anchor(map, start, end, double(gap * unit) + 500);
    ASSERT_TRUE(held);
    EXPECT_NE(held->slot, gap);
    EXPECT_TRUE(map.at(held->slot).group);
}

TEST(LiveVolumeMap, ARepairLeftOfTheDetachedPointerKeepsId204AtX33) {
    AnchorExample example;
    auto& map = example.map;
    const int64_t s = map.firstSlot();
    const double pitch = 12, left = double(s) + 0.5;
    // One quarter of the way across the 204-205 candle.
    const double pointer = (double(s + 3) + 0.25) * unit;
    EXPECT_DOUBLE_EQ(xOf(s + 3, 0.25, left, pitch), 33.0);
    const double start = left * unit, end = start + 40 * unit;
    const auto held = policy::anchor(map, start, end, pointer);
    ASSERT_TRUE(held);
    EXPECT_EQ(held->id, 204u);
    EXPECT_EQ(held->slot, s + 3);

    const auto outcome = example.repair(held->id);
    ASSERT_TRUE(outcome.applied);
    EXPECT_FALSE(outcome.anchorLost);
    ASSERT_EQ(map.positions(), 6u);
    EXPECT_EQ(map.separators(), 0u);
    EXPECT_EQ(firstIds(map), (std::vector<uint64_t>{200, 201, 202, 203, 204, 206}));
    // The camera did not move and the same execution is under the same pixel.
    ASSERT_EQ(map.slotOf(204), s + 3);
    EXPECT_DOUBLE_EQ(xOf(*map.slotOf(204), 0.25, left, pitch), 33.0);
    EXPECT_EQ(map.at(*Map::slotAt(pointer)).group->firstId, 204u);
    EXPECT_EQ(map.slotOf(203), s + 2); // where the separator was
    EXPECT_EQ(map.firstSlot(), s - 1); // the two earlier closes made room on the left
    EXPECT_EQ(map.at(s + 1).group->satoshis, 122'000'000);
}

TEST(LiveVolumeMap, WithoutAnAnchorTheOldestGroupStaysAndTheLeftEdgeMustMoveByOne) {
    AnchorExample example;
    auto& map = example.map;
    const int64_t s = map.firstSlot();
    const auto outcome = example.repair({});
    ASSERT_TRUE(outcome.applied);
    EXPECT_EQ(map.firstSlot(), s);
    ASSERT_EQ(map.slotOf(204), s + 4); // an unchanged camera would now show 203 at x=33
    EXPECT_EQ(map.at(s + 3).group->firstId, 203u);
    EXPECT_EQ(outcome.work.moved, 2u); // 204-205 and 206
    // The worked example: left edge 0.5 becomes 1.5 and x is 33 again.
    EXPECT_DOUBLE_EQ(xOf(s + 4, 0.25, double(s) + 1.5, 12), 33.0);
    policy::Anchor held{204, s + 3, (double(s + 3) - (double(s) + 0.5)) / 40.0};
    EXPECT_EQ(policy::startFor(held, s + 4, 40 * unit), int64_t((double(s) + 1.5) * unit));
}

TEST(LiveVolumeMap, ALostAnchorLeavesItsSurvivingNeighbourInPlaceAndSaysSo) {
    AnchorExample example;
    auto& map = example.map;
    const int64_t at = *map.slotOf(204), beside = *map.slotOf(201);
    Hour withdrawn = hour(1, HourState::Withdrawn, 204, 206, 0);
    const Delta gone[] = {{withdrawn, false, 0, 0, {}}};
    const auto outcome = map.apply(gone, false, 204);
    ASSERT_TRUE(outcome.applied);
    EXPECT_TRUE(outcome.anchorLost);
    EXPECT_EQ(outcome.neighbour, 201u);
    EXPECT_EQ(map.slotOf(201), beside); // real executions stay put: no jump to the newest edge
    EXPECT_EQ(map.slotOf(200), beside - 1);
    EXPECT_EQ(outcome.work.moved, 0u);
    EXPECT_FALSE(map.slotOf(204));
    EXPECT_EQ(map.at(at).kind, Kind::Outside); // nothing is drawn where the anchor was
    EXPECT_EQ(map.at(beside + 1).kind, Kind::Gap);
    EXPECT_EQ(map.at(beside + 1).gap, Map::Gap::Missing); // the earlier hour's break comes first
    // With no group left in place, a real neighbour takes the anchor's slot.
    AnchorExample replaced;
    const int64_t held = *replaced.map.slotOf(204);
    const std::vector<Group> regrouped{group(0, 0, 200, 2, 2 * btc)};
    const Delta all[] = {{hour(0, HourState::Broken, 200, 203, 1, 201), false, 0, 0, regrouped}, {withdrawn, false, 0, 0, {}}};
    const auto moved = replaced.map.apply(all, false, 204);
    ASSERT_TRUE(moved.applied);
    EXPECT_TRUE(moved.anchorLost);
    EXPECT_EQ(moved.neighbour, 200u);
    EXPECT_EQ(replaced.map.slotOf(201), held);

    // Both hours withdrawn: nothing is priced and nothing is invented.
    const Delta none[] = {{hour(0, HourState::Withdrawn, 200, 203, 0), false, 0, 0, {}}};
    const auto empty = map.apply(none, false, 201);
    ASSERT_TRUE(empty.applied);
    EXPECT_EQ(map.positions(), 0u);
    EXPECT_FALSE(map.pricedEnd());
    EXPECT_EQ(map.newest(), nullptr);
    EXPECT_EQ(map.at(beside).kind, Kind::Outside);
    EXPECT_EQ(policy::visible(map, 0, 1e15, true), policy::Issue::None);
}

TEST(LiveVolumeMap, ACropOrTheUnprovedPastIsNoGapAndABrokenTailIsOne) {
    Map map;
    const auto older = singles(1, 1000, 40, 60); // the worker holds 100, delivers the newest 60
    const Delta cropped[] = {
        {hour(0, HourState::Unproved, 990, 999, 0), false, 0, 0, {}}, // guard context only
        {hour(1, HourState::Broken, 1000, 1150, 100, 1099), false, 40, 40, older},
    };
    ASSERT_TRUE(map.apply(cropped, true).applied);
    ASSERT_EQ(map.positions(), 61u);
    EXPECT_EQ(map.at(map.firstSlot()).group->firstId, 1040u); // no separator at the crop edge
    EXPECT_EQ(map.past(), Map::Past::Cropped);
    EXPECT_EQ(map.separators(), 1u);
    EXPECT_EQ(map.at(map.endSlot() - 1).gap, Map::Gap::Missing); // ids 1100..1150 are unpriced
    EXPECT_EQ(map.pricedEnd(), map.endSlot() - 1); // follow stops at the newest priced group

    // A quiet change of hour: only the tail waits for a witness.
    const Delta closing[] = {{hour(1, HourState::Broken, 1000, 1099, 100, 1099), false, 40, 100, {}}};
    ASSERT_TRUE(map.apply(closing, false).applied);
    EXPECT_EQ(map.at(map.endSlot() - 1).gap, Map::Gap::Closing);

    // A pinned window that ends before the hour does: later hours are beyond
    // the crop, so no separator is drawn for them either.
    const auto pinned = singles(1, 1000, 0, 50);
    const Delta pin[] = {
        {hour(1, HourState::Complete, 1000, 1099, 100, 1099), false, 0, 0, pinned},
        {hour(2, HourState::Unproved, 1100, 1150, 0), false, 0, 0, {}},
    };
    ASSERT_TRUE(map.apply(pin, false).applied);
    EXPECT_EQ(map.positions(), 50u);
    EXPECT_EQ(map.separators(), 0u);
    EXPECT_EQ(map.past(), Map::Past::Unpriced); // nothing older is priced, and that is not a gap
}

TEST(LiveVolumeMap, TheNewestGroupIsConfirmedOnlyWhileNothingLaterIsMissing) {
    AnchorExample example;
    ASSERT_TRUE(example.map.confirmedNewest());
    EXPECT_EQ(example.map.confirmedNewest()->firstId, 206u) << "a gap before it changes nothing";
    EXPECT_FALSE(Map{}.confirmedNewest());
    auto closed = example.later;
    closed[1] = group(1, 1, 206);
    const Delta kept[] = {{hour(1, HourState::Live, 204, 206, 2, 206), false, 0, 1, std::span(closed).subspan(1)}};
    ASSERT_TRUE(example.map.apply(kept, false).applied);
    ASSERT_TRUE(example.map.confirmedNewest());
    EXPECT_EQ(example.map.confirmedNewest()->state, Closed::Threshold);
    const Delta tail[] = {{hour(1, HourState::Broken, 204, 207, 2, 206), false, 0, 2, {}}};
    ASSERT_TRUE(example.map.apply(tail, false).applied);
    ASSERT_TRUE(example.map.newest());
    EXPECT_FALSE(example.map.confirmedNewest()) << "id 207 has no price";

    // A pinned window ends before the newest group: what it delivers last is an older price.
    Map map;
    const auto pinned = singles(0, 1000, 0, 50);
    const Delta cropped[] = {{hour(0, HourState::Live, 1000, 1099, 100, 1099), false, 0, 0, pinned}};
    ASSERT_TRUE(map.apply(cropped, true).applied);
    ASSERT_TRUE(map.newest());
    EXPECT_FALSE(map.confirmedNewest());
}

// volume-window-examples.md: 40,000 one-fill groups, ids 1,000 upward.
TEST(LiveVolumeMap, KeepsTheDeliveredOverlapThroughJoinAppendPinAndRelease) {
    Map map;
    const uint64_t id0 = 1000;
    const auto window = [&](uint32_t groups, uint32_t first, uint32_t from, uint32_t count, uint64_t last) {
        const auto supplied = singles(0, id0, from, count);
        const Delta d[] = {{hour(0, HourState::Live, id0, last, groups, last), false, first, from, supplied}};
        return map.apply(d, false);
    };
    const auto ends = [&] { return std::pair{map.oldest()->firstId, map.newest()->lastId}; };
    const auto first = singles(0, id0, 7'232, 32'768);
    const Delta open[] = {{hour(0, HourState::Live, id0, 40'999, 40'000, 40'999), false, 7'232, 7'232, first}};
    ASSERT_TRUE(map.apply(open, true).applied);
    EXPECT_EQ(ends(), (std::pair<uint64_t, uint64_t>{8'232, 40'999}));
    const int64_t tracked = *map.slotOf(20'000);

    auto join = window(40'001, 7'233, 40'000, 1, 41'000);
    ASSERT_TRUE(join.applied);
    EXPECT_EQ(ends(), (std::pair<uint64_t, uint64_t>{8'233, 41'000}));
    EXPECT_EQ(join.work, (Map::Work{1, 1, 1, 0})); // one in, one out, nothing shifted
    auto append = window(40'002, 7'234, 40'001, 1, 41'001);
    ASSERT_TRUE(append.applied);
    EXPECT_EQ(ends(), (std::pair<uint64_t, uint64_t>{8'234, 41'001}));
    EXPECT_EQ(append.work, (Map::Work{1, 1, 1, 0}));
    EXPECT_EQ(map.positions(), 32'768u);
    EXPECT_EQ(map.slotOf(20'000), tracked);

    auto pin = window(40'002, 0, 0, 32'768, 41'001);
    ASSERT_TRUE(pin.applied);
    EXPECT_EQ(ends(), (std::pair<uint64_t, uint64_t>{1'000, 33'767}));
    EXPECT_EQ(map.slotOf(20'000), tracked); // an overlap keeps its place: older groups went to the left
    EXPECT_LT(map.firstSlot(), tracked - 18'000);
    auto release = window(40'002, 7'234, 32'768, 7'234, 41'001);
    ASSERT_TRUE(release.applied);
    EXPECT_EQ(ends(), (std::pair<uint64_t, uint64_t>{8'234, 41'001}));
    EXPECT_EQ(release.work.written, 7'234u);
    EXPECT_EQ(release.work.moved, 0u);
    EXPECT_EQ(map.slotOf(20'000), tracked);
    EXPECT_EQ(map.groups(), 32'768u);
}

TEST(LiveVolumeMap, ASuffixCannotRebuildAPrefixItNeverHeld) {
    Map map;
    const uint64_t id0 = 1000;
    // The release alone, after a reset: 25,534 kept groups are not there.
    const auto suffix = singles(0, id0, 32'768, 7'234);
    const Delta release[] = {{hour(0, HourState::Live, id0, 41'001, 40'002, 41'001), false, 7'234, 32'768, suffix}};
    const auto refused = map.apply(release, true);
    EXPECT_FALSE(refused.applied);
    EXPECT_EQ(map.positions(), 0u);
    EXPECT_EQ(map.groups(), 0u);

    // A dropped earlier-hour change leaves a stale group even though the later
    // append is valid by itself: both deltas are needed, in order.
    Map both, onlyLast;
    const auto a = singles(0, 100, 0, 3), b = singles(1, 103, 0, 2);
    const Delta start[] = {{hour(0, HourState::Complete, 100, 102, 3, 102), false, 0, 0, a},
                           {hour(1, HourState::Live, 103, 104, 2, 104), false, 0, 0, b}};
    ASSERT_TRUE(both.apply(start, true).applied);
    ASSERT_TRUE(onlyLast.apply(start, true).applied);
    const std::vector<Group> merged{group(0, 1, 101, 2, 2 * btc)}; // a correction merges 101 and 102
    const Delta earlier[] = {{hour(0, HourState::Complete, 100, 102, 2, 102), false, 0, 1, merged}};
    const auto more = singles(1, 103, 2, 1);
    const Delta later[] = {{hour(1, HourState::Live, 103, 105, 3, 105), false, 0, 2, more}};
    ASSERT_TRUE(both.apply(earlier, false).applied);
    ASSERT_TRUE(both.apply(later, false).applied);
    ASSERT_TRUE(onlyLast.apply(later, false).applied);
    EXPECT_EQ(firstIds(both), (std::vector<uint64_t>{100, 101, 103, 104, 105}));
    EXPECT_EQ(both.find(102)->fills, 2u);
    EXPECT_NE(firstIds(onlyLast), firstIds(both));
}

// volume-window-examples.md, "Count positions after the worker crop".
struct FourHours {
    static constexpr uint32_t each = 24'100;
    static constexpr uint64_t oldId = 4'000'000, newId = 4'024'104;
    std::vector<Group> older = singles(0, oldId, 15'432, 8'668), newer = singles(3, newId, 0, each);
    Hour quiet1 = hour(1, HourState::Unproved, 4'024'100, 4'024'101, 0);
    Hour quiet2 = hour(2, HourState::Unproved, 4'024'102, 4'024'103, 0);
    Map map;
    FourHours() {
        const Delta d[] = {
            {hour(0, HourState::Broken, oldId, oldId + each - 1, each, oldId + each - 1), false, 15'432, 15'432, older},
            {quiet1, false, 0, 0, {}},
            {quiet2, false, 0, 0, {}},
            {hour(3, HourState::Live, newId, newId + each - 1, each, newId + each - 1), false, 0, 0, newer},
        };
        EXPECT_TRUE(map.apply(d, true).applied);
    }
};

TEST(LiveVolumeMap, TheSeparatorCountsInTheShownLimitAndBothSidesStayIntact) {
    FourHours fixture;
    const auto& map = fixture.map;
    static_assert(Map::maxPositions == 32'768);
    EXPECT_EQ(map.groups(), 32'768u); // held
    ASSERT_EQ(map.positions(), 32'768u); // shown: one older group gave way to the separator
    EXPECT_EQ(map.separators(), 1u);
    const int64_t s = map.firstSlot();
    EXPECT_EQ(map.oldest()->firstId, 4'015'433u);
    EXPECT_FALSE(map.slotOf(4'015'432));
    EXPECT_EQ(map.at(s + 8'666).group->lastId, 4'024'099u);
    EXPECT_EQ(map.at(s + 8'667).kind, Kind::Gap); // two unproved hours, one slot
    EXPECT_EQ(map.at(s + 8'667).gap, Map::Gap::Closing);
    EXPECT_EQ(map.at(s + 8'668).group->firstId, 4'024'104u);
    EXPECT_EQ(map.newest()->lastId, 4'048'203u);
    EXPECT_EQ(map.past(), Map::Past::Cropped);
    for (const uint64_t id : {4'024'100u, 4'024'101u, 4'024'102u, 4'024'103u}) EXPECT_FALSE(map.slotOf(id));
    EXPECT_GE(s, Map::minSlot);
    EXPECT_LE(map.endSlot(), Map::maxSlot);
}

TEST(LiveVolumeMap, MoreThan48kGroupsPassThroughAFullWindowWithoutMovingASurvivor) {
    FourHours fixture;
    auto& map = fixture.map;
    const uint64_t tracked = FourHours::newId + 20'000; // the window drops 11,332 groups of this hour below
    const int64_t slot = *map.slotOf(tracked);
    uint32_t oldFirst = 15'432, groups = FourHours::each;
    uint64_t seen = map.groups(), worst = 0;
    for (int i = 0; i < 20'000; ++i) {
        const bool oldLeft = oldFirst < FourHours::each;
        if (oldLeft) ++oldFirst;
        const auto added = singles(3, FourHours::newId, groups, 1);
        ++groups;
        const uint64_t last = FourHours::newId + groups - 1;
        const uint32_t drop = oldLeft ? 0 : groups - 32'768;
        const Delta d[] = {
            {hour(0, HourState::Broken, FourHours::oldId, FourHours::oldId + FourHours::each - 1, FourHours::each,
                  FourHours::oldId + FourHours::each - 1), false, oldFirst, FourHours::each, {}},
            {hour(3, HourState::Live, FourHours::newId, last, groups, last), false, drop, groups - 1, added},
        };
        const auto outcome = map.apply(d, false);
        ASSERT_TRUE(outcome.applied) << i;
        worst = std::max(worst, outcome.work.written + outcome.work.dropped + outcome.work.moved);
        ++seen;
        ASSERT_LE(map.positions(), Map::maxPositions) << i;
        ASSERT_EQ(map.slotOf(tracked), slot) << i;
    }
    EXPECT_GT(seen, 48'000u);
    EXPECT_EQ(worst, 2u); // one group in, one out, none shifted, whatever the window holds
    EXPECT_EQ(map.positions(), 32'768u);
    // The older side is gone. The crop edge that replaced the separator is no gap.
    EXPECT_EQ(map.separators(), 0u);
    EXPECT_EQ(map.past(), Map::Past::Cropped);
    EXPECT_EQ(map.newest()->lastId, FourHours::newId + groups - 1);
    EXPECT_GT(map.firstSlot(), slot - 32'768);
}

// volume-window-examples.md, "Anchor inside a very large hour": 180,000 fills
// of 100, 40, 60, 30, 30 and 40 million satoshis make 90,000 groups of 1, 2 and 3 fills.
Group large(uint32_t index) {
    const uint64_t cycle = 6'000'000 + 6ull * (index / 3);
    switch (index % 3) {
    case 0: return group(0, index, cycle, 1);
    case 1: return group(0, index, cycle + 1, 2);
    default: return group(0, index, cycle + 3, 3);
    }
}
std::vector<Group> largeRun(uint32_t from, uint32_t count) {
    std::vector<Group> out;
    out.reserve(count);
    for (uint32_t i = 0; i < count; ++i) out.push_back(large(from + i));
    return out;
}
const Hour largeHour = hour(0, HourState::Complete, 6'000'000, 6'179'999, 90'000, 6'179'999);

TEST(LiveVolumeMap, AnInteriorExecutionOfA90kGroupHourKeepsItsPlaceWhenTheWindowMoves) {
    Map map;
    const auto first = largeRun(30'000, 32'768);
    const Delta open[] = {{largeHour, false, 30'000, 30'000, first}};
    ASSERT_TRUE(map.apply(open, true).applied);
    // All three ids of group 45,002 find it: local index 15,002.
    const int64_t s = map.firstSlot();
    for (const uint64_t id : {6'090'003u, 6'090'004u, 6'090'005u}) EXPECT_EQ(map.slotOf(id), s + 15'002);
    EXPECT_EQ(map.find(6'090'004)->index, 45'002u);
    EXPECT_EQ(map.find(6'090'004)->firstId, 6'090'003u);
    const double pitch = 12, left = double(s) + 14'999.5;
    EXPECT_DOUBLE_EQ(xOf(s + 15'002, 0.25, left, pitch), 33.0);
    const auto held = policy::anchor(map, left * unit, (left + 100) * unit, (double(s + 15'002) + 0.25) * unit);
    ASSERT_TRUE(held);
    EXPECT_EQ(held->id, 6'090'003u); // the group's first id, not the id under the pointer

    // The window now starts at group 30,733: the local index becomes 14,269.
    const auto more = largeRun(62'768, 733);
    const Delta moved[] = {{largeHour, false, 30'733, 62'768, more}};
    const auto outcome = map.apply(moved, false, held->id);
    ASSERT_TRUE(outcome.applied);
    EXPECT_FALSE(outcome.anchorLost);
    EXPECT_EQ(map.slotOf(6'090'004), s + 15'002); // the same slot, so the same x at the same camera
    EXPECT_EQ(*map.slotOf(6'090'004) - map.firstSlot(), 14'269);
    EXPECT_DOUBLE_EQ(xOf(*map.slotOf(6'090'004), 0.25, left, pitch), 33.0);
    EXPECT_EQ(outcome.work.moved, 0u);
    EXPECT_EQ(outcome.work.written, 733u);
    EXPECT_EQ(outcome.work.dropped, 733u);
}

// volume-pin-budget.md and volume-client-checks.md: both request limits.
TEST(LiveVolumeMap, ADetachedRequestIsBoundedInBlocksAndNeverSpansASeparator) {
    Map map;
    const auto first = largeRun(30'000, 32'768);
    const Delta open[] = {{largeHour, false, 30'000, 30'000, first}};
    ASSERT_TRUE(map.apply(open, true).applied);
    const int64_t at = *map.slotOf(6'090'003);
    // A view far wider than a pin may be: ids 6,060,000 to 6,125,535 are shown.
    const auto wide = policy::anchor(map, double(map.firstSlot() * unit), double(map.endSlot() * unit),
                                     (double(at) + 0.5) * unit);
    ASSERT_TRUE(wide);
    const auto request = policy::pin(map, double(map.firstSlot() * unit), double(map.endSlot() * unit), *wide);
    EXPECT_LE(request.first, 6'090'003u);
    EXPECT_GE(request.last, 6'090'005u);
    EXPECT_LE(request.last / 1000 - request.first / 1000 + 1, chart::live_ticks::maxBlocks);
    // An ordinary view asks for the groups it shows and no more.
    const double start = double((at - 3) * unit), end = double((at + 4) * unit);
    const auto narrow = policy::pin(map, start, end, *policy::anchor(map, start, end, {}));
    EXPECT_EQ(narrow.first, map.at(at - 3).group->firstId);
    EXPECT_EQ(narrow.last, map.at(at + 3).group->lastId);

    // One group of 200,001 fills covers 201 id blocks. The pin holds the part
    // around its first id: the group stays, and the request stays legal.
    Map huge;
    const std::vector<Group> big{group(0, 0, 4'000'000, 200'001)};
    const Delta d[] = {{hour(0, HourState::Complete, 4'000'000, 4'200'000, 1, 4'200'000), false, 0, 0, big}};
    ASSERT_TRUE(huge.apply(d, true).applied);
    EXPECT_EQ(huge.find(4'100'000)->fills, 200'001u);
    const double a = double(huge.firstSlot() * unit), b = a + 10 * unit;
    const auto wholeGroup = policy::pin(huge, a, b, *policy::anchor(huge, a, b, {}));
    EXPECT_EQ(wholeGroup.first, 4'000'000u);
    EXPECT_EQ(wholeGroup.last / 1000 - wholeGroup.first / 1000 + 1, chart::live_ticks::maxBlocks);
    EXPECT_LT(wholeGroup.last, 4'200'000u);

    // A separator hides an unknown number of groups: the pin stops at it.
    AnchorExample example;
    const auto& gapped = example.map;
    const double g0 = double(gapped.firstSlot() * unit), g1 = double(gapped.endSlot() * unit);
    const auto right = policy::pin(gapped, g0, g1, {204, *gapped.slotOf(204), 0});
    EXPECT_EQ(right.first, 204u);
    EXPECT_EQ(right.last, 206u);
    const auto leftSide = policy::pin(gapped, g0, g1, {200, *gapped.slotOf(200), 0});
    EXPECT_EQ(leftSide.first, 200u);
    EXPECT_EQ(leftSide.last, 201u);
    // An execution that is no longer shown is asked for by itself.
    const auto lost = policy::pin(gapped, g0, g1, {203, 0, 0});
    EXPECT_EQ(lost.first, 203u);
    EXPECT_EQ(lost.last, 203u);
}

TEST(LiveVolumeMap, CountsAbove16BitsAndWholeOvershootSurviveUnchanged) {
    Map map;
    const std::vector<Group> groups{
        group(0, 0, 4'000'000, 100'000),         // 100,000 fills of 1,000 satoshis
        group(0, 1, 4'100'000, 1, 240'000'000),  // one whole 2.4 BTC fill
        group(0, 2, 4'100'001, 3, 100'000'001),  // one satoshi over
        group(0, 3, 4'100'004, 2, 99'999'999, Closed::Short),
    };
    const Delta d[] = {{hour(0, HourState::Complete, 4'000'000, 4'100'005, 4, 4'100'005), false, 0, 0, groups}};
    ASSERT_TRUE(map.apply(d, true).applied);
    EXPECT_EQ(map.find(4'050'000)->fills, 100'000u);
    EXPECT_EQ(map.find(4'100'000)->satoshis, 240'000'000);
    EXPECT_EQ(map.find(4'100'002)->satoshis, 100'000'001);
    EXPECT_EQ(map.newest()->state, Closed::Short);
    ASSERT_EQ(map.positions(), 4u); // 2.4 BTC is one equal slot, not two and a bit
    char text[24];
    const auto shown = [&](int64_t satoshis) { return std::string(text, size_t(policy::formatBtc(satoshis, text))); };
    EXPECT_EQ(shown(100'000'000), "1.00");
    EXPECT_EQ(shown(240'000'000), "2.40");
    EXPECT_EQ(shown(99'999'999), "0.99999999");
    EXPECT_EQ(shown(100'000'001), "1.00000001");
    EXPECT_EQ(shown(122'000'000), "1.22");
    EXPECT_EQ(shown(1), "0.00000001");
}

TEST(LiveVolumeMap, FactsAloneReplaceTheStateWithoutAPriceChange) {
    // 0.99999999 BTC forming, then the same group as a witnessed short close.
    Map map;
    const std::vector<Group> forming{group(0, 0, 11, 1, 99'999'999, Closed::Forming)};
    const Delta open[] = {{hour(0, HourState::Live, 11, 11, 1, 11), false, 0, 0, forming}};
    ASSERT_TRUE(map.apply(open, true).applied);
    const int64_t slot = *map.slotOf(11);
    auto closed = forming;
    closed[0].state = Closed::Short;
    const std::vector<Group> next{group(1, 0, 12, 1, 100'000'001)};
    const Delta roll[] = {{hour(0, HourState::Complete, 11, 11, 1, 11), false, 0, 0, closed},
                          {hour(1, HourState::Live, 12, 12, 1, 12), false, 0, 0, next}};
    const auto outcome = map.apply(roll, false);
    ASSERT_TRUE(outcome.applied);
    EXPECT_EQ(map.slotOf(11), slot);
    EXPECT_EQ(map.find(11)->state, Closed::Short);
    EXPECT_EQ(map.find(11)->close, forming[0].close);
    EXPECT_EQ(map.find(11)->satoshis, 99'999'999);
    EXPECT_LE(outcome.dirtyFrom, slot);
    EXPECT_GT(outcome.dirtyTo, slot);
    EXPECT_EQ(map.separators(), 0u); // a witnessed close joins the next hour directly

    // The passive rollover in between: the forming group is withdrawn, not closed.
    Map passive;
    ASSERT_TRUE(passive.apply(open, true).applied);
    const Delta withheld[] = {{hour(0, HourState::Broken, 11, 11, 0, 11), false, 0, 0, {}}};
    ASSERT_TRUE(passive.apply(withheld, false).applied);
    EXPECT_EQ(passive.positions(), 0u);
    EXPECT_FALSE(passive.find(11));
    EXPECT_EQ(passive.past(), Map::Past::Unpriced);
}

TEST(LiveVolumeMap, ALegitimateSuffixRepairCostsItsSuffixAndReportsWhatShifted) {
    Map map;
    const auto a = singles(0, 1000, 0, 1000), b = singles(1, 2000, 0, 500);
    const Delta open[] = {{hour(0, HourState::Complete, 1000, 1999, 1000, 1999), false, 0, 0, a},
                          {hour(1, HourState::Live, 2000, 2499, 500, 2499), false, 0, 0, b}};
    ASSERT_TRUE(map.apply(open, true).applied);
    // A correction regroups the last 100 groups of the earlier hour into 50.
    std::vector<Group> merged;
    for (uint32_t i = 0; i < 50; ++i) merged.push_back(group(0, 900 + i, 1900 + 2 * i, 2, 2 * btc));
    const Delta fix[] = {{hour(0, HourState::Complete, 1000, 1999, 950, 1999), false, 0, 900, merged}};
    const auto outcome = map.apply(fix, false);
    ASSERT_TRUE(outcome.applied);
    EXPECT_EQ(outcome.work.written, 50u);
    EXPECT_EQ(outcome.work.dropped, 100u);
    EXPECT_EQ(outcome.work.moved, 500u); // the later hour slid left, no group of it was rewritten
    EXPECT_EQ(outcome.work.laid, 2u);
    EXPECT_EQ(map.positions(), 1450u);
    EXPECT_EQ(map.slotOf(1000), map.firstSlot());
    EXPECT_EQ(*map.slotOf(2000) - map.firstSlot(), 950);

    // An ordinary append touches the open group only.
    const std::vector<Group> grown{group(1, 499, 2499, 2, btc + 5)};
    const Delta more[] = {{hour(1, HourState::Live, 2000, 2500, 500, 2500), false, 0, 499, grown}};
    const auto append = map.apply(more, false);
    ASSERT_TRUE(append.applied);
    EXPECT_EQ(append.work, (Map::Work{1, 1, 2, 0}));
}

TEST(LiveVolumeMap, RemovalEvictionAndPrependKeepTheOverlapInPlace) {
    Map map;
    const auto a = singles(0, 1000, 0, 10), b = singles(1, 1010, 0, 10);
    const Delta open[] = {{hour(0, HourState::Complete, 1000, 1009, 10, 1009), false, 0, 0, a},
                          {hour(1, HourState::Live, 1010, 1019, 10, 1019), false, 0, 0, b}};
    ASSERT_TRUE(map.apply(open, true).applied);
    const int64_t slot = *map.slotOf(1015);
    Hour gone;
    gone.hourMs = hourAt(0);
    const Delta evicted[] = {{gone, true, 0, 0, {}}};
    ASSERT_TRUE(map.apply(evicted, false).applied);
    EXPECT_EQ(map.positions(), 10u);
    EXPECT_EQ(map.slotOf(1015), slot);
    EXPECT_EQ(map.past(), Map::Past::None);
    EXPECT_EQ(map.hours(), 1u);
    // The hour comes back (a pin reached it): it goes to the left of what is shown.
    const Delta back[] = {{hour(0, HourState::Complete, 1000, 1009, 10, 1009), false, 0, 0, a}};
    ASSERT_TRUE(map.apply(back, false).applied);
    EXPECT_EQ(map.slotOf(1015), slot);
    EXPECT_EQ(map.slotOf(1000), slot - 15);
    // No overlap at all: older ids go left of the old place, newer ids right.
    Map jump;
    ASSERT_TRUE(jump.apply(std::span(open).subspan(1), true).applied);
    const int64_t was = jump.firstSlot();
    const Delta swap[] = {{hour(0, HourState::Complete, 1000, 1009, 10, 1009), false, 0, 0, a},
                          {hour(1, HourState::Live, 1010, 1019, 0), true, 0, 0, {}}};
    ASSERT_TRUE(jump.apply(swap, false).applied);
    EXPECT_EQ(jump.endSlot(), was);
}

TEST(LiveVolumeMap, RefusesWhatItCannotJoinAndHoldsNothingAfterwards) {
    const auto good = singles(0, 1000, 0, 4);
    const Hour h = hour(0, HourState::Live, 1000, 1003, 4, 1003);
    const auto refused = [&](std::vector<Group> groups, Hour meta = hour(0, HourState::Live, 1000, 1003, 4, 1003),
                             uint32_t first = 0, uint32_t from = 0) {
        Map map;
        const Delta seed[] = {{h, false, 0, 0, good}};
        EXPECT_TRUE(map.apply(seed, true).applied);
        const Delta d[] = {{meta, false, first, from, groups}};
        const auto outcome = map.apply(d, false);
        EXPECT_EQ(outcome.applied, map.positions() != 0);
        return !outcome.applied;
    };
    EXPECT_FALSE(refused(good));
    auto wrongIndex = good;
    wrongIndex[2].index = 7;
    EXPECT_TRUE(refused(wrongIndex));
    auto hole = good;
    hole[2].firstId = hole[2].lastId = 1003; // 1002 is skipped
    hole.pop_back();
    EXPECT_TRUE(refused(hole, hour(0, HourState::Live, 1000, 1003, 3, 1003)));
    auto early = good;
    early[1].state = Closed::Forming; // only the last group can be open
    early[1].satoshis = btc / 2;
    EXPECT_TRUE(refused(early));
    auto thin = good;
    thin[0].satoshis = btc - 1; // closed at the threshold, but below it
    EXPECT_TRUE(refused(thin));
    auto open = good;
    open[3].state = Closed::Short; // a short close needs a finished hour
    open[3].satoshis = btc / 2;
    EXPECT_TRUE(refused(open));
    EXPECT_FALSE(refused(open, hour(0, HourState::Complete, 1000, 1003, 4, 1003)));
    EXPECT_TRUE(refused(good, hour(0, HourState::Unproved, 1000, 1003, 4))); // unproved hours have no group
    EXPECT_TRUE(refused({}, hour(0, HourState::Live, 1000, 1009, 10, 1009), 0, 6)); // keeps groups 4 and 5 it never had
    auto otherHour = good;
    otherHour[0].hourMs = hourAt(1);
    EXPECT_TRUE(refused(otherHour));
    auto badPrice = good;
    badPrice[1].low = badPrice[1].high + 1;
    EXPECT_TRUE(refused(badPrice));

    Map map;
    const auto tooMany = singles(0, 1000, 0, Map::maxGroups + 1);
    const Delta over[] = {{hour(0, HourState::Live, 1000, 1000 + Map::maxGroups, Map::maxGroups + 1, {}), false, 0, 0, tooMany}};
    EXPECT_FALSE(map.apply(over, true).applied);
    const Delta unordered[] = {{hour(1, HourState::Unproved, 2000, 2000, 0), false, 0, 0, {}},
                               {hour(0, HourState::Unproved, 1000, 1000, 0), false, 0, 0, {}}};
    EXPECT_FALSE(map.apply(unordered, true).applied);
    EXPECT_FALSE(Map::slotAt(std::nan("")));
    EXPECT_FALSE(Map::slotAt(-1.0));
    EXPECT_FALSE(Map::slotAt(double(Map::maxSlot) * unit));
    EXPECT_EQ(Map::slotAt(double(Map::originSlot) * unit + 999.9), Map::originSlot);
}

TEST(LiveVolumePolicy, OnlyAVisibleBreakOrADetachedLookIntoTheUnpricedPastIsAnIssue) {
    AnchorExample example;
    const auto& map = example.map;
    const double s = double(map.firstSlot() * unit), e = double(map.endSlot() * unit);
    EXPECT_EQ(policy::visible(map, s, e + 20 * unit, false), policy::Issue::Missing);
    // The forming group, follow padding and the break off screen are no issue.
    EXPECT_EQ(policy::visible(map, s + 3 * unit, e + 20 * unit, false), policy::Issue::None);
    EXPECT_EQ(policy::visible(map, s, s + 2 * unit, true), policy::Issue::None);
    EXPECT_EQ(policy::visible(map, s - 30 * unit, s + 2 * unit, false), policy::Issue::None);
    EXPECT_EQ(policy::visible(map, s - 30 * unit, s + 2 * unit, true), policy::Issue::None); // nothing older is retained

    Map past;
    const auto shown = singles(1, 1000, 40, 60);
    const Delta d[] = {{hour(0, HourState::Withdrawn, 900, 999, 0), false, 0, 0, {}},
                       {hour(1, HourState::Live, 1000, 1099, 100, 1099), false, 40, 40, shown}};
    ASSERT_TRUE(past.apply(d, true).applied);
    const double p = double(past.firstSlot() * unit);
    EXPECT_EQ(policy::visible(past, p - 9 * unit, p - 2 * unit, true), policy::Issue::Loading); // the worker holds more
    EXPECT_EQ(policy::visible(past, p - 9 * unit, p - 2 * unit, false), policy::Issue::None);
    EXPECT_EQ(policy::visible(past, p - 5 * unit, p + 5 * unit, true), policy::Issue::None); // room beside the first group
    const auto whole = singles(1, 1000, 0, 100);
    const Delta full[] = {{hour(1, HourState::Live, 1000, 1099, 100, 1099), false, 0, 0, whole}};
    ASSERT_TRUE(past.apply(full, false).applied);
    const double q = double(past.firstSlot() * unit);
    EXPECT_EQ(policy::visible(past, q - 9 * unit, q - 2 * unit, true), policy::Issue::Unavailable);
    EXPECT_EQ(policy::visible(past, q - 9 * unit, q, true), policy::Issue::Unavailable);
    EXPECT_EQ(policy::visible(past, q - 9 * unit, q + 1, true), policy::Issue::None);
    EXPECT_EQ(policy::visible(past, q - 9 * unit, q - 2 * unit, false), policy::Issue::None);

    // A view that shows no group has nothing to hold on to.
    EXPECT_FALSE(policy::anchor(map, e + 5 * unit, e + 9 * unit, {}));
    EXPECT_FALSE(policy::anchor(Map{}, s, e, s));
}
// A quantity is its own kind of interval: no clock label, duration, tick count
// or replay count is the 1 BTC choice, and its local key is neither tick series.
TEST(ChartInterval, OneBtcIsAQuantityAndNeverAnAliasOfAClockOrTickChoice) {
    const ChartInterval volume{ChartInterval::Kind::LiveVolume, ChartInterval::oneBtc};
    EXPECT_EQ(volume.value, 100'000'000);
    for (const auto kind : {ChartInterval::Kind::Clock, ChartInterval::Kind::Replay, ChartInterval::Kind::LiveTicks})
        for (const int64_t value : {int64_t(1), int64_t(60'000), int64_t(1000), ChartInterval::oneBtc})
            EXPECT_NE(volume, (ChartInterval{kind, value}));
    EXPECT_FALSE(ChartInterval::liveSize(ChartInterval::oneBtc));
    EXPECT_FALSE(ChartInterval::liveSize(1));
    EXPECT_TRUE(instrument::liveVolume(instrument::liveBtcVolume));
    EXPECT_FALSE(instrument::liveVolume(instrument::liveBtc));
    EXPECT_FALSE(instrument::liveTicks(instrument::liveBtcVolume));
    for (const QString& key : {instrument::liveBtc, instrument::liveBtcVolume}) {
        EXPECT_TRUE(instrument::liveSeries(key));
        EXPECT_TRUE(instrument::liveSeries(std::string_view(key.toStdString())));
        EXPECT_TRUE(instrument::executionAxis(key));
        EXPECT_TRUE(instrument::candlesOnly(key));
        EXPECT_EQ(instrument::marketSymbol(key), "BTC-USD");
        EXPECT_EQ(instrument::providerSymbol(key), "BTC-USD");
    }
    for (const char* other : {"BTC-USD", "TICK:BTC-USD", "TICK:VOLUME:ETH-USD", "TICK:VOLUME:BTC-USD ", "tick:volume:btc-usd", "EQ:BTC"}) {
        EXPECT_FALSE(instrument::liveVolume(QString::fromLatin1(other))) << other;
        EXPECT_FALSE(instrument::liveVolume(std::string_view(other))) << other;
        EXPECT_FALSE(instrument::liveSeries(std::string_view(other))) << other;
    }
}
} // namespace
