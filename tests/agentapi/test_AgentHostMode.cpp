#include "config/AgentHostMode.hpp"
#include "../support/TestPaths.hpp"

#include <QDir>
#include <QDirIterator>
#include <QRegularExpression>
#include <QFile>
#include <QFileInfo>
#include <QSettings>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <gtest/gtest.h>

// --agent-host: the GUI run by scripts/dev/gui-host.py for sandboxed agents. It must not capture
// screen pixels, must keep screenshots and general QSettings in its session, and must not
// load code (QML) from agent-writable paths. Candle selections also name a guarded symbol.
// These are the policy pieces that need no window.

class AgentHostModeTest : public ::testing::Test {
protected:
    void SetUp() override { AgentHostMode::resetForTests(); }
    void TearDown() override { AgentHostMode::resetForTests(); }
};

TEST_F(AgentHostModeTest, InactiveByDefaultAndAllowsEveryTarget) {
    EXPECT_FALSE(AgentHostMode::active());
    EXPECT_TRUE(AgentHostMode::screenshotTargetAllowed("main"));
    EXPECT_TRUE(AgentHostMode::screenshotTargetAllowed("anything"));
    EXPECT_TRUE(AgentHostMode::tradingAllowed());
    EXPECT_TRUE(AgentHostMode::symbolAllowed("ANYTHING-USD"));
}

TEST_F(AgentHostModeTest, ActiveModeRefusesScreenPixelTargets) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    QString error;
    ASSERT_TRUE(AgentHostMode::activate(dir.path(), {}, &error)) << qPrintable(error);
    EXPECT_TRUE(AgentHostMode::active());
    // "main" grabs screen pixels (FM-120); the legacy /screenshot route does not validate target
    // strings, so unknown and empty names must be refused too, not only "main".
    for (const char* bad : {"main", "lab", "aiCommentary", "screener", "", "MAIN", "screen", "../main", "settings:../x", "settings:", "settings:Nope"})
        EXPECT_FALSE(AgentHostMode::screenshotTargetAllowed(bad)) << bad;
    for (const char* ok : {"window", "heatmap", "orderBook", "watchlist", "stockChart", "paperTrading",
                           "sec", "copenet", "telemetry", "statusBar", "toolbar", "chartmenu",
                           "settings", "settings:Tick", "settings:TPO", "settings:Chart", "settings:Look",
                           "settings:Candles", "settings:Volume", "settings:Heatmap", "settings:Footprint",
                           "settings:Order Flow", "settings:Trades", "settings:Advanced", "settings:Budgets",
                           "settings:Live", "settings:Debug"})
        EXPECT_TRUE(AgentHostMode::screenshotTargetAllowed(ok)) << ok;
}

TEST_F(AgentHostModeTest, ActiveModeBlocksTradingAndRestrictsSymbolsToTheAllowlist) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    QString error;
    ASSERT_TRUE(AgentHostMode::activate(dir.path(), {}, &error)) << qPrintable(error);
    // /api/v1/input can drive the chart's TP/SL controls into the server's trading session, and a
    // symbol change makes the recorder subscribe upstream: both are off limits for an agent-run GUI.
    EXPECT_FALSE(AgentHostMode::tradingAllowed());
    EXPECT_FALSE(AgentHostMode::symbolAllowed("BTC-USD")) << "no allowlist means no symbol changes";
    AgentHostMode::setSymbolAllowlist({"BTC-USD", "ETH-USD"});
    EXPECT_TRUE(AgentHostMode::symbolAllowed("BTC-USD"));
    EXPECT_TRUE(AgentHostMode::symbolAllowed("ETH-USD"));
    for (const char* bad : {"btc-usd", "BTC-USD ", "SOL-USD", "", "BTC-USD,ETH-USD", "BTC", "ETH-USD\n"})
        EXPECT_FALSE(AgentHostMode::symbolAllowed(bad)) << bad;
    AgentHostMode::resetForTests();
    EXPECT_TRUE(AgentHostMode::tradingAllowed());
    EXPECT_TRUE(AgentHostMode::symbolAllowed("SOL-USD"));
}

TEST_F(AgentHostModeTest, ScreenshotDirIsFixedInsideTheSessionDirAndCreated) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    QString error;
    ASSERT_TRUE(AgentHostMode::activate(dir.path(), {}, &error)) << qPrintable(error);
    const QString canonical = QFileInfo(dir.path()).canonicalFilePath();
    EXPECT_EQ(AgentHostMode::screenshotDir(), canonical + "/screenshots");
    EXPECT_TRUE(QFileInfo(AgentHostMode::screenshotDir()).isDir());
}

