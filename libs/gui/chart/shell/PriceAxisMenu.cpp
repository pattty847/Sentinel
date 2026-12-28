#include "chart/shell/LayerVisibility.hpp"
#include <QAction>
#include <QMenu>

namespace chart {
namespace {
void addLabelOptions(QMenu& menu, LayerVisibility& settings) {
    auto add = [&](const QString& text, bool checked, auto setter) {
        auto* action = menu.addAction(text);
        action->setCheckable(true);
        action->setChecked(checked);
        QObject::connect(action, &QAction::triggered, &settings, setter);
    };
    add(QStringLiteral("Last price"), settings.lastPrice(), &LayerVisibility::setLastPrice);
    add(QStringLiteral("Countdown"), settings.barCountdown(), &LayerVisibility::setBarCountdown);
}
} // namespace

void LayerVisibility::openPriceAxisMenu(QPointF global) {
    auto* menu = new QMenu;
    menu->setObjectName(QStringLiteral("priceAxisMenu"));
    connect(menu, &QMenu::aboutToHide, menu, &QObject::deleteLater);
    connect(this, &QObject::destroyed, menu, &QObject::deleteLater);
    addLabelOptions(*menu, *this);
    menu->popup(global.toPoint());
}
} // namespace chart
