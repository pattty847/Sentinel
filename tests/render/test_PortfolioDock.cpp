#include "widgets/PortfolioDock.hpp"
#include "widgets/WebullReader.hpp"
#include "config/AgentHostMode.hpp"
#include "HostSettingsGuard.hpp"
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

const QByteArray account(64, 'a');
const QByteArray loaded = R"({"status":"ok","identity":")" + account + R"(","cash":9,"equity":11,"partial":false,
    "rows":[{"symbol":"TEST","shares":0.123456789,"last":16.123,"basis":10.123456,"value":2,"gain":0.74}]})";

TEST(Portfolio, FractionalBrokerAmountsAndInvalidReplies) {
    const auto reply = WebullReader::decode(loaded, {});
    ASSERT_EQ(reply.status, Reply::Loaded);
    Model model(reply.snapshot, nullptr);
    EXPECT_EQ(model.equity, 1100);
    EXPECT_EQ(model.gain, 74);
    EXPECT_EQ(model.row(0).value(), 200);
    EXPECT_DOUBLE_EQ(*model.row(0).basis, 1012.3456);
    EXPECT_TRUE(model.allocationAvailable());
    model.format(false, false);
    EXPECT_EQ(model.index(0, Shares).data().toString(), "0.123456789");
    auto snapshot = reply.snapshot;
    snapshot.netLiquidation = 1200;
    model.replace(snapshot);
    EXPECT_FALSE(model.allocationAvailable());
    snapshot.rows[0].basis.reset();
    model.replace(snapshot);
    EXPECT_FALSE(model.gain);
    snapshot.rows.clear();
    snapshot.cash = snapshot.netLiquidation;
    model.replace(snapshot);
    EXPECT_TRUE(model.reconciled());
    EXPECT_EQ(model.equity, 1200);
    EXPECT_FALSE(model.allocationAvailable());
    EXPECT_EQ(WebullReader::decode(loaded, QString(64, 'b')).status, Reply::Account);
    EXPECT_EQ(WebullReader::decode(QByteArray(131073, ' ')+loaded, {}).status, Reply::Unknown);
    EXPECT_EQ(WebullReader::decode(QByteArray(loaded).replace("TEST", "BTC-USD"), {}).status, Reply::Unknown);
    EXPECT_EQ(WebullReader::decode(QByteArray(loaded).replace("0.74", "\"secret\""), {}).status, Reply::Unknown);
}

#ifdef Q_OS_UNIX
class FakeInstallation : public ::testing::Test {
protected:
    QTemporaryDir dir;
    QByteArray prior = qgetenv("SENTINEL_COPENET_ROOT");
    void SetUp() override {
        ASSERT_TRUE(dir.isValid());
        ASSERT_TRUE(QDir(dir.path()).mkpath(".venv/bin"));
        qputenv("SENTINEL_COPENET_ROOT", dir.path().toUtf8());
    }
    void TearDown() override {
        if (prior.isNull()) qunsetenv("SENTINEL_COPENET_ROOT");
        else qputenv("SENTINEL_COPENET_ROOT", prior);
    }
    void install(QByteArray output) {
        QFile script(dir.filePath(".venv/bin/python"));
        ASSERT_TRUE(script.open(QIODevice::WriteOnly));
        script.write("#!/bin/sh\n[ \"$*\" = '-I -B -' ] || exit 2\ngrep -q 'def fetch(' || exit 3\n"
                     "echo secret >&2\n" + output + "\n");
        ASSERT_TRUE(script.setPermissions(QFile::ReadOwner | QFile::ExeOwner | QFile::WriteOwner));
    }
};

