#pragma once
#include "ProfileGeometry.hpp"
#include "chart/core/TpoStyle.hpp"
#include <QColor>
#include <functional>
#include <mutex>

namespace profile_render {
// Tpo: the TPO look (squares, letters, levels, IB, histogram) once a period is at least
// kSquaresEnterPx wide, back to blocks only below kSquaresLeavePx (no flicker at the edge).
// Blocks: always the GPU blocks.
enum class Look { Tpo, Blocks };
inline constexpr double kSquaresEnterPx = 3.0, kSquaresLeavePx = 2.5;
inline constexpr double kTpoShare = 2.0 / 3.0;
// Naked levels drawn right of each finished profile (ProfileLevelNode): none, the POC, or
// the POC with VAH and VAL.
enum class Naked { Off, Poc, All };
struct Presentation {
    bool enabled = false;
    Measure measure = Measure::Time;
    std::array<QColor, 3> colors;
    Look look = Look::Tpo;
    int64_t periodMs = sentinel::profile::DefaultPeriodLen; // TPO square width (15 or 30 min)
    tpo::StyleModel tpoLook = tpo::presetStyle(tpo::Preset::Letters);
    tpo::Rgba buyColor{38, 166, 154, 255}, sellColor{239, 83, 80, 255};
    Naked naked = Naked::Off;
    // Epoch clock sampled by frame capture and the GUI-thread session-boundary timer.
    // Rendering reads only frame.presentationTimeMs. Empty means QDateTime::currentMSecsSinceEpoch().
    std::function<int64_t()> clock;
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
    void update(const ProfileSnapshotPtr&, const Presentation&, const FrameContext&);
    const std::vector<Entry>& entries() const { return entries_; }
    uint64_t rebuilds() const { return rebuilds_; }
    size_t visited() const { return visited_; }
private:
    std::vector<Entry> entries_;
    uint64_t rebuilds_ = 0;
    size_t visited_ = 0;
};
} // namespace profile_render
