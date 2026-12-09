#pragma once
#include "profile/Profile.hpp"
#include "profile/ProfileLevels.hpp"
#include <memory>
#include <span>

// One period of a profile: the fixed-tick rows it occupied, as ascending
// inclusive runs of absolute rows (floor(price / tick)), read from its slab's
// occupancy. Empty when the period traded nothing.
struct ProfilePeriod {
    int64_t startMs = 0, lengthMs = 0;
    std::vector<sentinel::profile::RowRange> rows;
    bool operator==(const ProfilePeriod&) const = default;
};
using ProfilePeriods = std::shared_ptr<const std::vector<ProfilePeriod>>;
// Chronological slabs in, one entry per slab out. Never copies buy/sell rows.
inline ProfilePeriods profilePeriods(std::span<const sentinel::profile::Slab* const> slabs) {
    auto out = std::make_shared<std::vector<ProfilePeriod>>();
    out->reserve(slabs.size());
    for (const auto* slab : slabs) {
        const auto& d = slab->data();
        ProfilePeriod period{d.key.periodStart, d.key.periodLen, {}};
        if (d.extent) {
            for (size_t i = 0; i < d.occupied.size(); ++i) {
                if (!d.occupied[i]) continue;
                const auto row = d.extent->lowRow + int64_t(i);
                if (!period.rows.empty() && period.rows.back().highRow + 1 == row) period.rows.back().highRow = row;
                else period.rows.push_back({row, row});
            }
        }
        out->push_back(std::move(period));
    }
    return out;
}
struct ProfileResult {
    std::shared_ptr<const sentinel::profile::Profile> profile;
    sentinel::profile::Statistics time, volume;
    int64_t lastDataMinuteEndMs = 0; // exclusive epoch-ms end of newest traded minute; 0 when empty
    // Per-period occupancy for the TPO look; per-row buy/sell is profile->data().
    // Immutable and rebuilt with the profile whenever any slab revision changes.
    ProfilePeriods periods;
    std::string title; // the calendar's name for the range: "London", "Tue 1 Dec", ...
    // Per measure: the POC/VAH/VAL carried right from the profile's end over the snapshot's
    // later slabs (ProfileLevels.hpp). Empty while Naked is off and for unfinished sessions.
    sentinel::profile::NakedLevels nakedTime, nakedVolume;
};
struct ProfileSnapshot {
    std::string symbol, error;
    std::vector<ProfileResult> profiles; // includes the padding sessions
    size_t slabBytes = 0, slabBudget = 0, slabCount = 0, chunkBytes = 0, chunkWantedBytes = 0;
    uint64_t folds = 0, builds = 0, revalidations = 0, levelScans = 0; // levelScans: per measure and profile
};
using ProfileSnapshotPtr = std::shared_ptr<const ProfileSnapshot>;