TEST_F(FakeInstallation, ExplicitLoadStaleRefreshAccountLockAndCashOnly) {
    install("echo '" + loaded + "'");
    PortfolioDock dock;
    dock.resize(350, 480);
    dock.show();
    const auto capture = [&](const QString& name) {
        const QString dir = qEnvironmentVariable("SENTINEL_PORTFOLIO_SHOTS");
        if (dir.isEmpty()) return;
        QCoreApplication::processEvents();
        EXPECT_TRUE(dock.widget()->grab().save(dir + "/fixture-" + name + ".png"));
    };
    capture("disconnected");
    auto* table = dock.findChild<QTableView*>();
    auto* load = button(dock, "Load Webull");
    ASSERT_NE(load, nullptr);
    QSignalSpy picks(&dock, &PortfolioDock::symbolSelected);
    auto* reader = dock.findChild<WebullReader*>();
    QSignalSpy done(reader, &WebullReader::completed);
    auto request = [&] {
        int before = done.size();
        load->click();
        EXPECT_TRUE(QTest::qWaitFor([&] { return done.size() > before; }));
    };
    auto displays = [&](QString text) {
        for (auto* l : dock.findChildren<QLabel*>())
            if (l->isVisible() && l->text().contains(text)) return true;
        return false;
    };
    QCoreApplication::processEvents();
    EXPECT_TRUE(done.isEmpty());
    EXPECT_EQ(table->model()->rowCount(), 0);
    request();
    ASSERT_EQ(table->model()->rowCount(), 1);
    EXPECT_TRUE(dock.property("privatePortfolio").toBool());
    checkMasked(dock);
    capture("masked");
    EXPECT_FALSE(displays("0.123456789"));
    button(dock, "Show $")->click();
    EXPECT_TRUE(displays("0.123456789"));
    EXPECT_TRUE(displays("$10.123456"));
    capture("shown");
    QCoreApplication::processEvents();
    for (auto* l : dock.findChildren<QLabel*>())
        if (l->isVisible() && l->wordWrap())
            EXPECT_GE(l->height(), l->heightForWidth(l->width()));
    button(dock, "Edit note")->click();
    auto* editor = dock.findChild<QPlainTextEdit*>();
    editor->setPlainText("journal");
    install("echo '{\"status\":\"failed\",\"identity\":\"" + account + "\"}'");
    request();
    EXPECT_TRUE(displays("Stale"));
    EXPECT_EQ(table->model()->rowCount(), 1);
    install("echo '" + QByteArray(loaded).replace(account, QByteArray(64, 'b')) + "'");
    request();
    EXPECT_EQ(table->model()->rowCount(), 0);
    EXPECT_TRUE(editor->toPlainText().isEmpty());
    checkMasked(dock);
    install("echo '" + loaded + "'");
    request();
    button(dock, "Show $")->click();
    EXPECT_TRUE(displays("journal"));
    install("echo '{\"status\":\"ok\",\"identity\":\"" + account +
            "\",\"partial\":false,\"rows\":[],\"cash\":42,\"equity\":42}'");
    request();
    EXPECT_TRUE(displays("Cash only"));
    EXPECT_TRUE(displays("$42.00"));
    install("echo '" + QByteArray(loaded).replace("10.123456", "1010.101234") + "'");
    request();
    EXPECT_TRUE(displays("$1,010.101234"));
    install("echo '" + QByteArray(loaded).replace("10.123456", "-12") + "'");
    request();
    EXPECT_TRUE(displays("Partial"));
    EXPECT_EQ(table->model()->rowCount(), 1);
    install("echo '" + QByteArray(loaded).replace("10.123456", "10.10").replace("\"cash\":9", "\"cash\":-1")
            .replace("\"equity\":11", "\"equity\":1") + "'");
    request();
    EXPECT_TRUE(displays("$10.10"));
    EXPECT_TRUE(displays("Allocation unavailable"));
    install("echo '{\"status\":\"reauthorize\",\"identity\":\"" + account + "\"}'");
    request();
    EXPECT_TRUE(displays("Stale"));
    EXPECT_TRUE(displays("Reauthorize"));
    EXPECT_EQ(table->model()->rowCount(), 1);
    install("exit 1");
    request();
    EXPECT_EQ(table->model()->rowCount(), 0);
    EXPECT_TRUE(displays("installation"));
    install("echo '{\"status\":\"reauthorize\",\"identity\":\"" + account + "\"}'");
    request();
    EXPECT_TRUE(displays("Reauthorize"));
    EXPECT_FALSE(displays("Stale"));
    EXPECT_EQ(table->model()->rowCount(), 0);
    EXPECT_TRUE(picks.isEmpty());
}

TEST_F(FakeInstallation, TimeoutReplacementAndDestruction) {
    WebullReader reader;
    QSignalSpy done(&reader, &WebullReader::completed);
    reader.request({});
    ASSERT_TRUE(QTest::qWaitFor([&] { return done.size() == 1; }));
    install("exec sleep 30");
    reader.request({}, 100);
    ASSERT_TRUE(QTest::qWaitFor([&] { return done.size() == 2; }));
    install("echo '" + loaded + "'");
    reader.request({});
    reader.request({});
    ASSERT_TRUE(QTest::qWaitFor([&] { return done.size() == 3; }));
    EXPECT_EQ(done.last().first().value<Reply>().status, Reply::Loaded);
    { WebullReader transient; transient.request({}); }
    ASSERT_TRUE(QTest::qWaitFor([] {
        return qApp->findChildren<QProcess*>(QString(), Qt::FindDirectChildrenOnly).isEmpty();
    }));
}
#endif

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
    EXPECT_TRUE(picks.isEmpty());
    QTest::keyClick(table, Qt::Key_Return);
    ASSERT_EQ(picks.size(), 1);
    EXPECT_EQ(picks.last()[0].toString(), "SOFI");
    EXPECT_EQ(picks.last()[1].toString(), "stock");
    for (auto key : {Qt::Key_Home, Qt::Key_PageDown, Qt::Key_PageUp, Qt::Key_End, Qt::Key_Up, Qt::Key_Up, Qt::Key_Up})
        QTest::keyClick(table, key);
    EXPECT_EQ(picks.size(), 1);
    QTest::keyClick(table, Qt::Key_Space);
    ASSERT_EQ(picks.size(), 2);
    EXPECT_EQ(picks.last()[0].toString(), "ASX");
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
TEST(Portfolio, AgentHostHasNoLoadPath) {
    QTemporaryDir host;
    ASSERT_TRUE(host.isValid());
    HostSettingsGuard hostSettings; // before activate: it records the isolated QSettings state
    QString error;
    ASSERT_TRUE(AgentHostMode::activate(host.path(), {}, &error));
    PortfolioDock dock;
    EXPECT_FALSE(button(dock, "Load Webull")->isEnabled());
}

// Every test must leave QSettings on main's temporary INI files. A bare AgentHostMode::resetForTests()
// leaves both INI paths in the host directory, which is gone by then: use HostSettingsGuard.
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
    QApplication app(argc, argv);
    QTemporaryDir settings;
    if (!settings.isValid()) return 1;
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settings.path());
    QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, settings.path());
    ::testing::InitGoogleTest(&argc, argv);
    testing::UnitTest::GetInstance()->listeners().Append(new SettingsStayTemporary(settings.path()));
    return RUN_ALL_TESTS();
}
