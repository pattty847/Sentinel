#pragma once
// The price camera's zoom limits, free of the heatmap tick and its mode (owner decisions
// 2026-12-05): a tick or Auto/Manual change never changes them.
// - Zoom-out: a span of at most twice the price rounded up to a power of two (2x to 4x
//   the price; the power of two keeps the limit still while the price moves). 0 (no
//   limit) before a price is known: the effective tick (rows of at least one device px
//   over the whole preset ladder) keeps any finite span drawable.
// - Zoom-in: kMinZoomRows rows of the finest offered preset, a fact of the symbol's data,
//   not the selected tick. 0 before the data is known.
// Pure; no Qt.
#include <cmath>

namespace chart {

struct PriceSpanLimits {
    double minSpan = 0, maxSpan = 0;
    bool operator==(const PriceSpanLimits&) const = default;
};

inline constexpr int kMinZoomRows = 4;

// The smallest power of two at least `price` (0 for a non-positive or non-finite price).
inline double powerOfTwoAtLeast(double price) {
    if (!std::isfinite(price) || !(price > 0)) return 0;
    int exponent = 0;
    const double mantissa = std::frexp(price, &exponent); // price = mantissa * 2^exponent, mantissa in [0.5, 1)
    return std::ldexp(1.0, mantissa == 0.5 ? exponent - 1 : exponent);
}

inline PriceSpanLimits priceSpanLimits(double finestTick, double referencePrice) {
    PriceSpanLimits limits;
    if (std::isfinite(finestTick) && finestTick > 0) limits.minSpan = kMinZoomRows * finestTick;
    limits.maxSpan = 2 * powerOfTwoAtLeast(referencePrice);
    return limits;
}

} // namespace chart
