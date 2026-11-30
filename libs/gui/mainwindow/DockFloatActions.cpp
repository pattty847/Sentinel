#include "DockFloatActions.hpp"

#include <QApplication>
#include <QContextMenuEvent>
#include <QDockWidget>
#include <QMainWindow>
#include <QMenu>
#include <QTabBar>
#include <algorithm>

DockFloatActions::DockFloatActions(QMainWindow* window, QMenu* viewMenu)
    : QObject(window), m_window(window), m_floatMenu(viewMenu->addMenu("&Float / Dock")) {
    m_floatMenu->setObjectName("dockFloatMenu");
    connect(m_floatMenu, &QMenu::aboutToShow, this, &DockFloatActions::populateViewMenu);
    qApp->installEventFilter(this);
}

DockFloatActions::~DockFloatActions() {
    qApp->removeEventFilter(this);
}

QList<QDockWidget*> DockFloatActions::docks() const {
    auto result = m_window->findChildren<QDockWidget*>(QString(), Qt::FindDirectChildrenOnly);
    result.erase(std::remove_if(result.begin(), result.end(), [](QDockWidget* dock) {
        return dock->objectName().isEmpty();
    }), result.end());
    return result;
}

QList<QDockWidget*> DockFloatActions::groupForTab(QTabBar* bar, int index) const {
    if (index < 0 || bar->parentWidget() != m_window) return {};
    QStringList titles;
    for (int i = 0; i < bar->count(); ++i) titles.append(bar->tabText(i));
    titles.sort();
    QList<QDockWidget*> matches;
    for (auto* dock : docks()) {
        if (dock->windowTitle() != bar->tabText(index) || dock->isFloating()) continue;
        auto group = m_window->tabifiedDockWidgets(dock);
        group.prepend(dock);
        QStringList groupTitles;
        for (auto* member : group)
            if (!member->isHidden() && !member->isFloating()) groupTitles.append(member->windowTitle());
        groupTitles.sort();
        if (groupTitles == titles) matches.append(dock);
    }
    return matches;
}

void DockFloatActions::addDockAction(QMenu* menu, QDockWidget* dock, bool includeName, bool includeId) {
    const QString verb = dock->isFloating() ? QStringLiteral("Dock") : QStringLiteral("Float");
    QString label = includeName ? verb + " " + dock->windowTitle() : verb;
    if (includeId) label += " (" + dock->objectName() + ")";
    auto* action = menu->addAction(label);
    action->setObjectName("dockFloatAction_" + dock->objectName());
    QPointer<QDockWidget> target(dock);
    connect(action, &QAction::triggered, this, [target] {
        if (!target) return;
        target->setFloating(!target->isFloating());
        target->show();
        target->raise();
    });
}

void DockFloatActions::populateViewMenu() {
    m_floatMenu->clear();
    for (auto* dock : docks()) addDockAction(m_floatMenu, dock, true);
}

bool DockFloatActions::eventFilter(QObject* watched, QEvent* event) {
    if (event->type() != QEvent::ContextMenu) return false;
    auto* bar = qobject_cast<QTabBar*>(watched);
    if (!bar || bar->parentWidget() != m_window) return false;
    auto* context = static_cast<QContextMenuEvent*>(event);
    const auto matches = groupForTab(bar, bar->tabAt(context->pos()));
    if (matches.isEmpty()) return false;
    QMenu menu(m_window);
    menu.setObjectName("dockTabFloatMenu");
    // Duplicate titles cannot identify one dock. Offer the named candidates
    // instead of silently floating whichever happens to be current.
    for (auto* dock : matches) addDockAction(&menu, dock, matches.size() > 1, matches.size() > 1);
    menu.exec(context->globalPos());
    return true; // Replace Qt's visibility-only menu on dock tabs.
}
