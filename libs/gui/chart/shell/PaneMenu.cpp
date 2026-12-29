#include "chart/shell/PaneLayoutQml.hpp"
#include <QActionGroup>
#include <QApplication>
#include <QMenu>

namespace chart {
namespace {
QString paneName(ChartPaneItem::Kind kind) {
    switch (kind) {
    case ChartPaneItem::Volume: return QStringLiteral("Volume");
    case ChartPaneItem::Cvd: return QStringLiteral("CVD");
    case ChartPaneItem::Rsi: return QStringLiteral("RSI 14");
    case ChartPaneItem::Footer: return QStringLiteral("Flow footer");
    case ChartPaneItem::TimeAxis: return {};
    }
    return {};
}
QAction* action(QMenu* menu, const char* id, const QString& label) {
    auto* entry = menu->addAction(label);
    entry->setObjectName(QLatin1String(id));
    return entry;
}
void addFooterModes(QMenu* menu, PaneLayoutQml* stack) {
    auto* modes = new QActionGroup(menu);
    const auto add = [&](const char* id, const char* label, const char* mode, bool checked) {
        auto* entry = action(menu, id, QLatin1String(label));
        entry->setCheckable(true);
        entry->setChecked(checked);
        modes->addAction(entry);
        QObject::connect(entry, &QAction::triggered, stack, [stack, mode] {
            emit stack->patchRequested({{"footerMode", mode}});
        });
    };
    add("paneFlowCells", "Colored cells", "exact", stack->footerCells());
    add("paneFlowAdaptive", "Adaptive text", "adaptive", !stack->footerCells());
}
QJsonObject hidePatch(ChartPaneItem::Kind kind) {
    switch (kind) {
    case ChartPaneItem::Volume: return {{"showVolumeBars", false}};
    case ChartPaneItem::Cvd: return {{"cvdStripPx", 0}};
    case ChartPaneItem::Rsi: return {{"rsiStripPx", 0}};
    case ChartPaneItem::Footer: return {{"flowFooter", false}};
    case ChartPaneItem::TimeAxis: return {};
    }
    return {};
}
} // namespace

// Use the shell's QMenu theme, keyboard navigation and dismissal rules.
// A resize, symbol switch or hidden pane invalidates the action targets.
void PaneLayoutQml::openMenu(ChartPaneItem* pane, QPointF global, bool keyboard) {
    if (!pane || !pane->isVisible() || !pane->paneId() || drag_ ||
        !qobject_cast<QApplication*>(QCoreApplication::instance())) return;
    const auto kind = pane->kind();
    const auto title = paneName(kind);
    auto* menu = new QMenu;
    menu->setObjectName(QStringLiteral("chartPaneMenu"));
    menu->setToolTipsVisible(true);
    connect(menu, &QMenu::aboutToHide, menu, &QObject::deleteLater);
    connect(this, &QObject::destroyed, menu, &QObject::deleteLater);
    connect(this, &PaneLayoutQml::changed, menu, &QMenu::close);
    connect(pane, &QQuickItem::visibleChanged, menu, &QMenu::close);
    connect(pane, &ChartPaneItem::symbolChanged, menu, &QMenu::close);
    connect(pane, &ChartPaneItem::settingsModelChanged, menu, &QMenu::close);
    auto* settings = action(menu, "paneSettings", title + QStringLiteral(" settings…"));
    connect(settings, &QAction::triggered, this, [this, target = QPointer(pane), keyboard] {
        if (target && target->isVisible()) emit settingsRequested(target, keyboard);
    });
    menu->addSeparator();
    if (kind == ChartPaneItem::Footer) addFooterModes(menu, this);
    else addIndicatorActions(menu, pane);
    menu->addSeparator();
    auto* hide = action(menu, "paneHide", "Hide " + title);
    connect(hide, &QAction::triggered, this, [this, kind] { emit patchRequested(hidePatch(kind)); });
    menu->popup(global.toPoint());
    if (keyboard) menu->setActiveAction(settings);
}

void PaneLayoutQml::addIndicatorActions(QMenu* menu, ChartPaneItem* pane) {
    const auto id = pane->paneId();
    auto* maximize = action(menu, "paneMaximize", maximized_ ? "Restore panes" : "Maximize pane");
    connect(maximize, &QAction::triggered, this, [this, id] { toggleMaximized(id); });
    if (!maximized_) {
        const auto move = [&](const char* key, const char* title, int step) {
            auto* item = action(menu, key, QLatin1String(title));
            item->setEnabled(arrangement_.moved(layout_, id, step).has_value());
            connect(item, &QAction::triggered, this, [this, id, step] { movePane(id, step); });
        };
        move("paneMoveUp", "Move pane up", -1);
        move("paneMoveDown", "Move pane down", 1);
    }
    if (pane->kind() == ChartPaneItem::Volume) {
        auto* overlay = action(menu, "paneOverlay", "Move Volume onto price");
        connect(overlay, &QAction::triggered, this, [this] { emit patchRequested({{"volumePlacement", "overlay"}}); });
    }
    menu->addSeparator();
    auto* reset = action(menu, "paneResetScale", "Reset scale");
    reset->setEnabled(!pane->valueAutomatic());
    reset->setToolTip(pane->valueAutomatic() ? "Already fitting the data automatically" : "Fit the visible data automatically");
    connect(reset, &QAction::triggered, pane, &ChartPaneItem::resetValueScale);
}
} // namespace chart
