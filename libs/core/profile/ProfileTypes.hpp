#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace sentinel::profile {
inline constexpr int64_t MinuteMs = 60'000;
inline constexpr int64_t HourMs = 60 * MinuteMs;
inline constexpr int64_t DefaultPeriodLen = 15 * MinuteMs;

// Prices are integer priceScale units; all volumes are integer baseScale units.
// No conversion to double is needed after the FlowBar boundary.
struct Grid {
    std::string symbol;
    int64_t profileTick = 0, priceScale = 0, baseScale = 0;
    bool operator==(const Grid&) const = default;
};
struct ProfileSpec {
    int64_t t0 = 0, t1 = 0, periodLen = DefaultPeriodLen;
    bool operator==(const ProfileSpec&) const = default;
};
struct SlabKey {
    Grid grid;
    int64_t periodStart = 0, periodLen = DefaultPeriodLen;
    bool operator==(const SlabKey&) const = default;
};
struct RowRange {
    int64_t lowRow = 0, highRow = 0; // Inclusive absolute rows, floor(price / tick).
    bool operator==(const RowRange&) const = default;
};
// Inclusive traded prices in integer priceScale units.
struct PriceRange {
    int64_t low = 0, high = 0;
    bool operator==(const PriceRange&) const = default;
};
enum class MinuteState { Complete, Unrecorded, Live, Partial };
struct Coverage {
    int64_t complete = 0, unrecorded = 0, live = 0, partial = 0;
    bool hasHoles() const { return unrecorded != 0 || partial != 0; }
    bool building() const { return live != 0; }
    bool isComplete() const { return !hasHoles() && !building(); }
    bool operator==(const Coverage&) const = default;
};
struct SlabRevision {
    int64_t periodStart = 0, periodLen = 0;
    uint64_t revision = 0;
    bool operator==(const SlabRevision&) const = default;
};
enum class Measure { Time, Volume };
struct ValueArea {
    int64_t poc = 0, lowRow = 0, highRow = 0;
    bool operator==(const ValueArea&) const = default;
};
struct Statistics {
    std::optional<ValueArea> valueArea;
    std::optional<RowRange> extremes, initialBalance;
    int64_t total = 0, unlocatedVolume = 0;
    Coverage coverage;
    bool operator==(const Statistics&) const = default;
};
} // namespace sentinel::profile
