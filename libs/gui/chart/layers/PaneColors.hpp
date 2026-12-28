#pragma once
#include "themes/ThemePalette.hpp"
#include <QColor>

namespace chart::pane_colors {
// The chart canvas uses theme::bg0(). Value text and badge fills need different
// shades of the same hue for contrast on that canvas and behind white digits.
inline QColor quiet() { return QColor(0xab, 0xb7, 0xc7); }
inline QColor blue() { return QColor(0x4c, 0x91, 0xff); }
inline QColor blueText() { return QColor(0x6c, 0x9f, 0xff); }
inline QColor curve(double value) {
    return value > 0 ? QColor(0x20, 0xcf, 0xa1) : value < 0 ? QColor(0xff, 0x58, 0x6b) : quiet();
}
inline QColor signedText(double value) {
    return value < 0 ? QColor(0xff, 0x69, 0x77) : curve(value);
}
inline QColor badge(bool oscillator, double value) {
    if (oscillator) return QColor(0x23, 0x5d, 0xdd);
    return value > 0 ? QColor(0x0d, 0x71, 0x5a) : value < 0 ? QColor(0xab, 0x34, 0x46) : QColor(0x38, 0x42, 0x51);
}
} // namespace chart::pane_colors
