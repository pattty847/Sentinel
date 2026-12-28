#pragma once
// The value axis every indicator pane can own, Qt-free: the value to pixel map one frame drew,
// graduated ticks with their text, the range the user holds, and the sample under a time cursor.
// An indicator supplies its fitted range and its points; nothing here knows what they measure.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <optional>

namespace chart {
struct PaneValueRange {
    double min = 0, max = 0;
    bool operator==(const PaneValueRange&) const = default;
    bool valid() const { return std::isfinite(min) && std::isfinite(max) && max > min; }
};

// Pane-local logical px: min at `bottom`, max at `top`. Never clamps: a value outside the
// range maps outside the band, and the layer clips it there.
struct PaneValueMap {
    PaneValueRange range;
    double top = 0, bottom = 0;
    bool operator==(const PaneValueMap&) const = default;
    bool valid() const { return range.valid() && std::isfinite(top) && std::isfinite(bottom) && bottom > top; }
    double y(double value) const { return bottom - (value - range.min) / (range.max - range.min) * (bottom - top); }
    double value(double y) const { return range.min + (bottom - y) / (bottom - top) * (range.max - range.min); }
    bool contains(double value) const { return value >= range.min && value <= range.max; }

    // Intersect before projection. Zoom can leave either or both fixed levels
    // outside a held range while some of the highlighted interval remains.
    struct Band { double top, bottom; };
    std::optional<Band> band(double low, double high) const {
        if (!valid() || !(low < high)) return {};
        low = std::max(low, range.min);
        high = std::min(high, range.max);
        if (low >= high) return {};
        return Band{y(high), y(low)};
    }
};

// Automatic until a drag on the pane's own gutter takes the range over; then it is held through
// data, time and size changes until reset. The GUI thread changes it. The render thread reads the
// range and publishes the drawn map only in sync, while the GUI thread is blocked.
class PaneValueAxis {
public:
    static constexpr double kThresholdPx = 3;  // a click, or the jitter of one, takes nothing over
    static constexpr double kPxPerE = 100;     // the span changes by e over this travel
    static constexpr double kMinSpan = 1e-3, kMaxSpan = 1e15;
    bool automatic() const { return !held_; }
    uint64_t revision() const { return revision_; }
    PaneValueRange range(PaneValueRange fitted) const { return held_.value_or(fitted); }
    void publish(const PaneValueMap& drawn) { drawn_ = drawn; }
    const PaneValueMap& drawn() const { return drawn_; }