TEST_F(AgentHostModeTest, DataDirIsCreatedInsideTheSessionAndEmptyWhenInactive) {
    EXPECT_TRUE(AgentHostMode::dataDir().isEmpty());
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    QString error;
    ASSERT_TRUE(AgentHostMode::activate(dir.path(), {}, &error)) << qPrintable(error);
    EXPECT_EQ(AgentHostMode::dataDir(), QFileInfo(dir.path()).canonicalFilePath() + "/data");
    EXPECT_TRUE(QFileInfo(AgentHostMode::dataDir()).isDir());
    AgentHostMode::resetForTests();
    EXPECT_TRUE(AgentHostMode::dataDir().isEmpty());
}

TEST_F(AgentHostModeTest, RefusesDataDirResolvingIntoPreferencesBeforeCreatingDirectories) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QByteArray oldHome = qgetenv("HOME");
    const auto restoreHome = qScopeGuard([&] { qputenv("HOME", oldHome); });
    qputenv("HOME", dir.path().toUtf8());
    ASSERT_EQ(QDir::homePath(), dir.path());
    const QString preferences = dir.path() + "/Library/Preferences";
    ASSERT_TRUE(QDir().mkpath(preferences));
    ASSERT_TRUE(QDir().mkpath(dir.path() + "/session"));
    ASSERT_TRUE(QFile::link(preferences, dir.path() + "/session/data"));
    QString error;
    EXPECT_FALSE(AgentHostMode::activate(dir.path() + "/session", {}, &error));
    EXPECT_TRUE(error.contains("data directory must not be under ~/Library/Preferences")) << qPrintable(error);
    EXPECT_FALSE(AgentHostMode::active());
    EXPECT_TRUE(AgentHostMode::dataDir().isEmpty());
    EXPECT_FALSE(QFileInfo::exists(dir.path() + "/session/settings"));
    EXPECT_FALSE(QFileInfo::exists(dir.path() + "/session/screenshots"));
    EXPECT_TRUE(QDir(preferences).isEmpty());
}

TEST_F(AgentHostModeTest, DataDirGetsTheSessionForbiddenRootChecksBeforeCreatingDirectories) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString forbidden = dir.path() + "/repo";
    ASSERT_TRUE(QDir().mkpath(forbidden));
    ASSERT_TRUE(QDir().mkpath(dir.path() + "/session"));
    ASSERT_TRUE(QFile::link(forbidden, dir.path() + "/session/data"));
    QString error;
    EXPECT_FALSE(AgentHostMode::activate(dir.path() + "/session", {forbidden}, &error));
    EXPECT_FALSE(AgentHostMode::active());
    EXPECT_FALSE(QFileInfo::exists(dir.path() + "/session/settings"));
    EXPECT_TRUE(QDir(forbidden).isEmpty());
}

TEST_F(AgentHostModeTest, SettingsAreIsolatedIntoTheSessionDirNotTheOwnersDomain) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    QString error;
    ASSERT_TRUE(AgentHostMode::activate(dir.path(), {}, &error)) << qPrintable(error);
    // The GUI constructs QSettings("Sentinel", "SentinelTerminal") with the process default format.
    {
        QSettings settings(QSettings::defaultFormat(), QSettings::UserScope, "Sentinel", "AgentHostModeTestDomain");
        settings.setValue("probe", 42);
        settings.sync();
        EXPECT_EQ(settings.format(), QSettings::IniFormat);
        EXPECT_TRUE(settings.fileName().startsWith(QFileInfo(dir.path()).canonicalFilePath() + "/settings/"))
            << qPrintable(settings.fileName());
    }
    EXPECT_FALSE(QFile::exists(QDir::homePath() + "/Library/Preferences/com.sentinel.AgentHostModeTestDomain.plist"));
}

