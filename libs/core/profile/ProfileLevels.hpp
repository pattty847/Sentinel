#pragma once
// Naked levels: a profile's POC (or VAH/VAL) price carried right from the profile's end until
// the first later minute whose traded range [low, high] touches it. The scan reads only slabs
// the caller already holds (their minute extrema and minute coverage), never a summary or a
// fetch. A minute that is not known (unrecorded, partially recorded with no recorded trade, or
// a past minute that has not loaded) ends the scan as Unresolved: a level is never called
// naked across a minute it has not seen. A partially recorded minute with trades counts by
// its recorded low-high range. Trailing minutes with no data yet (the live edge) leave it Open.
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
struct LevelRun {
    int64_t row = 0;    // absolute fixed-tick row
    int64_t fromMs = 0; // the profile's end
    // Touched: start of the touching minute. Unresolved: start of the first unknown minute.
    // Open: end of the last known minute (no later minute touched the row).
    int64_t toMs = 0;
    LevelEnd end = LevelEnd::Open;
    bool operator==(const LevelRun&) const = default;
};
// Rows are VAH/VAL edges as the value area's highest and lowest rows.
struct NakedLevels {
    std::optional<LevelRun> poc, vah, val;
    bool operator==(const NakedLevels&) const = default;
};

// `timeline` is chronological and may start before `fromMs`; a hole between entries is
// unknown. Cost: one pass over minutes only in slabs that could touch the row or are not
// complete; complete slabs whose extent misses the row are skipped whole.
LevelRun revisit(int64_t row, int64_t fromMs, std::span<const TimelinePeriod> timeline);
// Empty when the statistics have no value area.
NakedLevels nakedLevels(const Statistics& stats, int64_t fromMs, std::span<const TimelinePeriod> timeline);
} // namespace sentinel::profile
