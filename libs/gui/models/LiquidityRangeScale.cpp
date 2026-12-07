#include "LiquidityRangeScale.hpp"
#include <QLocale>
#include <algorithm>
#include <cmath>

namespace {
constexpr double kAmountFloor = 0.0001;
bool positive(double v) { return std::isfinite(v) && v > 0; }
double round3(double value) { return QString::number(value, 'g', 3).toDouble(); }
} // namespace

QString LiquidityRangeScale::amountText(double value) {
    if (!positive(value)) return QStringLiteral("0");
    if (value < kAmountFloor) return QStringLiteral("<0.0001");
    const int decimals = std::max(0, 2 - int(std::floor(std::log10(value))));
    const double rounded = QString::number(value, 'f', decimals).toDouble();
    if (rounded >= 1000) return QLocale(QLocale::English, QLocale::UnitedStates).toString(rounded, 'f', 0);
    QString text = QString::number(rounded, 'f', decimals);
    if (text.contains(QLatin1Char('.'))) {
        while (text.endsWith(QLatin1Char('0'))) text.chop(1);
        if (text.endsWith(QLatin1Char('.'))) text.chop(1);
    }
    return text;
}

QString LiquidityRangeScale::rangeText(const QString &unit) const {
    return amountText(low_) + QStringLiteral(" – ") + amountText(high_) + QStringLiteral(" ") + unit;
}

QString LiquidityRangeScale::toolTip(const QString &unit) const {
    return QStringLiteral("Liquidity range (log scale, %3 per cell at the reference tick)\n"
                          "Low %1: smaller cells get no colour and no label\n"
                          "High %2: colour saturates at and above it\n"
                          "Home/End selects a handle; arrows adjust; Space switches handle")
        .arg(amountText(low_), amountText(high_), unit);
}

bool LiquidityRangeScale::setDomain(double lo, double hi) {
    if (!positive(lo) || !positive(hi) || !(hi > lo)) lo = hi = 0;
    if (lo == domainLo_ && hi == domainHi_) return false;
    domainLo_ = lo;
    domainHi_ = hi;
    return true;
}

bool LiquidityRangeScale::setValues(double low, double high) {
    if (!positive(low) || !positive(high) || !(high > low)) return false;
    if (low == low_ && high == high_) return false;
    low_ = low;
    high_ = high;
    return true;
}

double LiquidityRangeScale::endLo() const {
    if (dragging()) return frozenLo_;
    const double lo = domainLo_ > 0 ? domainLo_ : low_ / 10;
    return std::min(lo, low_ / 1.25);
}

double LiquidityRangeScale::endHi() const {
    if (dragging()) return frozenHi_;
    const double hi = domainHi_ > 0 ? domainHi_ : high_ * 10;
    return std::max(hi, high_ * 1.25);
}

double LiquidityRangeScale::positionOf(double value) const {
    const double lo = std::log(endLo()), hi = std::log(endHi());
    const double t = hi > lo ? (std::log(std::max(value, 1e-300)) - lo) / (hi - lo) : 0.5;
    return std::clamp(t, 0.0, 1.0);
}

double LiquidityRangeScale::valueAt(double position) const {
    const double t = std::clamp(position, 0.0, 1.0);
    const double lo = std::log(endLo()), hi = std::log(endHi());
    return std::exp(lo + t * (hi - lo));
}

LiquidityRangeScale::Handle LiquidityRangeScale::press(double position) {
    const double dl = std::abs(position - positionOf(low_)), dh = std::abs(position - positionOf(high_));
    pressHandle(dl < dh || (dl == dh && position < positionOf(low_)) ? Handle::Low : Handle::High);
    return active_;
}

void LiquidityRangeScale::pressHandle(Handle handle) {
    frozenLo_ = endLo();
    frozenHi_ = endHi();
    active_ = handle;
}

bool LiquidityRangeScale::moveTo(double position) {
    const double v = valueAt(position);
    double low = low_, high = high_;
    if (active_ == Handle::Low) low = std::min(v, high_ / kMinRatio);
    else if (active_ == Handle::High) high = std::max(v, low_ * kMinRatio);
    // Three significant digits: settings and tooltips stay readable.
    low = round3(low);
    high = round3(high);
    if (!(high > low)) return false;
    const bool changed = low != low_ || high != high_;
    low_ = low;
    high_ = high;
    return changed;
}

bool LiquidityRangeScale::step(Handle handle, int direction, bool big) {
    if (handle == Handle::None || direction == 0 || dragging()) return false;
    // Move by a fixed fraction of the visible log domain, independently of quote
    // magnitude. Keyboard edits are complete transactions, unlike drags.
    const double span = std::log(endHi()) - std::log(endLo());
    const double stepSize = span / (big ? 10 : 50);
    const double current = handle == Handle::Low ? low_ : high_;
    const double candidate = std::exp(std::log(current) + (direction > 0 ? 1 : -1) * stepSize);
    const double next = round3(std::clamp(candidate, endLo(), endHi()));
    double low = low_, high = high_;
    if (handle == Handle::Low) low = std::min(next, high_ / kMinRatio);
    else high = std::max(next, low_ * kMinRatio);
    if (low == low_ && high == high_) return false;
    low_ = low;
    high_ = high;
    return true;
}
