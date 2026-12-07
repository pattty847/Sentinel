#include "Profile.hpp"
#include "ProfileInternal.hpp"
#include <algorithm>

namespace sentinel::profile {
namespace {
// Doubled distance avoids floating-point centre and tie comparisons. The vector
// capacity bounds its indices well below half of UINT64_MAX.
uint64_t distance(size_t a, size_t b) { return a > b ? a - b : b - a; }

ValueArea valueArea(const std::vector<int64_t>& weights, size_t first, size_t last, int64_t total) {
    size_t poc = first;
    const auto centre = first + last;
    for (size_t i = first; i <= last; ++i) {
        if (weights[i] > weights[poc] ||
            (weights[i] == weights[poc] && distance(2 * i, centre) < distance(2 * poc, centre)))
            poc = i;
    }
    // ceil(total * 7/10), exact even above 2^53 and without overflowing int64.
    const int64_t target = (total / 10) * 7 + ((total % 10) * 7 + 9) / 10;
    auto covered = weights[poc];
    size_t lo = poc, hi = poc;
    while (covered < target && (lo > first || hi < last)) {
        const auto downEnd = lo - std::min(size_t(2), lo - first);
        const auto upEnd = hi + std::min(size_t(2), last - hi);
        int64_t down = 0, up = 0;
        for (size_t i = downEnd; i < lo; ++i) down += weights[i];
        for (size_t i = hi + 1; i <= upEnd; ++i) up += weights[i];
        const bool takeUp = hi < last && (lo == first || up > down ||
            (up == down && distance(hi + 1 + upEnd, centre) < distance(downEnd + lo - 1, centre)));
        if (takeUp) { covered += up; hi = upEnd; }
        else { covered += down; lo = downEnd; }
    }
    return {static_cast<int64_t>(poc), static_cast<int64_t>(lo), static_cast<int64_t>(hi)};
}
} // namespace

Statistics statistics(const Profile& profile, Measure measure) {
    if (measure != Measure::Time && measure != Measure::Volume)
        throw std::invalid_argument("invalid profile measure");
    const auto& data = profile.data();
    Statistics out;
    out.coverage = data.coverage;
    out.unlocatedVolume = data.unlocatedVolume;
    for (const auto& minute : data.firstHour) detail::include(out.initialBalance, minute);
    std::vector<int64_t> weights(data.timeCount.size());
    size_t first = weights.size(), last = 0;
    for (size_t i = 0; i < weights.size(); ++i) {
        weights[i] = measure == Measure::Time ? data.timeCount[i] : detail::add(data.buy[i], data.sell[i]);
        out.total = detail::add(out.total, weights[i]);
        if (weights[i] > 0) {
            first = std::min(first, i);
            last = i;
        }
    }
    if (!out.total) return out;
    const auto low = data.extent->lowRow;
    auto va = valueArea(weights, first, last, out.total);
    va.poc = detail::add(va.poc, low);
    va.lowRow = detail::add(va.lowRow, low);
    va.highRow = detail::add(va.highRow, low);
    out.valueArea = va;
    out.extremes = RowRange{detail::add(low, static_cast<int64_t>(first)),
                           detail::add(low, static_cast<int64_t>(last))};
    return out;
}
} // namespace sentinel::profile
