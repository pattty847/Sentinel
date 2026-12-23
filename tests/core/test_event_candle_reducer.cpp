// Synthetic executions only. The reference groups a whole list at once, by rank
// division or prefix sums, and shares no arithmetic with the reducer.
#include "marketdata/EventCandleReducer.hpp"
#include <boost/multiprecision/cpp_int.hpp>
#include <gtest/gtest.h>
#include <algorithm>
#include <limits>
#include <random>

namespace {
using namespace sentinel::marketdata;
using sentinel::flow::Side;
using boost::multiprecision::cpp_int;
using Kind = EventCandleRule::Kind;
using Error = EventCandleReducer::Error;
using Rows = std::vector<EventExecution>;
using Bars = std::vector<EventCandle>;
constexpr uint64_t Rev = 7;
constexpr int64_t Max = std::numeric_limits<int64_t>::max();
constexpr EventCandleRule Tick10{Kind::Ticks, 10};

cpp_int wide(const EventNotional& n) { return (cpp_int(n.high) << 64) + n.low; }

// Ties, inversions, unknown sides and proven-empty id jumps.
Rows sample(size_t count, uint64_t firstId = 5'000, uint64_t firstOrdinal = 0) {
    std::mt19937_64 random(42);
    Rows rows;
    uint64_t id = firstId;
    int64_t ms = 1'797'550'000'000;
    for (size_t i = 0; i < count; ++i) {
        const bool jump = i && random() % 13 == 0;
        if (i) id += jump ? 2 + random() % 40 : 1;
        ms += int64_t(random() % 5) - 1;
        rows.push_back({id, firstOrdinal + i, ms, int64_t(4'460'000 + random() % 900),
                        int64_t(1 + random() % (random() % 50 ? 400 : 9'000)), Side(random() % 3), jump});
    }
    return rows;
}
EventCandle summarize(const Rows& rows, size_t from, size_t to) {
    const auto first = rows.begin() + ptrdiff_t(from), last = rows.begin() + ptrdiff_t(to);
    const auto total = [&](auto keep) {
        int64_t sum = 0;
        for (auto i = first; i != last; ++i) if (keep(*i)) sum += i->size;
        return sum;
    };
    const auto byPrice = [](const auto& a, const auto& b) { return a.price < b.price; };
    const auto byTime = [](const auto& a, const auto& b) { return a.exchangeMs < b.exchangeMs; };
    EventCandle b;
    b.firstId = first->id; b.lastId = std::prev(last)->id;
    b.firstOrdinal = first->ordinal; b.count = to - from;
    b.firstMs = first->exchangeMs; b.lastMs = std::prev(last)->exchangeMs;
    b.minMs = std::min_element(first, last, byTime)->exchangeMs;
    b.maxMs = std::max_element(first, last, byTime)->exchangeMs;
    b.open = first->price; b.close = std::prev(last)->price;
    b.high = std::max_element(first, last, byPrice)->price;
    b.low = std::min_element(first, last, byPrice)->price;
    b.volume = total([](const auto&) { return true; });
    b.buy = total([](const auto& e) { return e.side == Side::Buy; });
    b.sell = total([](const auto& e) { return e.side == Side::Sell; });
    b.unknown = total([](const auto& e) { return e.side == Side::Unknown; });
    cpp_int notional = 0;
    for (auto i = first; i != last; ++i) notional += cpp_int(i->price) * i->size;
    b.notional = {uint64_t(notional >> 64), uint64_t(notional & std::numeric_limits<uint64_t>::max())};
    const auto fill = std::max_element(first, last, [](const auto& a, const auto& c) { return a.size < c.size; });
    b.maxFill = fill->size; b.maxFillId = fill->id;
    return b;
}
struct Expected { Bars closed; std::optional<EventCandle> forming; };
Expected reference(const Rows& rows, EventCandleRule rule) {
    std::vector<int64_t> before{0};
    for (const auto& row : rows) before.push_back(before.back() + row.size);
    Expected out;
    for (size_t from = 0; from < rows.size();) {
        size_t to; // one past the last member if the bar closes
        const auto n = size_t(rule.threshold);
        if (rule.kind == Kind::Ticks) to = from + n - size_t(rows[from].ordinal % n);
        else to = size_t(std::lower_bound(before.begin(), before.end(), before[from] + rule.threshold) - before.begin());
        const bool closed = to <= rows.size();
        auto bar = summarize(rows, from, std::min(to, rows.size()));
        bar.closed = closed;
        bar.leftClipped = rule.kind == Kind::Ticks && rows[from].ordinal % n != 0;
        if (closed) out.closed.push_back(bar); else out.forming = bar;
        from = to;
    }
    return out;
}
EventCandleReducer make(EventCandleRule rule, const Rows& rows, uint64_t revision = Rev) {
    return EventCandleReducer::create(rule, revision, {rows.front().id, rows.front().ordinal, true}).value();
}
void expectRefused(const EventCandleReducer& state, const Rows& rows, Error error, size_t index,
                   uint64_t revision = Rev) {
    auto reducer = state;
    const auto result = reducer.append(revision, rows);
    EXPECT_EQ(result.error, error);
    EXPECT_EQ(result.index, index);
    EXPECT_TRUE(result.closed.empty());
    EXPECT_EQ(reducer.nextOrdinal(), state.nextOrdinal());
    EXPECT_EQ(reducer.lastId(), state.lastId());
    EXPECT_EQ(reducer.forming(), state.forming());
}

TEST(EventCandleReducer, MatchesReferenceForEveryRuleAndSplit) {
    const auto rows = sample(5'237);
    const std::span all(rows);
    for (const auto rule : {Tick10, EventCandleRule{Kind::Ticks, 100}, EventCandleRule{Kind::Ticks, 1000},
                            EventCandleRule{Kind::Ticks, 137}, EventCandleRule{Kind::Volume, 1},
                            EventCandleRule{Kind::Volume, 5'000}, EventCandleRule{Kind::Volume, 100'000}}) {
        SCOPED_TRACE(testing::Message() << int(rule.kind) << '/' << rule.threshold);
        const auto expected = reference(rows, rule);
        ASSERT_FALSE(expected.closed.empty());
        for (const size_t chunk : {size_t(1), size_t(7), size_t(100), size_t(999), rows.size()}) {
            auto reducer = make(rule, rows);
            Bars closed;
            for (size_t at = 0; at < rows.size(); at += chunk) {
                auto resumed = reducer; // a copy is a checkpoint
                const auto part = resumed.append(Rev, all.subspan(at, std::min(chunk, rows.size() - at)));
                ASSERT_EQ(part.error, Error::None);
                closed.insert(closed.end(), part.closed.begin(), part.closed.end());
                reducer = resumed;
            }
            EXPECT_EQ(closed, expected.closed);
            EXPECT_EQ(reducer.forming(), expected.forming);
            EXPECT_EQ(reducer.nextOrdinal(), rows.size());
        }
    }
}

TEST(EventCandleReducer, ClippedLeftEdgeAndFormingTailAreNeverComplete) {
    const auto rows = sample(38, 900, 43);
    auto reducer = make(Tick10, rows);
    const auto result = reducer.append(Rev, rows);
    ASSERT_EQ(result.closed.size(), 4u); // ranks 43-49, 50-59, 60-69, 70-79, then 80 alone
    EXPECT_EQ(result.closed, reference(rows, Tick10).closed);
    EXPECT_EQ(result.closed[0].count, 7u);
    EXPECT_TRUE(result.closed[0].closed);
    EXPECT_FALSE(result.closed[0].complete());
    EXPECT_TRUE(result.closed[1].complete());
    EXPECT_EQ(result.closed[1].firstOrdinal, 50u); // on the global grid, not from the first row
    ASSERT_TRUE(reducer.forming());
    EXPECT_EQ(reducer.forming()->count, 1u);
    EXPECT_FALSE(reducer.forming()->complete());

    // Clipped on both sides at once.
    auto both = make(Tick10, rows);
    ASSERT_EQ(both.append(Rev, std::span(rows).first(3)).error, Error::None);
    EXPECT_TRUE(both.forming()->leftClipped);
    EXPECT_FALSE(both.forming()->complete());
}

TEST(EventCandleReducer, RejectsRulesAndOriginsItCannotHonor) {
    const auto create = [](Kind kind, int64_t n, bool start) {
        return EventCandleReducer::create({kind, n}, Rev, {5, 3, start}).has_value();
    };
    EXPECT_FALSE(create(Kind::Ticks, 9, true));
    EXPECT_FALSE(create(Kind::Ticks, -10, true));
    EXPECT_TRUE(create(Kind::Ticks, 10, false));
    EXPECT_FALSE(create(Kind::Volume, 0, true));
    EXPECT_FALSE(create(Kind::Volume, 100, false)); // the phase cannot be guessed
    EXPECT_TRUE(create(Kind::Volume, 100, true));
    EXPECT_FALSE(create(Kind(9), 100, true));
}

TEST(EventCandleReducer, FirstRetainedRowIsNotTheOrigin) {
    const auto rows = sample(30);
    const auto fresh = make(Tick10, rows);
    expectRefused(fresh, Rows(rows.begin() + 4, rows.end()), Error::MissingPrefix, 0);
    auto early = rows;
    early[0].id -= 1;
    expectRefused(fresh, early, Error::OutOfOrder, 0);
    auto shifted = rows;
    shifted[0].ordinal = 1;
    expectRefused(fresh, shifted, Error::OrdinalMismatch, 0);
}

TEST(EventCandleReducer, RefusesUnresolvedGapsAndKeepsProvenOnes) {
    // The shape of a recorded hole: 20 consecutive ids missing inside a dense run.
    Rows rows;
    for (uint64_t i = 0; i < 120; ++i) rows.push_back({1'000 + i, i, int64_t(i), 100 + int64_t(i), 1, Side::Buy});
    auto holed = rows;
    holed.erase(holed.begin() + 43, holed.begin() + 63);
    for (size_t i = 0; i < holed.size(); ++i) holed[i].ordinal = i; // the tempting renumbering
    expectRefused(make(Tick10, rows), holed, Error::UnresolvedGap, 43);

    // Stopping before the hole leaves an open bar, and nothing after it.
    auto stopped = make(Tick10, rows);
    EXPECT_EQ(stopped.append(Rev, std::span(holed).first(43)).closed.size(), 4u);
    EXPECT_EQ(stopped.forming()->count, 3u);
    expectRefused(stopped, Rows(holed.begin() + 43, holed.end()), Error::UnresolvedGap, 0);

    // Honest ranks without proof fail too: neither claim substitutes for the other.
    auto ranked = rows;
    ranked.erase(ranked.begin() + 43, ranked.begin() + 63);
    expectRefused(make(Tick10, rows), ranked, Error::UnresolvedGap, 43);
    ranked[43].idGapProvenEmpty = true;
    expectRefused(make(Tick10, rows), ranked, Error::OrdinalMismatch, 43);

    // Negative control: a false proof does change the bars, so the refusal matters.
    holed[43].idGapProvenEmpty = true;
    auto bridged = make(Tick10, rows), whole = make(Tick10, rows);
    const auto wrong = bridged.append(Rev, holed), right = whole.append(Rev, rows);
    ASSERT_EQ(wrong.error, Error::None);
    EXPECT_NE(wrong.closed, right.closed);
    // Ids that truly do not exist: counted by rank, never by id distance.
    EXPECT_EQ(wrong.closed, reference(holed, Tick10).closed);
    EXPECT_EQ(wrong.closed[4].count, 10u);
    EXPECT_EQ(wrong.closed[4].lastId - wrong.closed[4].firstId + 1, 30u);
}

TEST(EventCandleReducer, RepeatsAndConflictsNeverCountTwice) {
    const auto rows = sample(25);
    auto state = make(Tick10, rows);
    ASSERT_EQ(state.append(Rev, std::span(rows).first(15)).error, Error::None);
    // Overlapping pages: the last row is recognizable, older ones only as out of order.
    expectRefused(state, Rows(rows.begin() + 14, rows.end()), Error::Duplicate, 0);
    expectRefused(state, Rows(rows.begin() + 12, rows.end()), Error::OutOfOrder, 0);
    for (int field = 0; field < 5; ++field) {
        auto changed = rows[14];
        if (field == 0) changed.price += 1;
        if (field == 1) changed.size += 1;
        if (field == 2) changed.exchangeMs += 1;
        if (field == 3) changed.side = changed.side == Side::Buy ? Side::Sell : Side::Buy;
        if (field == 4) changed.ordinal += 1;
        expectRefused(state, {changed}, Error::Conflict, 0);
    }
    // Within one batch, after bars have already closed in it: nothing leaks out.
    auto repeated = rows;
    repeated.insert(repeated.begin() + 22, rows[21]);
    expectRefused(make(Tick10, rows), repeated, Error::Duplicate, 22);
    auto unsorted = rows;
    std::swap(unsorted[21], unsorted[22]);
    unsorted[21].idGapProvenEmpty = unsorted[22].idGapProvenEmpty = true;
    unsorted[21].ordinal = 21; unsorted[22].ordinal = 22;
    expectRefused(make(Tick10, rows), unsorted, Error::OutOfOrder, 22);
    // After the caller trims the overlap the same state continues.
    ASSERT_EQ(state.append(Rev, std::span(rows).subspan(15)).error, Error::None);
    EXPECT_EQ(state.forming(), reference(rows, Tick10).forming);
}

TEST(EventCandleReducer, InvalidFieldsAndOverflowAreRefused) {
    const EventCandleRule large{Kind::Volume, Max};
    const Rows good{{10, 0, 0, 100, 5, Side::Buy}};
    for (int field = 0; field < 6; ++field) {
        auto row = good[0];
        if (field == 0) row.price = 0;
        if (field == 1) row.price = -1;
        if (field == 2) row.size = 0;
        if (field == 3) row.size = -5;
        if (field == 4) row.exchangeMs = -1;
        if (field == 5) row.side = Side(3);
        SCOPED_TRACE(field);
        expectRefused(make(large, good), {row}, Error::Invalid, 0);
    }
    auto state = make(large, good);
    ASSERT_EQ(state.append(Rev, good).error, Error::None);
    expectRefused(state, {{11, 1, 0, 100, Max - 4, Side::Sell}}, Error::Overflow, 0);
    const auto exact = state.append(Rev, Rows{{11, 1, 0, Max, Max - 5, Side::Sell}});
    ASSERT_EQ(exact.closed.size(), 1u);
    EXPECT_EQ(exact.closed[0].volume, Max);
    EXPECT_EQ(wide(exact.closed[0].notional), cpp_int(Max) * (Max - 5) + 500);

    const auto top = std::numeric_limits<uint64_t>::max();
    const Rows edge{{10, top, 0, 1, 1, Side::Buy}};
    expectRefused(make(Tick10, edge), edge, Error::Overflow, 0);
}

TEST(EventCandleReducer, WideNotionalCarries) {
    EventNotional n;
    cpp_int expected = 0;
    std::mt19937_64 random(3);
    for (int i = 0; i < 2'000; ++i) {
        const uint64_t a = random() >> (1 + random() % 40), b = random() >> (1 + random() % 40);
        n.add(a, b);
        expected += cpp_int(a) * b;
    }
    EXPECT_EQ(wide(n), expected);
    EXPECT_GT(n.high, 0u);
    EXPECT_DOUBLE_EQ(n.value(), expected.convert_to<double>());
}

TEST(EventCandleReducer, TiesAndInversionsHaveSafeDurations) {
    Rows tied, inverted;
    for (uint64_t i = 0; i < 10; ++i) {
        tied.push_back({i + 1, i, 5'000, 200, 2, Side::Buy});
        inverted.push_back({i + 1, i, 5'000 - int64_t(i) * 100, 200 + int64_t(i), 2, Side::Sell});
    }
    const auto bar = [](const Rows& rows) { return make(Tick10, rows).append(Rev, rows).closed.at(0); };
    const auto a = bar(tied), b = bar(inverted);
    EXPECT_EQ(a.durationMs(), 0u);
    EXPECT_FALSE(a.executionsPerSecond());
    EXPECT_DOUBLE_EQ(a.vwap(), 200);
    EXPECT_EQ(a.maxFillId, 1u);
    // Membership and OHLC follow id order even though the clock runs backwards.
    EXPECT_EQ(b.firstMs, 5'000);
    EXPECT_EQ(b.lastMs, 4'100);
    EXPECT_EQ(b.durationMs(), 900u);
    EXPECT_DOUBLE_EQ(b.executionsPerSecond().value(), 10.0 / 0.9);
    EXPECT_EQ(b.open, 200);
    EXPECT_EQ(b.close, 209);
    EXPECT_EQ(b.delta(), -20);
}

TEST(EventCandleReducer, VolumeKeepsTheWholeCrossingFill) {
    const Rows rows{{1, 0, 0, 10, 60, Side::Buy}, {2, 1, 1, 12, 75, Side::Sell}, {3, 2, 2, 11, 100, Side::Unknown},
                    {4, 3, 3, 11, 950, Side::Buy}, {5, 4, 4, 9, 99, Side::Buy}};
    auto reducer = make({Kind::Volume, 100}, rows);
    const auto bars = reducer.append(Rev, rows).closed;
    ASSERT_EQ(bars.size(), 3u);
    EXPECT_EQ(bars[0].volume, 135); // no carry of the extra 35
    EXPECT_EQ(bars[0].delta(), -15);
    EXPECT_EQ(bars[1].volume, 100); // closes on exact equality
    EXPECT_EQ(bars[1].unknown, 100);
    EXPECT_EQ(bars[2].volume, 950); // one bar, not nine
    EXPECT_EQ(bars[2].maxFillId, 4u);
    EXPECT_EQ(reducer.forming()->volume, 99);
}

TEST(EventCandleReducer, CorrectionRebuildsOnlyFromASafeCheckpoint) {
    // Revision 7 is missing one id at rank 57. Revision 8 restores it.
    Rows after;
    for (uint64_t i = 0; i < 100; ++i)
        after.push_back({500 + i, i, int64_t(i), 100 + int64_t(i % 7), 1 + int64_t(i % 5), Side::Sell});
    auto before = after;
    before.erase(before.begin() + 57);
    for (size_t i = 57; i < before.size(); ++i) before[i].ordinal = i;
    before[57].idGapProvenEmpty = true;
    const uint64_t changed = 557;

    auto live = make(Tick10, before);
    const auto prefix = live.append(Rev, std::span(before).first(45)).closed;
    const auto checkpoint = live;
    const auto stale = live.append(Rev, std::span(before).subspan(45)).closed;

    // Revisions never mix, in either direction.
    expectRefused(checkpoint, Rows(after.begin() + 45, after.end()), Error::WrongRevision, 0, Rev + 1);
    expectRefused(live, {}, Error::WrongRevision, 0, Rev - 1);
    EXPECT_FALSE(live.rebased(Rev + 1, changed));             // already past the correction
    EXPECT_FALSE(checkpoint.rebased(Rev + 1, 544));           // its own last id changed
    EXPECT_FALSE(checkpoint.rebased(Rev, changed));           // not newer
    EXPECT_FALSE(make(Tick10, before).rebased(Rev + 1, 500)); // the pinned origin changed

    auto rebuilt = checkpoint.rebased(Rev + 1, changed).value();
    EXPECT_EQ(rebuilt.revision(), Rev + 1);
    expectRefused(rebuilt, Rows(before.begin() + 45, before.end()), Error::WrongRevision, 0);
    const auto suffix = rebuilt.append(Rev + 1, std::span(after).subspan(45)).closed;
    auto bars = prefix;
    bars.insert(bars.end(), suffix.begin(), suffix.end());
    EXPECT_EQ(bars, reference(after, Tick10).closed);
    EXPECT_EQ(suffix.front(), stale.front()); // the bar before the correction is unchanged
    EXPECT_NE(suffix[1], stale[1]);
}
} // namespace
