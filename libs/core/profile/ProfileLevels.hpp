#pragma once
// Naked levels: a profile's POC (or VAH/VAL) price carried right from the profile's end until
// the first later minute whose traded range [low, high] contains that price (inclusive). The
// level's price is the one drawn and labelled: POC at its row's centre, VAH at its row's top
// edge, VAL at its row's bottom edge (levelPrice2). The test uses each minute's exact traded
// low/high, never row membership. The scan reads only slabs the caller already holds (minute
// prices and minute coverage), never a summary or a fetch. A minute that is not known
// (unrecorded, partially recorded with no recorded trade, or a past minute that has not loaded)
// ends the scan as Unresolved: a level is never called naked across a minute it has not seen.
// A partially recorded minute with trades counts by its recorded low-high range (owner
// decision 2026-12-08: recorded BTC days carry Partial hours daily). Trailing minutes with no
// data yet (the live edge) leave it Open.
#include "ProfileSlab.hpp"
#include "ProfileTypes.hpp"
#include <span>

namespace sentinel::profile {
// One period of the later timeline: a held slab, or a period nothing is known about (nullptr).
struct TimelinePeriod {
    int64_t startMs = 0, lengthMs = 0;
    const Slab* slab = nullptr;
};
enum class LevelEnd { Touched, Open, Unresolved };
enum class Level { Poc, Vah, Val };
// Twice the level's price in integer priceScale units: exact for a row centre at any tick.
int64_t levelPrice2(Level, int64_t row, int64_t profileTick);
struct LevelRun {
    int64_t row = 0;    // absolute fixed-tick row of the statistic
    int64_t price2 = 0; // levelPrice2: the price scanned, drawn and labelled
    int64_t fromMs = 0; // the profile's end
    // Touched: start of the touching minute. Unresolved: start of the first unknown minute.
    // Open: end of the last known minute (no later minute touched the price).
    int64_t toMs = 0;
    LevelEnd end = LevelEnd::Open;
    bool operator==(const LevelRun&) const = default;
};
struct NakedLevels {
    std::optional<LevelRun> poc, vah, val;
    bool operator==(const NakedLevels&) const = default;
};

// Whether `range` (exact traded prices) contains the level price, inclusive. Exact for any
// int64 prices.
bool containsPrice(const std::optional<PriceRange>& range, int64_t price2);
// `timeline` is chronological and contiguous-or-holed; a hole between entries is unknown.
// The scan starts at the period containing fromMs (a binary search), walks minutes only in
// slabs whose price extent contains the price or that are not complete, and skips the rest
// whole with the same inclusive price test.
LevelRun revisit(int64_t row, int64_t price2, int64_t fromMs, std::span<const TimelinePeriod> timeline);
// Empty when the statistics have no value area.
NakedLevels nakedLevels(const Statistics& stats, int64_t profileTick, int64_t fromMs,
                        std::span<const TimelinePeriod> timeline);
} // namespace sentinel::profile
