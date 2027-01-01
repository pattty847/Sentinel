#include "PriceAxisModel.hpp"
#include "../render/GridViewState.hpp"
#include <QDebug>
#include "SentinelLogging.hpp"
#include "servermodel/PriceLadder.hpp"
#include "PriceUnits.hpp"
#include "ChartInstrument.hpp"
#include "chart/core/CandleReadout.hpp"
#include <algorithm>
#include <cmath>

namespace {

// Use enough integer price units to represent the cell tick without rounding it. The
// tolerance is relative to the scaled tick: an absolute one counted a 1e-8 tick as 0
// units at scale 1, so a tiny-priced product's labels stepped by $1 (none in view).
double priceScaleForTick(double tick) {
    double scale = 1.0;
    while (scale < 1e12) {
        const double units = tick * scale;
        if (units >= 0.5 && std::abs(units - std::round(units)) <= 1e-8 * units) break;
        scale *= 10.0;
    }
    return scale;
}

QString groupedPrice(double shown, int decimals) {
    QString text = QString::number(shown, 'f', decimals);
    const qsizetype dot = text.indexOf('.');
    const qsizetype end = dot < 0 ? text.size() : dot;
    for (qsizetype i = end - 3; i > 0 && text[i - 1] != '-'; i -= 3) text.insert(i, ',');
    return text;
}

bool isTickMultiple(double step, double tick) {
    const double quotient = step / tick;
    return std::abs(quotient - std::round(quotient)) <= 1e-8;
}

// Without a supplied tick: the view's ordinary resolution while it gives the range a few rows.
// Its steady decimals keep the axis, and so the plot, one width through small refits. A smaller
// range takes the decade of its own label spacing, which also holds the decimals (1, 2, 5).
double resolutionWithoutTick(double ordinary, double range, double spacing) {
    constexpr double kMinRows = 3;
    return ordinary * kMinRows <= range ? ordinary : std::pow(10.0, std::floor(std::log10(spacing)));
}

} // namespace

PriceAxisModel::PriceAxisModel(QObject* parent)
    : AxisModel(parent) {
    connect(&PriceUnits::instance(), &PriceUnits::unitChanged, this, [this](const QString& symbol) {
        if (symbol == m_symbol) applyUnit();
    });
}

void PriceAxisModel::setMinimumColumnWidth(int width) {
    width = std::max(0, width);
    if (m_minimumColumnWidth == width) return;
    m_minimumColumnWidth = width;
    emit minimumColumnWidthChanged(width);
}

void PriceAxisModel::setSymbol(const QString& symbol) {
    if (symbol == m_symbol) return;
    m_symbol = symbol;
    m_lastNiceSpacing = 0.0;
    applyUnit();
}

// The unit tag reserves a column of its own. Ask for it before the labels shorten and release it
// after they lengthen, so a switch takes one step and never passes through a narrower column.
void PriceAxisModel::applyUnit() {
    m_pixelDecimals = 0;
    const bool tagged = !unitLabel().isEmpty();
    if (tagged) emit unitChanged();
    recalculateTicks();
    if (!tagged) emit unitChanged();
}

QString PriceAxisModel::unitLabel() const { return PriceUnits::instance().label(m_symbol); }
double PriceAxisModel::unitFactor() const { return PriceUnits::instance().unitFor(m_symbol).factor(); }

// The heatmap reports 0 while it has no tick (a symbol switch, an equity): forget the old one.
void PriceAxisModel::setTickSize(double size) {
    if (!std::isfinite(size) || size < 0.0) size = 0.0;
    if (size == m_tickSize) return;
    m_tickSize = size;
    m_pixelDecimals = 0;
    emit tickSizeChanged();
    recalculateTicks();
}

bool PriceAxisModel::updateEffectiveViewport() {
    m_effectiveViewportValid = false;
    if (!isViewportValid()) {
        return false;
    }

    // The drawn window (raster camera, drag included as whole device pixels); the
    // committed viewport without a renderer.
    refreshRaster();
    const double viewMin = m_raster.valid ? m_raster.drawnMinPrice : getViewportStart();
    const double viewMax = m_raster.valid ? m_raster.drawnMaxPrice : getViewportEnd();
    const double viewSpan = viewMax - viewMin;
    const double viewHeight = m_raster.valid ? m_raster.heightDev / m_raster.dpr : getViewportHeight();
    if (viewSpan <= 0.0 || viewHeight <= 0.0) {
        return false;
    }

    m_effectiveMinPrice = viewMin;
    m_effectiveMaxPrice = viewMax;
    m_effectiveOffsetPx = 0.0;
    m_effectiveSpanPx = viewHeight;
    m_effectiveViewportValid = true;
    // Price labels should reflect the current viewport even when the view extends
    // beyond the filled heatmap rows during interaction.
    return m_effectiveViewportValid;
}

