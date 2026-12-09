#include "HeaderMenuStyle.hpp"
#include <QApplication>
#include <QEvent>
#include <QMenu>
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
            padding: 6px 24px 6px 30px;
            border-radius: @radiuspx;
            background-color: transparent;
        }
        QMenu::item:selected { background-color: @menuHover; color: @text; }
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
        QMenu::right-arrow {
            image: url(:/svg/menu_chevron.svg);
            width: 6px;
            height: 8px;
        }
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
        {"@menuHover", menuHover().name().toUpper()},   {"@onLayerMark", onLayerMark().name().toUpper()},
        {"@popupLine", popupLine().name().toUpper()},
        {"@line", line().name().toUpper()},             {"@textOff", textOff().name().toUpper()},
        {"@text3", text3().name().toUpper()},           {"@text", text().name().toUpper()}};
    for (const auto &[name, value] : tokens) qss.replace(QLatin1String(name), value);
    return qss;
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