    // The value under the press stays under the press row. Up zooms in, as on the price axis.
    bool begin(double y) {
        drag_.reset();
        if (!drawn_.valid() || !std::isfinite(y)) return false;
        drag_ = Drag{drawn_.range, drawn_.value(y), y};
        return true;
    }
    bool drag(double y) {
        if (!drag_ || !std::isfinite(y)) return false;
        if (!drag_->moving) {
            if (std::abs(y - drag_->y) < kThresholdPx) return false;
            drag_->moving = true;
            drag_->y = y; // no jump at the threshold
            return false;
        }
        const auto& from = drag_->from;
        const double span = from.max - from.min;
        const double least = std::max(kMinSpan, std::max(std::abs(from.min), std::abs(from.max)) * 1e-6);
        const double factor = std::clamp(std::exp((y - drag_->y) / kPxPerE), std::min(1.0, least / span),
                                         std::max(1.0, kMaxSpan / span));
        const PaneValueRange next{drag_->anchor - (drag_->anchor - from.min) * factor,
                                  drag_->anchor + (from.max - drag_->anchor) * factor};
        if (!next.valid()) return false;
        held_ = next;
        ++revision_;
        return true;
    }
    void end() { drag_.reset(); }
    bool reset() {
        drag_.reset();
        if (!held_) return false;
        held_.reset();
        ++revision_;
        return true;
    }
private:
    struct Drag {
        PaneValueRange from;
        double anchor = 0, y = 0;
        bool moving = false;
    };
    std::optional<PaneValueRange> held_;
    std::optional<Drag> drag_;
    PaneValueMap drawn_;
    uint64_t revision_ = 0;
};

// Round values (1, 2, 2.5 or 5 times a power of ten) at least `spacingPx` apart. Every label of one
// axis has the same unit and decimals, enough to tell two neighbouring ticks apart.
struct PaneTicks {
    static constexpr int kMax = 32;
    static constexpr double kSpacingRows = 1.4; // of a label row, between two graduated ticks
    std::array<double, kMax> values{};
    int count = 0, unit = 0, decimals = 0; // unit: thousands exponent (k, M, B, T)
    double step = 0;
    static double scaleOf(int unit) { return std::pow(1000.0, unit); }
    // The fewest decimals that write the step exactly: 0 for 25, 1 for 2.5, 2 for 0.25.
    static int decimalsFor(double step) {
        int places = 0;
        for (; places < 9; ++places, step *= 10)
            if (std::abs(step - std::round(step)) <= 1e-6 * step) break;
        return places;
    }
    static double roundedStep(double raw) {
        const double power = std::pow(10.0, std::floor(std::log10(raw)));
        if (!std::isfinite(power) || !(power > 0)) return 0;
        for (const double lead : {1., 2., 2.5, 5.})
            if (raw / power <= lead + 1e-9) return power * lead;
        return power * 10;
    }
    static PaneTicks of(const PaneValueMap& map, double spacingPx) {
        PaneTicks out;
        if (!map.valid() || !(spacingPx > 0)) return out;
        const double raw = (map.range.max - map.range.min) * spacingPx / (map.bottom - map.top);
        out.step = roundedStep(raw);
        if (!std::isfinite(out.step) || !(out.step > 0)) return out;
        const double first = std::ceil(map.range.min / out.step - 1e-9), last = std::floor(map.range.max / out.step + 1e-9);
        double largest = 0;
        for (double k = first; k <= last && out.count < kMax; ++k) {
            const double value = k == 0 ? 0 : k * out.step; // no negative zero
            out.values[size_t(out.count++)] = value;
            largest = std::max(largest, std::abs(value));
        }
        while (out.unit < 4 && largest >= scaleOf(out.unit + 1)) ++out.unit;
        // 87.123k and 87.124k read worse than 87,123 and 87,124.
        while (out.unit > 0 && decimalsFor(out.step / scaleOf(out.unit)) > 2) --out.unit;
        out.decimals = decimalsFor(out.step / scaleOf(out.unit));
        return out;
    }
    // Puts a fixed level (an oscillator's 30 or 70) among the ticks, in place of any graduated tick
    // closer than `clearPx`. A level outside the range changes nothing.
    void include(double level, const PaneValueMap& map, double clearPx) {
        if (!map.valid() || !map.contains(level)) return;
        int kept = 0;
        for (int i = 0; i < count; ++i)
            if (std::abs(map.y(values[size_t(i)]) - map.y(level)) >= clearPx) values[size_t(kept++)] = values[size_t(i)];
        kept = std::min(kept, kMax - 1);
        values[size_t(kept)] = level;
        count = kept + 1;
        std::sort(values.begin(), values.begin() + count);
        decimals = std::min(9, std::max(decimals, decimalsFor(level / scaleOf(unit))));
    }
    // `extra` decimals beyond the ticks', for a value between them. Returns the length.
    int format(double value, char (&out)[24], int extra = 0) const {
        out[0] = '\0';
        if (!std::isfinite(value)) return 0;
        if (value == 0) return out[0] = '0', out[1] = '\0', 1;
        const int places = std::min(decimals + extra, 9);
        double shown = value / scaleOf(unit);
        if (std::abs(shown) < 0.5 * std::pow(10.0, -places)) shown = 0;
        static constexpr const char* kUnits[] = {"", "k", "M", "B", "T"};
        return std::clamp(std::snprintf(out, sizeof(out), "%.*f%s", places, shown, shown == 0 ? "" : kUnits[unit]), 0, 23);
    }
};

// The index of the point whose bar [timeMs, timeMs + duration) holds `timeMs`, or -1: a gap, the
// future and the time before the first bar have no point, and no neighbour stands in for one.
template<class Points>
int paneBarAt(const Points& points, int count, double timeMs, int64_t duration) {
    if (!std::isfinite(timeMs) || count <= 0) return -1;
    const auto begin = points.begin(), end = begin + count;
    const auto after = std::upper_bound(begin, end, timeMs, [](double t, const auto& p) { return t < double(p.timeMs); });
    if (after == begin) return -1;
    return timeMs < double((after - 1)->timeMs) + double(duration) ? int(after - begin) - 1 : -1;
}
// The same, only when that bar has a finite value.
template<class Points>
int paneSampleAt(const Points& points, int count, double timeMs, int64_t duration) {
    const int bar = paneBarAt(points, count, timeMs, duration);
    return bar >= 0 && std::isfinite(points[size_t(bar)].value) ? bar : -1;
}
} // namespace chart
