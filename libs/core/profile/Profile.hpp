#pragma once

#include "ProfileSlab.hpp"

namespace sentinel::profile {
struct ProfileData {
    Grid grid;
    ProfileSpec spec;
    std::optional<RowRange> extent;
    std::vector<int64_t> timeCount, buy, sell;
    int64_t unlocatedVolume = 0;
    Coverage coverage;
    std::vector<std::optional<RowRange>> firstHour; // Up to 60 minutes from spec.t0.
    std::vector<SlabRevision> revisions; // Chronological, independent of fold grouping.
    bool operator==(const ProfileData&) const = default;
};

class Profile {
public:
    const ProfileData& data() const { return data_; }
    bool operator==(const Profile&) const = default;
private:
    explicit Profile(ProfileData data) : data_(std::move(data)) {}
    ProfileData data_;
    friend Profile fold(const Grid&, const ProfileSpec&, std::span<const Slab* const>);
    friend Profile merge(const Profile&, const Profile&);
};

// Borrows immutable cached slabs for this call; never copies slab row arrays.
// Minute-aligned [t0,t1), periods anchored at t0. Input order is irrelevant;
// slabs outside the range are ignored. Selected slabs must exactly tile it (no
// gaps, duplicates or overlaps). A short final slab uses its actual periodLen.
// An off-grid start/end needs newly built slabs from the caller's cached minutes.
Profile fold(const Grid& grid, const ProfileSpec& spec, std::span<const Slab* const> slabs);

// Adjacent ranges on the same grid/period lattice. The left range must end on a
// period edge unless the right is empty. Splitting at period edges then merging
// preserves every integer accumulator, coverage count, IB minute and revision.
Profile merge(const Profile& left, const Profile& right);

// Both measures use the same 70% two-row rule. Ties choose the candidate closest
// to the measure's nonzero price-range centre, then lower price if still equidistant.
// IB is the traded range of [t0, min(t1,t0+1h)), including unknown-side prints.
Statistics statistics(const Profile& profile, Measure measure);
} // namespace sentinel::profile
