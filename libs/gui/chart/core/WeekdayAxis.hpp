#pragma once
// The time axis of a daily stock chart that skips weekends. A position counts New York weekdays:
// slot * one day + the time since that day's midnight. Saturday and Sunday have no width: they lie on
// the seam between Friday's end and Monday's start. US clock changes fall on Sundays, so every weekday
// is exactly one day long. A holiday is a weekday and keeps its slot.
//
// Only the picture counts weekdays: the stored view and the raster camera. Candles, drawings, the
// crosshair and the Agent API keep real epoch milliseconds and convert here. One seam position stands
// for Saturday 00:00, Monday 00:00 and all between: an instant, and a window's start, read as Monday;
// a window's exclusive end reads as Saturday.
//
// Conversions are arithmetic over an immutable table of UTC offsets. They allocate nothing, make no
// time zone calls and are safe on any thread.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <utility>
#include <vector>

namespace chart {
class WeekdayAxis {
public:
    static constexpr double kDayMs = 86400000;
    struct Offset { double fromMs, offsetMs; };

    // The one New York axis, for the life of the process. Null when the system has no usable
    // New York rules: the chart then keeps elapsed time.
    static const WeekdayAxis* newYork();
    // `offsets` ascends, holds at least one entry and changes on Sundays only.
    explicit WeekdayAxis(std::vector<Offset> offsets) : offsets_(std::move(offsets)) {}

    double offsetAt(double timeMs) const {
        const auto after = std::upper_bound(std::next(offsets_.begin()), offsets_.end(), timeMs,
                                            [](double t, const Offset& o) { return t < o.fromMs; });
        return std::prev(after)->offsetMs;
    }
    double toAxis(double timeMs) const {
        const double local = timeMs + offsetAt(timeMs), day = std::floor(local / kDayMs);
        const double slot = slotOf(day);
        return isWeekend(day) ? slot * kDayMs : slot * kDayMs + (local - day * kDayMs);
    }
    double fromAxis(double axisMs) const {
        const double slot = std::floor(axisMs / kDayMs);
        return instant(slot, axisMs - slot * kDayMs);
    }
    double windowStart(double axisMs) const { return fromAxis(settled(axisMs)); }
    double windowEnd(double axisMs) const {
        const double at = settled(axisMs), slot = std::floor(at / kDayMs);
        const bool seam = slot * kDayMs == at && std::floor(slot / 5) * 5 == slot;
        return seam ? instant(slot - 1, kDayMs) : fromAxis(at);
    }

    // Dates as days since 1970-01-01. A weekend date has the slot of the Monday after it.
    static double slotOf(double day) {
        const double fromMonday = day + kEpochWeekday, week = std::floor(fromMonday / 7);
        return week * 5 + std::min(fromMonday - week * 7, 5.0);
    }
    static double dayOf(double slot) {
        const double week = std::floor(slot / 5);
        return week * 7 + (slot - week * 5) - kEpochWeekday;
    }
    static bool isWeekend(double day) {
        const double fromMonday = day + kEpochWeekday;
        return fromMonday - std::floor(fromMonday / 7) * 7 >= 5;
    }

    // [startMs, endMs) starts at a weekday's midnight and stays within that day, inside the years
    // the axis covers: the only daily candle it can show at its true date.
    bool holdsDay(int64_t startMs, int64_t endMs) const {
        if (startMs < kFirstMs || endMs > kLastMs || endMs <= startMs || endMs - startMs > int64_t(kDayMs)) return false;
        const double local = double(startMs) + offsetAt(double(startMs)), day = std::floor(local / kDayMs);
        return local == day * kDayMs && !isWeekend(day);
    }
    static constexpr int64_t kFirstMs = 18000000;      // 1970-01-01 00:00 New York
    static constexpr int64_t kLastMs = 4102444800000;  // 2100-01-01 00:00 UTC, the equity feed's end

private:
    static constexpr double kEpochWeekday = 3; // 1970-01-01 was a Thursday
    static constexpr double kStandardMs = -18000000;
    // A camera's edge carries about 1e-4 ms of rounding, which must not decide the side of a seam.
    static double settled(double axisMs) {
        const double whole = std::round(axisMs);
        return std::abs(axisMs - whole) < 0.01 ? whole : axisMs;
    }
    // No offset changes between Monday 00:00 and Saturday 00:00, so standard time finds the right one.
    double instant(double slot, double sinceMidnightMs) const {
        const double local = dayOf(slot) * kDayMs + sinceMidnightMs;
        return local - offsetAt(local - kStandardMs);
    }
    std::vector<Offset> offsets_;
};

// The three crossings between real time and the axis a view counts in. A null axis is elapsed time:
// values pass through untouched.
template <class T> T axisTime(const WeekdayAxis* axis, T timeMs) {
    return axis ? T(axis->toAxis(double(timeMs))) : timeMs;
}
template <class T> std::pair<T, T> realWindow(const WeekdayAxis* axis, T start, T end) {
    if (!axis) return {start, end};
    return {T(axis->windowStart(double(start))), T(axis->windowEnd(double(end)))};
}
// A window of nothing but weekend has no width: it takes the weekday on each side.
template <class T> std::pair<T, T> axisWindow(const WeekdayAxis* axis, T start, T end) {
    T from = axisTime(axis, start), to = axisTime(axis, end);
    if (axis && end > start && !(to > from)) {
        from -= T(WeekdayAxis::kDayMs);
        to += T(WeekdayAxis::kDayMs);
    }
    return {from, to};
}
} // namespace chart