TEST_F(AgentHostModeTest, OnlyDockProfileSurvivesDifferentSessionDirectories) {
    QTemporaryDir dir;
    const QString profile = dir.path() + "/profile/docks.ini";
    QString error;
    ASSERT_TRUE(AgentHostMode::activate(dir.path() + "/first", {}, &error, profile)) << qPrintable(error);
    {
        QSettings settings(QSettings::defaultFormat(), QSettings::UserScope, "Sentinel", "AgentHostProfileTest");
        settings.setValue("heatmap/changed", true);
        settings.sync();
    }
    {
        QSettings docks(profile, QSettings::IniFormat);
        docks.setValue("agentApi/docks/visible", QVariantMap{{"heatmap", true}});
        docks.sync();
    }
    AgentHostMode::resetForTests();
    ASSERT_TRUE(AgentHostMode::activate(dir.path() + "/second", {}, &error, profile)) << qPrintable(error);
    QSettings settings(QSettings::defaultFormat(), QSettings::UserScope, "Sentinel", "AgentHostProfileTest");
    EXPECT_FALSE(settings.contains("heatmap/changed"));
    EXPECT_TRUE(settings.fileName().startsWith(QFileInfo(dir.path()).canonicalFilePath() + "/second/settings/"))
        << qPrintable(settings.fileName());
    QSettings docks(profile, QSettings::IniFormat);
    EXPECT_TRUE(docks.value("agentApi/docks/visible").toMap().value("heatmap").toBool());
    EXPECT_NE(AgentHostMode::screenshotDir(), dir.path() + "/first/screenshots");
}

TEST_F(AgentHostModeTest, ProfileDirGetsSameForbiddenRootChecksAsSessionDir) {
    QTemporaryDir dir;
    ASSERT_TRUE(QDir().mkpath(dir.path() + "/repo"));
    QString error;
    EXPECT_FALSE(AgentHostMode::activate(dir.path() + "/session", {dir.path() + "/repo"}, &error,
                                          dir.path() + "/repo/docks.ini"));
    EXPECT_FALSE(QFileInfo::exists(dir.path() + "/session"));
    EXPECT_FALSE(AgentHostMode::activate(dir.path() + "/session", {}, &error, "/Volumes/T7/profile/docks.ini"));
    EXPECT_FALSE(AgentHostMode::activate(dir.path() + "/session", {}, &error,
                                         QDir::homePath() + "/Library/Preferences/docks.ini"));
}

TEST_F(AgentHostModeTest, DockPersistencePolicyHonorsHostAndOwnerFlag) {
    EXPECT_FALSE(AgentHostMode::dockChangesPersist(false));
    EXPECT_TRUE(AgentHostMode::dockChangesPersist(true));
    QTemporaryDir dir;
    QString error;
    ASSERT_TRUE(AgentHostMode::activate(dir.path(), {}, &error)) << qPrintable(error);
    EXPECT_TRUE(AgentHostMode::dockChangesPersist(false));
    EXPECT_TRUE(AgentHostMode::dockChangesPersist(true));
}

TEST_F(AgentHostModeTest, RefusesDirectoriesThatAreNotSafeAndLeavesModeInactive) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    QString error;
    EXPECT_FALSE(AgentHostMode::activate("relative/dir", {}, &error));
    EXPECT_FALSE(error.isEmpty());
    EXPECT_FALSE(AgentHostMode::activate("", {}, &error));
    EXPECT_FALSE(AgentHostMode::activate("/Volumes/T7/anything", {}, &error)) << "recording drive and agent worktrees";
    EXPECT_FALSE(AgentHostMode::activate("/Volumes", {}, &error));
    // Inside a forbidden root (the repo / the build tree): agents can write there.
    const QString inside = dir.path() + "/repo/session";
    EXPECT_FALSE(AgentHostMode::activate(inside, {dir.path() + "/repo"}, &error));
    ASSERT_TRUE(QDir().mkpath(dir.path() + "/repo"));
    EXPECT_FALSE(AgentHostMode::activate(inside, {dir.path() + "/repo"}, &error));
    EXPECT_FALSE(AgentHostMode::activate(dir.path() + "/repo", {dir.path() + "/repo"}, &error)) << "the root itself";
    EXPECT_FALSE(AgentHostMode::active());
}

TEST_F(AgentHostModeTest, ARefusedDirectoryIsNeverCreated) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ASSERT_TRUE(QDir().mkpath(dir.path() + "/repo"));
    QString error;
    EXPECT_FALSE(AgentHostMode::activate(dir.path() + "/repo/new/deeper", {dir.path() + "/repo"}, &error));
    EXPECT_FALSE(QFileInfo::exists(dir.path() + "/repo/new")) << "refusal must not leave directories in the repo";
    ASSERT_TRUE(QFile::link(dir.path() + "/repo", dir.path() + "/link"));
    EXPECT_FALSE(AgentHostMode::activate(dir.path() + "/link/via/symlink", {dir.path() + "/repo"}, &error));
    EXPECT_FALSE(QFileInfo::exists(dir.path() + "/repo/via"));
}

