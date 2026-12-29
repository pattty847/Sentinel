#include "HeaderMenuStyle.hpp"
#include <QAction>
#include <QApplication>
#include <QCursor>
#include <QEvent>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPaintEvent>
#include <QScopedValueRollback>
#include <QStyle>
#include <QStyleOptionMenuItem>
#include <utility>

QString headerMenuStyleSheet() {
    using namespace headertokens;
    QString qss = QStringLiteral(R"(
        /* Menus: the header's pop-up (TOKENS.md, Menus) */
        QMenu {
            background-color: @bg2;
            color: @text;
            border: 1px solid @popupLine;
            border-radius: @popupRadiuspx;
            padding: 4px;
        }
        QMenu::item {
            padding: 6px @textRightpx 6px @textLeftpx;
            border-radius: @radiuspx;
            background-color: transparent;
        }
        QMenu::item:selected { background-color: @menuHover; color: @text; }
        QMenu::item:selected:pressed { background-color: @press; }
        QMenu::item:disabled { color: @text3; }
        QMenu::indicator, QMenu::icon {
            subcontrol-origin: padding;
            subcontrol-position: center left;
            left: 7px;
        }
        /* An icon sits in the check box's column. Qt draws a checkable entry's icon in place
           of its box (the candle styles, Extend), so a checked one shows the header's "on":
           the 2 px onLayerMark underline under the icon (textOff while disabled). */
        QMenu::icon {
            width: @iconpx;
            height: @iconpx;
            left: 7px;
            padding: 1px 0px 2px 0px;
            border: none;
            border-bottom: 2px solid transparent;
        }
        QMenu::icon:checked { border-bottom-color: @onLayerMark; }
        QMenu::icon:checked:disabled { border-bottom-color: @textOff; }
        QMenu::indicator {
            width: 12px;
            height: 12px;
            border: 1px solid @text3;
            border-radius: 2px;
            background: transparent;
        }
        QMenu::indicator:checked { border-color: @text; image: url(:/svg/menu_check.svg); }
        QMenu::indicator:disabled { border-color: @textOff; }
        /* One choice of several (an exclusive action group) is a round dot, an independent
           switch the square check. */
        QMenu::indicator:exclusive { border-radius: 7px; }
        QMenu::indicator:exclusive:checked { image: url(:/svg/menu_radio.svg); }
        QMenu::right-arrow {
            image: url(:/svg/menu_chevron.svg);
            subcontrol-origin: padding;
            subcontrol-position: center right;
            right: 9px;
            width: 6px;
            height: 8px;
        }
        QMenu::right-arrow:selected { image: url(:/svg/menu_chevron_on.svg); }
        QMenu::right-arrow:disabled { image: url(:/svg/menu_chevron_off.svg); }
        QMenu::separator {
            height: 1px;
            background-color: @line;
            margin: 4px 8px;
        }
    )");
    // Longer names first, so @text3 is not read as @text.
    const std::pair<const char *, QString> tokens[] = {
        {"@popupRadius", QString::number(popupRadius)}, {"@radius", QString::number(radius)},
        {"@icon", QString::number(menuIconPx)},         {"@bg2", bg2().name().toUpper()},
        {"@textRight", QString::number(menuTextRight)}, {"@textLeft", QString::number(menuTextLeft)},
        {"@press", press().name().toUpper()},
        {"@menuHover", menuHover().name().toUpper()},   {"@onLayerMark", onLayerMark().name().toUpper()},
        {"@popupLine", popupLine().name().toUpper()},
        {"@line", line().name().toUpper()},             {"@textOff", textOff().name().toUpper()},
        {"@text3", text3().name().toUpper()},           {"@text", text().name().toUpper()}};
    for (const auto &[name, value] : tokens) qss.replace(QLatin1String(name), value);
    return qss;
}

QString headerMenuLabel(const QAction *action) { return action->text().section(QLatin1Char('\t'), 0, 0); }

QString headerMenuValue(const QAction *action) { return action->text().section(QLatin1Char('\t'), 1).trimmed(); }

void setHeaderMenuValue(QAction *action, const QString &value) {
    // The leading space widens the least gap between the longest name and the longest value (Qt
    // sums the two columns' widths and 12 px); the painted value is trimmed.
    const QString label = headerMenuLabel(action);
    action->setText(value.isEmpty() ? label : label + QStringLiteral("\t ") + value);
}