void PriceAxisModel::recalculateTicks() {
    const int before = m_columnChars;
    updateTicksAndNotify();
    // A finer tick can lengthen the pointer's price and leave every label as it was.
    if (m_columnChars != before) emit columnCharsChanged();
}

// Without a tick or a precision of its own the last price prints one pixel's price in full
// (LastPriceLabel), usually an endless fraction: a pair until the heatmap supplies its tick, and
// an offline replay always. The pointer prints the same or fewer decimals (CrosshairLayer).
bool PriceAxisModel::printsPixelPrice() const {
    return m_tickSize <= 0 && !hasOwnPrecision();
}

// A stock's and a live execution chart's last price, as ChartLayers::bindAxisLabels sets it.
bool PriceAxisModel::hasOwnPrecision() const {
    return instrument::calendarBars(m_symbol) || instrument::liveSeries(m_symbol);
}

int PriceAxisModel::badgeDecimals(double resolution) const {
    // A stock or a live execution chart: its pointer reads to the decimal place one pixel resolves.
    const double step = m_tickSize > 0 ? m_tickSize
                      : printsPixelPrice() ? resolution : std::pow(10.0, std::floor(std::log10(resolution)));
    return sentinel::displayDecimals(PriceUnits::instance().unitFor(m_symbol).toDisplay(step));
}

// The longest text at either end of the view, as the badges write it. Whether the pointer or the
// last price is shown does not matter, so neither moves the plot.
int PriceAxisModel::priceLength(double lo, double hi, int decimals) const {
    const auto unit = PriceUnits::instance().unitFor(m_symbol);
    const auto length = [&unit](double price, int places) {
        return int(groupedPrice(unit.toDisplay(price), places).size());
    };
    if (std::abs(unit.toDisplay(lo)) < std::pow(10.0, -decimals) * 1e-6) lo = 0; // no sign for a rounding error
    int longest = std::max(length(lo, decimals), length(hi, decimals));
    if (m_tickSize > 0 || !hasOwnPrecision() || hi <= 0) return longest;
    // LastPriceLabel's precision there: significant digits, so a lower price can be the longer one.
    for (const double price : {std::clamp(hi / 10, lo, hi), hi}) {
        const double own = chart::candle_readout::priceStep(0.01, price, unit);
        longest = std::max(longest, length(price, sentinel::displayDecimals(unit.toDisplay(own))));
    }
    return longest;
}

// Grow at once, and shrink only when a view with some room around it is shorter too. Trades that
// swing the view across a digit, a sign or a decimal place then leave the plot's width alone.
// The labels in view always fit, whatever the badges need.
void PriceAxisModel::updateColumnChars(double lo, double hi, double resolution) {
    const double room = 0.1 * std::max({std::abs(lo), std::abs(hi), hi - lo});
    int decimals = badgeDecimals(resolution), roomyDecimals = decimals;
    // Some spans divide evenly into the pixels and most do not. Keep the most decimals seen until
    // a tick arrives, or each refit without one could take another width.
    if (printsPixelPrice()) decimals = roomyDecimals = m_pixelDecimals = std::max(m_pixelDecimals, decimals);
    else roomyDecimals = badgeDecimals(resolution / 1.5);
    int needed = priceLength(lo, hi, decimals);
    for (const auto& tick : m_ticks) needed = std::max(needed, int(tick.label.size()));
    const int roomy = std::max(needed, priceLength(lo - room, hi + room, roomyDecimals));
    m_columnChars = std::clamp(m_columnChars, needed, roomy);
}