TEST_F(AgentHostModeTest, ANewNestedDirectoryOutsideTheForbiddenRootsIsCreatedAndCanonical) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    QString error;
    ASSERT_TRUE(AgentHostMode::activate(dir.path() + "/a/b/c", {}, &error)) << qPrintable(error);
    EXPECT_EQ(AgentHostMode::screenshotDir(), QFileInfo(dir.path()).canonicalFilePath() + "/a/b/c/screenshots");
}

TEST_F(AgentHostModeTest, StartupSymbolIsAnAllowlistedOneOrNoneAtAll) {
    EXPECT_EQ(AgentHostMode::startupSymbol("BTC-USD"), "BTC-USD") << "inactive: the caller's choice stands";
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    QString error;
    ASSERT_TRUE(AgentHostMode::activate(dir.path(), {}, &error)) << qPrintable(error);
    // The GUI starts on a hard-coded BTC-USD and on the server's default symbol, then resubscribes it
    // on every reconnect; none of that may reach the recorder for a symbol outside the allowlist.
    EXPECT_EQ(AgentHostMode::startupSymbol("BTC-USD"), "") << "empty allowlist: stay unsubscribed";
    AgentHostMode::setSymbolAllowlist({"ETH-USD", "SOL-USD"});
    EXPECT_EQ(AgentHostMode::startupSymbol("BTC-USD"), "ETH-USD") << "allowlist excludes BTC: first allowed symbol";
    EXPECT_EQ(AgentHostMode::startupSymbol("SOL-USD"), "SOL-USD") << "an allowed preference stands";
    AgentHostMode::setSymbolAllowlist({"BTC-USD"});
    EXPECT_EQ(AgentHostMode::startupSymbol("BTC-USD"), "BTC-USD");
}

TEST_F(AgentHostModeTest, SymlinkIntoAForbiddenRootIsResolvedBeforeTheCheck) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ASSERT_TRUE(QDir().mkpath(dir.path() + "/repo"));
    ASSERT_TRUE(QFile::link(dir.path() + "/repo", dir.path() + "/innocent"));
    QString error;
    EXPECT_FALSE(AgentHostMode::activate(dir.path() + "/innocent", {dir.path() + "/repo"}, &error));
    EXPECT_FALSE(AgentHostMode::active());
}

namespace {
// 1-based lines of the native-format QSettings constructors in C++ source: ("org"), ("org", "app"), either
// one after a scope, and an explicit NativeFormat. A constructor may span lines. This heuristic covers common
// literal forms, but misses variables, macros, some string wrappers and qualified enum spellings.
QList<int> nativeSettingsLines(QString source) {
    static const QRegularExpression lineComment(R"(//[^\n]*)");
    static const QRegularExpression nativeCtor(
        R"re(\bQSettings>?\s*\w*\s*[({]\s*(?:QSettings::NativeFormat\b|QSettings::\w+Scope\s*,\s*(?:\w+\()?"|(?:"[^"]*"\w*|\w+\("[^"]*"\))\s*(?:[)}]|,\s*(?:\w+\()?")))re");
    source.remove(lineComment);
    QList<int> lines;
    for (auto it = nativeCtor.globalMatch(source); it.hasNext();)
        lines << source.left(it.next().capturedStart()).count('\n') + 1;
    return lines;
}

struct SettingsScan {
    QStringList files, offenders;  // paths relative to the root; offenders as path:line
};
SettingsScan scanForNativeSettings(const QString& root, const QStringList& dirs) {
    SettingsScan scan;
    for (const QString& dir : dirs) {
        QDirIterator it(root + "/" + dir, {"*.cpp", "*.hpp", "*.h"}, QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            const QString path = QDir(root).relativeFilePath(it.next());
            if (path.startsWith("libs/gui/lab/")) continue;
            QFile file(root + "/" + path);
            if (!file.open(QIODevice::ReadOnly)) {
                ADD_FAILURE() << "cannot read " << qPrintable(path);
                continue;
            }
            scan.files << path;
            for (int line : nativeSettingsLines(QString::fromUtf8(file.readAll())))
                scan.offenders << path + ":" + QString::number(line);
        }
    }
    return scan;
}

// Fixtures write the class name as '@', so the guard scans this file too and needs no exemption for it.
QString settingsFixture(const char* source) { return QString(source).replace('@', "QSettings"); }
} // namespace

