#pragma once

#include <cstdint>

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

} // namespace chart
