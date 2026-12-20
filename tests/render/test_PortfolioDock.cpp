#include "widgets/PortfolioDock.hpp"
#include "mainwindow/MenuBuilder.h"
#include "mainwindow/LayoutOrchestrator.h"
#include <QAccessible>
#include <QApplication>
#include <QComboBox>
#include <QLabel>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSettings>
#include <QScrollArea>
#include <QScrollBar>
#include <QShortcut>
#include <QSignalSpy>
#include <QTableView>
#include <QTemporaryDir>
#include <QTest>
#include <gtest/gtest.h>

namespace {
using namespace portfolio;

TEST(Portfolio, CentsNumericSortAndCoverage) {
    Model m(demo(), nullptr);
    EXPECT_EQ(m.equity, 2439310);
    EXPECT_EQ(m.gain, 198055);
    EXPECT_TRUE(m.allocationAvailable());
    m.sort(Gain, Qt::AscendingOrder);
    EXPECT_EQ(m.row(0).key, "EQ:SOFI");
    m.sort(Shares, Qt::DescendingOrder);
    EXPECT_EQ(m.row(0).shares, 250);
    m.preview(Partial);
    EXPECT_FALSE(m.row(0).gain());
    EXPECT_FALSE(m.gain);
    EXPECT_FALSE(m.allocationAvailable());
    EXPECT_EQ(m.equity, 2439310);
    auto sample = demo();
    sample.cash = -1;
    EXPECT_FALSE(Model(sample, nullptr).allocationAvailable());
    sample.cash = 324075;
    sample.rows[0].shares = -2;
    EXPECT_FALSE(Model(sample, nullptr).allocationAvailable());
    sample.rows[0].shares = 34;
    sample.rows[0].last.reset();
    Model missing(sample, nullptr);
    EXPECT_FALSE(missing.gain);
    EXPECT_FALSE(missing.equity);
    EXPECT_FALSE(missing.allocationAvailable());
    EXPECT_EQ(missing.index(0, Gain).data().toString(), "—\nNo price");
}

QPushButton* button(QWidget& root, QString text) {
    for (auto* b : root.findChildren<QPushButton*>())
        if (b->text() == text) return b;
    return nullptr;
}

void checkMasked(PortfolioDock& dock) {
    for (auto* w : dock.findChildren<QWidget*>()) {
        QString text = w->toolTip() + w->accessibleName() + w->accessibleDescription();
        if (auto* l = qobject_cast<QLabel*>(w)) text += l->text();
        if (auto* a = QAccessible::queryAccessibleInterface(w)) text += a->text(QAccessible::Value);
        EXPECT_FALSE(text.contains("journal") || text.contains("trim into") || text.contains("$24,393"));
    }
    auto* m = dock.findChild<QTableView*>()->model();
    for (int i = 0; i < m->rowCount(); ++i) {
        for (int c = 0; c < Columns; ++c) {
            const auto idx = m->index(i, c);
            EXPECT_FALSE(idx.data().toString().contains('$'));
            EXPECT_FALSE(idx.data(Qt::ToolTipRole).isValid());
            EXPECT_FALSE(idx.data(Qt::AccessibleTextRole).isValid());
            EXPECT_FALSE(idx.data(Qt::EditRole).isValid());
        }
        EXPECT_EQ(m->index(i, Shares).data().toString(), "•••");
    }
}

TEST(Portfolio, ResponsiveAndPrivate) {
    PortfolioDock dock(demo());
    QSignalSpy picks(&dock, &PortfolioDock::symbolSelected);
    dock.show();
    auto* table = dock.findChild<QTableView*>();
    for (int width : {350, 728, 350}) {
        dock.resize(width, 660);
        QCoreApplication::processEvents();
        auto* content = dock.widget();
        EXPECT_EQ(content->width(), width);
        EXPECT_EQ(table->isColumnHidden(Shares), width == 350);
        EXPECT_EQ(table->isColumnHidden(Weight), width == 350);
        for (bool masked : {true, false}) {
            QCoreApplication::processEvents();
            for (auto* l : dock.findChildren<QLabel*>())
                if (l->isVisible() && l->wordWrap())
                    EXPECT_GE(l->height(), l->heightForWidth(l->width())) << l->text().toStdString();
            if (masked) checkMasked(dock);
            else EXPECT_TRUE(table->model()->index(0, Value).data().toString().contains("$9,775.00"));
            const QString dir = qEnvironmentVariable("SENTINEL_PORTFOLIO_SHOTS");
            if (!dir.isEmpty())
                EXPECT_TRUE(content->grab().save(dir+QString("/portfolio-%1-%2.png").arg(width).arg(masked?"masked":"shown")));
            button(dock, masked?"Show $":"Hide $")->click();
        }
    }
    dock.resize(350, 280);
    QCoreApplication::processEvents();
    auto* scroll = dock.findChild<QScrollArea*>();
    EXPECT_GT(scroll->verticalScrollBar()->maximum(), 0);
    EXPECT_EQ(scroll->horizontalScrollBar()->maximum(), 0);
    scroll->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOn);
    dock.resize(551, 280);
    QCoreApplication::processEvents();
    EXPECT_FALSE(table->isColumnHidden(Shares));
    EXPECT_TRUE(picks.isEmpty());
}

