#pragma once
#include "ProfileGeometry.hpp"
#include <QColor>
#include <mutex>

namespace profile_render {
struct Presentation {
    bool enabled = false;
    Measure measure = Measure::Time;
    std::array<QColor, 3> colors;
};
class Mailbox {
public:
    void post(ProfileSnapshotPtr snapshot) { std::lock_guard lock(mutex_); pending_ = std::move(snapshot); fresh_ = true; }
    void take(ProfileSnapshotPtr& snapshot) {
        std::lock_guard lock(mutex_);
        if (fresh_) { snapshot.swap(pending_); fresh_ = false; }
    }
private:
    std::mutex mutex_;
    ProfileSnapshotPtr pending_;
    bool fresh_ = false;
};
// Only visible sessions are retained. Immutable Profile identity is its revision:
// ProfileDataCache reuses that object until any input slab/coverage changes.
struct Entry {
    std::shared_ptr<const sentinel::profile::Profile> source;
    Measure measure = Measure::Time;
    Rows rows;
    Projection projection;
    uint64_t revision = 0;
};
class VisibleProfiles {
public:
    void update(const ProfileSnapshotPtr&, const Presentation&, const chart_raster::RasterCamera&, const QRectF&);
    const std::vector<Entry>& entries() const { return entries_; }
    uint64_t rebuilds() const { return rebuilds_; }
    size_t visited() const { return visited_; }
private:
    std::vector<Entry> entries_;
    uint64_t rebuilds_ = 0;
    size_t visited_ = 0;
};
} // namespace profile_render