// Choose label density from pixel spacing with hysteresis, not one label per data tick.
void PriceAxisModel::calculateTicks() {
    clearTicks();
    
    if (!isViewportValid()) return;
    if (!updateEffectiveViewport()) return;
    
    const double priceMin = m_effectiveMinPrice;
    const double priceMax = m_effectiveMaxPrice;
    double priceRange = priceMax - priceMin;
    if (priceRange <= 0.0) {
        priceRange = 1.0;
    }

    const double viewportPx = std::max(1.0, m_effectiveSpanPx);
    constexpr double kMinLabelGapPx = 60.0;
    int maxLabelCount = static_cast<int>(std::floor(viewportPx / kMinLabelGapPx));
    maxLabelCount = std::max(2, maxLabelCount);

    const double rawSpacing = priceRange / static_cast<double>(maxLabelCount - 1);
    const double tickSize = m_tickSize > 0.0
        ? m_tickSize
        : resolutionWithoutTick(m_viewState->calculateOptimalPriceResolution(), priceRange, rawSpacing);
    if (!std::isfinite(tickSize) || tickSize <= 0.0 || !std::isfinite(rawSpacing)) {
        return;
    }

    const double priceScale = priceScaleForTick(tickSize);
    const double nativeUnit = 1.0 / priceScale;
    const bool cellTickIsLadder =
        recording::ladderTick(tickSize, nativeUnit, priceScale) == tickSize;
    const double minSpacing = std::max(rawSpacing, tickSize);
    double niceSpacing = recording::ladderTick(
        minSpacing, cellTickIsLadder ? tickSize : nativeUnit, priceScale);
    if (niceSpacing <= 0.0) {
        return;
    }

    if (m_lastNiceSpacing > 0.0) {
        const double ratio = niceSpacing / m_lastNiceSpacing;
        if (ratio <= 1.2 && ratio >= 0.83 &&
            m_lastNiceSpacing >= minSpacing &&
            (!cellTickIsLadder || isTickMultiple(m_lastNiceSpacing, tickSize))) {
            niceSpacing = m_lastNiceSpacing;
        }
    }
    m_lastNiceSpacing = niceSpacing;
    sLog_Probe("zoom.axis", "priceRange=" << priceRange << " viewportPx=" << viewportPx
               << " labelStep=" << niceSpacing << " minTick=" << tickSize
               << " labels<=" << maxLabelCount);

    const double firstTick = std::floor(priceMin / niceSpacing) * niceSpacing;
    const double lastTick = std::ceil(priceMax / niceSpacing) * niceSpacing;

    int safeCount = 0;
    for (double price = firstTick; price <= lastTick + (tickSize * 0.5); price += niceSpacing) {
        // Steps that start below zero miss it by a rounding error, which would read "-0.00".
        const double value = std::abs(price) < niceSpacing * 1e-6 ? 0.0 : price;
        const double screenY = valueToScreenPosition(value);
        if (screenY >= 0 && screenY <= getViewportHeight()) {
            const QString label = formatLabel(value);
            addTick(value, screenY, label);
        }
        if (++safeCount > 1000) {
            break;
        }
    }
    updateColumnChars(priceMin, priceMax, m_raster.valid ? m_raster.tick : priceRange / viewportPx);
}

QString PriceAxisModel::formatLabel(double value) const {
    const auto unit = PriceUnits::instance().unitFor(m_symbol);
    value = unit.toDisplay(value);
    const double step = unit.toDisplay(m_lastNiceSpacing > 0 ? m_lastNiceSpacing : m_tickSize);
    return groupedPrice(value, sentinel::displayDecimals(step));
}

double PriceAxisModel::getViewportStart() const {
    return m_viewState ? m_viewState->getMinPrice() : 0.0;
}

double PriceAxisModel::getViewportEnd() const {
    return m_viewState ? m_viewState->getMaxPrice() : 100.0;
}

double PriceAxisModel::valueToScreenPosition(double value) const {
    if (!isViewportValid()) return 0.0;
    if (m_effectiveViewportValid && m_raster.valid) return m_raster.yDev(value) / m_raster.dpr;

    if (m_effectiveViewportValid && m_effectiveMaxPrice > m_effectiveMinPrice) {
        double normalized = (value - m_effectiveMinPrice) / (m_effectiveMaxPrice - m_effectiveMinPrice);
        return m_effectiveOffsetPx + m_effectiveSpanPx * (1.0 - normalized);
    }

    double priceMin = getViewportStart();
    double priceMax = getViewportEnd();
    
    if (priceMax <= priceMin) return 0.0;

    double normalized = (value - priceMin) / (priceMax - priceMin);
    return getViewportHeight() * (1.0 - normalized);
}

double PriceAxisModel::calculateNicePriceStep(double range, int targetTicks) const {
    if (range <= 0 || targetTicks <= 0) return 1.0;
    
    double rawStep = range / targetTicks;
    double magnitude = std::pow(10.0, std::floor(std::log10(rawStep)));
    double normalizedStep = rawStep / magnitude;
    double niceStep;
    if (normalizedStep <= 1.0) {
        niceStep = 1.0;
    } else if (normalizedStep <= 2.0) {
        niceStep = 2.0;
    } else if (normalizedStep <= 2.5) {
        niceStep = 2.5;
    } else if (normalizedStep <= 5.0) {
        niceStep = 5.0;
    } else {
        niceStep = 10.0;
    }
    
    double step = niceStep * magnitude;
    if (step < 0.01) step = 0.01;
    return step;
}
