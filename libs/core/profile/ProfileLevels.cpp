#include "ProfileLevels.hpp"
#include "ProfileInternal.hpp"
#include <algorithm>

namespace sentinel::profile {
bool containsPrice(const std::optional<PriceRange>& range, int64_t price2) {
    // Halve the level price instead of doubling the extrema (which can pass INT64_MAX):
    // for integer low/high, 2*low <= p2 <=> low <= floor(p2/2) and p2 <= 2*high <=> ceil(p2/2) <= high.
    if (!range) return false;
    const auto floorHalf = price2 / 2 - (price2 % 2 < 0 ? 1 : 0);
    const auto ceilHalf = floorHalf + (price2 - 2 * floorHalf); // remainder is 0 or 1; 2*floorHalf cannot overflow
    return range->low <= floorHalf && ceilHalf <= range->high;
}

int64_t levelPrice2(Level level, int64_t row, int64_t tick) {
    const auto edge = level == Level::Vah ? detail::add(row, 1) : row;
    const auto twice = detail::multiply(detail::multiply(edge, 2), tick);
    return level == Level::Poc ? detail::add(twice, tick) : twice;
}

LevelRun revisit(int64_t row, int64_t price2, int64_t fromMs, std::span<const TimelinePeriod> timeline) {
    LevelRun out{row, price2, fromMs, fromMs, LevelEnd::Open};
    int64_t cursor = fromMs;          // the next minute to examine
    std::optional<int64_t> pending;   // first of the trailing minutes with no data yet
    // Unknown data ends the line where knowledge ends: at the first not-yet-seen minute when
    // live minutes without data turn out to lie before later data (an unloaded stretch).
    const auto unresolved = [&](int64_t at) {
        out.toMs = pending ? *pending : at;
        out.end = LevelEnd::Unresolved;
        return out;
    };
    // The period containing fromMs: the last one starting at or before it.
    auto first = std::upper_bound(timeline.begin(), timeline.end(), fromMs,
                                  [](int64_t t, const TimelinePeriod& p) { return t < p.startMs; });
    if (first != timeline.begin()) --first;
    for (auto it = first; it != timeline.end(); ++it) {
        const auto& period = *it;
        const auto end = period.startMs + period.lengthMs;
        if (end <= cursor) continue;
        if (period.startMs > cursor || !period.slab) return unresolved(cursor);
        const auto& d = period.slab->data();
        if (!pending && d.coverage.isComplete() && !containsPrice(d.priceExtent, price2)) {
            cursor = end;
            continue;
        }
        const auto minutes = std::min(d.minuteStates.size(), d.minutePrices.size());
        for (auto i = size_t((cursor - period.startMs) / MinuteMs); i < minutes; ++i) {
            const auto t = period.startMs + int64_t(i) * MinuteMs;
            const auto& prices = d.minutePrices[i];
            const auto state = d.minuteStates[i];
            if (containsPrice(prices, price2)) {
                if (pending) return unresolved(t);
                out.toMs = t;
                out.end = LevelEnd::Touched;
                return out;
            }
            if (state == MinuteState::Unrecorded || (state == MinuteState::Partial && !prices)) return unresolved(t);
            if (state == MinuteState::Live && !prices) {
                if (!pending) pending = t;
                continue;
            }
            if (pending) return unresolved(t);
        }
        cursor = end;
    }
    out.toMs = pending ? *pending : cursor;
    return out;
}

NakedLevels nakedLevels(const Statistics& stats, int64_t tick, int64_t fromMs, std::span<const TimelinePeriod> timeline) {
    if (!stats.valueArea) return {};
    const auto& va = *stats.valueArea;
    const auto run = [&](Level level, int64_t row) { return revisit(row, levelPrice2(level, row, tick), fromMs, timeline); };
    return {run(Level::Poc, va.poc), run(Level::Vah, va.highRow), run(Level::Val, va.lowRow)};
}
} // namespace sentinel::profile
