#pragma once
#include <QColor>
#include <QString>
#include <utility>

namespace theme {
inline QColor positive() { return QColor(46, 189, 133); }
inline QColor negative() { return QColor(246, 70, 93); }
inline QColor chartBackground() { return QColor::fromRgb(0xff0f1114); }
// Canvas and separator roles shared by QML chrome and chart overlays.
inline QColor bg0() { return chartBackground(); }
inline QColor bg1() { return QColor("#1B1F24"); }
inline QColor bg2() { return QColor("#20252B"); }
inline QColor text() { return QColor("#E6EDF3"); }
inline QColor text3() { return QColor("#93A1AF"); }
inline QColor textOff() { return QColor("#6E7580"); }
inline QColor accent() { return QColor("#00AAFF"); }
inline QColor sel() { return QColor("#2A4A6A"); }
inline QColor selLine() { return QColor("#3A6A9A"); }
inline QColor primary() { return QColor("#2B5A7A"); } // the one primary button per surface
inline QColor line() { return QColor::fromRgb(0xff2b3138); }
inline QColor text2() { return QColor::fromRgb(0xffb6c2cf); }
// Chrome-only state text; pair each with a glyph ("!" warning, "×" error), never on the plot.
inline QColor warn() { return QColor("#E6C07B"); }
inline QColor error() { return QColor("#F07A6A"); }

// The Qt Widgets shell (docks, tables, tabs, inputs, menus, dialogs, status bar): one
// off-black ramp shared with the chart's header strip. The chart and its own chrome keep
// bg0..line above; text roles are shared.
inline QColor surface() { return QColor("#0D0F12"); }   // windows, docks, tables, tabs, status bar
inline QColor raised() { return QColor("#111418"); }    // inputs, table headers, menus, tooltips
inline QColor hover() { return QColor("#262C34"); }
inline QColor press() { return QColor("#363E49"); }
inline QColor menuHover() { return QColor("#252B33"); } // hovered menu row
inline QColor divider() { return QColor("#1C2026"); }   // rules between shell areas
inline QColor popupLine() { return QColor("#3A424C"); } // menu, tooltip and pop-up borders

// A stylesheet written with @token names (@surface, @text3, ...) in place of colours.
// A name that begins another (@text, @sel) is listed after it, so @text3 is not read as @text.
inline QString themed(QString qss) {
    const std::pair<const char *, QColor> tokens[] = {
        {"@surface", surface()}, {"@raised", raised()},   {"@hover", hover()},       {"@press", press()},
        {"@menuHover", menuHover()}, {"@divider", divider()}, {"@popupLine", popupLine()},
        {"@textOff", textOff()}, {"@text3", text3()},     {"@text2", text2()},       {"@text", text()},
        {"@selLine", selLine()}, {"@sel", sel()},         {"@accent", accent()},     {"@bg1", bg1()},
        {"@bg2", bg2()},         {"@line", line()},       {"@primary", primary()}};
    for (const auto &[name, color] : tokens) qss.replace(QLatin1String(name), color.name(QColor::HexRgb).toUpper());
    return qss;
}
} // namespace theme
