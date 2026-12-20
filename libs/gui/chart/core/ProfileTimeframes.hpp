#pragma once
#include "heatmap/ChartSurface.hpp"
#include <cstdint>
#include <string_view>

namespace chart {
inline constexpr int64_t profileDefaultTimeframe(std::string_view session) {
    if (session == "week") return 4 * 60 * 60 * 1000;
    if (session == "day") return 15 * 60 * 1000;
    return 0;
}

// Use a stable upper envelope independent of the current date. Allow a fall-back
// hour for calendar sessions. Asia is the longest city session (up to 11 hours
// from the New York close to the London open when DST dates differ).
inline constexpr bool profileSessionFits(std::string_view session, int64_t ms) {
    const int hours = session == "month" ? 31 * 24 + 1 : session == "week" ? 7 * 24 + 1 :
                      session == "sessions" ? 11 : 25;
    constexpr auto columns = heatmap::kMaxChartColumns;
    return ms >= (hours * 3600000LL + columns - 1) / columns;
}
} // namespace chart
