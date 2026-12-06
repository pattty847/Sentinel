#pragma once
// Heatmap resolution policy: whole-pixel columns and buildable price-tick presets.
// - Timeframe: chosen by the user only. A column is exactly the timeframe; zoom never
//   changes it (there is no auto-timeframe). Time zoom-out clamps at one column per pixel.
// - Tick: Auto (smallest preset at least minRowPx tall, with hysteresis) or Manual
//   (a locked preset). Either is drawn with rows of at least one device pixel: a finer
//   one draws the finest coarser buildable preset (flooredTickUnitsIf); the choice stays.
// - Presets: {1, 2, 2.5, 5} x 10^k in price units, multiples of the common tick of
//   the data in view. All tick arithmetic is in integer price units
//   (price * priceScale), as recording::ladderTickUnits.
// Pure functions and value types; any thread.
#include "ChartSurface.hpp"
#include "SparseColumns.hpp"
#include "../servermodel/PriceLadder.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace heatmap {
// The smallest price-ladder tick that is at least minRowPx tall (no hysteresis).
// Defaults retain the BTC-USD near-grid policy; callers with other instruments
// supply their grid. The legacy page path (RecordingBandPolicy) uses this.
inline double idealTick(double minPrice, double maxPrice, double heightPx, double minRowPx,
                        double finestTick = 1.0, double priceScale = 100.0) {
    if (!std::isfinite(minPrice) || !std::isfinite(maxPrice) || maxPrice <= minPrice ||
        !std::isfinite(heightPx) || heightPx <= 0 || !std::isfinite(minRowPx) || minRowPx <= 0 ||
        !std::isfinite(finestTick) || finestTick <= 0 || !std::isfinite(priceScale) || priceScale <= 0 ||
        finestTick * priceScale >= 0x1p63) return 0;
    return recording::ladderTick((maxPrice - minPrice) / heightPx * minRowPx, finestTick, priceScale);
}
// Migration only (near/deep HMC2 layers); not a product rule.
inline std::string_view layerFor(double tick, double deepTick, int64_t tfMs) {
    return tfMs >= kHourMs || tick >= deepTick ? "deep" : "near";
}

// ------------------------------------------------------------------ presets
enum class TickMode : uint8_t { Auto, Manual };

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

// ------------------------------------------------------------------ Auto
struct AutoTickParams {
    double minRowPx = 2;      // physical pixels
    double hysteresis = 0.25; // h, clamped to [0, 0.9]
};

// Auto tick, stateful: `currentUnits` is the tick drawn now (0 = none yet, which
// evaluates fresh). `unitsPerPx` is price units per physical pixel of the view.
// Rows of tick T are T / unitsPerPx pixels tall.
// - Target: the smallest preset (multiple of commonUnits) whose rows are >= minRowPx.
// - Step finer only to a preset whose rows are >= minRowPx * (1 + h).
// - Step coarser only when the current rows fall below minRowPx * (1 - h); then
//   take the target. A current tick the data in view cannot build is replaced by
//   the target at once (Auto may skip to the finest compatible preset).
// With h = 0 this is the plain target (idealTick). For h > 0 the result is a fixed
// point: re-evaluating at the same zoom never changes it, and a zoom that stays
// inside the hysteresis band around a threshold never flips it.
// The predicate overload shares the slice-T hysteresis with multi-source policy.
// Eligibility need not be one LCM: a fine source may cover just the rows in view.
template <class Builds>
inline int64_t autoTickUnitsIf(int64_t currentUnits, double unitsPerPx, Builds builds,
                               const AutoTickParams &params = {}) {
    if (!std::isfinite(unitsPerPx) || !(unitsPerPx > 0) || !std::isfinite(params.minRowPx) ||
        !(params.minRowPx > 0)) return 0;
    auto atLeast = [&](double minimum) {
        for (const auto p : presetLadderUnits()) if (double(p) >= minimum && builds(p)) return p;
        return int64_t{0};
    };
    const double h = std::isfinite(params.hysteresis) ? std::clamp(params.hysteresis, 0.0, 0.9) : 0.0;
    const int64_t target = atLeast(params.minRowPx * unitsPerPx);
    if (!isPresetUnits(currentUnits) || !builds(currentUnits)) return target;
    if (double(currentUnits) / unitsPerPx < params.minRowPx * (1 - h)) return target;
    const int64_t finer = atLeast(params.minRowPx * (1 + h) * unitsPerPx);
    return finer > 0 && finer < currentUnits ? finer : currentUnits;
}
inline int64_t autoTickUnits(int64_t currentUnits, int64_t commonUnits, double unitsPerPx,
                             const AutoTickParams &params = {}) {
    return autoTickUnitsIf(currentUnits, unitsPerPx,
                          [=](int64_t p) { return buildsOn(p, commonUnits); }, params);
}

// ------------------------------------------------------------------ floor
// The tick drawn for a requested one (the Manual choice, or Auto's pick) with a floor of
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
// Whole cells of kMinChartCellLogicalPx that fit a logical length (at least one).
inline double chartCells(double logicalPx) { return std::max(1.0, std::floor(logicalPx / kMinChartCellLogicalPx)); }
// Time zoom-out stops at one column per kMinChartCellLogicalPx logical px (spec rule 1).
inline double maxTimeSpanMs(double widthLogical, int64_t tfMs) {
    return std::isfinite(widthLogical) && widthLogical > 0 && tfMs > 0 ? chartCells(widthLogical) * double(tfMs) : 0;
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
