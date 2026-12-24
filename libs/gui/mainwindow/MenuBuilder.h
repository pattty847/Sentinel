/*
Sentinel — MenuBuilder
Role: Builds and manages the menu bar for MainWindowGPU.
Inputs/Outputs: Takes dock widgets and callbacks, builds View/Layouts/Tools menus.
Threading: Runs on main GUI thread.
Performance: Setup-only, not on hot path.
Integration: Called from MainWindowGPU::setupMenuBar().
Observability: Logs menu actions via sLog_App.
Related: MainWindowGpu.cpp, LayoutManager.hpp.
*/
#pragma once

#include <QMenuBar>
#include <QMenu>
#include <QAction>
#include <QWidget>
#include <functional>
#include <memory>

// Forward declarations
class ChartDock;
class SecFilingDock;
class CopenetFeedDock;
class WatchlistDock;
class StockChartDock;
class OrderBookDock;

class QDockWidget;
class QMainWindow;
class DockFloatActions;

class MenuBuilder {
public:
    struct DockWidgets {
        ChartDock* heatmapDock = nullptr;
        SecFilingDock* secDock = nullptr;
        CopenetFeedDock* copenetDock = nullptr;
        QDockWidget* portfolioDock = nullptr;
        WatchlistDock* watchlistDock = nullptr;
        StockChartDock* stockChartDock = nullptr;
        OrderBookDock* orderBookDock = nullptr;
        QDockWidget* paperTradingDock = nullptr;
        QDockWidget* heatmapTelemetryDock = nullptr;
    };

    struct Callbacks {
        std::function<void()> saveLayout;
        std::function<void()> restoreLayout;
        std::function<void()> resetLayout;
        std::function<void()> openSecFilingViewer;
        std::function<void()> openFontSettings;
        std::function<void()> openOfflineReplay; // unset: no such menu item (a replay window)
        std::function<void()> toggleSidePanel;
    };

    explicit MenuBuilder(QMainWindow* window);
    explicit MenuBuilder(QMenuBar* menuBar);
    ~MenuBuilder();

    void buildMenus(const DockWidgets& docks, const Callbacks& callbacks);
    void setChartDock(ChartDock* heatmapDock) { m_heatmapDock = heatmapDock; }

private:
    void buildViewMenu(const DockWidgets& docks, const Callbacks& callbacks);
    void buildLayoutsMenu(const Callbacks& callbacks);
    void buildToolsMenu(const Callbacks& callbacks);
    void buildDebugMenu();

    QMenuBar* m_menuBar;
    QMainWindow* m_window;
    QMenu* m_viewMenu = nullptr;
    QMenu* m_layoutsMenu = nullptr;
    QMenu* m_toolsMenu = nullptr;
    QMenu* m_debugMenu = nullptr;
    ChartDock* m_heatmapDock = nullptr;
    std::unique_ptr<DockFloatActions> m_dockFloatActions;
};