// Regression guard: QSettings("org", "app") hardcodes the NATIVE format, which --agent-host and a test's
// setDefaultFormat cannot redirect. Use the default constructor or pass defaultFormat() explicitly.
// A native constructor could quietly touch the owner's preferences plist from an agent run or a test. Use
// QSettings(QSettings::defaultFormat(), QSettings::UserScope, "org", "app"), or in a test an INI file in a
// temporary directory. The standalone lab app (libs/gui/lab) is not run under --agent-host and is exempt.
// This reads source only: it cannot see a default format left native at run time (see HostSettingsGuard).
TEST(AgentHostModeSources, NoNativeFormatQSettingsInTheGuiOrTests) {
    const auto scan = scanForNativeSettings(testpaths::qsource(), {"libs/gui", "apps/sentinel_gui", "tests"});
    for (const char* expected : {"libs/gui/config/AgentHostMode.cpp", "apps/sentinel_gui/main.cpp",
                                 "tests/agentapi/test_AgentHostMode.cpp"})
        EXPECT_TRUE(scan.files.contains(expected)) << "not scanned: " << expected;
    EXPECT_TRUE(scan.offenders.isEmpty())
        << "native-format QSettings (see comment): " << qPrintable(scan.offenders.join(", "));
}

TEST(AgentHostModeSources, NativeSettingsScanFlagsNativeAndAcceptsIsolatedConstructors) {
    for (const char* native : {
             R"(@ s("Sentinel", "SentinelTerminal");)",
             R"(@ s{QStringLiteral("Sentinel"), QStringLiteral("SentinelTerminal")};)",
             R"(@ s("Sentinel");)",
             R"(@ s(QStringLiteral("Sentinel"));)",
             R"(@ s(@::UserScope, "Sentinel", "SentinelTerminal");)",
             R"(@ s(@::NativeFormat, @::UserScope, "Sentinel", "SentinelTerminal");)",
             R"(auto s = std::make_unique<@>("Sentinel", "SentinelTerminal");)",
             "@ s(\n    \"Sentinel\", // organization\n    \"SentinelTerminal\");"})
        EXPECT_EQ(nativeSettingsLines(settingsFixture(native)), QList<int>{1}) << native;
    for (const char* isolated : {
             R"(@ s(@::defaultFormat(), @::UserScope, "Sentinel", "SentinelTerminal");)",
             R"(@ s(@::IniFormat, @::UserScope, "Sentinel", "SentinelTerminal");)",
             R"(@ s(dir.filePath("chart.ini"), @::IniFormat);)",
             R"(@ s("config.ini", @::IniFormat);)",
             R"(@ a(QStringLiteral("config.ini"), @::IniFormat);)",
             R"(@ b(QString("%1/chart.ini").arg(dir.path()), @::IniFormat);)",
             R"(@ c(filePath("chart.ini"), @::IniFormat);)",
             R"(@ d{QLatin1String("x.ini"), @::IniFormat};)",
             R"(@ e(QDir("x").filePath("y.ini"), @::IniFormat);)",
             R"(@ h(QString("a") + "/b.ini", @::IniFormat);)",
             R"(// @ s("Sentinel", "SentinelTerminal");)"})
        EXPECT_TRUE(nativeSettingsLines(settingsFixture(isolated)).isEmpty()) << isolated;

    // The same through the file scan: a native constructor under tests/ is reported by path and line.
    QTemporaryDir root;
    ASSERT_TRUE(root.isValid());
    ASSERT_TRUE(QDir().mkpath(root.path() + "/tests/render"));
    const auto write = [&](const QString& name, const char* source) {
        QFile file(root.path() + "/tests/render/" + name);
        const QByteArray bytes = settingsFixture(source).toUtf8();
        return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
    };
    ASSERT_TRUE(write("test_isolated.cpp", R"(@ s(dir.filePath("chart.ini"), @::IniFormat);)"));
    EXPECT_TRUE(scanForNativeSettings(root.path(), {"tests"}).offenders.isEmpty());
    ASSERT_TRUE(write("test_native.cpp", "#include <@>\n\n@ s(\"Sentinel\", \"SentinelTerminal\");\n"));
    const auto scan = scanForNativeSettings(root.path(), {"tests"});
    EXPECT_EQ(scan.files.size(), 2);
    EXPECT_EQ(scan.offenders, QStringList{"tests/render/test_native.cpp:3"});
}

