#pragma once

#include <cstdint>
#include <cmath>
#include <algorithm>

namespace chart {

// One pane's vertical camera as a frame captured it: its price (value) range and the
// revision of the camera it belongs to. The revision advances once with every
// committed change of that camera (its range or the shared time window), never with
// a surface resize, so a reader can tell which camera a frame drew.
struct PaneCameraSnapshot {
    double min = 0.0;
    double max = 0.0;
    uint64_t revision = 0;
};

// Continuous Auto camera for indicator values. Publication changes only when the
// fitted range changes; resizing the pane does not revise its value camera.
class PaneCamera {
public:
    const PaneCameraSnapshot& snapshot() const { return snapshot_; }
    void fit(double min, double max) {
        if (!std::isfinite(min) || !std::isfinite(max) || max < min) return;
        if (min == max) {
            const double margin = std::max(std::abs(min) * 0.01, 1e-9);
            min -= margin; max += margin;
        }
        if (snapshot_.min == min && snapshot_.max == max) return;
        snapshot_ = {min, max, snapshot_.revision + 1};
    }
private:
    PaneCameraSnapshot snapshot_;
};

} // namespace chart
