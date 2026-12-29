#pragma once
// Every QMenu's look: the chart header's off-black pop-up (libs/gui/qml/header/TOKENS.md,
// Menus), one Qt stylesheet that the shell theme (DarkTheme) carries for the whole app.
// The colours are HeaderTokens.qml's, named here as they are there (a test compares
// them). Only the look changes: keyboard, focus and submenus stay native QMenu.
// HeaderMenu is the header's own QMenu: its rows also show their current value.
#include <QColor>
#include <QMenu>
#include <QString>

class QAction;
class QApplication;

namespace headertokens {
// HeaderTokens.qml, the tokens a menu uses.
inline QColor bg2() { return QColor("#111418"); }        // pop-ups
inline QColor menuHover() { return QColor("#252B33"); }  // hovered or current pop-up row
inline QColor press() { return QColor("#363E49"); }      // a pop-up row under a held mouse button
inline QColor popupLine() { return QColor("#3A424C"); }  // pop-up border
inline QColor line() { return QColor("#1C2026"); }       // dividers: menu separators
inline QColor text() { return QColor("#E6EDF3"); }       // entries, check marks
inline QColor text2() { return QColor("#9AA5B1"); }      // a row's current value; a liquidity handle at rest
inline QColor text3() { return QColor("#8A94A0"); }      // disabled entries and headings, check boxes
inline QColor textOff() { return QColor("#4A525B"); }    // a disabled check box or checked icon's underline
inline QColor onLayerMark() { return QColor("#C58A1E"); }// a checked menu icon's underline; the liquidity span
inline QColor markOff() { return QColor("#2A2F36"); }    // the liquidity track outside the range
inline QColor accent() { return QColor("#00AAFF"); }     // keyboard focus ring
inline QColor warn() { return QColor("#E6C07B"); }       // the veiled-tick warning
constexpr int popupRadius = 6;                           // pop-up corners
constexpr int radius = 4;                                // a row's hover fill
constexpr int menuIconPx = 16;                           // menu entry icons
constexpr int menuTextLeft = 30;                         // a row's text column, right of its check mark or icon
constexpr int menuTextRight = 24;                        // right of the text and value: the submenu arrow's column
constexpr double iconOffOpacity = 0.35;                  // a disabled layer or menu icon: its colours, dimmed
} // namespace headertokens

// The QMenu rules (written from the tokens above; part of DarkTheme::stylesheet()).
QString headerMenuStyleSheet();

// A row's name and its current value ("Ladder width", "64 px"). The value is the action text
// after a tab, Qt's shortcut column, so a plain QMenu and a screen reader have it as well.
QString headerMenuLabel(const QAction *action);
QString headerMenuValue(const QAction *action);
void setHeaderMenuValue(QAction *action, const QString &value); // an empty value: the name alone
// The title of a group of rows: a disabled row, because the macOS style draws addSection as a bare line.
QAction *addHeaderMenuHeading(QMenu *menu, const QString &title, const char *name);

// A menu of the header: values (and shortcuts) end at one right edge beside the submenu arrows,
// in text2, and the current row has the strip's accent focus ring while the keyboard moves it
// (in the innermost open menu only, the one the keys go to).
class HeaderMenu final : public QMenu {
public:
    explicit HeaderMenu(const QString &title = {}, QWidget *parent = nullptr) : QMenu(title, parent) {}
    // The menu just opened by a key: its current row has the ring at once.
    static void showKeyboardFocus() { setKeyboard(true); }

protected:
    void initStyleOption(QStyleOptionMenuItem *option, const QAction *action) const override;
    void paintEvent(QPaintEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void showEvent(QShowEvent *event) override;
    void hideEvent(QHideEvent *event) override;

private:
    static void setKeyboard(bool on);
    static void updateOpen(); // the ring moved to or from another open menu
    static inline bool s_keyboard = false; // the last input to a header menu was a key
    static inline QPoint s_pointer;        // where the pointer was then: a menu opening under it is no move
    bool m_painting = false;               // the style draws the name only
};

// Rounded pop-up corners need a translucent menu window: an application filter sets it on
// every QMenu before its first show (QMenu polishes before it creates its window).
void installHeaderMenuChrome(QApplication *app);
