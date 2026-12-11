#include "ChartHeaderRules.hpp"
#include <QLocale>
#include <algorithm>
#include <cmath>

namespace chartheader {

QString fixedText(double value) {
    // The amount grammar of LiquidityRangeScale::amountText (fixed notation,
    // thousands separators, never an exponent) without its 3-digit rounding and
    // floor: a tick is exact, so it keeps up to 12 significant digits. The explicit
    // US locale groups whole and fractional values alike ("123,456.789"), whatever
    // the system locale.
    if (!std::isfinite(value) || value <= 0) return QStringLiteral("0");
    const int decimals = std::clamp(11 - int(std::floor(std::log10(value))), 0, 12);
    QString text = QLocale(QLocale::English, QLocale::UnitedStates).toString(value, 'f', decimals);
    if (text.contains(QLatin1Char('.'))) {
        while (text.endsWith(QLatin1Char('0'))) text.chop(1);
        if (text.endsWith(QLatin1Char('.'))) text.chop(1);
    }
    return text;
}

QString tickText(int64_t units, double priceScale, sentinel::PriceDisplayUnit unit) {
    if (units <= 0 || !(priceScale > 0)) return QStringLiteral("-");
    if (unit.scaled())
        return fixedText(unit.toDisplay(double(units) / priceScale)) + QLatin1Char(' ') + QLatin1String(unit.tag());
    return QStringLiteral("$") + fixedText(double(units) / priceScale);
}

std::vector<TickPresetEntry> tickPresetEntries(const TickSelectorState &state) {
    const int64_t shown = state.shownUnits();
    const bool shownOffered =
        shown > 0 && std::find(state.offeredUnits.begin(), state.offeredUnits.end(), shown) != state.offeredUnits.end();
    std::vector<int64_t> units = state.offeredUnits;
    if (shown > 0 && !shownOffered) {
        units.push_back(shown);
        std::sort(units.begin(), units.end());
    }
    std::vector<TickPresetEntry> entries;
    entries.reserve(units.size());
    for (const int64_t u : units) {
        TickPresetEntry entry;
        entry.units = u;
        entry.offered = u != shown || shownOffered;
        entry.current = u == shown;
        const bool hidden = !entry.offered && state.shownBuildable;
        entry.text = tickText(u, state.priceScale, state.unit) +
            (entry.offered ? QString() : hidden ? QStringLiteral(" (hidden)") : QStringLiteral(" (unavailable)"));
        if (hidden) entry.toolTip = QStringLiteral("Not in the menu for this symbol; still drawn from your saved setting.");
        else if (!entry.offered) entry.toolTip = QStringLiteral("No loaded data builds this tick; its columns are veiled.");
        entries.push_back(std::move(entry));
    }
    return entries;
}

ControlVisibility controlVisibility(const ModeState &mode) {
    ControlVisibility v;
    // Fixed slots: tick and candle style keep their place in every mode and are
    // disabled while their layers are off, so nothing to their right moves.
    v.tickSelector = true;
    v.rangeSlider = mode.heatmap;
    v.candleStyle = true;
    return v;
}

} // namespace chartheader
