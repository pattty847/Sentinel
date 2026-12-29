#pragma once
// The chart header's pure rules (GUI thread, no widgets): which controls the active
// layers use, the tick selector's state and the text of a tick. The header strip
// model, the chart controls, the settings dialog and the Agent API share them.
#include "PriceDisplayUnit.hpp"
#include <QString>
#include <cstdint>
#include <vector>

namespace chartheader {

// The heatmap tick selector shows the locked preset; the menu lists buildable
// presets allowed for the symbol. Disabled (with reason) while no chart is attached.
struct TickSelectorState {
    bool enabled = false;
    QString disabledReason;
    int64_t drawnUnits = 0;            // the tick drawn now (0: none yet)
    int64_t manualUnits = 0;           // the locked Manual preset
    std::vector<int64_t> offeredUnits; // presets some loaded data can build
    double priceScale = 100;           // price units per price
    QString indicator;                 // veiled availability (empty: none)
    sentinel::PriceDisplayUnit unit;   // the symbol's display unit (PEPE: x1M)
    bool shownBuildable = false;       // a saved tick hidden by the menu can still draw
    bool suggested = false;            // reference preset, no explicit choice for this symbol/timeframe
    bool operator==(const TickSelectorState &) const = default;
    // The tick the selector shows: the locked preset.
    int64_t shownUnits() const { return manualUnits; }
};

// "$0.5"; in a scaled unit "0.01 x1M" (PEPE's 1e-8 tick); "-" for none.
QString tickText(int64_t units, double priceScale, sentinel::PriceDisplayUnit unit = {});
// A positive value in fixed notation with its significant digits (no exponent).
QString fixedText(double value);

// One entry of a preset list (the tick menu, the dialog's combo): only offered
// presets are selectable; a saved value outside the menu stays checked and
// disabled, marked hidden if buildable or unavailable if no loaded data builds it.
struct TickPresetEntry {
    int64_t units = 0;
    QString text;
    bool offered = true;
    bool current = false;
    QString toolTip; // why an entry is unavailable
};
std::vector<TickPresetEntry> tickPresetEntries(const TickSelectorState &state);

// Which chart controls the active layers use (the Agent API's ui.toolbar.shown).
// controlVisibility() is the ONE place the rules live:
// - tick and candle style: every mode (the header's layer menus set them while the layer
//   is off);
// - liquidity range: heatmap is on;
// - palette (the Heatmap menu), label visibility and label currency (the gear menu) are
//   not counted.
struct ModeState {
    bool heatmap = true, footprint = false, candles = true;
    bool operator==(const ModeState &) const = default;
    bool tickLayerOn() const { return heatmap || footprint; }
};
struct ControlVisibility {
    bool tickSelector = false, palette = false, liquidity = false, rangeSlider = false;
    bool candleStyle = false;
    bool labelsToggle = false;
    bool operator==(const ControlVisibility &) const = default;
};
ControlVisibility controlVisibility(const ModeState &mode);

// The candle styles in ChartLookSettings' order (0 Candle, 1 Hollow, 2 Line): each one's name
// and its icon in the owner's set (resources/icons/header/color/<icon>.svg). The header's
// Candles menu and the settings dialog's Style combo both show them.
struct CandleStyleChoice {
    const char *name;
    const char *icon;
};
inline constexpr CandleStyleChoice kCandleStyles[] = {
    {"Candle", "candles"}, {"Hollow", "candles-hollow"}, {"Line", "candles-line"}};

} // namespace chartheader
