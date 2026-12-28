#pragma once

#include <algorithm>
#include <cmath>

namespace chart::axis_label {
struct Rows {
    double top = 0, height = 0;
    bool countdownAbove = false;
};

// Keep the primary row on the price. At the bottom the countdown fits
// above it. Countdown alone takes the primary row, without a blank price.
inline Rows place(double centre, double bottom, double priceHeight, double countdownHeight) {
    const double height = priceHeight + countdownHeight;
    if (!(height > 0 && bottom >= height && std::isfinite(centre))) return {};
    const double first = priceHeight > 0 ? priceHeight : countdownHeight;
    const double top = centre - first / 2;
    const bool above = priceHeight > 0 && countdownHeight > 0 && top + height > bottom;
    return {std::clamp(above ? top - countdownHeight : top, 0., bottom - height), height, above};
}

// Both badges stay on their own price rows. The pointer's badge moves
// inward only if the actual, edge-clamped spans meet after pixel snapping.
inline bool movePointerInside(double top, double height, double labelTop, double labelBottom) {
    return labelBottom > labelTop && top < labelBottom + 1 && top + height > labelTop - 1;
}
} // namespace chart::axis_label