TEST(Portfolio, ExplicitSelectionAndVolatileEdits) {
    auto sample = demo();
    sample.rows[0].key = "BTC-USD";
    PortfolioDock dock(sample);
    dock.resize(728, 720);
    dock.show();
    QCoreApplication::processEvents();
    auto* table = dock.findChild<QTableView*>();
    auto* editor = dock.findChild<QPlainTextEdit*>();
    auto* state = dock.findChild<QComboBox*>();
    QSignalSpy picks(&dock, &PortfolioDock::symbolSelected);
    dock.activateWindow();
    ASSERT_TRUE(QTest::qWaitForWindowActive(&dock));
    QShortcut chart(QKeySequence("Ctrl+R"), &dock);
    QSignalSpy shortcuts(&chart, &QShortcut::activated);
    button(dock, "Show $")->click();
    button(dock, "Edit note")->click();
    ASSERT_TRUE(QTest::qWaitFor([&] { return editor->hasFocus(); }));
    for (auto key : {Qt::Key_Q, Qt::Key_W}) {
        QKeyEvent overrideEvent(QEvent::ShortcutOverride, key, Qt::ControlModifier);
        QApplication::sendEvent(editor, &overrideEvent);
        EXPECT_FALSE(overrideEvent.isAccepted());
    }
    editor->setPlainText(QString(510, 'x'));
    EXPECT_EQ(editor->toPlainText().size(), 500);
    editor->selectAll();
    QTest::keyClicks(editor, "journal");
    QTest::keyClick(editor, Qt::Key_R, Qt::ControlModifier);
    EXPECT_TRUE(shortcuts.isEmpty());
    table->sortByColumn(Shares, Qt::DescendingOrder);
    EXPECT_TRUE(picks.isEmpty());
    EXPECT_EQ(editor->toPlainText(), "journal");
    table->setFocus();
    QTest::keyClick(table, Qt::Key_Down);
    ASSERT_EQ(picks.size(), 1);
    EXPECT_EQ(picks.last()[0].toString(), "SOFI");
    EXPECT_EQ(picks.last()[1].toString(), "stock");
    QTest::keyClick(table, Qt::Key_Up);
    button(dock, "Edit note")->click();
    EXPECT_EQ(editor->toPlainText(), "journal");
    button(dock, "Hide $")->click();
    EXPECT_TRUE(editor->toPlainText().isEmpty());
    checkMasked(dock);
    auto* model = table->model();
    QTest::mouseClick(table->viewport(), Qt::LeftButton, {}, table->visualRect(model->index(3, Holding)).center());
    EXPECT_EQ(picks.size(), 2);
    for (int s : {Offline, Empty, Partial, Stale, Snapshot}) {
        state->setCurrentIndex(s);
        EXPECT_EQ(model->rowCount(), s==Offline || s==Empty ? 0 : 5);
        EXPECT_EQ(table->isVisible(), model->rowCount()>0);
        if (s == Stale) {
            bool warned = false;
            for (auto* l : dock.findChildren<QLabel*>())
                warned |= l->isVisible() && l->text().contains("Stale");
            EXPECT_TRUE(warned);
        }
        if (s == Partial) EXPECT_TRUE(model->index(0, Gain).data().toString().contains("No basis"));
    }
    EXPECT_EQ(picks.size(), 2);
    for (auto* b : dock.findChildren<QPushButton*>())
        if (b->accessibleName()=="Select EQ:ASX") b->click();
    ASSERT_EQ(picks.size(), 3);
    EXPECT_EQ(picks.last()[0].toString(), "ASX");
    button(dock, "Show $")->click();
    button(dock, "Edit note")->click();
    EXPECT_EQ(editor->toPlainText(), "journal");
    QTest::keyClick(editor, Qt::Key_Escape);
    EXPECT_TRUE(editor->isHidden());
    PortfolioDock fresh(sample);
    button(fresh, "Show $")->click();
    button(fresh, "Edit note")->click();
    EXPECT_FALSE(fresh.findChild<QPlainTextEdit*>()->toPlainText().contains("journal"));
}

