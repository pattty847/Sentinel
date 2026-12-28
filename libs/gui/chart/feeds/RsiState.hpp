#pragma once
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

namespace chart {
// One closed bar the RSI helper kept. NaN while its run is still warming up; a gap has no entry.
struct RsiSample { int64_t timeMs = 0; double value = 0; };
struct RsiSnapshot {
    std::shared_ptr<const std::vector<RsiSample>> samples; // the whole retained series, never a view of it
    int64_t timeframeMs = 0;
};
// The GUI thread publishes; the pane takes it in scene-graph sync, while the GUI is blocked.
class RsiState {
public:
    void publish(RsiSnapshot next) { pending_ = std::move(next); fresh_ = true; }
    void sync() {
        if (!fresh_) return;
        current_ = std::move(pending_);
        fresh_ = false;
        ++revision_;
    }
    const RsiSnapshot& current() const { return current_; }
    uint64_t revision() const { return revision_; }
private:
    RsiSnapshot current_, pending_;
    bool fresh_ = false;
    uint64_t revision_ = 0;
};
} // namespace chart
