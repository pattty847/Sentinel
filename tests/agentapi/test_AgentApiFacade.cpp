#include "mainwindow/AgentApiFacade.hpp"
#include "mainwindow/SymbolSwitchController.hpp"
#include "UnifiedGridRenderer.h"
#include "config/AgentHostMode.hpp"
#include "config/GuiConfigStore.hpp"
#include "marketdata/model/TradeData.h"
#include <QApplication>
#include <QDateTime>
#include <QDir>
#include <QSettings>
#include <QTemporaryDir>
#include <gtest/gtest.h>

namespace {
// No MainWindow, QQuickView, network client or listener. Only the getters/actions
// exercised by each test are installed, so accidental extra dependencies fail.
struct FakeContext {
    QString symbol = "BTC-USD";
    bool connected = false;
    UnifiedGridRenderer* renderer = nullptr;
    qint64 selectedTimeframe = 0;
    int timeframeCalls = 0;
    SymbolSwitchController symbols{SymbolSwitchController::Sink{}};

    AgentApiFacade::Context context() {
        AgentApiFacade::Context out;
        out.renderer = [this] { return renderer; };
        out.currentSymbol = [this] { return symbol; };
        out.connected = [this] { return connected; };
        out.serverConfigReady = [] { return false; };
        out.symbolSwitch = [this] { return &symbols; };
        out.candlesEnabled = [] { return std::optional<bool>{}; };
        out.selectTimeframe = [this](qint64 ms) { selectedTimeframe = ms; ++timeframeCalls; };
        return out;
    }
};

TEST(AgentApiFacade, MetadataAndSelectionUseCurrentContext) {
    FakeContext fake;
    AgentApiFacade api(fake.context());
    const auto before = QDateTime::currentMSecsSinceEpoch();
    const auto meta = api.agentApiMetadata();
    EXPECT_FALSE(meta.sessionId.isEmpty());
    EXPECT_EQ(meta.symbol, "BTC-USD");
    EXPECT_EQ(meta.selectionEpoch, 1u);
    EXPECT_TRUE(meta.stale);
    EXPECT_EQ(meta.coverage, "unknown");
    EXPECT_FALSE(meta.truncated);
    EXPECT_GE(meta.observedAtMs, before);
    EXPECT_LE(meta.observedAtMs, QDateTime::currentMSecsSinceEpoch());
    api.selectionChanged(); // window calls before assigning its symbol
    fake.symbol = "ETH-USD";
    const auto after = api.agentApiMetadata();
    EXPECT_EQ(after.sessionId, meta.sessionId);
    EXPECT_EQ(after.symbol, "ETH-USD");
    EXPECT_EQ(after.selectionEpoch, 2u);
    AgentApiFacade another(fake.context());
    EXPECT_NE(another.agentApiMetadata().sessionId, meta.sessionId);
}

TEST(AgentApiFacade, ConnectionEdgesAdvanceEpochBeforeWindowAssignment) {
    FakeContext fake;
    AgentApiFacade api(fake.context());
    api.connectionChanged(false);
    EXPECT_EQ(api.agentApiMetadata().selectionEpoch, 1u);
    api.connectionChanged(true);
    fake.connected = true;
    EXPECT_EQ(api.agentApiMetadata().selectionEpoch, 2u);
    EXPECT_FALSE(api.agentApiMetadata().stale);
    api.connectionChanged(true);
    EXPECT_EQ(api.agentApiMetadata().selectionEpoch, 2u);
    api.connectionChanged(false);
    fake.connected = false;
    EXPECT_EQ(api.agentApiMetadata().selectionEpoch, 3u);
    EXPECT_TRUE(api.agentApiMetadata().stale);
}

void receiveAll(AgentApiFacade& api, const QString& symbol) {
    api.candlesReceived();
    api.bookReceived();
    Trade trade;
    trade.product_id = symbol.toStdString();
    trade.trade_id = "trade-1";
    trade.price = 123;
    trade.size = 2;
    trade.side = AggressorSide::Buy;
    api.tradeReceived(trade);
}
void expectReceived(const AgentApi::StateSnapshot& s, bool present) {
    EXPECT_EQ(s.candlesReceivedAtMs.has_value(), present);
    EXPECT_EQ(s.bookReceivedAtMs.has_value(), present);
    EXPECT_EQ(s.tradesReceivedAtMs.has_value(), present);
}

TEST(AgentApiFacade, SelectionAndConnectionResetAllReceiveStampsAndExcludeOldTrades) {
    FakeContext fake;
    AgentApiFacade api(fake.context());
    expectReceived(api.agentApiStateSnapshot(), false);
    receiveAll(api, fake.symbol);
    expectReceived(api.agentApiStateSnapshot(), true);
    const auto trades = api.agentApiTradesSnapshot(60000, 100);
    ASSERT_EQ(trades.trades.size(), 1u);
    EXPECT_EQ(trades.trades.front().id, "trade-1");
    EXPECT_EQ(trades.trades.front().side, "buy");
    EXPECT_EQ(trades.trades.front().price, 123);
    EXPECT_EQ(trades.trades.front().qty, 2);
    api.selectionChanged();
    expectReceived(api.agentApiStateSnapshot(), false);
    EXPECT_TRUE(api.agentApiTradesSnapshot(60000, 100).trades.empty());
    receiveAll(api, fake.symbol);
    api.connectionChanged(true);
    fake.connected = true;
    expectReceived(api.agentApiStateSnapshot(), false);
    EXPECT_TRUE(api.agentApiTradesSnapshot(60000, 100).trades.empty());
    receiveAll(api, fake.symbol);
    const auto before = api.agentApiStateSnapshot();
    api.connectionChanged(true); // repeated notification preserves all timestamps
    const auto unchanged = api.agentApiStateSnapshot();
    EXPECT_EQ(unchanged.candlesReceivedAtMs, before.candlesReceivedAtMs);
    EXPECT_EQ(unchanged.bookReceivedAtMs, before.bookReceivedAtMs);
    EXPECT_EQ(unchanged.tradesReceivedAtMs, before.tradesReceivedAtMs);
    api.connectionChanged(false);
    fake.connected = false;
    expectReceived(api.agentApiStateSnapshot(), false);
}

TEST(AgentApiFacade, TimeframeResetsOnlyCandlesAndAdvancesEpoch) {
    FakeContext fake;
    AgentApiFacade api(fake.context());
    receiveAll(api, fake.symbol);
    const auto before = api.agentApiStateSnapshot();
    api.timeframeChanged();
    const auto after = api.agentApiStateSnapshot();
    EXPECT_EQ(after.meta.selectionEpoch, before.meta.selectionEpoch + 1);
    EXPECT_FALSE(after.candlesReceivedAtMs);
    EXPECT_EQ(after.bookReceivedAtMs, before.bookReceivedAtMs);
    EXPECT_EQ(after.tradesReceivedAtMs, before.tradesReceivedAtMs);
    EXPECT_TRUE(api.agentApiTradesSnapshot(60000, 100).trades.empty());
}

TEST(AgentApiFacade, OtherSymbolTradeDoesNotTouchTimestampOrTape) {
    FakeContext fake;
    AgentApiFacade api(fake.context());
    Trade trade;
    trade.product_id = "ETH-USD";
    api.tradeReceived(trade);
    EXPECT_FALSE(api.agentApiStateSnapshot().tradesReceivedAtMs);
    EXPECT_TRUE(api.agentApiTradesSnapshot(60000, 100).trades.empty());
}

TEST(AgentApiFacade, MissingRendererRejectsControlBeforeCallingAction) {
    FakeContext fake;
    AgentApiFacade api(fake.context());
    AgentApi::ControlBody body;
    body.timeframeMs = 60000;
    const auto out = api.agentApiApplyControl("timeframe", body);
    EXPECT_EQ(out.status, 503);
    EXPECT_EQ(out.code, "chart_unavailable");
    EXPECT_EQ(out.message, "Chart renderer is unavailable");
    EXPECT_TRUE(out.data.isEmpty());
    EXPECT_EQ(out.viewportVersion, 0u);
    EXPECT_EQ(fake.timeframeCalls, 0);
}

TEST(AgentApiFacade, UnknownKindKeepsExistingNoOpSuccess) {
    FakeContext fake;
    UnifiedGridRenderer renderer; // unattached item; no window or GPU surface
    fake.renderer = &renderer;
    AgentApiFacade api(fake.context());
    const auto out = api.agentApiApplyControl("unknown", {});
    EXPECT_EQ(out.status, 200);
    EXPECT_TRUE(out.code.isEmpty());
    EXPECT_TRUE(out.message.isEmpty());
    EXPECT_TRUE(out.data.isEmpty());
    EXPECT_EQ(fake.timeframeCalls, 0);
    EXPECT_EQ(out.viewportVersion, api.chartAgentPort().snapshot().viewportVersion.value_or(0));
}

TEST(AgentApiFacade, TimeframePassesThroughAndReportsLinkedFields) {
    FakeContext fake;
    UnifiedGridRenderer renderer;
    fake.renderer = &renderer;
    AgentApiFacade api(fake.context());
    AgentApi::ControlBody body;
    body.timeframeMs = 60000;
    const auto out = api.agentApiApplyControl("timeframe", body);
    EXPECT_EQ(out.status, 200);
    EXPECT_EQ(fake.timeframeCalls, 1);
    EXPECT_EQ(fake.selectedTimeframe, 60000);
    EXPECT_EQ(out.data, (QJsonObject{{"linked", true}, {"heatmapTimeframeMs", 60000}, {"candleTimeframeMs", 60000}}));
    EXPECT_EQ(out.viewportVersion, api.chartAgentPort().snapshot().viewportVersion.value_or(0));
}

TEST(AgentApiFacade, EquityMonthAndLayerCapabilities) {
    FakeContext fake;
    fake.symbol = "EQ:AAPL";
    UnifiedGridRenderer renderer;
    fake.renderer = &renderer;
    AgentApiFacade api(fake.context());
    const auto state = api.agentApiStateSnapshot();
    ASSERT_TRUE(state.servedTimeframesMs);
    EXPECT_EQ(*state.servedTimeframesMs, (QList<qint64>{900000, 14400000, 86400000, 604800000, 2592000000LL}));
    EXPECT_EQ(state.candlesLayer, true);
    AgentApi::ControlBody body;
    for (const qint64 ms : {900000LL, 2592000000LL}) {
        body.timeframeMs = ms;
        EXPECT_EQ(api.agentApiApplyControl("timeframe", body).status, 200);
        EXPECT_EQ(fake.selectedTimeframe, ms);
    }
    EXPECT_EQ(api.agentApiApplyControl("layers", {}).status, 422);
}

TEST(AgentApiFacade, TickCandlesServeTheirOwnSizes) {
    FakeContext fake;
    fake.symbol = "TICK:BTC-USD";
    UnifiedGridRenderer renderer;
    fake.renderer = &renderer;
    AgentApiFacade api(fake.context());
    const auto state = api.agentApiStateSnapshot();
    ASSERT_TRUE(state.servedTimeframesMs);
    EXPECT_EQ(*state.servedTimeframesMs, (QList<qint64>{100000, 250000, 1000000}));
    EXPECT_EQ(api.agentApiApplyControl("layers", {}).status, 422);
}

class AgentApiFacadeConfig : public ::testing::Test {
protected:
    ClientConfig saved = GuiConfigStore::instance().clientConfig();
    QByteArray port = qgetenv("SENTINEL_GUI_API_PORT");
    QByteArray dir = qgetenv("SENTINEL_GUI_SCREENSHOT_DIR");
    ClientConfig config = saved;
    void SetUp() override {
        qunsetenv("SENTINEL_GUI_API_PORT");
        qunsetenv("SENTINEL_GUI_SCREENSHOT_DIR");
        config.gui.apiPort = 17119;
        config.gui.screenshotDir = "configured-shots";
        GuiConfigStore::instance().setClientConfig(config);
    }
    void TearDown() override {
        AgentHostMode::resetForTests();
        QSettings::setDefaultFormat(QSettings::IniFormat);
        GuiConfigStore::instance().setClientConfig(saved);
        if (port.isNull()) qunsetenv("SENTINEL_GUI_API_PORT"); else qputenv("SENTINEL_GUI_API_PORT", port);
        if (dir.isNull()) qunsetenv("SENTINEL_GUI_SCREENSHOT_DIR"); else qputenv("SENTINEL_GUI_SCREENSHOT_DIR", dir);
    }
};

TEST_F(AgentApiFacadeConfig, PortUsesConfigAndEnvironmentOverrideWithRangeFallback) {
    EXPECT_EQ(AgentApiFacade::resolveServerConfig().port, 17119);
    for (const auto& value : {QByteArray("1"), QByteArray("65535"), QByteArray("17120")}) {
        qputenv("SENTINEL_GUI_API_PORT", value);
        const auto resolved = AgentApiFacade::resolveServerConfig();
        EXPECT_FALSE(resolved.disabled);
        EXPECT_EQ(resolved.port, value.toInt());
    }
    for (const auto& value : {QByteArray("-1"), QByteArray("65536"), QByteArray("invalid"), QByteArray("")}) {
        SCOPED_TRACE(value.toStdString());
        qputenv("SENTINEL_GUI_API_PORT", value);
        const auto resolved = AgentApiFacade::resolveServerConfig();
        EXPECT_FALSE(resolved.disabled);
        EXPECT_EQ(resolved.port, 17119);
    }
}

TEST_F(AgentApiFacadeConfig, PortZeroDisablesFromConfigOrEnvironment) {
    config.gui.apiPort = 0;
    GuiConfigStore::instance().setClientConfig(config);
    ASSERT_TRUE(AgentApiFacade::resolveServerConfig().disabled);
    qputenv("SENTINEL_GUI_API_PORT", "17120");
    EXPECT_FALSE(AgentApiFacade::resolveServerConfig().disabled);
    EXPECT_EQ(AgentApiFacade::resolveServerConfig().port, 17120);
    config.gui.apiPort = 17119;
    GuiConfigStore::instance().setClientConfig(config);
    qputenv("SENTINEL_GUI_API_PORT", "0");
    ASSERT_TRUE(AgentApiFacade::resolveServerConfig().disabled);
    // A disabled server must not even inspect the widget context or try to bind.
    AgentApiFacade api({});
    api.setupGuiApiServer();
    EXPECT_EQ(api.port(), 0);
}

TEST_F(AgentApiFacadeConfig, OutOfRangeEnvironmentPortFallsBackToDisabledConfig) {
    config.gui.apiPort = 0;
    GuiConfigStore::instance().setClientConfig(config);
    qputenv("SENTINEL_GUI_API_PORT", "65536");
    const auto resolved = AgentApiFacade::resolveServerConfig();
    EXPECT_TRUE(resolved.disabled && resolved.port == 0 && resolved.screenshotDir.isEmpty());
}

TEST_F(AgentApiFacadeConfig, NonNumericEnvironmentPortKeepsDisabledConfig) {
    config.gui.apiPort = 0;
    GuiConfigStore::instance().setClientConfig(config);
    qputenv("SENTINEL_GUI_API_PORT", "invalid");
    const auto resolved = AgentApiFacade::resolveServerConfig();
    EXPECT_TRUE(resolved.disabled && resolved.port == 0 && resolved.screenshotDir.isEmpty());
}

TEST_F(AgentApiFacadeConfig, ScreenshotDirectoryUsesConfigEnvironmentAndWorkingDirectory) {
    EXPECT_EQ(AgentApiFacade::resolveServerConfig().screenshotDir, "configured-shots");
    qputenv("SENTINEL_GUI_SCREENSHOT_DIR", "env-shots");
    EXPECT_EQ(AgentApiFacade::resolveServerConfig().screenshotDir, "env-shots");
    qputenv("SENTINEL_GUI_SCREENSHOT_DIR", "");
    EXPECT_EQ(AgentApiFacade::resolveServerConfig().screenshotDir, "configured-shots");
    config.gui.screenshotDir.clear();
    GuiConfigStore::instance().setClientConfig(config);
    EXPECT_EQ(AgentApiFacade::resolveServerConfig().screenshotDir, QDir::currentPath() + "/screenshots");
}

TEST_F(AgentApiFacadeConfig, AgentHostScreenshotDirectoryOverridesConfigAndEnvironment) {
    QTemporaryDir host(QDir::tempPath() + "/sentinel-facade-host-XXXXXX");
    ASSERT_TRUE(host.isValid());
    QString error;
    ASSERT_TRUE(AgentHostMode::activate(host.path(), {}, &error)) << error.toStdString();
    qputenv("SENTINEL_GUI_SCREENSHOT_DIR", "env-shots");
    EXPECT_EQ(AgentApiFacade::resolveServerConfig().screenshotDir,
              QDir(host.path()).canonicalPath() + "/screenshots");
}
} // namespace

int main(int argc, char** argv) {
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    QTemporaryDir settings;
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settings.path());
    QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, settings.path());
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
