#pragma once
// Heatmap resolution policy: whole-pixel columns and buildable price-tick presets.
// - Timeframe: chosen by the user only. A column is exactly the timeframe; zoom never
//   changes it (there is no auto-timeframe). The heatmap retains its density envelope;
//   the camera's independent interval cap lives in ChartSurface.hpp.
// - Tick: a locked Manual preset, drawn with rows of at least one device pixel: a finer
//   one draws the finest coarser buildable preset (flooredTickUnitsIf); the choice stays.
// - Presets: {1, 2, 2.5, 5} x 10^k in price units, multiples of the common tick of
//   the data in view. All tick arithmetic is in integer price units
//   (price * priceScale), as recording::ladderTickUnits.
// Pure functions and value types; any thread.
#include "ChartSurface.hpp"
#include "SparseColumns.hpp"
#include "../servermodel/PriceLadder.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace heatmap {
// Migration only (near/deep HMC2 layers); not a product rule.
inline std::string_view layerFor(double tick, double deepTick, int64_t tfMs) {
    return tfMs >= kHourMs || tick >= deepTick ? "deep" : "near";
}

// ------------------------------------------------------------------ presets

// Every preset {1, 2, 2.5, 5} x 10^k that is a whole number of price units, ascending.
inline const std::vector<int64_t> &presetLadderUnits() {
    static const std::vector<int64_t> ladder = [] {
        std::vector<int64_t> out;
        static constexpr int64_t kMantissaTenths[] = {10, 20, 25, 50};
        int64_t decade = 1;
        for (int k = 0; k < 19; ++k) {
            for (const int64_t m : kMantissaTenths) {
                if (decade > std::numeric_limits<int64_t>::max() / m) return out;
                const int64_t tenths = m * decade;
                if (tenths % 10 == 0) out.push_back(tenths / 10);
            }
            if (decade > std::numeric_limits<int64_t>::max() / 10) break;
            decade *= 10;
        }
        return out;
    }();
    return ladder;
}
inline bool isPresetUnits(int64_t units) {
    const auto &ladder = presetLadderUnits();
    return std::binary_search(ladder.begin(), ladder.end(), units);
}
// True when a display tick can be built from a native grid (or set of grids)
// whose common tick is commonUnits: the tick is a whole multiple of it.
inline bool buildsOn(int64_t tickUnits, int64_t commonUnits) {
    return tickUnits > 0 && commonUnits > 0 && tickUnits % commonUnits == 0;
}
// Smallest preset >= minUnits that is a multiple of commonUnits; 0 if none.
inline int64_t presetAtLeast(double minUnits, int64_t commonUnits) {
    if (commonUnits <= 0 || std::isnan(minUnits)) return 0;
    for (const int64_t p : presetLadderUnits())
        if (double(p) >= minUnits && p % commonUnits == 0) return p;
    return 0;
}
// Price <-> integer price units. 0 for non-positive or non-finite input.
inline int64_t toUnits(double price, double priceScale) {
    const double units = price * priceScale;
    if (!std::isfinite(units) || units <= 0 || units >= 0x1p62) return 0;
    return int64_t(std::llround(units));
}
inline double fromUnits(int64_t units, double priceScale) {
    return priceScale > 0 ? double(units) / priceScale : 0;
}

// Temporary menu policy until W-0447 redesigns the storage grid; delete then.
// Prices are whole dollars so conversion to a symbol's integer price units is exact.
inline std::span<const int64_t> allowedTickMenuPrices(std::string_view symbol) {
    static constexpr std::array<int64_t, 9> btc{1, 2, 5, 10, 20, 25, 50, 100, 200};
    static constexpr std::array<int64_t, 8> eth{1, 2, 5, 10, 20, 25, 50, 100};
    static constexpr std::array<std::pair<std::string_view, std::span<const int64_t>>, 2> table{{
        {"BTC-USD", btc}, {"ETH-USD", eth}
    }};
    for (const auto &[name, prices] : table)
        if (symbol == name) return prices;
    return {};
}

// Intersect the temporary symbol list with presets buildable by loaded data.
// The ladder and saved Manual ticks remain independent of this menu policy.
inline std::vector<int64_t> tickMenuPresetUnits(std::string_view symbol, double priceScale,
                                                 std::vector<int64_t> offered, bool *fellBack = nullptr) {
    if (fellBack) *fellBack = false;
    const auto prices = allowedTickMenuPrices(symbol);
    if (prices.empty()) return offered;
    if (!std::isfinite(priceScale) || priceScale < 1 || priceScale != std::floor(priceScale) ||
        priceScale > double(std::numeric_limits<int64_t>::max() / prices.back())) {
        if (fellBack && !offered.empty()) *fellBack = true;
        return offered;
    }
    const auto scale = int64_t(priceScale);
    std::vector<int64_t> filtered;
    filtered.reserve(prices.size());
    for (const int64_t price : prices) {
        const int64_t units = price * scale;
        if (std::binary_search(offered.begin(), offered.end(), units)) filtered.push_back(units);
    }
    if (filtered.empty() && !offered.empty()) {
        if (fellBack) *fellBack = true;
        return offered;
    }
    return filtered;
}

// Manual one-pixel fallback: retain the default switch margin independently of settings.
inline constexpr double kTickFloorMargin = 0.25;

