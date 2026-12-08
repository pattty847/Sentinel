#include "ProfileState.hpp"
#include <algorithm>

namespace profile_render {
void VisibleProfiles::update(const ProfileSnapshotPtr& snapshot, const Presentation& look,
                             const FrameContext& frame) {
    const auto& camera = frame.raster;
    const auto pane = frame.surfaceBounds.intersected(frame.itemBounds);
    visited_ = 0;
    if (!look.enabled || !snapshot || !camera.valid || pane.isEmpty()) { entries_.clear(); return; }
    const auto& profiles = snapshot->profiles;
    auto it = std::lower_bound(profiles.begin(), profiles.end(), camera.drawnStartMs,
        [](const ProfileResult& r, double t) { return double(r.profile->data().spec.t1) <= t; });
    size_t used = 0;
    for (; it != profiles.end() && double(it->profile->data().spec.t0) < camera.drawnEndMs; ++it) {
        ++visited_;
        const auto found = std::find_if(entries_.begin() + used, entries_.end(),
            [&](const Entry& e) { return e.source == it->profile && e.measure == look.measure; });
        if (found != entries_.end()) std::swap(entries_[used], *found);
        else {
            Entry entry{it->profile, look.measure, buildRows(*it, look.measure), {}, ++rebuilds_};
            entries_.insert(entries_.begin() + used, std::move(entry));
        }
        auto& entry = entries_[used++];
        entry.projection = project(entry.rows, entry.source->data().spec, frame, it->lastDataMinuteEndMs);
    }
    entries_.resize(used);
}
} // namespace profile_render
