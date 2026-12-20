#include "LayoutManager.hpp"
#include <QSettings>
#include <QByteArray>
#include <QDockWidget>
#include "SentinelLogging.hpp"

void LayoutManager::saveLayout(QMainWindow* window, const QString& layoutName) {
    if (!window) return;
    
    QSettings settings(QSettings::defaultFormat(), QSettings::UserScope, "Sentinel", "SentinelTerminal");
    settings.beginGroup("layouts");
    settings.beginGroup(layoutName);
    
    settings.setValue("version", APP_LAYOUT_VERSION);
    
    QByteArray state = window->saveState();
    settings.setValue("state", state);
    settings.setValue("hasPortfolio", window->findChild<QDockWidget*>("PortfolioDock") != nullptr);
    
    settings.endGroup();
    settings.endGroup();
    settings.sync();
}

bool LayoutManager::restoreLayout(QMainWindow* window, const QString& layoutName) {
    if (!window) return false;
    
    QSettings settings(QSettings::defaultFormat(), QSettings::UserScope, "Sentinel", "SentinelTerminal");
    settings.beginGroup("layouts");
    settings.beginGroup(layoutName);
    
    int savedVersion = settings.value("version", 0).toInt();
    if (savedVersion != APP_LAYOUT_VERSION) {
        sLog_Warning("Layout version mismatch, falling back to default layout: layout=" << layoutName
                     << " savedVersion=" << savedVersion << " appVersion=" << APP_LAYOUT_VERSION);
        settings.endGroup();
        settings.beginGroup(layoutName);
        settings.remove(QString());
        settings.endGroup();
        settings.endGroup();
        return false;
    }
    
    const bool hasPortfolio = settings.value("hasPortfolio", false).toBool();
    QByteArray state = settings.value("state").toByteArray();
    settings.endGroup();
    settings.endGroup();
    
    if (state.isEmpty()) {
        sLog_Warning("Layout restore failed, empty state data: layout=" << layoutName);
        deleteLayout(layoutName);
        return false;
    }
    
    // Qt preserves a missing dock as a placeholder in saved QMainWindow state.
    // Supply retired docks during restore, then remove them so surviving tabs
    // keep their positions and the next save contains only live docks.
    const auto options = window->dockOptions();
    const bool updatesEnabled = window->updatesEnabled();
    window->setUpdatesEnabled(false);
    window->setDockOptions(options & ~QMainWindow::AnimatedDocks);
    QDockWidget retiredLab;
    retiredLab.setObjectName("LabDock");
    QDockWidget retiredAICommentary;
    retiredAICommentary.setObjectName("AICommentaryFeedDock");
    QDockWidget retiredScreener;
    retiredScreener.setObjectName("ScreenerDock");
    window->addDockWidget(Qt::RightDockWidgetArea, &retiredLab);
    window->addDockWidget(Qt::BottomDockWidgetArea, &retiredAICommentary);
    window->addDockWidget(Qt::RightDockWidgetArea, &retiredScreener);
    const bool restored = window->restoreState(state);
    window->removeDockWidget(&retiredLab);
    window->removeDockWidget(&retiredAICommentary);
    window->removeDockWidget(&retiredScreener);
    auto* portfolio = window->findChild<QDockWidget*>("PortfolioDock");
    auto* watch = window->findChild<QDockWidget*>("WatchlistDock");
    // Only migrate layouts saved before Portfolio existed. A hidden standalone
    // panel in a newer layout may be a deliberate placement.
    if (restored && !hasPortfolio && portfolio) {
        portfolio->hide();
        portfolio->setFloating(false);
        window->addDockWidget(Qt::RightDockWidgetArea, portfolio);
        if (watch && !watch->isFloating()) window->tabifyDockWidget(watch, portfolio);
        portfolio->hide();
    }
    window->setDockOptions(options);
    window->setUpdatesEnabled(updatesEnabled);
    if (!restored) {
        sLog_Warning("Layout restore failed, restoreState() returned false, falling back to default: layout="
                     << layoutName << " stateBytes=" << state.size());
        deleteLayout(layoutName);
        return false;
    }
    settings.beginGroup("layouts");
    settings.beginGroup(layoutName);
    settings.setValue("state", window->saveState());
    settings.setValue("hasPortfolio", portfolio != nullptr);
    settings.endGroup();
    settings.endGroup();
    settings.sync();
    
    return true;
}

QStringList LayoutManager::availableLayouts() {
    QSettings settings(QSettings::defaultFormat(), QSettings::UserScope, "Sentinel", "SentinelTerminal");
    settings.beginGroup("layouts");
    QStringList layouts = settings.childGroups();
    settings.endGroup();
    return layouts;
}

void LayoutManager::deleteLayout(const QString& layoutName) {
    QSettings settings(QSettings::defaultFormat(), QSettings::UserScope, "Sentinel", "SentinelTerminal");
    settings.beginGroup("layouts");
    settings.remove(layoutName);
    settings.endGroup();
    settings.sync();
}

void LayoutManager::resetToDefault(QMainWindow* window) {
    if (!window) return;
    
    deleteLayout(defaultLayoutName());
    
    QMetaObject::invokeMethod(window, "resetLayoutToDefault", Qt::QueuedConnection);
}
