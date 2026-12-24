#include "mainwindow/DockFloatActions.hpp"
#include "config/AgentHostMode.hpp"
#include "HostSettingsGuard.hpp"

#include <QApplication>
#include <QContextMenuEvent>
#include <QDockWidget>
#include <QFile>
#include <QMainWindow>
#include <QMenu>
#include <QMenuBar>
#include <QSettings>
#include <QTabBar>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <gtest/gtest.h>

namespace {
struct Window {
    QMainWindow main;
    QDockWidget watchlist{"Watchlist", &main};
    QDockWidget orderBook{"Order Book", &main};
    QDockWidget paper{"Paper Trading", &main};
    QMenu* view;
    DockFloatActions actions;

    Window() : view(main.menuBar()->addMenu("View")), actions(&main, view) {
        main.resize(900, 600);
        watchlist.setObjectName("watchlist");
        orderBook.setObjectName("orderBook");
        paper.setObjectName("PaperTradingDock");
        for (auto* dock : {&watchlist, &orderBook, &paper}) {
            dock->setWidget(new QWidget(dock));
            main.addDockWidget(Qt::RightDockWidgetArea, dock);
        }
        main.tabifyDockWidget(&watchlist, &orderBook);
        main.tabifyDockWidget(&watchlist, &paper);
        main.show();
        QApplication::processEvents();
    }

    QTabBar* tabs() {
        for (auto* bar : main.findChildren<QTabBar*>(QString(), Qt::FindDirectChildrenOnly))
            if (bar->count() == 3) return bar;
        return nullptr;
    }