TEST(Portfolio, DragAndRightClickKeepInspectorAligned) {
    PortfolioDock dock(demo());
    dock.resize(728, 660);
    QSignalSpy picks(&dock, &PortfolioDock::symbolSelected);
    dock.show();
    QCoreApplication::processEvents();
    auto* table = dock.findChild<QTableView*>();
    auto point = [&](int row) { return table->visualRect(table->model()->index(row, Holding)).center(); };
    QTest::mousePress(table->viewport(), Qt::LeftButton, {}, point(0));
    QTest::mouseMove(table->viewport(), point(1));
    QTest::mouseRelease(table->viewport(), Qt::LeftButton, {}, point(1));
    auto check = [&] {
        const auto idx = table->currentIndex();
        EXPECT_TRUE(table->selectionModel()->isSelected(idx));
        bool aligned = false;
        for (auto* label : dock.findChildren<QLabel*>())
            aligned |= label->text() == idx.data().toString().section('\n', 0, 0) + " · Decision note";
        EXPECT_TRUE(aligned);
    };
    check();
    const int before = picks.size();
    QTest::mouseClick(table->viewport(), Qt::RightButton, {}, point(4));
    check();
    EXPECT_EQ(picks.size(), before);
}

TEST(Portfolio, ViewMenuAndLayoutRestore) {
    QMainWindow window;
    QDockWidget anchor("Watchlist", &window);
    anchor.setObjectName("WatchlistDock");
    window.addDockWidget(Qt::RightDockWidgetArea, &anchor);
    LayoutOrchestrator layout(&window);
    window.show();
    layout.saveLayout("legacy");
    PortfolioDock dock(demo(), &window);
    window.addDockWidget(Qt::RightDockWidgetArea, &dock);
    dock.hide();
    MenuBuilder menus(&window);
    MenuBuilder::DockWidgets menusDocks;
    menusDocks.portfolioDock = &dock;
    menus.buildMenus(menusDocks, {});
    LayoutOrchestrator::DockWidgets docks;
    docks.portfolioDock = &dock;
    ASSERT_TRUE(layout.restoreLayout(docks, "legacy"));
    EXPECT_TRUE(dock.isHidden());
    EXPECT_TRUE(anchor.isVisible());
    EXPECT_TRUE(window.menuBar()->actions().first()->menu()->actions().contains(dock.toggleViewAction()));
    dock.toggleViewAction()->trigger();
    ASSERT_TRUE(dock.isVisible());
    EXPECT_TRUE(window.tabifiedDockWidgets(&anchor).contains(&dock));
    layout.saveLayout("tabbed");
    dock.hide();
    ASSERT_TRUE(layout.restoreLayout(docks, "tabbed"));
    EXPECT_TRUE(window.tabifiedDockWidgets(&anchor).contains(&dock));
    EXPECT_FALSE(dock.isHidden());
    window.addDockWidget(Qt::LeftDockWidgetArea, &dock);
    dock.hide();
    layout.saveLayout("separate");
    ASSERT_TRUE(layout.restoreLayout(docks, "separate"));
    EXPECT_EQ(window.dockWidgetArea(&dock), Qt::LeftDockWidgetArea);
    EXPECT_TRUE(dock.isHidden());
}
} // namespace

int main(int argc, char** argv) {
    QApplication app(argc, argv);
    QTemporaryDir settings;
    if (!settings.isValid()) return 1;
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settings.path());
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
