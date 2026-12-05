#pragma once
// The chart header's pure rules (GUI thread, no widgets): which controls the active
// layers use, the tick selector's state and the text of a tick. The header strip
// model, the chart controls, the settings dialog and the Agent API share them.
#include "PriceDisplayUnit.hpp"
#include <QString>
#include <cstdint>
#include <vector>

namespace chartheader {

// The heatmap tick selector (spec rules 2 and 4). Auto shows the drawn tick, Manual
// the locked preset; the preset list is what some loaded data can build (rule 4
// option B). Disabled (with reason) while no chart is attached.
struct TickSelectorState {
    bool enabled = false;
    QString disabledReason;
    bool manual = false;
    int64_t drawnUnits = 0;            // the tick drawn now (0: none yet)
    int64_t manualUnits = 0;           // the locked Manual preset
    std::vector<int64_t> offeredUnits; // presets some loaded data can build
    double priceScale = 100;           // price units per price
    QString indicator;                 // veiled availability (empty: none)
    sentinel::PriceDisplayUnit unit;   // the symbol's display unit (PEPE: x1M)
    bool operator==(const TickSelectorState &) const = default;
    // The tick the selector shows: the locked preset in Manual, the drawn one in Auto.
    int64_t shownUnits() const { return manual ? manualUnits : drawnUnits; }
};

// "$0.5"; in a scaled unit "0.01 x1M" (PEPE's 1e-8 tick); "-" for none.
QString tickText(int64_t units, double priceScale, sentinel::PriceDisplayUnit unit = {});
// A positive value in fixed notation with its significant digits (no exponent).
QString fixedText(double value);

// One entry of a preset list (the tick menu, the dialog's combo): only offered
// presets are selectable; a shown value no loaded data builds (a locked Manual
// tick) is listed in order, marked unavailable and disabled.
struct TickPresetEntry {
    int64_t units = 0;
    QString text;
    bool offered = true;
    bool current = false;
    QString toolTip; // why an entry is unavailable
};
std::vector<TickPresetEntry> tickPresetEntries(const TickSelectorState &state);

// Fixed slots in a fixed order: symbol, modes, timeframe, tick, candle style,
// mode-specific, then the actions pinned right. controlVisibility() is the ONE place
// the rules live:
// - tick and candle style always keep their slot, so a mode switch moves nothing to
//   their right; the tick is disabled only while both the heatmap and the footprint
//   are off (the footprint bins on the tick), candle style while candles are off;
// - liquidity range: heatmap is on;
// - palette, label visibility and label currency: the gear menu, leaving the strip
//   for navigation and data controls;
// - TPO session: TPO or volume profile is on (the profile follows the TPO session);
//   TPO layout: TPO is on.
struct ModeState {
    bool heatmap = true, footprint = false, tpo = false, volumeProfile = false, candles = true;
    bool operator==(const ModeState &) const = default;
    bool tickLayerOn() const { return heatmap || footprint; }
};
struct ControlVisibility {
    bool tickSelector = false, palette = false, liquidity = false, rangeSlider = false;
    bool candleStyle = false, tpoSession = false, tpoLayout = false;
    bool labelsToggle = false;
    bool operator==(const ControlVisibility &) const = default;
};
ControlVisibility controlVisibility(const ModeState &mode);

} // namespace chartheader
