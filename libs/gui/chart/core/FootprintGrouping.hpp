#pragma once
#include "FootprintStep.hpp"

namespace chart {
// The lock is a price, independent of both the camera tick and Auto's band factor.
inline FootprintStep footprintStep(int64_t units, int64_t scale) {
    if (units <= 0 || scale <= 0) return {};
    const auto divisor = std::gcd(units, scale);
    return {units / divisor, scale / divisor};
}

// Both the price in the bar's own units and the number of native bins must fit.
inline int64_t footprintNativeBins(FootprintStep interval, FootprintStep native, int64_t priceScale) {
    if (interval.units <= 0 || interval.scale <= 0 || native.units <= 0 || native.scale <= 0 || priceScale <= 0)
        return 0;
    if (!interval.multipleOf({1, priceScale})) return 0;
    return interval.multipleOf(native);
}

// Use the span of a real band, after rounding up to a whole native bin. Only
// accept prices representable in integer units on the actual source grid.
inline FootprintStep footprintBandStep(double rowPrice, int64_t span, FootprintStep native, int64_t priceScale) {
    if (span <= 0 || !(rowPrice > 0) || priceScale <= 0 || native.units <= 0 || native.scale <= 0) return {};
    auto row = FootprintStep::fromTick(rowPrice, priceScale);
    if (!row.units) {
        // A finer grid can have sub-unit ticks on this source scale. Count
        // whole native rows first, before multiplying in integer price units.
        const auto ticks = FootprintStep::fromTick(native.price() / rowPrice, 1).units;
        if (!ticks || span % ticks) return {};
        span /= ticks;
        row = native;
    }
    const auto units = row.multipleOf({1, priceScale});
    if (!units || span > INT64_MAX / units) return {};
    const auto step = footprintStep(units * span, priceScale);
    return footprintNativeBins(step, native, priceScale) ? step : FootprintStep{};
}

// Divide before projecting to screen prices. Truncation towards zero would
// incorrectly put the last negative bin into the first positive band.
inline int64_t footprintRowIndex(int64_t nativeRow, int64_t bins) {
    return nativeRow / bins - (nativeRow % bins < 0);
}

enum class FootprintRowIssue {
    None, Hidden, Unsupported, Loading, Unavailable, Incomplete, Empty, Outside,
    Invalid, Mixed, Incompatible, Capacity
};

struct FootprintGrouping {
    FootprintStep step;
    bool fixed = false;
    FootprintRowIssue issue = FootprintRowIssue::None;
    bool operator==(const FootprintGrouping&) const = default;

    bool canLock() const { return !fixed && step.units > 0 && issue == FootprintRowIssue::None; }
    bool paused() const {
        return fixed && (issue == FootprintRowIssue::Invalid || issue == FootprintRowIssue::Incompatible ||
                         issue == FootprintRowIssue::Capacity);
    }
    void include(FootprintStep interval) {
        if (!interval.units) issue = FootprintRowIssue::Invalid;
        else if (step.units && step != interval && issue == FootprintRowIssue::None) issue = FootprintRowIssue::Mixed;
        else if (!step.units) step = interval;
    }
};
} // namespace chart
