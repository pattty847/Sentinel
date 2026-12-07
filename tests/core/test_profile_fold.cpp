#include "ProfileTestHelpers.hpp"
#include <gtest/gtest.h>
#include <bit>

using namespace profile_test;
namespace {
std::vector<Slab> variedSlabs() {
    std::vector<Slab> out;
    for (int i = 0; i < 8; ++i) {
        const auto state = i == 5 ? MinuteState::Unrecorded : i == 7 ? MinuteState::Live : MinuteState::Complete;
        std::vector<PrintRow> rows;
        if (i != 5) rows = {{95 + i, 9'007'199'254'740'993LL + i, 0}, {110 + i, 0, i + 7}};
        out.push_back(slab(i * DefaultPeriodLen, rows, DefaultPeriodLen, i == 5 ? 0 : i + 1, 90 + i, state));
    }
    return out;
}
Profile slice(const std::vector<Slab>& slabs, int lo, int hi) {
    return foldValues(grid(), {lo * DefaultPeriodLen, hi * DefaultPeriodLen}, slabs);
}
// A canonical bit stream of every public field, excluding object padding and
// vector addresses. Integer data above 2^53 must survive all grouping choices.
std::vector<uint64_t> bits(const Profile& profile) {
    const auto& p = profile.data();
    std::vector<uint64_t> out;
    const auto integer = [&](int64_t n) { out.push_back(std::bit_cast<uint64_t>(n)); };
    const auto range = [&](const std::optional<RowRange>& r) {
        out.push_back(r.has_value());
        if (r) { integer(r->lowRow); integer(r->highRow); }
    };
    out.push_back(p.grid.symbol.size());
    for (unsigned char c : p.grid.symbol) out.push_back(c);
    for (auto n : {p.grid.profileTick, p.grid.priceScale, p.grid.baseScale, p.spec.t0, p.spec.t1,
                   p.spec.periodLen, p.unlocatedVolume, p.coverage.complete, p.coverage.unrecorded, p.coverage.live, p.coverage.partial})
        integer(n);
    range(p.extent);
    for (const auto* array : {&p.timeCount, &p.buy, &p.sell}) {
        out.push_back(array->size());
        for (auto n : *array) integer(n);
    }
    out.push_back(p.firstHour.size());
    for (const auto& r : p.firstHour) range(r);
    out.push_back(p.revisions.size());
    for (const auto& r : p.revisions) { integer(r.periodStart); integer(r.periodLen); out.push_back(r.revision); }
    return out;
}
} // namespace

TEST(ProfileFold, AssociativeAndSplitMergeIdentityBitForBit) {
    const auto slabs = variedSlabs();
    const auto whole = slice(slabs, 0, 8);
    const auto expectedBits = bits(whole);
    EXPECT_EQ(whole.data().buy.front(), 9'007'199'254'740'993LL);
    EXPECT_EQ(whole.data().coverage, (Coverage{90, 15, 15}));
    EXPECT_EQ(whole.data().unlocatedVolume, 30);
    ASSERT_EQ(whole.data().revisions.size(), 8u);
    EXPECT_EQ(whole.data().revisions.front(), (SlabRevision{0, DefaultPeriodLen, 90}));
    EXPECT_EQ(whole.data().revisions.back(), (SlabRevision{7 * DefaultPeriodLen, DefaultPeriodLen, 97}));
    for (int i = 0; i <= 8; ++i) {
        EXPECT_EQ(bits(merge(slice(slabs, 0, i), slice(slabs, i, 8))), expectedBits) << i;
        for (int j = i; j <= 8; ++j) {
            const auto a = slice(slabs, 0, i), b = slice(slabs, i, j), c = slice(slabs, j, 8);
            EXPECT_EQ(bits(merge(merge(a, b), c)), expectedBits) << i << "," << j;
            EXPECT_EQ(bits(merge(a, merge(b, c))), expectedBits) << i << "," << j;
        }
    }
    auto reversed = slabs;
    std::reverse(reversed.begin(), reversed.end());
    EXPECT_EQ(bits(slice(reversed, 0, 8)), expectedBits);
}

TEST(ProfileFold, StatisticsAreIdenticalForEveryPartitionAndMeasure) {
    const auto slabs = variedSlabs();
    const auto whole = slice(slabs, 0, 8);
    for (const auto measure : {Measure::Time, Measure::Volume}) {
        const auto expected = statistics(whole, measure);
        EXPECT_EQ(expected.initialBalance, (RowRange{95, 113}));
        EXPECT_TRUE(expected.coverage.hasHoles());
        EXPECT_TRUE(expected.coverage.building());
        for (int i = 0; i <= 8; ++i)
            for (int j = i; j <= 8; ++j) {
                const auto a = slice(slabs, 0, i), b = slice(slabs, i, j), c = slice(slabs, j, 8);
                EXPECT_EQ(statistics(merge(a, merge(b, c)), measure), expected) << i << "," << j;
                EXPECT_EQ(statistics(merge(merge(a, b), c), measure), expected) << i << "," << j;
            }
    }
}

TEST(ProfileFold, DstLengthRangesFoldAsOrdinaryMilliseconds) {
    // Off UTC midnight by 5:45; the engine receives no zone or session type.
    const int64_t start = 20'000LL * 86'400'000 + 5 * HourMs + 45 * MinuteMs;
    for (int hours : {23, 25}) {
        const auto end = start + hours * HourMs;
        std::vector<Slab> slabs;
        for (int64_t t = start; t < end; t += DefaultPeriodLen)
            slabs.push_back(slab(t, {{100, 1, 0}, {102, 0, 2}}));
        const auto full = foldValues(grid(), {start, end}, slabs);
        const auto n = hours * 4;
        EXPECT_EQ(full.data().timeCount, (std::vector<int64_t>{n, n, n}));
        EXPECT_EQ(full.data().buy, (std::vector<int64_t>{n, 0, 0}));
        EXPECT_EQ(full.data().coverage.complete, hours * 60);
        EXPECT_EQ(statistics(full, Measure::Time).total, 3 * n);
        const auto cut = start + 12 * HourMs;
        EXPECT_EQ(bits(merge(foldValues(grid(), {start, cut}, slabs), foldValues(grid(), {cut, end}, slabs))), bits(full));
    }
}

TEST(ProfileFold, ShortLastPeriodAndOffGridAnchorAreExplicit) {
    const int64_t start = -17 * MinuteMs;
    std::vector<Slab> slabs{slab(start, {{100, 1, 0}}), slab(start + DefaultPeriodLen, {{105, 2, 0}}, 7 * MinuteMs)};
    const ProfileSpec spec{start, start + 22 * MinuteMs};
    const auto whole = foldValues(grid(), spec, slabs);
    EXPECT_EQ(whole.data().coverage.complete, 22);
    EXPECT_EQ(whole.data().revisions.back().periodLen, 7 * MinuteMs);
    EXPECT_EQ(merge(foldValues(grid(), {start, start + DefaultPeriodLen}, slabs),
                    foldValues(grid(), {start + DefaultPeriodLen, spec.t1}, slabs)), whole);
    EXPECT_THROW(foldValues(grid(), {start + MinuteMs, spec.t1}, slabs), std::invalid_argument);
    const auto tail = slab(spec.t1, {{106, 1, 0}});
    const auto b = foldValues(grid(), {spec.t1, spec.t1 + DefaultPeriodLen}, std::span(&tail, 1));
    EXPECT_THROW(merge(whole, b), std::invalid_argument) << "rebuild the cut period before merging";
}

TEST(ProfileFold, RefusesGapsDuplicatesMixedGridsOverlapAndOverflow) {
    auto slabs = variedSlabs();
    EXPECT_THROW(foldValues(grid(), {1, DefaultPeriodLen}, slabs), std::invalid_argument);
    EXPECT_THROW(foldValues(grid(), {0, DefaultPeriodLen, 0}, slabs), std::invalid_argument);
    EXPECT_THROW(foldValues(grid(), {DefaultPeriodLen, 0}, slabs), std::invalid_argument);
    EXPECT_THROW(foldValues(grid(500), {0, 8 * DefaultPeriodLen}, slabs), std::invalid_argument);
    EXPECT_THROW(merge(slice(slabs, 0, 2), slice(slabs, 1, 3)), std::invalid_argument);
    EXPECT_THROW(merge(slice(slabs, 0, 1), slice(slabs, 2, 3)), std::invalid_argument);
    slabs.pop_back();
    EXPECT_THROW(slice(slabs, 0, 8), std::invalid_argument);
    slabs.push_back(slabs.front());
    EXPECT_THROW(slice(slabs, 0, 7), std::invalid_argument);
    slabs = {slab(0, {{100, INT64_MAX, 0}}), slab(DefaultPeriodLen, {{200, 1, 0}})};
    EXPECT_THROW(slice(slabs, 0, 2), std::overflow_error);
    EXPECT_THROW(merge(slice(slabs, 0, 1), slice(slabs, 1, 2)), std::overflow_error);
}

TEST(ProfileFold, BorrowsNoncontiguousSlabsFromSeveralCachedLattices) {
    // A cache may hold the UTC lattice and a second, off-grid lattice at once.
    const auto first = slab(0, {{100, 3, 0}});
    const auto other = slab(MinuteMs, {{105, 7, 0}});
    const auto second = slab(DefaultPeriodLen, {{110, 0, 5}});
    const Slab* selected[] = {&second, &first};
    const auto p = sentinel::profile::fold(grid(), {0, 2 * DefaultPeriodLen}, selected);
    EXPECT_EQ(p, foldValues(grid(), {0, 2 * DefaultPeriodLen}, std::vector<Slab>{first, second}));
    const Slab* offGrid[] = {&other};
    EXPECT_EQ(statistics(sentinel::profile::fold(grid(), {MinuteMs, MinuteMs + DefaultPeriodLen}, offGrid),
                         Measure::Volume).total, 7);
    const Slab* nulls[] = {nullptr};
    EXPECT_THROW(sentinel::profile::fold(grid(), {0, DefaultPeriodLen}, nulls), std::invalid_argument);
}
