#pragma once
// Engine profiles -> the TPO renderer's neutral session input (render thread).
// Statistics are the engine's (fixed tick, chosen measure); only display periods
// group engine periods. Squares of an N x 15-minute period fill low to high over
// the engine periods it groups (the same low-to-high rule the engine uses).
#include "datasources/ProfileSnapshot.hpp"
#include "render/TpoOverlayRenderer.hpp"

namespace profile_render {
using Measure = sentinel::profile::Measure;
// Classic rotation factor: over consecutive non-empty periods, +1 for a higher high,
// -1 for a lower high, and the same for the low; equal extremes count 0.
int rotationFactor(const std::vector<ProfilePeriod>& periods);
// A profile's title block: its calendar name, then TPO (occupied squares at the drawn square
// width, on the fixed tick), V (traded base volume), D (buy minus sell base volume, toned by
// its sign) and R/F (rotation factor over the engine periods).
TpoOverlayRenderer::Title profileTitle(const ProfileResult&, size_t tpoCount);
std::shared_ptr<TpoOverlayRenderer::SessionInput> tpoSession(const ProfileResult&, Measure, int64_t periodMs,
                                                              int64_t topAbs, uint64_t version);
class TpoScene {
public:
    // Only sessions intersecting [drawnStartMs, drawnEndMs) are converted and kept. Returns
    // true when the scene changed. An unchanged publication, visible set, measure and period
    // return at once without allocating (every pan frame). Each kept conversion owns its
    // source profile, so no later profile can reuse its address while it is cached.
    bool update(const ProfileSnapshotPtr&, double drawnStartMs, double drawnEndMs, Measure, int64_t periodMs);
    const TpoOverlayRenderer::SceneInput& scene() const { return scene_; }
    uint64_t conversions() const { return version_; }
    uint64_t reconciles() const { return reconciles_; }
private:
    struct Cached {
        std::shared_ptr<const sentinel::profile::Profile> source;
        Measure measure = Measure::Time;
        int64_t periodMs = 0;
        std::shared_ptr<const TpoOverlayRenderer::SessionInput> input;
    };
    TpoOverlayRenderer::SceneInput scene_;
    std::vector<Cached> cache_, next_;
    ProfileSnapshotPtr snapshot_;
    size_t first_ = 0, last_ = 0;
    Measure measure_ = Measure::Time;
    int64_t periodMs_ = 0;
    uint64_t version_ = 0, reconciles_ = 0;
};
} // namespace profile_render
