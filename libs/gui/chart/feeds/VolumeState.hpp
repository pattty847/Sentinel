#pragma once
#include "render/TimeAxisMapping.hpp"
#include <QColor>
#include <cstdint>
#include <utility>
#include <vector>

namespace chart {
struct VolumeWindow {
    qint64 seriesMs = 0;
    double columnMs = 0, start = 0, end = 0;
    static VolumeWindow visible(const TimeAxisMapping&, qint64 timeframeMs);
    bool operator==(const VolumeWindow&) const = default;
};
struct VolumeSnapshot {
    struct Bar { qint64 start; double volume; bool up; qint64 explicitEnd = 0; };
    VolumeWindow window;
    std::vector<Bar> bars;
    double maximum = 0;
};
struct VolumeStyle {
    QColor up, down;
    double fraction = 0.85, maxBodyPx = 71, bandPercent = 22, opacity = 0.45;
    bool connected = false;
    bool operator==(const VolumeStyle&) const = default;
};

// The GUI fills pending and can replace it again before sync. The sole consumer
// swaps only during scene-graph synchronization, while the GUI is blocked.
class VolumeState {
public:
    VolumeStyle style;
    const VolumeSnapshot& current() const { return current_; }
    uint64_t revision() const { return revision_; }
    void sync() {
        if (!fresh_) return;
        std::swap(current_, pending_);
        fresh_ = false;
        ++revision_;
    }
private:
    friend class VolumeFeed;
    VolumeSnapshot current_, pending_;
    bool fresh_ = false;
    uint64_t revision_ = 0;
};
} // namespace chart
