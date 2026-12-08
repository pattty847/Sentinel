#pragma once
// Engine profiles -> the TPO renderer's neutral session input (render thread).
// Statistics are the engine's (fixed tick, chosen measure); only display periods
// group engine periods. Squares of an N x 15-minute period fill low to high over
// the engine periods it groups (the same low-to-high rule the engine uses).
#include "datasources/ProfileSnapshot.hpp"
#include "render/TpoOverlayRenderer.hpp"
#include <map>
#include <tuple>

namespace profile_render {
using Measure = sentinel::profile::Measure;
// Classic rotation factor: over consecutive non-empty periods, +1 for a higher high,
// -1 for a lower high, and the same for the low; equal extremes count 0.
int rotationFactor(const std::vector<ProfilePeriod>& periods);
// Stats box lines: Range (traded price span), Volume (base units), VA width (of the
// measure's value area) and Rotation.
std::vector<std::pair<std::string, std::string>> statsLines(const ProfileResult&, Measure);
std::shared_ptr<TpoOverlayRenderer::SessionInput> tpoSession(const ProfileResult&, Measure, int64_t periodMs,
                                                              int64_t topAbs, uint64_t version);
class TpoScene {
public:
    // Only sessions intersecting [drawnStartMs, drawnEndMs) are converted and kept.
    // Returns true when the scene changed.
    bool update(const ProfileSnapshotPtr&, double drawnStartMs, double drawnEndMs, Measure, int64_t periodMs);
    const TpoOverlayRenderer::SceneInput& scene() const { return scene_; }
    uint64_t conversions() const { return version_; }
private:
    using Key = std::tuple<const sentinel::profile::Profile*, Measure, int64_t>;
    TpoOverlayRenderer::SceneInput scene_;
    std::map<Key, std::shared_ptr<const TpoOverlayRenderer::SessionInput>> cache_;
    uint64_t version_ = 0;
};
} // namespace profile_render
