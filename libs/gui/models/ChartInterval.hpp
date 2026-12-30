#pragma once

#include "marketdata/ExecutionRunStore.hpp"
#include <array>
#include <cstdint>

// UI selections keep their native units. Only the chart projection converts
// a count of trade IDs to a position step. A duration cannot select ticks.
struct ChartInterval {
    enum class Kind { Clock, Replay, LiveTicks };
    Kind kind;
    int64_t value; // milliseconds for Clock, count for Replay and LiveTicks
    bool operator==(const ChartInterval&) const = default;

    static constexpr std::array<int64_t, 3> liveSizes{10, 100, 1000};
    static constexpr bool liveSize(int64_t ticks) {
        for (auto n : liveSizes) if (n == ticks) return true;
        return false;
    }
};

// Carried with an observed bar. No tick information on clock charts or
// replay. The first observed offset is the camera's actual trade anchor.
struct TradeIdCoverage {
    uint16_t observed = 0, expected = 0, conflicts = 0, firstOffset = 0;
    sentinel::marketdata::TickCoverage state = sentinel::marketdata::TickCoverage::Unavailable;
    bool firstPresent = false, lastPresent = false;
    bool operator==(const TradeIdCoverage&) const = default;
};
