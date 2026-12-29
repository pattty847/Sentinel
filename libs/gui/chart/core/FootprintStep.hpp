#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numeric>

namespace chart {
// A native row's price as a reduced fraction. Zero means there is no usable row.
struct FootprintStep {
    int64_t units = 0, scale = 1;
    double price() const { return double(units) / double(scale); }
    bool operator==(const FootprintStep&) const = default;

    // The integer and ULP checks of flow::chunks::tickUnits, without throwing on a bad bar.
    static FootprintStep fromTick(double tick, int64_t priceScale) {
        const double scaled = tick * double(priceScale);
        if (priceScale <= 0 || !(scaled >= .5 && scaled < 0x1p63)) return {};
        const int64_t n = std::llround(scaled);
        const double ulp = std::nextafter(scaled, std::numeric_limits<double>::infinity()) - scaled;
        if (std::abs(double(n) - scaled) > std::clamp(2 * ulp, 1e-6, .499)) return {};
        const auto divisor = std::gcd(n, priceScale);
        return {n / divisor, priceScale / divisor};
    }

    // On the same scale this is the GCD in price units. Across scales the
    // reduced denominators need their least common multiple.
    FootprintStep common(FootprintStep other) const {
        if (!units) return other;
        if (!other.units || *this == other) return *this;
        const int64_t factor = other.scale / std::gcd(scale, other.scale);
        if (scale > INT64_MAX / factor) return {};
        return {std::gcd(units, other.units), scale * factor};
    }

    // Smallest price interval containing whole bins from *both* sources.
    // Steps are reduced, so the numerator uses LCM and the denominator GCD.
    FootprintStep commonMultiple(FootprintStep other) const {
        if (!units || !other.units) return {};
        const auto factor = other.units / std::gcd(units, other.units);
        if (units > INT64_MAX / factor) return {};
        return {units * factor, std::gcd(scale, other.scale)};
    }

    // Exact whole rows in this step, or zero if it cannot be represented on grid.
    int64_t multipleOf(FootprintStep grid) const {
        if (!units || !grid.units || units % grid.units || grid.scale % scale) return 0;
        const int64_t n = units / grid.units, factor = grid.scale / scale;
        return n <= INT64_MAX / factor ? n * factor : 0;
    }
};
} // namespace chart