// ------------------------------------------------------------------ floor
// The tick drawn for a requested one (the Manual choice) with a floor of
// one device pixel per row. `current` is the tick drawn now, `unitsPerPx` price units per
// device pixel of the view. A coarser preset p is taken from the first tier that has one
// with rows of at least 1 px: `builds(p)` (it may be drawn instead, e.g. it keeps every
// row the requested tick builds), then `aligned(p)` (it is drawn wherever its bins are
// whole, e.g. a multiple of the data's grid), then any preset (the rows veil). The floor
// wins over coverage: no tier leaves rows under 1 px.
// - Requested rows of at least 1 px: the requested tick.
// - Finer: the finest preset above it in that tier with rows of at least 1 px.
// - A coarser current tick stays while its rows are at least 1 px and it is in that tier,
//   and no finer candidate of the tier (the requested one included) has rows of 1 + h;
//   then the finest such one.
// A fixed point: re-evaluating at the same zoom returns the same tick (the tier is a fact
// of the view, not of the current tick). The whole ladder is searched (no menu cap). Past
// its end the requested tick stays (rows under 1 px).
template <class Builds, class Aligned>
inline int64_t flooredTickUnitsIf(int64_t requested, int64_t current, double unitsPerPx, Builds builds,
                                  double hysteresis, Aligned aligned) {
    if (!isPresetUnits(requested) || !std::isfinite(unitsPerPx) || !(unitsPerPx > 0)) return requested;
    const double h = std::isfinite(hysteresis) ? std::clamp(hysteresis, 0.0, 0.9) : 0.0;
    // Rows of exactly one pixel (a fit of P = 1) count as one pixel despite rounding.
    auto rows = [&](int64_t p) { return double(p) / unitsPerPx * (1 + 1e-9); };
    enum Tier { Builds_, Aligned_, Any };
    auto inTier = [&](int64_t p, Tier tier) {
        return p == requested || tier == Any || (tier == Builds_ ? builds(p) : aligned(p));
    };
    auto search = [&](double minPx, Tier tier) {
        for (const auto p : presetLadderUnits())
            if (p >= requested && rows(p) >= minPx && inTier(p, tier)) return p;
        return int64_t{0};
    };
    const bool coarsened = current > requested && isPresetUnits(current) && rows(current) >= 1;
    if (!coarsened && rows(requested) >= 1) return requested;
    const Tier tier = search(1, Builds_) > 0 ? Builds_ : search(1, Aligned_) > 0 ? Aligned_ : Any;
    if (coarsened && inTier(current, tier)) {
        const int64_t finer = search(1 + h, tier);
        return finer > 0 && finer < current ? finer : current;
    }
    if (rows(requested) >= 1) return requested;
    const int64_t floor = search(1, tier);
    return floor > 0 ? floor : requested;
}
// Without an aligned tier: coarser presets that build, else the plain floor.
template <class Builds>
inline int64_t flooredTickUnitsIf(int64_t requested, int64_t current, double unitsPerPx, Builds builds,
                                  double hysteresis) {
    return flooredTickUnitsIf(requested, current, unitsPerPx, builds, hysteresis, [](int64_t) { return false; });
}

// ------------------------------------------------------------------ Manual
// Presets offered to Manual, ascending, at most maxUnits: every preset that at
// least one of the loaded native grids (given by their common ticks) can build.
// A preset some of the data cannot build is still offered; those regions draw
// the veil and the UI shows the resolution indicator (spec rule 2).
inline std::vector<int64_t> manualPresetUnits(const std::vector<int64_t> &gridCommonUnits, int64_t maxUnits) {
    std::vector<int64_t> out;
    for (const int64_t p : presetLadderUnits()) {
        if (p > maxUnits) break;
        for (const int64_t c : gridCommonUnits)
            if (buildsOn(p, c)) { out.push_back(p); break; }
    }
    return out;
}

// ------------------------------------------------------------------ clamps
// Interval capacity of a logical length (at least one). Preserve fractional item
// widths: source admission compares stored spans, not a rounded bucket count.
inline double chartCells(double logicalPx) { return std::max(1.0, logicalPx / kMinChartCellLogicalPx); }
// Heatmap density envelope: one column per logical px (including odd logical widths),
// also bounded by the camera's hard interval cap.
inline double maxTimeSpanMs(double widthLogical, int64_t tfMs) {
    return std::isfinite(widthLogical) && widthLogical > 0 && tfMs > 0
        ? std::min(chartCells(widthLogical), double(kMaxChartColumns)) * double(tfMs) : 0;
}
// Shrinks [lo, hi) about its centre so hi - lo <= maxSpan (no-op if maxSpan <= 0).
inline void clampSpan(double &lo, double &hi, double maxSpan) {
    if (!(maxSpan > 0) || !(hi - lo > maxSpan)) return;
    const double centre = (lo + hi) * 0.5;
    lo = centre - maxSpan * 0.5;
    hi = centre + maxSpan * 0.5;
}

// The Manual tick per (symbol, timeframe), so BTC 1m can keep $1 while BTC 1h
// keeps $25 (spec rule 2). Units are integer price units of the symbol's grid.
class ManualTickMemory {
public:
    std::optional<int64_t> get(const std::string &symbol, int64_t tfMs) const {
        const auto it = ticks_.find({symbol, tfMs});
        return it == ticks_.end() ? std::nullopt : std::optional<int64_t>(it->second);
    }
    // Stores a preset; returns false (and stores nothing) for a non-preset.
    bool set(const std::string &symbol, int64_t tfMs, int64_t units) {
        if (symbol.empty() || tfMs <= 0 || !isPresetUnits(units)) return false;
        ticks_[{symbol, tfMs}] = units;
        return true;
    }
    void erase(const std::string &symbol, int64_t tfMs) { ticks_.erase({symbol, tfMs}); }
    const std::map<std::pair<std::string, int64_t>, int64_t> &entries() const { return ticks_; }
private:
    std::map<std::pair<std::string, int64_t>, int64_t> ticks_;
};
} // namespace heatmap