// Regression guard: an agent-run GUI (--agent-host) must not send a TradeCommand or an algo start/stop,
// and no outbound request may name a symbol outside the allowlist (a subscribe makes the recorder
// subscribe upstream). Every such message leaves the GUI through RemoteGridDataSource or the
// managers it owns, then the stream client. This fails if (a) a second place talks to the stream
// client's trade/algo senders, (b) a sender loses its guard or the guard comes after the send,
// (c) a manager is wired to bypass the allowlist, or (d) a new outbound method is unclassified.
TEST(AgentHostModeSources, EveryOutboundRequestInTheDataSourceIsGuarded) {
    // The legacy heatmap requests (heatmap history, recording view and history) went in S8a.
    const QSet<QString> guarded{"subscribe", "requestCandleHistory", "selectLiveCandle",
                                "subscribeFlowLive", "requestFlowSeconds", "requestTradeHistory",
                                "sendTradeCommand", "sendAlgoCommand"};
    // Connection management, releases, cancels and the local generation lookup:
    // they name no new symbol to the server or carry no request.
    const QSet<QString> exempt{"connectToServer", "unsubscribe",
                               "unsubscribeFlowLive", "setCandleDeliveryGeneration", "bookDeliveryGeneration"};
    QFile file(testpaths::qsource() + "/libs/gui/datasources/RemoteGridDataSource.cpp");
    ASSERT_TRUE(file.open(QIODevice::ReadOnly));
    const QString sourceText = QString::fromUtf8(file.readAll());
    // The manager's injected permission check must be the same allowlist helper.
    const QRegularExpression bookPermission(
        R"(^\s*,\s*m_books\s*\(\s*m_client\s*,\s*m_marketHealth\s*,\s*symbolPermitted\s*,)",
        QRegularExpression::MultilineOption);
    EXPECT_TRUE(bookPermission.match(sourceText).hasMatch())
        << "OrderBookReplicaManager must be constructed with symbolPermitted as its permission check";
    const QRegularExpression candlePermission(
        R"(^\s*,\s*m_candles\s*\(\s*m_client\s*,\s*symbolPermitted\s*,\s*AgentHostMode::symbolAllowed\s*,)",
        QRegularExpression::MultilineOption);
    EXPECT_TRUE(candlePermission.match(sourceText).hasMatch())
        << "CandleStreamController must use symbolPermitted and AgentHostMode::symbolAllowed for reconnect";
    QString text = sourceText;
    const QRegularExpression flowPermission(
        R"(^\s*,\s*m_flow\s*\(\s*m_client\s*,\s*flowPermitted\s*,\s*AgentHostMode::symbolAllowed\s*,)",
        QRegularExpression::MultilineOption);
    EXPECT_TRUE(flowPermission.match(sourceText).hasMatch())
        << "FlowStreamController must use flowPermitted and AgentHostMode::symbolAllowed for seconds";
    QFile flow(testpaths::qsource() + "/libs/gui/datasources/FlowStreamController.cpp");
    ASSERT_TRUE(flow.open(QIODevice::ReadOnly));
    text += QString::fromUtf8(flow.readAll());
    QFile books(testpaths::qsource() + "/libs/gui/datasources/OrderBookReplicaManager.cpp");
    ASSERT_TRUE(books.open(QIODevice::ReadOnly));
    text += QString::fromUtf8(books.readAll());

    QFile candles(testpaths::qsource() + "/libs/gui/datasources/CandleStreamController.cpp");
    ASSERT_TRUE(candles.open(QIODevice::ReadOnly));
    text += QString::fromUtf8(candles.readAll());

    const QRegularExpression definition(R"(^[\w:<>&\* ]*\b(RemoteGridDataSource|OrderBookReplicaManager|CandleStreamController|FlowStreamController)::(\w+)\s*\()",
                                        QRegularExpression::MultilineOption);
    const QRegularExpression send(R"(\bm_client\s*\.\s*(\w+)\s*\()");
    QList<QRegularExpressionMatch> defs;
    int sourceDefinitions = 0, managerDefinitions = 0, managerConstructors = 0;
    int candleDefinitions = 0, candleConstructors = 0;
    int flowDefinitions = 0, flowConstructors = 0;
    for (auto it = definition.globalMatch(text); it.hasNext();) {
        const auto match = it.next();
        defs << match;
        if (match.captured(1) == "OrderBookReplicaManager") {
            ++managerDefinitions;
            if (match.captured(2) == "OrderBookReplicaManager") ++managerConstructors;
        } else if (match.captured(1) == "CandleStreamController") {
            ++candleDefinitions;
            if (match.captured(2) == "CandleStreamController") ++candleConstructors;
        } else if (match.captured(1) == "FlowStreamController") {
            ++flowDefinitions;
            if (match.captured(2) == "FlowStreamController") ++flowConstructors;
        } else ++sourceDefinitions;
    }
    ASSERT_GT(sourceDefinitions, 20) << "the data source definition scan found too little";
    ASSERT_GT(managerDefinitions, 0) << "the manager definition scan found nothing";
    ASSERT_EQ(managerConstructors, 1) << "the manager must have exactly one constructor definition";
    ASSERT_GT(candleDefinitions, 0) << "the candle controller definition scan found nothing";
    ASSERT_EQ(candleConstructors, 1) << "the candle controller must have exactly one constructor definition";
    ASSERT_GT(flowDefinitions, 0) << "the flow controller definition scan found nothing";
    ASSERT_EQ(flowConstructors, 1) << "the flow controller must have exactly one constructor definition";
    const QRegularExpression storedSecondsPermission(
        R"([:,]\s*m_secondsPermitted\s*\(\s*std::move\s*\(\s*secondsPermitted\s*\)\s*\))");
    const QRegularExpression flowGuard(R"(\bm_permitted\s*\()");
    const QRegularExpression secondsGuard(R"(\bm_secondsPermitted\s*\()");
    const QRegularExpression storedReconnectPermission(
        R"([:,]\s*m_reconnectPermitted\s*\(\s*std::move\s*\(\s*reconnectPermitted\s*\)\s*\))");
    const QRegularExpression storedPermission(R"([:,]\s*m_permitted\s*\(\s*std::move\s*\(\s*permitted\s*\)\s*\))");
    const QRegularExpression sourceGuard(R"(AgentHostMode::|\b(?:symbolPermitted|flowPermitted)\s*\()");
    const QRegularExpression managerGuard(sourceGuard.pattern() + R"(|\bm_permitted\s*\()");

    const QRegularExpression candleGuard(R"(\bm_permitted\s*\()");
    const QRegularExpression candleReconnectGuard(R"(\bm_reconnectPermitted\s*\()");
    QSet<QString> seen;
    for (int i = 0; i < defs.size(); ++i) {
        const int begin = defs[i].capturedStart();
        const int end = i + 1 < defs.size() ? defs[i + 1].capturedStart() : text.size();
        const QString body = text.mid(begin, end - begin);
        if (defs[i].captured(1) == "OrderBookReplicaManager" && defs[i].captured(2) == "OrderBookReplicaManager") {
            EXPECT_TRUE(storedPermission.match(body).hasMatch())
                << "OrderBookReplicaManager must initialize m_permitted from its permitted parameter";
        }
        const bool candleController = defs[i].captured(1) == "CandleStreamController";
        if (candleController && defs[i].captured(2) == "CandleStreamController") {
            EXPECT_TRUE(storedPermission.match(body).hasMatch())
                << "CandleStreamController must initialize m_permitted from its permitted parameter";
            EXPECT_TRUE(storedReconnectPermission.match(body).hasMatch())
                << "CandleStreamController must initialize m_reconnectPermitted from its reconnectPermitted parameter";
        }
        const bool flowController = defs[i].captured(1) == "FlowStreamController";
        if (flowController && defs[i].captured(2) == "FlowStreamController") {
            EXPECT_TRUE(storedPermission.match(body).hasMatch())
                << "FlowStreamController must initialize m_permitted from its permitted parameter";
            EXPECT_TRUE(storedSecondsPermission.match(body).hasMatch())
                << "FlowStreamController must initialize m_secondsPermitted from its secondsPermitted parameter";
        }
        // Wiring is checked above, but initializer references are not guards.
        // Skip parenthesized initializers, including their lambda bodies, to find
        // the function body. Reject brace-init members in scanned constructors:
        // otherwise an initializer could be mistaken for the body and a later
        // initializer's permission callback could masquerade as a runtime guard.
        // The definition match ends just after its opening '('.
        int parenDepth = 1;
        qsizetype bodyStart = -1, lastTopLevelClose = -1;
        for (qsizetype pos = defs[i].capturedLength(); pos < body.size(); ++pos) {
            if (body[pos] == '(') ++parenDepth;
            else if (body[pos] == ')') {
                if (--parenDepth == 0) lastTopLevelClose = pos;
            }
            else if (body[pos] == '{' && parenDepth == 0) {
                if (defs[i].captured(1) == defs[i].captured(2)) {
                    QString tail = body.mid(lastTopLevelClose + 1, pos - lastTopLevelClose - 1);
                    tail.remove(QRegularExpression(R"(/\*[\s\S]*?\*/|//[^\n]*)"));
                    ASSERT_TRUE(tail.trimmed().isEmpty())
                        << "brace-init initializer in scanned constructor: " << qPrintable(defs[i].captured(2));
                }
                bodyStart = pos;
                break;
            }
        }
        ASSERT_GE(bodyStart, 0) << "function body not found: " << qPrintable(defs[i].captured(2));
        for (auto it = send.globalMatch(body); it.hasNext();) {
            const auto m = it.next();
            const QString name = m.captured(1);
            if (guarded.contains(name)) {
                seen << name;
                // Only the owning controller bodies may use their injected permission check.
                const bool manager = defs[i].captured(1) == "OrderBookReplicaManager";
                const auto& expectedGuard = flowController
                    ? (defs[i].captured(2) == "requestNextFlowSecondPage" ? secondsGuard : flowGuard)
                    : candleController
                    ? (defs[i].captured(2) == "onConnected" ? candleReconnectGuard : candleGuard)
                    : (manager ? managerGuard : sourceGuard);
                const int guard = body.indexOf(expectedGuard, bodyStart + 1);
                EXPECT_TRUE(guard >= 0 && guard < m.capturedStart())
                    << qPrintable(defs[i].captured(2)) << " sends " << qPrintable(name) << " without the agent-host guard before it";
            } else if (!exempt.contains(name)) {
                ADD_FAILURE() << qPrintable(defs[i].captured(2)) << " sends m_client." << qPrintable(name)
                              << ": classify it as guarded or exempt in this test (does it name a symbol or trade?)";
            }
        }
    }
    EXPECT_EQ(seen, guarded) << "every guarded sender must actually be found, or the scan is vacuous";
    // The helper the symbol guards call must itself consult the allowlist.
    const int helper = text.indexOf("bool symbolPermitted(");
    ASSERT_GE(helper, 0) << "symbolPermitted helper not found";
    const int helperEnd = text.indexOf("\n}\n", helper);
    EXPECT_TRUE(text.mid(helper, helperEnd - helper).contains("AgentHostMode::symbolAllowed"))
        << "symbolPermitted must call AgentHostMode::symbolAllowed";

    // Flow chunk requests leave asynchronously through the core service. Guard
    // the GUI handoff before queuing a want, as well as the direct live sender.
    const int flowHelper = text.indexOf("bool flowPermitted(");
    ASSERT_GE(flowHelper, 0);
    EXPECT_TRUE(text.mid(flowHelper, text.indexOf("\n}\n", flowHelper) - flowHelper)
                    .contains("AgentHostMode::symbolAllowed"));
    const int flowView = text.indexOf("void FlowStreamController::refreshFlowView()");
    ASSERT_GE(flowView, 0);
    const auto flowBody = text.mid(flowView, text.indexOf("void FlowStreamController::onFlowBarsReceived", flowView) - flowView);
    ASSERT_GE(flowBody.indexOf("m_permitted("), 0);
    EXPECT_LT(flowBody.indexOf("m_permitted("), flowBody.indexOf("m_flowChunks->queued("));

    // Nobody else may reach the trade/algo senders; callers go through m_dataSource->.
    const QRegularExpression tradeSend(R"((\w+)\s*(\.|->)\s*(sendTradeCommand|sendAlgoCommand)\s*\()");
    QStringList offenders;
    for (const QString& sub : {QStringLiteral("libs/gui"), QStringLiteral("apps/sentinel_gui")}) {
        QDirIterator it(testpaths::qsource() + "/" + sub, {"*.cpp", "*.hpp", "*.h"}, QDir::Files,
                        QDirIterator::Subdirectories);
        while (it.hasNext()) {
            const QString path = it.next();
            QFile f(path);
            ASSERT_TRUE(f.open(QIODevice::ReadOnly)) << qPrintable(path);
            const QString t = QString::fromUtf8(f.readAll());
            for (auto m = tradeSend.globalMatch(t); m.hasNext();) {
                const QString receiver = m.next().captured(1);
                const bool viaDataSource = receiver == "m_dataSource";
                const bool theGuardedSender = receiver == "m_client" && path.endsWith("/datasources/RemoteGridDataSource.cpp");
                if (!viaDataSource && !theGuardedSender) offenders << path + " (" + receiver + ")";
            }
        }
    }
    EXPECT_TRUE(offenders.isEmpty()) << "trade/algo commands must go through m_dataSource->: " << qPrintable(offenders.join(", "));
}
