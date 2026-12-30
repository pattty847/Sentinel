#include "chart/core/LiveTickPolicy.hpp"
#include <algorithm>
#include <cmath>

namespace chart::live_ticks {
std::optional<Range> visible(double start, double end) {
    constexpr double limit = double((lastId + 1) * unit);
    if (!std::isfinite(start) || !std::isfinite(end) || start >= end || end <= 0 || start >= limit)
        return std::nullopt;
    // Round in positions before dividing. A large (end - 1) / 1000 can
    // otherwise round onto the first ID outside the half-open interval.
    const auto lo = uint64_t(std::max(start, 0.0));
    const auto hi = uint64_t(std::ceil(std::min(end, limit)));
    return Range{lo / unit, (hi - 1) / unit};
}

Range pin(Range view, uint64_t anchor) {
    const auto left = view.first / block, right = view.last / block;
    if (right - left < maxBlocks) return view;
    const auto centre = std::clamp(anchor, view.first, view.last) / block;
    const auto first = std::clamp(centre - std::min(centre, maxBlocks / 2), left, right + 1 - maxBlocks);
    return {std::max(view.first, first * block), std::min(view.last, (first + maxBlocks) * block - 1)};
}

Anchor anchor(double start, double end, std::optional<uint64_t> observed) {
    if (observed && *observed <= lastId) {
        const double at = double(*observed * unit);
        if (at >= start && at < end) return {at, (at - start) / (end - start)};
    }
    return {start + (end - start) * .5, .5};
}

int64_t endAt(Anchor anchor, int64_t span) {
    return std::llround(anchor.position + (1.0 - anchor.fraction) * double(span));
}
} // namespace chart::live_ticks
