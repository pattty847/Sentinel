#pragma once
// Places a stock's announced sessions on the plot by their own times, whatever the candle interval is.
#include "models/StockSession.hpp"
#include "render/TimeAxisMapping.hpp"
#include <algorithm>
#include <cmath>
#include <span>

namespace chart {
struct SessionPlot {
    double left = 0, right = 0; // logical px a band may cover
    double dpr = 1;
    bool snap = false; // the time axis rests on whole device pixels
    bool operator==(const SessionPlot&) const = default;
};
// Calls draw(session, left, right) for every session in view. `sessions` is sorted and disjoint.
// Each boundary maps on its own, so neighbours meet at one shared edge and never blend twice.
template <class Draw>
void forEachSessionBand(std::span<const StockSession> sessions, const TimeAxisMapping& map, const SessionPlot& plot,
                        Draw&& draw) {
    // A non-finite mapping sends both ends of a session to one place, or to NaN: nothing is drawn.
    if (!map.valid || !(plot.left < plot.right) || !(plot.dpr > 0)) return;
    const auto edge = [&](qint64 timeMs) {
        const double x = map.timeToScreenX(double(timeMs));
        return std::clamp(plot.snap ? std::round(x * plot.dpr) / plot.dpr : x, plot.left, plot.right);
    };
    const double from = map.screenXToTime(plot.left), to = map.screenXToTime(plot.right);
    auto it = std::partition_point(sessions.begin(), sessions.end(),
                                   [from](const StockSession& s) { return double(s.endMs) <= from; });
    for (; it != sessions.end() && double(it->startMs) < to; ++it) {
        const double left = edge(it->startMs), right = edge(it->endMs);
        if (left < right) draw(*it, left, right);
    }
}
} // namespace chart