QAction *addHeaderMenuHeading(QMenu *menu, const QString &title, const char *name) {
    QAction *heading = menu->addAction(title);
    heading->setObjectName(QLatin1String(name));
    heading->setEnabled(false);
    return heading;
}

void HeaderMenu::initStyleOption(QStyleOptionMenuItem *option, const QAction *action) const {
    QMenu::initStyleOption(option, action);
    // The style would draw the value at the left of its column, in the name's ink.
    if (m_painting) option->text = option->text.section(QLatin1Char('\t'), 0, 0);
}

void HeaderMenu::paintEvent(QPaintEvent *event) {
    {
        const QScopedValueRollback<bool> painting(m_painting, true);
        QMenu::paintEvent(event);
    }
    using namespace headertokens;
    QPainter painter(this);
    const QList<QAction *> rows = actions();
    if (rows.isEmpty()) return;
    // A menu taller than the screen draws its scroll arrows over the first and last rows.
    const int scroller = style()->pixelMetric(QStyle::PM_MenuScrollerHeight, nullptr, this);
    QRect shown = rect();
    if (actionGeometry(rows.first()).top() < 0) shown.setTop(scroller);
    if (actionGeometry(rows.last()).bottom() > rect().bottom()) shown.setBottom(rect().bottom() - scroller);
    painter.setClipRect(shown);
    for (QAction *action : rows) {
        const QRect row = actionGeometry(action);
        if (!action->isVisible() || action->isSeparator() || !event->region().intersects(row)) continue;
        QStyleOptionMenuItem option;
        QMenu::initStyleOption(&option, action);
        const QString value = option.text.section(QLatin1Char('\t'), 1).trimmed();
        if (!value.isEmpty()) {
            painter.setFont(option.font);
            painter.setPen(action->isEnabled() ? text2() : text3());
            painter.drawText(row.adjusted(menuTextLeft, 0, -menuTextRight, 0),
                             Qt::AlignRight | Qt::AlignVCenter | Qt::TextSingleLine, value);
        }
        if (s_keyboard && action == activeAction() && QApplication::activePopupWidget() == this) {
            painter.setRenderHint(QPainter::Antialiasing);
            painter.setPen(QPen(accent(), 1));
            painter.setBrush(Qt::NoBrush);
            painter.drawRoundedRect(QRectF(row).adjusted(0.5, 0.5, -0.5, -0.5), radius, radius);
            painter.setRenderHint(QPainter::Antialiasing, false);
        }
    }
}

void HeaderMenu::updateOpen() {
    for (QWidget *widget : QApplication::topLevelWidgets())
        if (widget->isVisible() && dynamic_cast<HeaderMenu *>(widget)) widget->update();
}

void HeaderMenu::setKeyboard(bool on) {
    if (on) s_pointer = QCursor::pos();
    if (s_keyboard == on) return;
    s_keyboard = on;
    updateOpen();
}

void HeaderMenu::keyPressEvent(QKeyEvent *event) {
    setKeyboard(true);
    QMenu::keyPressEvent(event);
}

void HeaderMenu::mouseMoveEvent(QMouseEvent *event) {
    if (event->globalPosition().toPoint() != s_pointer) setKeyboard(false);
    QMenu::mouseMoveEvent(event);
}

void HeaderMenu::showEvent(QShowEvent *event) {
    // A submenu goes on as its parent was driven; a fresh pop-up starts without the ring.
    const QWidget *open = QApplication::activePopupWidget();
    if (!open || open == this) s_keyboard = false;
    QMenu::showEvent(event);
    updateOpen();
}

void HeaderMenu::hideEvent(QHideEvent *event) {
    QMenu::hideEvent(event);
    updateOpen();
}

namespace {
class MenuChrome final : public QObject {
public:
    using QObject::QObject;
    bool eventFilter(QObject *watched, QEvent *event) override {
        if (event->type() == QEvent::Polish)
            if (auto *menu = qobject_cast<QMenu *>(watched)) menu->setAttribute(Qt::WA_TranslucentBackground);
        return false;
    }
};
} // namespace

void installHeaderMenuChrome(QApplication *app) {
    if (!app || app->findChild<QObject *>(QStringLiteral("headerMenuChrome"), Qt::FindDirectChildrenOnly)) return;
    auto *chrome = new MenuChrome(app);
    chrome->setObjectName(QStringLiteral("headerMenuChrome"));
    app->installEventFilter(chrome);
}
