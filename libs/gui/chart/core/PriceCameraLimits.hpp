#pragma once
// What bounds the price camera, free of the heatmap tick: a tick change never changes it.
// - The stored window is signed. Empty space below zero is a view like any other.
// - Zoom-in: kMinZoomRows rows of the finest offered preset, a fact of the symbol's data,
//   not the selected tick. 0 before the data is known.
// - Zoom-out and pan: no limit of their own, only the prices the chart's arithmetic can
//   hold (representablePriceWindow), whatever the price is now.
// Pure; no Qt.
#include <algorithm>
#include <cmath>

namespace chart {

// HeatmapGpuBinner refuses a grid whose bins reach 2^31 native rows from price zero, and its
// node bins the window plus its height on each side: three times the largest price, and a bin.
// A quarter of 2^31 rows therefore always fits.
inline constexpr double kMaxNativeRows = 0x1p29;
// Prices in integer units (and ticks of at least one unit) stay inside an int64 with the same
// margin, and the preset ladder still has rows of one device pixel over the widest window. A
// recording's own prices are below 2^53 units (roller::deriveGrid).
inline constexpr double kMaxPriceUnits = 0x1p58;
// Narrower than this share of its own prices, a window's edges round to visible pixels.
inline constexpr double kMinRelativePriceSpan = 0x1p-32;
inline constexpr double kMinPriceSpan = 1e-18; // the same for a window about zero

// The largest price, of either sign, a view may reach. nativeTick: the finest row the heatmap
// holds, at least one price unit; 0: none, nothing is binned. priceScale 0: not known yet.
inline double maxPriceMagnitude(double nativeTick, double priceScale) {
    const double unit = std::isfinite(priceScale) && priceScale > 0 ? 1 / priceScale : 0;
    const double most = kMaxPriceUnits * (unit > 0 ? unit : 1);
    return std::isfinite(nativeTick) && nativeTick > 0 ? std::min(most, kMaxNativeRows * std::max(nativeTick, unit))
                                                       : most;
}

// Finite, ordered and inside the chart's arithmetic.
inline bool representablePriceWindow(double lo, double hi, double maxMagnitude) {
    if (!std::isfinite(lo) || !std::isfinite(hi)) return false;
    const double magnitude = std::max(std::abs(lo), std::abs(hi));
    return magnitude <= maxMagnitude && hi - lo >= std::max(kMinPriceSpan, magnitude * kMinRelativePriceSpan);
}

inline constexpr int kMinZoomRows = 4;
inline double minPriceSpan(double finestTick) {
    return std::isfinite(finestTick) && finestTick > 0 ? kMinZoomRows * finestTick : 0;
}

// The price now, which the heatmap's default tick and tick brightness start from. After a
// symbol switch the stored window is the previous symbol's until it is seeded or carried
// (none until then). Then the book mid, the last trade, the recording's recent mid, the
// newest visible close: the first that is positive.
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

} // namespace chart
