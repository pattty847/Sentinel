#pragma once
#include "models/StockSession.hpp"
#include <QColor>
#include <algorithm>
#include <array>
#include <span>
#include <vector>

namespace chart {
struct StockSessionStyle {
    // Indexed by StockSession::Kind. The alpha is the band's opacity; zero hides it.
    std::array<QColor, 3> fill{QColor(0, 0, 0, 0), QColor(0, 0, 0, 0), QColor(0, 0, 0, 0)};
    const QColor& of(StockSession::Kind kind) const { return fill[size_t(kind)]; }
    bool visible() const {
        return std::any_of(fill.begin(), fill.end(), [](const QColor& c) { return c.alpha() > 0; });
    }
    bool operator==(const StockSessionStyle&) const = default;
};
struct StockSessionSnapshot {
    std::vector<StockSession> sessions; // sorted, disjoint
    qint64 timeframeMs = 0;             // the interval they were published for
    StockSessionStyle style;
};

// One publication for the price plot and the Volume pane. The GUI writes pending; either surface
// takes it during scene-graph synchronization, while the GUI is blocked, in any order.
class StockSessionState {
public:
    // Both return whether anything changed.
    bool publish(std::span<const StockSession> sessions, qint64 timeframeMs) {
        if (pending_.timeframeMs == timeframeMs && std::equal(sessions.begin(), sessions.end(),
                                                              pending_.sessions.begin(), pending_.sessions.end()))
            return false;
        pending_.sessions.assign(sessions.begin(), sessions.end());
        pending_.timeframeMs = timeframeMs;
        return fresh_ = true;
    }
    bool setStyle(const StockSessionStyle& style) {
        if (pending_.style == style) return false;
        pending_.style = style;
        return fresh_ = true;
    }
    const StockSessionSnapshot& published() const { return pending_; } // GUI thread
    void sync() {
        if (!fresh_) return;
        current_ = pending_; // reuses its storage
        fresh_ = false;
        ++revision_;
    }
    const StockSessionSnapshot& current() const { return current_; }
    uint64_t revision() const { return revision_; }
private:
    StockSessionSnapshot current_, pending_;
    bool fresh_ = false;
    uint64_t revision_ = 0;
};
} // namespace chart
