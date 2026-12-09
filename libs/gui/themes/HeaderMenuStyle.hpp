#pragma once
// Every QMenu's look: the chart header's off-black pop-up (libs/gui/qml/header/TOKENS.md,
// Menus), one Qt stylesheet that the shell theme (DarkTheme) carries for the whole app.
// The colours are HeaderTokens.qml's, named here as they are there (a test compares
// them). Only the look changes: keyboard, focus and submenus stay native QMenu.
#include <QColor>
#include <QString>

class QApplication;

namespace headertokens {
// HeaderTokens.qml, the tokens a menu uses.
inline QColor bg2() { return QColor("#111418"); }        // pop-ups
inline QColor menuHover() { return QColor("#252B33"); }  // hovered or current pop-up row
inline QColor popupLine() { return QColor("#3A424C"); }  // pop-up border
inline QColor line() { return QColor("#1C2026"); }       // dividers: menu separators
inline QColor text() { return QColor("#E6EDF3"); }       // entries, check marks
inline QColor text2() { return QColor("#9AA5B1"); }      // a liquidity handle at rest
inline QColor text3() { return QColor("#8A94A0"); }      // disabled entries and headings, check boxes
inline QColor textOff() { return QColor("#4A525B"); }    // a disabled check box or checked icon's underline
inline QColor onLayerMark() { return QColor("#C58A1E"); }// a checked menu icon's underline; the liquidity span
inline QColor markOff() { return QColor("#2A2F36"); }    // the liquidity track outside the range
inline QColor accent() { return QColor("#00AAFF"); }     // keyboard focus ring
inline QColor warn() { return QColor("#E6C07B"); }       // the veiled-tick warning
constexpr int popupRadius = 6;                           // pop-up corners
constexpr int radius = 4;                                // a row's hover fill
constexpr int menuIconPx = 16;                           // menu entry icons
constexpr double iconOffOpacity = 0.35;                  // a disabled layer or menu icon: its colours, dimmed
} // namespace headertokens

// The QMenu rules (written from the tokens above; part of DarkTheme::stylesheet()).
QString headerMenuStyleSheet();

// Rounded pop-up corners need a translucent menu window: an application filter sets it on
// every QMenu before its first show (QMenu polishes before it creates its window).
void installHeaderMenuChrome(QApplication *app);
