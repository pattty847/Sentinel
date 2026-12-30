// Synthetic BTC fills only. The reference collects every version seen in the
// page prefix, orders by numeric id and computes each requested bucket afresh.
#include "marketdata/ExecutionRunStore.hpp"
#include <gtest/gtest.h>
#include <algorithm>
#include <array>
#include <limits>
#include <numeric>
#include <random>
#include <span>

namespace {
using namespace sentinel::marketdata;
using sentinel::flow::Side;
using Store = ExecutionRunStore;
using Session = Store::Session;
using Result = Store::Result;
using Range = Store::IdRange;
using Fills = std::vector<ExecutionFill>;
constexpr Session Live{5, 17};
constexpr TickBounds LiveEdge{.live = true};
constexpr auto MaxId = std::numeric_limits<uint64_t>::max();
constexpr auto Max = std::numeric_limits<int64_t>::max();
constexpr std::array<uint32_t, 3> Widths{10, 100, 1000};

ExecutionFill fill(uint64_t id) {
    // Ties and exchange time inversions must not reorder prints.
    return {id, 1'800'000'000'000 - int64_t(id % 23), 8'000'000 + int64_t(id % 137),
            1 + int64_t(id % 41), id % 2 ? Side::Buy : Side::Sell};
}

Store started() {
    Store store;
    EXPECT_TRUE(store.reset(Live));
    return store;
}

TickSlot reference(std::span<const ExecutionFill> seen, uint32_t n, uint64_t key) {
    TickSlot out;
    out.key = key;
    out.expected = n;
    Fills ordered;
    uint64_t newest = 0;
    for (const auto& e : seen) {
        newest = std::max(newest, e.id);
        if (e.id / n == key) ordered.push_back(e);
    }
    std::sort(ordered.begin(), ordered.end(), [](const auto& a, const auto& b) { return a.id < b.id; });
    Fills valid;
    for (auto i = ordered.begin(); i != ordered.end();) {
        const auto next = std::find_if(i, ordered.end(), [&](const auto& e) { return e.id != i->id; });
        if (std::all_of(i, next, [&](const auto& e) { return e == *i; })) valid.push_back(*i);
        else ++out.conflicts;
        i = next;
    }
    out.observed = uint32_t(valid.size());
    if (!valid.empty()) {
        const auto& first = valid.front();
        const auto& last = valid.back();
        const auto [low, high] = std::minmax_element(valid.begin(), valid.end(),
            [](const auto& a, const auto& b) { return a.price < b.price; });
        out.prices = TickSlot::Prices{first.id, last.id, first.exchangeMs, first.price,
                                     high->price, low->price, last.price};
        out.firstPresent = first.id % n == 0;
        out.lastPresent = last.id % n == n - 1;
        out.volume = std::accumulate(valid.begin(), valid.end(), int64_t{0},
                                     [](int64_t sum, const auto& e) { return sum + e.size; });
    }
    if (out.conflicts) out.coverage = TickCoverage::Conflict;
    else if (valid.size() == n) out.coverage = TickCoverage::Complete;
    else if (!valid.empty()) {
        bool prefix = valid.back().id == newest && newest < MaxId;
        for (size_t i = 0; i < valid.size(); ++i) prefix &= valid[i].id % n == i;
        out.coverage = prefix ? TickCoverage::Forming : TickCoverage::Incomplete;
    }
    return out;
}

TEST(ExecutionRunStore, IdOrderWinsOverPageOrderAndExchangeTime) {
    auto store = started();
    for (const auto id : {106u, 100u, 108u, 101u, 109u, 103u, 104u, 102u, 107u, 105u})
        ASSERT_EQ(store.insert(Live, fill(id)).result, Result::Inserted);
    const auto slot = store.slot(Live, 10, 10, LiveEdge).value();
    ASSERT_TRUE(slot.complete());
    ASSERT_TRUE(slot.prices);
    EXPECT_EQ(slot.prices->open, fill(100).price);
    EXPECT_EQ(slot.prices->close, fill(109).price);
    EXPECT_EQ(slot.prices->firstMs, fill(100).exchangeMs);
    EXPECT_GT(slot.prices->firstMs, fill(109).exchangeMs);
    EXPECT_EQ(slot.observed, 10u);
    EXPECT_TRUE(slot.firstPresent);
    EXPECT_TRUE(slot.lastPresent);
}

TEST(ExecutionRunStore, ArbitraryPermutationsAndPageSplitsMatchIndependentReference) {
    std::mt19937_64 random(627);
    for (const auto n : Widths) {
        Fills input;
        for (uint64_t id = 4 * n; id < 11 * n + n / 2; ++id) {
            const auto key = id / n, offset = id % n;
            if (key == 7 || (key == 5 && (offset == 0 || offset == n - 1)) ||
                (key == 6 && offset == n / 2) || (key == 9 && random() % 7 == 0))
                continue;
            input.push_back(fill(id));
            if (id % 13 == 0) input.push_back(fill(id));
            if (key == 8 && offset == 1) {
                auto disagreement = fill(id);
                ++disagreement.price;
                input.push_back(disagreement);
            }
        }
        for (int run = 0; run < 8; ++run) {
            if (run == 1) std::reverse(input.begin(), input.end());
            if (run > 1) std::shuffle(input.begin(), input.end(), random);
            auto store = started();
            for (size_t at = 0; at < input.size();) {
                const size_t page = run == 0 ? input.size() : 1 + random() % (n + 1);
                const size_t end = std::min(at + page, input.size());
                for (; at < end; ++at) {
                    const auto update = store.insert(Live, input[at]);
                    ASSERT_TRUE(update.changed() || update.result == Result::Duplicate ||
                                update.result == Result::Quarantined);
                    ASSERT_FALSE(update.evicted);
                }
                SCOPED_TRACE(testing::Message() << n << "T run " << run << " prefix " << end);
                for (uint64_t key = 4; key <= 11; ++key) {
                    SCOPED_TRACE(key);
                    EXPECT_EQ(store.slot(Live, n, key, LiveEdge), reference(std::span(input).first(end), n, key));
                }
            }
        }
    }
}

TEST(ExecutionRunStore, LateRepairsKeepLaterSlotsFixedAcrossEveryBoundary) {
    constexpr uint64_t first = 1'000;
    for (const auto n : Widths) {
        SCOPED_TRACE(n);
        const auto key = first / n;
        const auto interior = first + 4 * n + n / 2;
        const std::vector<Range> holes{{first, first}, {first + 2 * n - 1, first + 2 * n + 2},
                                       {first + 3 * n, first + 4 * n - 1}, {interior, interior}};
        auto store = started();
        Fills initial, late;
        for (uint64_t id = first; id < first + 6 * n; ++id) {
            const bool missing = std::any_of(holes.begin(), holes.end(),
                [id](Range gap) { return gap.first <= id && id <= gap.last; });
            if (missing) {
                late.push_back(fill(id));
                continue;
            }
            initial.push_back(fill(id));
            ASSERT_EQ(store.insert(Live, initial.back()).result, Result::Inserted);
        }
        EXPECT_EQ(store.gaps(Live, {first, first + 6 * n - 1}), holes);
        EXPECT_EQ(store.find(Live, interior - 1), fill(interior - 1));
        EXPECT_FALSE(store.find(Live, interior));
        EXPECT_EQ(store.find(Live, interior + 1), fill(interior + 1));
        EXPECT_FALSE(store.slot(Live, n, key)->firstPresent);
        EXPECT_FALSE(store.slot(Live, n, key + 1)->lastPresent);
        EXPECT_FALSE(store.slot(Live, n, key + 2)->firstPresent);
        const auto empty = store.slot(Live, n, key + 3).value();
        EXPECT_EQ(empty.coverage, TickCoverage::Unavailable);
        EXPECT_EQ(empty.observed, 0u);
        EXPECT_EQ(empty.volume, 0);
        EXPECT_FALSE(empty.prices);
        const auto later = store.slot(Live, n, key + 5, LiveEdge).value();
        ASSERT_TRUE(later.complete());
        for (auto k = key; k <= key + 5; ++k)
            EXPECT_EQ(store.slot(Live, n, k, LiveEdge), reference(initial, n, k));

        // Repair a whole slot, both borders of a multi-slot hole and the open
        // of the oldest bar, without re-keying or rebuilding the later bar.
        for (auto it = late.rbegin(); it != late.rend(); ++it) {
            ASSERT_EQ(store.insert(Live, *it).result, Result::Inserted);
            ASSERT_EQ(store.slot(Live, n, key + 5, LiveEdge), later);
        }
        initial.insert(initial.end(), late.begin(), late.end());
        ASSERT_TRUE(store.gaps(Live, {first, first + 6 * n - 1})->empty());
        EXPECT_EQ(store.find(Live, interior), fill(interior));
        for (auto k = key; k <= key + 5; ++k) {
            const auto actual = store.slot(Live, n, k, LiveEdge).value();
            EXPECT_TRUE(actual.complete());
            EXPECT_EQ(actual, reference(initial, n, k));
        }
    }
}

TEST(ExecutionRunStore, OnlyALiveContiguousPrefixIsForming) {
    auto store = started();
    for (const auto id : {1000u, 1001u, 1002u}) store.insert(Live, fill(id));
    const auto coverage = [&](TickBounds bounds) { return store.slot(Live, 10, 100, bounds)->coverage; };
    EXPECT_EQ(coverage({}), TickCoverage::Incomplete); // no live evidence
    EXPECT_EQ(coverage({.loadingAfter = 1002}), TickCoverage::Loading);
    EXPECT_EQ(coverage(LiveEdge), TickCoverage::Forming);
    store.insert(Live, fill(1004));
    EXPECT_EQ(coverage(LiveEdge), TickCoverage::Incomplete);
    EXPECT_EQ(coverage({.loadingAfter = 1004}), TickCoverage::Incomplete);
    store.insert(Live, fill(1003));
    EXPECT_EQ(coverage(LiveEdge), TickCoverage::Forming);
    store.insert(Live, fill(1010));
    EXPECT_EQ(coverage(LiveEdge), TickCoverage::Incomplete);
    EXPECT_EQ(store.slot(Live, 10, 101, LiveEdge)->coverage, TickCoverage::Forming);
    EXPECT_EQ(store.slot(Live, 100, 10, LiveEdge)->coverage, TickCoverage::Incomplete);
    for (uint64_t id = 1005; id < 1010; ++id) store.insert(Live, fill(id));
    EXPECT_EQ(coverage(LiveEdge), TickCoverage::Complete);
    EXPECT_EQ(store.slot(Live, 100, 10, LiveEdge)->coverage, TickCoverage::Forming);
}

TEST(ExecutionRunStore, LoadingEdgesAreExplicitAndNeverHideInteriorHoles) {
    auto store = started();
    const TickBounds loading{.loadingBefore = 103, .loadingAfter = 127};
    for (uint64_t id = 103; id <= 127; ++id)
        if (id != 105 && id / 10 != 11) store.insert(Live, fill(id));
    const auto at = [&](uint64_t key, TickBounds bounds) { return store.slot(Live, 10, key, bounds).value(); };
    EXPECT_EQ(at(9, loading).coverage, TickCoverage::Loading);
    EXPECT_EQ(at(10, loading).coverage, TickCoverage::Incomplete);
    EXPECT_EQ(at(11, loading).coverage, TickCoverage::Unavailable);
    EXPECT_EQ(at(12, loading).coverage, TickCoverage::Loading);
    EXPECT_EQ(at(13, loading).coverage, TickCoverage::Loading);
    EXPECT_EQ(at(9, {}).coverage, TickCoverage::Unavailable);
    EXPECT_EQ(at(12, {}).coverage, TickCoverage::Incomplete);
    ASSERT_EQ(store.insert(Live, fill(105)).result, Result::Inserted);
    EXPECT_EQ(at(10, loading).coverage, TickCoverage::Loading);
    EXPECT_EQ(at(10, {}).coverage, TickCoverage::Incomplete);
    EXPECT_EQ(at(10, loading).prices, at(10, {}).prices);
    EXPECT_EQ(at(10, loading).volume, at(10, {}).volume);
    EXPECT_FALSE(at(10, loading).firstPresent);
    EXPECT_TRUE(at(10, loading).lastPresent);
    EXPECT_EQ(store.slot(Live, 100, 1, loading)->coverage, TickCoverage::Incomplete);
    for (uint64_t id = 110; id < 120; ++id) store.insert(Live, fill(id));
    EXPECT_EQ(store.slot(Live, 100, 1, loading)->coverage, TickCoverage::Loading);
    EXPECT_EQ(store.slot(Live, 100, 1, {.loadingBefore = 103, .live = true})->coverage, TickCoverage::Loading);
    EXPECT_EQ(store.slot(Live, 100, 1, LiveEdge)->coverage, TickCoverage::Incomplete);
    EXPECT_FALSE(store.slot(Live, 10, 10, {.loadingBefore = 103, .loadingAfter = 102}));
    EXPECT_FALSE(store.slot(Live, 10, 10, {.loadingAfter = 127, .live = true}));
}

TEST(ExecutionRunStore, ConflictsWithdrawPricesAndVolumeUntilReset) {
    auto store = started();
    Fills input;
    for (uint64_t id = 1000; id <= 1009; ++id) {
        input.push_back(fill(id));
        ASSERT_EQ(store.insert(Live, input.back()).result, Result::Inserted);
        EXPECT_EQ(store.insert(Live, input.back()).result, Result::Duplicate);
    }
    ASSERT_TRUE(store.slot(Live, 10, 100)->complete());
    for (const auto id : {1000u, 1009u, 1005u, 1004u, 1001u, 1002u, 1003u, 1006u, 1007u, 1008u}) {
        auto changed = fill(id);
        switch (id % 4) {
        case 0: ++changed.price; break;
        case 1: ++changed.size; break;
        case 2: ++changed.exchangeMs; break;
        case 3: changed.side = Side::Sell; break; // odd ids start as Buy
        }
        input.push_back(changed);
        const auto update = store.insert(Live, changed);
        ASSERT_EQ(update.result, Result::Conflict);
        ASSERT_TRUE(update.changed());
        EXPECT_EQ(store.insert(Live, fill(id)).result, Result::Quarantined);
        EXPECT_EQ(store.insert(Live, changed).result, Result::Quarantined);
        EXPECT_EQ(store.retained(), 10u);
        EXPECT_FALSE(store.find(Live, id));
        for (const auto n : Widths) {
            const auto slot = store.slot(Live, n, 1000 / n, LiveEdge).value();
            EXPECT_EQ(slot.coverage, TickCoverage::Conflict);
            EXPECT_FALSE(slot.complete());
            EXPECT_EQ(slot, reference(input, n, 1000 / n));
        }
    }
    const auto empty = store.slot(Live, 10, 100).value();
    EXPECT_FALSE(empty.prices);
    EXPECT_EQ(empty.volume, 0);
    EXPECT_EQ(empty.observed, 0u);
    EXPECT_EQ(empty.conflicts, 10u);
    EXPECT_TRUE(store.gaps(Live, {1000, 1009})->empty());
    ASSERT_TRUE(store.reset({5, 18}));
    EXPECT_EQ(store.insert({5, 18}, fill(1000)).result, Result::Inserted);
}

TEST(ExecutionRunStore, RejectsStalePagesAndStopsOnExplicitDiscontinuity) {
    Store store;
    EXPECT_EQ(store.insert(Live, fill(11)).result, Result::Stale);
    ASSERT_TRUE(store.reset(Live));
    ASSERT_EQ(store.insert(Live, fill(1'000'000)).result, Result::Inserted);
    ASSERT_EQ(store.insert(Live, fill(20)).result, Result::Inserted); // no reset heuristic
    for (Session other : {Session{4, MaxId}, Session{5, 16}, Session{5, 18}, Session{6, 0}}) {
        EXPECT_EQ(store.insert(other, fill(1'000'001)).result, Result::Stale);
        EXPECT_FALSE(store.pin(other, Range{1, 20}));
        EXPECT_FALSE(store.slot(other, 10, 2));
        EXPECT_FALSE(store.gaps(other, {1, 20}));
        EXPECT_FALSE(store.latestId(other));
        EXPECT_FALSE(store.find(other, 20));
        EXPECT_FALSE(store.invalidate(other));
    }
    EXPECT_FALSE(store.reset({4, MaxId}));
    EXPECT_FALSE(store.reset(Live));
    EXPECT_EQ(store.retained(), 2u);
    EXPECT_EQ(store.latestId(Live), 1'000'000u);
    ASSERT_TRUE(store.invalidate(Live));
    EXPECT_EQ(store.retained(), 0u);
    EXPECT_FALSE(store.slot(Live, 10, 2));
    EXPECT_EQ(store.insert(Live, fill(22)).result, Result::Stale);
    EXPECT_FALSE(store.reset(Live));
    ASSERT_TRUE(store.reset({5, 18}));
    EXPECT_EQ(store.insert(Live, fill(23)).result, Result::Stale);
    EXPECT_EQ(store.insert({5, 18}, fill(22)).result, Result::Inserted);
    ASSERT_TRUE(store.reset({6, 0}));
    EXPECT_EQ(store.retained(), 0u);
    EXPECT_FALSE(store.reset({5, MaxId}));
    EXPECT_EQ(store.insert({6, 0}, fill(22)).result, Result::Inserted);
}

TEST(ExecutionRunStore, InvalidRecordsCannotMoveTheWindowOrQuarantineAnId) {
    auto store = started();
    const auto good = fill(19);
    ASSERT_EQ(store.insert(Live, good).result, Result::Inserted);
    const auto before = store.slot(Live, 10, 1);
    for (int i = 0; i < 9; ++i) {
        auto row = good;
        if (i == 0) row.price = 0;
        if (i == 1) row.price = -1;
        if (i == 2) row.size = 0;
        if (i == 3) row.size = -1;
        if (i == 4) row.exchangeMs = -1;
        if (i == 5) row.side = Side::Unknown;
        if (i == 6) row.side = Side(255);
        if (i == 7) row.count = 0;
        if (i == 8) row.count = 2;
        EXPECT_EQ(store.insert(Live, row).result, Result::Invalid);
        row.id = MaxId;
        EXPECT_EQ(store.insert(Live, row).result, Result::Invalid);
    }
    EXPECT_EQ(store.latestId(Live), good.id);
    EXPECT_EQ(store.retained(), 1u);
    EXPECT_EQ(store.slot(Live, 10, 1), before);
    for (const auto n : {0u, 1u, 9u, 11u, 50u, 1001u, UINT32_MAX})
        EXPECT_FALSE(store.slot(Live, n, 1));
}

TEST(ExecutionRunStore, CheckedVolumeIsSharedByAllWidthsAndFreedOnConflict) {
    auto store = started();
    const ExecutionFill big{100, 0, Max, Max - 5, Side::Sell};
    const ExecutionFill small{101, Max, 1, 5, Side::Buy};
    ASSERT_EQ(store.insert(Live, big).result, Result::Inserted);
    ASSERT_EQ(store.insert(Live, small).result, Result::Inserted);
    EXPECT_EQ(store.insert(Live, big).result, Result::Duplicate);
    for (const auto n : Widths) EXPECT_EQ(store.slot(Live, n, 100 / n)->volume, Max);
    for (const auto id : {102u, 110u, 999u}) {
        const auto failed = store.insert(Live, fill(id));
        EXPECT_EQ(failed.result, Result::Overflow);
        EXPECT_FALSE(failed.changed());
        EXPECT_FALSE(failed.evicted);
    }
    EXPECT_EQ(store.latestId(Live), 101u);
    EXPECT_EQ(store.retained(), 2u);
    auto changed = big;
    ++changed.size;
    ASSERT_EQ(store.insert(Live, changed).result, Result::Conflict);
    EXPECT_EQ(store.slot(Live, 1000, 0)->volume, 5);
    EXPECT_EQ(store.insert(Live, fill(999)).result, Result::Inserted);
    EXPECT_EQ(store.insert(Live, {1000, 1, 1, Max, Side::Buy}).result, Result::Inserted);
    EXPECT_EQ(store.slot(Live, 1000, 1)->volume, Max);
}

TEST(ExecutionRunStore, SparseHolesAndTerminalUint64BucketsNeverWrap) {
    auto store = started();
    const Range domain{0, MaxId};
    EXPECT_EQ(store.gaps(Live, domain), std::vector<Range>{domain});
    EXPECT_FALSE(store.gaps(Live, {MaxId, 0}));
    EXPECT_FALSE(store.pin(Live, domain));
    EXPECT_FALSE(store.pin(Live, Range{7, 6}));
    ASSERT_EQ(store.insert(Live, fill(MaxId)).result, Result::Inserted);
    ASSERT_EQ(store.insert(Live, fill(0)).result, Result::Inserted);
    EXPECT_EQ(store.retained(), 2u);
    EXPECT_EQ(store.gaps(Live, domain), (std::vector<Range>{{1, MaxId - 1}}));
    EXPECT_TRUE(store.gaps(Live, {MaxId, MaxId})->empty());
    EXPECT_TRUE(store.gaps(Live, {0, 0})->empty());
    for (const auto n : Widths) {
        EXPECT_EQ(store.slot(Live, n, 0, LiveEdge)->coverage, TickCoverage::Incomplete);
        EXPECT_FALSE(store.slot(Live, n, MaxId / n + 1));
        EXPECT_FALSE(store.slot(Live, n, MaxId));
        const auto missing = store.slot(Live, n, MaxId / n / 2, LiveEdge).value();
        EXPECT_EQ(missing.coverage, TickCoverage::Unavailable);
        EXPECT_FALSE(missing.prices);
    }
    const auto first = MaxId - MaxId % 1000;
    for (auto id = first; id < MaxId; ++id)
        ASSERT_EQ(store.insert(Live, fill(id)).result, Result::Inserted);
    for (const auto n : Widths) {
        const auto terminal = store.slot(Live, n, MaxId / n, LiveEdge).value();
        ASSERT_TRUE(terminal.prices);
        EXPECT_TRUE(terminal.firstPresent);
        EXPECT_FALSE(terminal.lastPresent);
        EXPECT_EQ(terminal.prices->lastId, MaxId);
        EXPECT_EQ(terminal.observed, MaxId % n + 1);
        EXPECT_EQ(terminal.coverage, TickCoverage::Incomplete);
    }
    EXPECT_TRUE(store.gaps(Live, {first, MaxId})->empty());
    EXPECT_EQ(store.gaps(Live, {1, MaxId}), (std::vector<Range>{{1, first - 1}}));
}

TEST(ExecutionRunStore, DetachedHistorySurvivesMoreThan48000LiveTenTickSlots) {
    auto store = started();
    for (uint64_t id = 0; id < Store::MaxRecords; ++id)
        ASSERT_EQ(store.insert(Live, fill(id)).result, Result::Inserted);
    ASSERT_EQ(store.retained(), Store::MaxRecords);
    ASSERT_TRUE(store.pin(Live, Range{0, 199'999})); // 200 full 1000T slots
    std::vector<TickSlot> detached;
    for (uint64_t key = 0; key < 200; ++key) {
        detached.push_back(store.slot(Live, 1000, key, LiveEdge).value());
        ASSERT_TRUE(detached.back().complete());
    }
    uint64_t evictions = 0;
    constexpr uint64_t end = 740'000; // 49,000 more live 10T slots
    for (uint64_t id = Store::MaxRecords; id < end; ++id) {
        const auto update = store.insert(Live, fill(id));
        ASSERT_EQ(update.result, Result::Inserted);
        ASSERT_LE(store.retained(), Store::MaxRecords);
        if (update.evicted) {
            ASSERT_EQ(update.evicted, (Range{id - 50'000, id - 49'001}));
            ++evictions;
        }
        if (id % 10 == 9) ASSERT_TRUE(store.slot(Live, 10, id / 10, LiveEdge)->complete());
    }
    EXPECT_EQ(evictions, 490u);
    EXPECT_EQ(store.retained(), Store::MaxRecords);
    EXPECT_EQ(store.latestId(Live), end - 1);
    for (size_t key = 0; key < detached.size(); ++key)
        EXPECT_EQ(store.slot(Live, 1000, key, LiveEdge), detached[key]);
    EXPECT_EQ(store.gaps(Live, {0, end - 1}), (std::vector<Range>{{200'000, end - 50'001}}));
    EXPECT_EQ(store.insert(Live, fill(200'000)).result, Result::OutsideWindow);
    EXPECT_FALSE(store.slot(Live, 1000, 200)->prices);
    EXPECT_FALSE(store.find(Live, 200'000));
    // Moving the detached view lets history reload, evicting the oldest
    // formerly protected block, while the current live slot stays put.
    ASSERT_TRUE(store.pin(Live, Range{200'000, 200'999}));
    EXPECT_EQ(store.insert(Live, fill(200'000)).evicted, (Range{0, 999}));
    for (uint64_t id = 200'001; id < 201'000; ++id)
        ASSERT_EQ(store.insert(Live, fill(id)).result, Result::Inserted);
    EXPECT_TRUE(store.slot(Live, 1000, 200)->complete());
    EXPECT_TRUE(store.slot(Live, 10, (end - 1) / 10)->complete());
    ASSERT_TRUE(store.pin(Live, std::nullopt));
    EXPECT_EQ(store.insert(Live, fill(end)).evicted, (Range{1000, 1999}));
}

TEST(ExecutionRunStore, QuarantineCountsTowardCapacityAndCannotDisplaceTheLiveTail) {
    auto store = started();
    // Pin the largest admissible view. Rejected changes leave it intact.
    ASSERT_TRUE(store.pin(Live, Range{1, 248'000}));
    ASSERT_FALSE(store.pin(Live, Range{1, 249'000}));
    for (uint64_t id = 0; id < Store::MaxRecords; ++id) {
        auto original = fill(id);
        ASSERT_EQ(store.insert(Live, original).result, Result::Inserted);
        ++original.price;
        ASSERT_EQ(store.insert(Live, original).result, Result::Conflict);
    }
    EXPECT_EQ(store.retained(), Store::MaxRecords);
    const auto update = store.insert(Live, fill(MaxId));
    EXPECT_EQ(update.evicted, (Range{249'000, 249'999}));
    EXPECT_EQ(store.retained(), Store::MaxRecords - 999);
    EXPECT_EQ(store.insert(Live, fill(249'999)).result, Result::OutsideWindow);
    EXPECT_EQ(store.insert(Live, fill(0)).result, Result::Quarantined);
    EXPECT_EQ(store.slot(Live, 1000, 248)->conflicts, 1000u);
    EXPECT_EQ(store.latestId(Live), MaxId);
    ASSERT_TRUE(store.pin(Live, Range{249'999, 249'999}));
    EXPECT_EQ(store.insert(Live, fill(249'999)).result, Result::Inserted);
    EXPECT_EQ(store.latestId(Live), MaxId);
}

} // namespace
