#include "MenuBuilder.h"
#include "DockFloatActions.hpp"
#include "../config/TooltipHelp.hpp"
#include <QDockWidget>
#include <QKeySequence>
#include <QAction>
#include "../widgets/ChartDock.hpp"
#include "../widgets/SecFilingDock.hpp"
#include "../widgets/CopenetFeedDock.hpp"
#include "../widgets/WatchlistDock.hpp"
#include "../widgets/StockChartDock.hpp"
#include "../widgets/OrderBookDock.hpp"
#include <QInputDialog>
#include <QLineEdit>
#include <QMessageBox>
#include <QObject>
#include <QQuickItem>
#include <QMainWindow>

MenuBuilder::MenuBuilder(QMainWindow* window) : m_menuBar(window->menuBar()), m_window(window) {
}

MenuBuilder::MenuBuilder(QMenuBar* menuBar) : m_menuBar(menuBar), m_window(nullptr) {
}

MenuBuilder::~MenuBuilder() = default;

void MenuBuilder::buildMenus(const DockWidgets& docks, const Callbacks& callbacks) {
    buildViewMenu(docks, callbacks);
    buildLayoutsMenu(callbacks);
    buildToolsMenu(callbacks);
    buildDebugMenu();
}

void MenuBuilder::buildViewMenu(const DockWidgets& docks, const Callbacks& callbacks) {
    m_viewMenu = m_menuBar->addMenu("&View");
    if (m_window) m_dockFloatActions = std::make_unique<DockFloatActions>(m_window, m_viewMenu);
    
    if (docks.heatmapDock) {
        m_viewMenu->addAction(docks.heatmapDock->toggleViewAction());
    }
    if (docks.secDock) {
        m_viewMenu->addAction(docks.secDock->toggleViewAction());
    }
    if (docks.watchlistDock) {
        m_viewMenu->addAction(docks.watchlistDock->toggleViewAction());
    }
    if (docks.portfolioDock) m_viewMenu->addAction(docks.portfolioDock->toggleViewAction());
    if (docks.copenetDock) {
        m_viewMenu->addAction(docks.copenetDock->toggleViewAction());
    }
    if (docks.stockChartDock) {
        m_viewMenu->addAction(docks.stockChartDock->toggleViewAction());
    }
    if (docks.orderBookDock) {
        m_viewMenu->addAction(docks.orderBookDock->toggleViewAction());
    }
    if (docks.paperTradingDock) {
        m_viewMenu->addAction(docks.paperTradingDock->toggleViewAction());
    }
    if (docks.heatmapTelemetryDock) {
        m_viewMenu->addAction(docks.heatmapTelemetryDock->toggleViewAction());
    }
    if (callbacks.toggleSidePanel) {
        m_viewMenu->addSeparator();
        // Hides every right-area dock at once so the chart gets the full width.
        QAction* sidePanel = m_viewMenu->addAction("Hide/Show &Side Panel");
        sidePanel->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_Backslash));
        QObject::connect(sidePanel, &QAction::triggered, callbacks.toggleSidePanel);
    }
}

void MenuBuilder::buildLayoutsMenu(const Callbacks& callbacks) {
    m_layoutsMenu = m_menuBar->addMenu("&Layouts");
    
    QAction* saveLayoutAction = m_layoutsMenu->addAction("&Save Current Layout...");
    QObject::connect(saveLayoutAction, &QAction::triggered, [callbacks]() {
        if (callbacks.saveLayout) {
            callbacks.saveLayout();
        }
    });
    
    QAction* restoreLayoutAction = m_layoutsMenu->addAction("&Restore Layout...");
    QObject::connect(restoreLayoutAction, &QAction::triggered, [callbacks]() {
        if (callbacks.restoreLayout) {
            callbacks.restoreLayout();
        }
    });
    
    QAction* resetLayoutAction = m_layoutsMenu->addAction("&Reset to Default Layout");
    QObject::connect(resetLayoutAction, &QAction::triggered, [callbacks]() {
        if (callbacks.resetLayout) {
            callbacks.resetLayout();
        }
    });
}

void MenuBuilder::buildToolsMenu(const Callbacks& callbacks) {
    m_toolsMenu = m_menuBar->addMenu("&Tools");
    
    QAction* openSecAction = m_toolsMenu->addAction("Open &SEC Filing Viewer");
    QObject::connect(openSecAction, &QAction::triggered, [callbacks]() {
        if (callbacks.openSecFilingViewer) {
            callbacks.openSecFilingViewer();
        }
    });

    if (callbacks.openOfflineReplay)
        QObject::connect(m_toolsMenu->addAction(QStringLiteral("Open Offline &BTC Tick Replay…")), &QAction::triggered,
                         callbacks.openOfflineReplay);

    auto& help = TooltipHelp::instance();
    auto* helpAction = m_toolsMenu->addAction("Show explanatory tooltips");
    helpAction->setCheckable(true);
    helpAction->setChecked(help.explanatory());
    QObject::connect(helpAction, &QAction::toggled, &help, &TooltipHelp::setExplanatory);
    QObject::connect(&help, &TooltipHelp::changed, helpAction, &QAction::setChecked);

    QAction* fontAction = m_toolsMenu->addAction("Font Settings...");
    QObject::connect(fontAction, &QAction::triggered, [callbacks]() {
        if (callbacks.openFontSettings) {
            callbacks.openFontSettings();
        }
    });
}

void MenuBuilder::buildDebugMenu() {
    m_debugMenu = m_menuBar->addMenu("&Debug");

    QAction* gpuStatsAction = m_debugMenu->addAction("Resource Usage");
    gpuStatsAction->setCheckable(true);
    gpuStatsAction->setChecked(false);
    QObject::connect(gpuStatsAction, &QAction::toggled, [this](bool checked) {
        if (m_heatmapDock && m_heatmapDock->qquickView()) {
            QObject* renderer = m_heatmapDock->qquickView()->rootObject()->findChild<QObject*>("unifiedGridRenderer");
            if (renderer) {
                renderer->property("debug").value<QObject*>()->setProperty("showGpuStatsOverlay", checked);
            }
        }
    });

    QAction* dataPipelineAction = m_debugMenu->addAction("Data Pipeline");
    dataPipelineAction->setCheckable(true);
    dataPipelineAction->setChecked(false);
    QObject::connect(dataPipelineAction, &QAction::toggled, [this](bool checked) {
        if (m_heatmapDock && m_heatmapDock->qquickView()) {
            QObject* renderer = m_heatmapDock->qquickView()->rootObject()->findChild<QObject*>("unifiedGridRenderer");
            if (renderer) {
                renderer->property("debug").value<QObject*>()->setProperty("showDataPipelineOverlay", checked);
            }
        }
    });

    QAction* viewportMathAction = m_debugMenu->addAction("Viewport Math");
    viewportMathAction->setCheckable(true);
    viewportMathAction->setChecked(false);
    QObject::connect(viewportMathAction, &QAction::toggled, [this](bool checked) {
        if (m_heatmapDock && m_heatmapDock->qquickView()) {
            QObject* renderer = m_heatmapDock->qquickView()->rootObject()->findChild<QObject*>("unifiedGridRenderer");
            if (renderer) {
                renderer->property("debug").value<QObject*>()->setProperty("showViewportMathOverlay", checked);
            }
        }
    });

}

