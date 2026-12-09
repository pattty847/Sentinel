#pragma once
// The price camera's zoom limits, free of the heatmap tick (owner decisions
// 2026-12-05): a tick change never changes them.
// - Zoom-out: a span of at most twice the price rounded up to a power of two (2x to 4x
//   the price; the power of two keeps the limit still while the price moves). 0 (no
//   limit) before a price is known: the effective tick (rows of at least one device px
//   over the whole preset ladder) keeps any finite span drawable.
// - Zoom-in: kMinZoomRows rows of the finest offered preset, a fact of the symbol's data,
//   not the selected tick. 0 before the data is known.
// Pure; no Qt.
#include <cmath>

namespace chart {

// View bounds are doubles in price, not integer ticks. Translate an invalid window
// without changing its scale; assigning zero makes the floor exact at every price scale.
inline void floorPriceWindow(double& lo, double& hi) {
    if (lo < 0 && hi > lo && std::isfinite(lo) && std::isfinite(hi)) {
        hi -= lo;
        lo = 0.0;
    }
}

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

// What sets the zoom-out limit: the price now. After a symbol switch the stored window
// is the previous symbol's until it is seeded or carried (no limit until then, so the new
// price never clamps the old window). Then the book mid, the last trade, the recording's
// recent mid, the newest visible close: the first that is positive.
struct PriceReferenceInputs {
    bool reseedPending = false, carryPending = false;
    double bookMid = 0, lastTrade = 0;
};
template <class RecentMid, class NewestClose>
double referencePrice(const PriceReferenceInputs& in, RecentMid recentMid, NewestClose newestClose) {
    if (in.reseedPending || in.carryPending) return 0;
    if (in.bookMid > 0) return in.bookMid;
    if (in.lastTrade > 0) return in.lastTrade;
    if (const double mid = recentMid(); mid > 0) return mid;
    return newestClose();
}

inline PriceSpanLimits priceSpanLimits(double finestTick, double referencePrice) {
    PriceSpanLimits limits;
    if (std::isfinite(finestTick) && finestTick > 0) limits.minSpan = kMinZoomRows * finestTick;
    limits.maxSpan = 2 * powerOfTwoAtLeast(referencePrice);
    return limits;
}

} // namespace chart