    QAction* viewAction(const QString& id) {
        auto* menu = view->findChild<QMenu*>("dockFloatMenu");
        menu->popup(QPoint(0, 0));
        QApplication::processEvents();
        auto* action = menu->findChild<QAction*>("dockFloatAction_" + id);
        menu->hide();
        return action;
    }
};

TEST(DockFloatActions, TabTargetAndViewActionFloatOnlyChosenDockAndDockBack) {
    Window w;
    auto* bar = w.tabs();
    ASSERT_NE(bar, nullptr);
    int watchTab = -1;
    for (int i = 0; i < bar->count(); ++i)
        if (bar->tabText(i) == "Watchlist") watchTab = i;
    ASSERT_GE(watchTab, 0);
    bar->setCurrentIndex((watchTab + 1) % bar->count());
    bool foundFloat = false;
    QTimer::singleShot(0, [&] {
        auto* menu = qobject_cast<QMenu*>(qApp->activePopupWidget());
        if (!menu) return;
        auto* action = menu->findChild<QAction*>("dockFloatAction_watchlist");
        foundFloat = action && action->text() == "Float" && menu->actions().size() == 1;
        if (action) action->trigger();
        menu->close();
    });
    const auto pos = bar->tabRect(watchTab).center();
    QContextMenuEvent context(QContextMenuEvent::Mouse, pos, bar->mapToGlobal(pos));
    QApplication::sendEvent(bar, &context);
    ASSERT_TRUE(foundFloat);
    EXPECT_TRUE(w.watchlist.isFloating());
    EXPECT_FALSE(w.orderBook.isFloating());
    EXPECT_FALSE(w.paper.isFloating());

    auto* dock = w.viewAction("watchlist");
    ASSERT_NE(dock, nullptr);
    EXPECT_EQ(dock->text(), "Dock Watchlist");
    dock->trigger();
    EXPECT_FALSE(w.watchlist.isFloating());
    EXPECT_EQ(w.main.dockWidgetArea(&w.watchlist), Qt::RightDockWidgetArea);

    auto* floatPaper = w.viewAction("PaperTradingDock");
    ASSERT_NE(floatPaper, nullptr);
    EXPECT_EQ(floatPaper->text(), "Float Paper Trading");
    floatPaper->trigger();
    EXPECT_TRUE(w.paper.isFloating());
    EXPECT_FALSE(w.watchlist.isFloating());
    EXPECT_FALSE(w.orderBook.isFloating());
    const auto saved = w.main.saveState();
    w.paper.setFloating(false);
    ASSERT_TRUE(w.main.restoreState(saved));
    EXPECT_TRUE(w.paper.isFloating());
    EXPECT_FALSE(w.watchlist.isFloating());
    EXPECT_FALSE(w.orderBook.isFloating());
    auto* dockPaper = w.viewAction("PaperTradingDock");
    ASSERT_NE(dockPaper, nullptr);
    EXPECT_EQ(dockPaper->text(), "Dock Paper Trading");
    dockPaper->trigger();
    EXPECT_FALSE(w.paper.isFloating());
    EXPECT_EQ(w.main.dockWidgetArea(&w.paper), Qt::RightDockWidgetArea);
}

TEST(DockFloatActions, HostedFloatDoesNotWriteVisibilityProfile) {
    HostSettingsGuard hostSettings; // before activate: it records the isolated QSettings state
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    QString error;
    const auto profile = dir.path() + "/docks.ini";
    ASSERT_TRUE(AgentHostMode::activate(dir.path() + "/host", {}, &error, profile)) << qPrintable(error);
    const QByteArray expected = "[agentApi]\nvisible=unchanged\n";
    { QFile file(profile); ASSERT_TRUE(file.open(QIODevice::WriteOnly)); ASSERT_EQ(file.write(expected), expected.size()); }
    Window w;
    auto* action = w.viewAction("watchlist");
    ASSERT_NE(action, nullptr);
    action->trigger();
    EXPECT_TRUE(w.watchlist.isFloating());
    QFile file(profile);
    ASSERT_TRUE(file.open(QIODevice::ReadOnly));
    EXPECT_EQ(file.readAll(), expected);
}

TEST(DockFloatActions, ViewActionShowsClosedDockWhenFloatingAndDocking) {
    Window w;
    w.paper.hide();
    ASSERT_TRUE(w.paper.isHidden());
    auto* floatPaper = w.viewAction("PaperTradingDock");
    ASSERT_NE(floatPaper, nullptr);
    EXPECT_EQ(floatPaper->text(), "Float Paper Trading");
    floatPaper->trigger();
    EXPECT_TRUE(w.paper.isFloating());
    EXPECT_TRUE(w.paper.isVisible());

    w.paper.hide();
    ASSERT_TRUE(w.paper.isHidden());
    auto* dockPaper = w.viewAction("PaperTradingDock");
    ASSERT_NE(dockPaper, nullptr);
    EXPECT_EQ(dockPaper->text(), "Dock Paper Trading");
    dockPaper->trigger();
    EXPECT_FALSE(w.paper.isFloating());
    EXPECT_TRUE(w.paper.isVisible());
    EXPECT_EQ(w.main.dockWidgetArea(&w.paper), Qt::RightDockWidgetArea);
}

// Every test must leave QSettings on main's temporary INI files. A bare AgentHostMode::resetForTests()
// leaves it on the owner's preferences plist: use HostSettingsGuard.
struct SettingsStayTemporary : testing::EmptyTestEventListener {
    const QString dir;
    explicit SettingsStayTemporary(const QString& path) : dir(path) {}
    void OnTestEnd(const testing::TestInfo&) override {
        EXPECT_EQ(QSettings::defaultFormat(), QSettings::IniFormat);
        EXPECT_EQ(HostSettingsGuard::iniDir(QSettings::UserScope), dir);
        EXPECT_EQ(HostSettingsGuard::iniDir(QSettings::SystemScope), dir);
    }
};
} // namespace

int main(int argc, char** argv) {
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    QTemporaryDir settings; // never the owner's settings
    if (!settings.isValid()) return 1;
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settings.path());
    QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, settings.path());
    testing::InitGoogleTest(&argc, argv);
    testing::UnitTest::GetInstance()->listeners().Append(new SettingsStayTemporary(settings.path()));
    return RUN_ALL_TESTS();
}
