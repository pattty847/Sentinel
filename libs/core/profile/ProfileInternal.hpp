#pragma once

#include "ProfileTypes.hpp"
#include <algorithm>
#include <limits>
#include <stdexcept>

namespace sentinel::profile::detail {
inline int64_t add(int64_t a, int64_t b) {
    if ((b > 0 && a > INT64_MAX - b) || (b < 0 && a < INT64_MIN - b))
        throw std::overflow_error("profile integer addition overflow");
    return a + b;
}
inline int64_t multiply(int64_t row, int64_t tick) {
    if (row > INT64_MAX / tick || row < INT64_MIN / tick)
        throw std::overflow_error("profile price overflow");
    return row * tick;
}
inline void validateGrid(const Grid& grid) {
    if (grid.symbol.empty() || grid.profileTick <= 0 || grid.priceScale <= 0 || grid.baseScale <= 0)
        throw std::invalid_argument("invalid profile grid");
}
inline int64_t duration(int64_t start, int64_t end) {
    if (end < start || (start < 0 && end > INT64_MAX + start))
        throw std::invalid_argument("invalid profile range");
    return end - start;
}
inline void validateSpec(const ProfileSpec& spec) {
    duration(spec.t0, spec.t1);
    if (spec.t0 % MinuteMs || spec.t1 % MinuteMs || spec.periodLen <= 0 || spec.periodLen % MinuteMs)
        throw std::invalid_argument("profile requires minute-aligned ranges and periods");
}
inline void include(std::optional<RowRange>& into, const std::optional<RowRange>& from) {
    if (!from) return;
    if (!into) into = from;
    else {
        into->lowRow = std::min(into->lowRow, from->lowRow);
        into->highRow = std::max(into->highRow, from->highRow);
    }
}
inline size_t rows(const std::optional<RowRange>& extent) {
    if (!extent) return 0;
    const auto count = add(duration(extent->lowRow, extent->highRow), 1);
    if (uint64_t(count) > std::vector<int64_t>().max_size())
        throw std::length_error("profile row span too large");
    return static_cast<size_t>(count);
}
inline Coverage combine(const Coverage& a, const Coverage& b) {
    return {add(a.complete, b.complete), add(a.unrecorded, b.unrecorded), add(a.live, b.live), add(a.partial, b.partial)};
}
inline void appendFirstHour(std::vector<std::optional<RowRange>>& into,
                            const std::vector<std::optional<RowRange>>& from) {
    const auto count = std::min(size_t(60) - into.size(), from.size());
    into.insert(into.end(), from.begin(), from.begin() + count);
}
} // namespace sentinel::profile::detail
