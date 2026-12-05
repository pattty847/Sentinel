#pragma once
// The liquidity range filter's values and log scale (S7b, owner decision 2), shared by
// the header strip's slider and the overflow menu's slider. The low handle hides cells
// below it (no colour, no label); the high handle is the colour saturation point.
// Values are base-asset quantities (the chart settings sensitivityMin/sensitivityMax).
//
// The ends span the liquidity of the current view (setDomain, from the label window),
// widened to always include both handles. While a handle is dragged the ends stay where
// they were at the press, so the handle never jumps under the cursor. Positions are
// 0..1 along the track. No widgets, GUI thread.
#include <QString>

class LiquidityRangeScale {
public:
    static constexpr double kMinRatio = 1.05; // high >= low * kMinRatio
    enum class Handle { None, Low, High };

    // The liquidity in view (lo < hi, both > 0); an invalid pair keeps the ends around
    // the handles (a decade beyond each). Returns true when the ends changed.
    bool setDomain(double lo, double hi);
    // The handles. Invalid values are ignored. Returns true when they changed.
    bool setValues(double low, double high);
    double low() const { return low_; }
    double high() const { return high_; }
    double domainLo() const { return domainLo_; }
    double domainHi() const { return domainHi_; }
    // The ends drawn now (the domain widened to the handles; frozen while dragging).
    double endLo() const;
    double endHi() const;
    double positionOf(double value) const;
    double valueAt(double position) const;

    // A drag: press freezes the ends and picks the handle nearer to the position;
    // moveTo moves the active handle (three significant digits, low below high by
    // kMinRatio); release ends it. moveTo returns true when a value changed.
    Handle press(double position);
    void pressHandle(Handle handle);
    bool moveTo(double position);
    void release() { active_ = Handle::None; }
    bool dragging() const { return active_ != Handle::None; }
    Handle active() const { return active_; }
    // A keyboard step of the given handle: 1/50 of the visible log domain, 1/10 when
    // big. Returns true when a value changed.
    bool step(Handle handle, int direction, bool big);

    // One amount grammar for the label, tooltips and menus (brief principle 8):
    // three significant digits in fixed notation, thousands separators from 1,000,
    // never an exponent, and "<0.0001" instead of a tiny value or zero.
    static QString amountText(double value);
    // "<low> – <high> <unit>"
    QString rangeText(const QString &unit) const;
    // The slider's tooltip (low, high, unit, keyboard keys).
    QString toolTip(const QString &unit) const;

private:
    double domainLo_ = 0, domainHi_ = 0;
    double low_ = 0.05, high_ = 50;
    Handle active_ = Handle::None;
    double frozenLo_ = 0, frozenHi_ = 0; // the ends at the press
};
