#include <iostream>
#include <QComboBox>
#include "../support/FixedDisplayTime.hpp"
#include "models/DisplayTime.hpp"
#include "MainWindowGpu.h"
#include "ChartModeController.h"
#include "../render/BookTopFixture.hpp"
#include "config/GuiConfigStore.hpp"
#include "config/TooltipHelp.hpp"
#include "config/AgentHostMode.hpp"
#include "datasources/IGridDataSource.hpp"
#include "datasources/RemoteGridDataSource.hpp"
#include "datasources/CandleBackfillState.hpp"
#include "models/MarketHealth.hpp"
#include "widgets/StatusBar.hpp"
#include "widgets/HeatmapTelemetryDock.hpp"
#include "widgets/WatchlistDock.hpp"
#include "mainwindow/QmlSceneController.h"
#include "render/heatmap/HeatmapDataService.hpp"
#include "render/heatmap/HeatmapGpuLayer.hpp"
#include "../servermodel/FakeChunkTransport.hpp"
#include "widgets/ChartDock.hpp"
#include "widgets/HeaderStripModel.hpp"
#include "widgets/ServiceLocator.hpp"
#include "mainwindow/GuiApiServer.h"
#include "mainwindow/AgentApiCodec.hpp"
#include "mainwindow/ChartAgentPort.hpp"
#include "UnifiedGridRenderer.h"
#include "models/TimeAxisModel.hpp"
#include "models/PriceAxisModel.hpp"
#include "render/CandlestickOverlayItem.hpp"
#include "render/PaneRenderSource.hpp"
#include "render/AlgoOverlayRenderer.hpp"
#include "render/PaperTradeOverlayModel.hpp"
#include "render/PaperTradeOverlayRenderer.hpp"

#include <QApplication>
#include <QElapsedTimer>
#include <QDateTime>
#include <QEventLoop>
#include <QHostAddress>
#include <QJsonDocument>
#include <QLabel>
#include <QMenu>
#include <QMenuBar>
#include <QQmlEngine>
#include <QTreeView>
#include <QStandardItemModel>
#include <QSettings>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QStatusBar>
#include <QTemporaryDir>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTest>
#include <QTimer>
#include <QQuickView>
#include <QtQml/qqml.h>
#include <gtest/gtest.h>
#include <limits>
#include <utility>

#include "datasources/EquityFeed.hpp"
#include "chart/shell/CandleBufferSource.hpp"
#include "widgets/OrderBookDock.hpp"
#include "widgets/PaperTradingDock.hpp"
#include "mainwindow/OfflineReplay.hpp"
#include "../support/ExecutionTapeFile.hpp"
#include <QFileDialog>
#include <QLineEdit>
#include <QMessageBox>
#include "mainwindow/DockVisibilityController.hpp"
struct MainWindowSymbolLifecyclePeer {
    static auto* offlineReplay(MainWindowGPU& w) { return w.m_offlineReplay.get(); }
    static auto* book(MainWindowGPU& w) { return w.m_orderBookDock; }
    static auto* docks(MainWindowGPU& w) { return w.m_dockVisibility.get(); }
    static auto* layouts(MainWindowGPU& w) { return w.m_layoutOrchestrator.get(); }
    static auto widgets(MainWindowGPU& w) { return w.getDockWidgets(); }
    static void fixture(MainWindowGPU& window, std::unique_ptr<EquityFeed> feed) {
        window.m_equities->feed = std::move(feed);
    }
    static std::unique_ptr<IGridDataSource> replaceSource(MainWindowGPU& window, std::unique_ptr<IGridDataSource> source) {
        return std::exchange(window.m_dataSource, std::move(source));
    }
    static void historyReady(MainWindowGPU& window) {
        window.m_connected = window.m_serverConfigReady = true;
        window.m_symbolSwitch->m_lease = SymbolSwitchController::Active{};
    }
    static AgentApi::ViewportSnapshot viewport(const MainWindowGPU& window) { return window.m_agentApi->chartAgentPort().snapshot(window.m_agentApi->agentApiMetadata()); }
    static UnifiedGridRenderer* renderer(const MainWindowGPU& window) { return window.m_qmlController->getUnifiedGridRenderer(); }
    static void clearChartScene(MainWindowGPU& window) { window.m_qquickView->setSource(QUrl{}); }
    static void arrange(MainWindowGPU& window) { window.m_layoutOrchestrator->arrangeDefaultLayout(window.getDockWidgets()); }
    static bool subscriptionReady(const MainWindowGPU& window) { return window.m_symbolSwitch->subscribed(); }
    static int retryInterval(const MainWindowGPU& window) { return window.m_symbolSwitch->m_heldRetryTimer.interval(); }
    static bool retryActive(const MainWindowGPU& window) { return window.m_symbolSwitch->m_heldRetryTimer.isActive(); }
    static bool switchTimeoutActive(const MainWindowGPU& window) { return window.m_symbolSwitch->m_symbolSwitchTimer.isActive(); }
    static int switchTimeoutInterval(const MainWindowGPU& window) { return window.m_symbolSwitch->m_symbolSwitchTimer.interval(); }
    static void fireSwitchTimeout(MainWindowGPU& window) {
        window.m_symbolSwitch->m_symbolSwitchTimer.stop();
        QMetaObject::invokeMethod(&window.m_symbolSwitch->m_symbolSwitchTimer, "timeout", Qt::DirectConnection);
    }
    static AgentApi::StateSnapshot state(const MainWindowGPU& window) { return window.m_agentApi->agentApiStateSnapshot(); }
    static AgentApi::ControlApply applyDocks(MainWindowGPU& window, const AgentApi::ControlBody& body) {
        return window.m_agentApi->agentApiApplyControl("docks", body);
    }
    static AgentApi::ControlApply applyLayers(MainWindowGPU& window, const AgentApi::ControlBody& body) {
        return window.m_agentApi->agentApiApplyControl("layers", body);
    }
    static AgentApi::ControlApply applyHeatmapSettings(MainWindowGPU& window, const AgentApi::ControlBody& body) {
        return window.m_agentApi->agentApiApplyControl("heatmap/settings", body);
    }
    static quint16 apiPort(const MainWindowGPU& window) { return window.m_agentApi->port(); }
    static ChartModeController* modeController(const MainWindowGPU& window) { return window.m_modeController; }
    static void fireRetry(MainWindowGPU& window) {
        window.m_symbolSwitch->m_heldRetryTimer.stop();
        QMetaObject::invokeMethod(&window.m_symbolSwitch->m_heldRetryTimer, "timeout", Qt::DirectConnection);
    }
};

namespace {
QString isolatedSettingsPath;
// Each window now saves timeframe/layer changes immediately. A process-scoped
// temporary INI directory alone does not isolate successive test cases.
class IsolatedMainWindowSettings : public testing::Test {
protected:
    void SetUp() override {
        ASSERT_EQ(QSettings::defaultFormat(), QSettings::IniFormat);
        ASSERT_FALSE(isolatedSettingsPath.isEmpty());
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, isolatedSettingsPath);
        QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, isolatedSettingsPath);
        QSettings settings(QSettings::defaultFormat(), QSettings::UserScope, "Sentinel", "SentinelTerminal");
        ASSERT_TRUE(settings.fileName().startsWith(isolatedSettingsPath + "/"));
        settings.clear();
        settings.sync();
        ASSERT_EQ(settings.status(), QSettings::NoError);
    }
};
using MainWindowCandleViewport = IsolatedMainWindowSettings;
using ChartAgentPin = IsolatedMainWindowSettings;
using MainWindowHealthIntegration = IsolatedMainWindowSettings;
using MainWindowMenus = IsolatedMainWindowSettings;
using MainWindowLayers = IsolatedMainWindowSettings;
using MainWindowSymbolLifecycle = IsolatedMainWindowSettings;
void select(MainWindowGPU& window, HeaderStripModel* input, const QString& symbol);
// The chart scene's root (DepthChartView): the chart sits in its chart area, under the header strip.
QQuickItem* chartRoot(UnifiedGridRenderer* renderer) {
    auto* view = renderer ? qobject_cast<QQuickView*>(renderer->window()) : nullptr;
    return view ? view->rootObject() : nullptr;
}
void deliver(RemoteGridDataSource* source) { QCoreApplication::sendPostedEvents(source, QEvent::MetaCall); }
void acknowledge(RemoteGridDataSource* source, const QString& symbol) {
    source->streamClient()->subscriptionAcknowledged(symbol);
    deliver(source);
}
void book(RemoteGridDataSource* source, const QString& symbol, uint64_t version = 1) {
    const auto generation = source->streamClient()->bookDeliveryGeneration(symbol.toStdString());
    source->streamClient()->snapshotReceived(symbol, {{100, 1}}, {{101, 1}}, 0.1, generation, "ready", version);
    deliver(source);
}
QStandardItem* watchItem(WatchlistDock* rail, const QString& symbol) {
    auto* tree = rail->findChild<QTreeView*>("watchRows");
    auto* rows = qobject_cast<QStandardItemModel*>(tree->model());
    for (int i = 0; i < rows->rowCount(); ++i)
        if (rows->item(i)->data(WatchlistDock::TickerRole).toString() == symbol) return rows->item(i);
    return nullptr;
}

class CandleViewportSource final : public IGridDataSource {
public:
    struct Request { QString symbol; int64_t timeframeMs; qint64 startMs; qint64 endMs; };
    std::vector<Request> requests;
    struct FlowRequest { int64_t start, end, anchor; bool rows; };
    std::vector<FlowRequest> flowRequests;
    void setFlowViewport(const QString&, int64_t, int64_t start, int64_t end, int64_t anchor = -1, bool rows = false) override {
        flowRequests.push_back({start, end, anchor, rows});
    }
    void subscribe(const QString&) override {}
    void unsubscribe(const QString&) override {}
    void setCandleHistoryViewport(const QString& symbol, int64_t tfMs, qint64 start, qint64 end) override {
        requests.push_back({symbol, tfMs, start, end});
    }
    void sendTradeCommand(const trading::TradeCommand&) override {}
    void sendAlgoCommand(const std::string&, const std::string&, const std::string&, const trading::AlgoParams&,
                         const std::string&) override {}
    const LiveOrderBook& getDirectLiveOrderBook(const std::string&) const override { return book_; }
private:
    LiveOrderBook book_;
};

// The price column, and so the plot, follows the label size: 13 px until the guard ends.
[[nodiscard]] auto pinAxisLabelPx() {
    const auto before = qgetenv("SENTINEL_AXIS_LABEL_PX");
    qputenv("SENTINEL_AXIS_LABEL_PX", "13");
    return qScopeGuard([before] {
        if (before.isNull()) qunsetenv("SENTINEL_AXIS_LABEL_PX");
        else qputenv("SENTINEL_AXIS_LABEL_PX", before);
    });
}

TEST_F(MainWindowCandleViewport, WindowAndQmlPassUnroundedMilliseconds) {
    MainWindowGPU window;
    auto* renderer = MainWindowSymbolLifecyclePeer::renderer(window);
    ASSERT_TRUE(renderer);
    auto* overlay = chartRoot(renderer)->findChild<CandlestickOverlayItem*>();
    ASSERT_TRUE(overlay);
    auto source = std::make_unique<CandleViewportSource>();
    auto* captured = source.get();
    auto original = MainWindowSymbolLifecyclePeer::replaceSource(window, std::move(source));
    const auto restore = qScopeGuard([&] {
        MainWindowSymbolLifecyclePeer::replaceSource(window, std::move(original));
    });
    MainWindowSymbolLifecyclePeer::historyReady(window);
    chartRoot(renderer)->setSize({1000, 600});
    renderer->view()->setAutoPriceScale(false);
    renderer->view()->enableAutoScroll(false);
    // Both a supported subsecond interval and a non-whole-second value catch
    // conversion through rounded seconds in either the window or QML binding.
    for (const int tfMs : {100, 1501, 1000}) {
        captured->requests.clear();
        renderer->view()->setTimeframe(tfMs);
        renderer->view()->setViewport(1'800'000'000'123, 1'800'000'120'456, 100, 200);
        ASSERT_FALSE(captured->requests.empty()) << tfMs;
        for (const auto& request : captured->requests) {
            EXPECT_EQ(request.symbol, "BTC-USD");
            EXPECT_EQ(request.timeframeMs, tfMs);
        }
        const auto& request = captured->requests.back();
        EXPECT_EQ(request.startMs, renderer->view()->getVisibleTimeStart());
        EXPECT_EQ(request.endMs, renderer->view()->getVisibleTimeEnd());
        EXPECT_GT(request.endMs, request.startMs);
        EXPECT_EQ(overlay->timeframeMs(), tfMs);
        EXPECT_EQ(chartRoot(renderer)->property("currentActiveTimeframe").toInt(), tfMs);
    }
}

TEST_F(ChartAgentPin, StartupTimeframeNotificationOrder) {
    MainWindowGPU window;
    auto* renderer = MainWindowSymbolLifecyclePeer::renderer(window);
    ASSERT_TRUE(renderer);
    auto* root = chartRoot(renderer);
    auto* overlay = root->findChild<CandlestickOverlayItem*>();
    ASSERT_TRUE(overlay);
    int rootTimeframeAtCandleChange = 0;
    QObject::connect(overlay, &CandlestickOverlayItem::timeframeMsChanged, &window, [&] {
        rootTimeframeAtCandleChange = root->property("currentActiveTimeframe").toInt();
    });
    renderer->view()->setTimeframe(60000);
    EXPECT_EQ(rootTimeframeAtCandleChange, 60000);
    EXPECT_EQ(overlay->timeframeMs(), 60000);
}

TEST_F(ChartAgentPin, ControlledStartupHistoryAndViewport) {
    const auto restoreLabelPx = pinAxisLabelPx();
    MainWindowGPU window;
    auto* renderer = MainWindowSymbolLifecyclePeer::renderer(window);
    ASSERT_TRUE(renderer);
    auto* root = chartRoot(renderer);
    auto* controller = renderer->findChild<chart::ChartViewController*>();
    ASSERT_TRUE(controller);
    // No window, network delivery or render timing enters this fixture.
    constexpr qint64 now = 1791782235000;
    controller->livePlacement().setTimingForTest([] { return now; }, {});
    renderer->view()->setTimeframe(60000);
    root->setSize({504, 931});
    auto* state = renderer->getViewState();
    const auto initialVersion = state->getViewportVersion();
    QSignalSpy commits(state, &GridViewState::viewportChanged);
    CandleBackfillState history;
    std::vector<std::pair<qint64, int>> requests;
    qint64 oldest = 0, clock = now;
    const auto updateHistory = [&] {
        history.setViewport("BTC-USD", 60000, state->getVisibleTimeStart(), state->getVisibleTimeEnd());
    };
    QObject::connect(renderer->view(), &chart::ChartViewQml::viewportChanged, &window, updateHistory);
    const auto page = [&] {
        clock += 100;
        CandleCoverage covered; // contiguous from the oldest bar on
        if (oldest > 0) covered.add(oldest, std::numeric_limits<qint64>::max() / 4);
        const auto request = history.next({covered, oldest, false}, clock);
        if (!request) return;
        requests.emplace_back(request->endMs / 1000, request->limit);
        oldest = request->startMs;
        EXPECT_TRUE(history.accept("BTC-USD", 60000, request->startMs, request->endMs, oldest, clock));
        auto* buffer = qobject_cast<CandleSeriesBuffer*>(renderer->candleBuffer());
        ASSERT_TRUE(buffer);
        buffer->applyHistory("BTC-USD", 60000, {
            {oldest, oldest + 60000, 84000, 84100, 83900, 84000, 1, true},
            {request->endMs - 60000, request->endMs, 84000, 84100, 83900, 84000, 1, true}});
    };
    EXPECT_EQ(renderer->width(), 504 - 56) << "the column before its first price";
    renderer->setLiveBook(bookWithTop(84088.2, 84088.4));
    // The seed commits 56 columns of 8 px. Its prices ("84,088.3") then widen the column to
    // 78 px, and the untouched view keeps its column width on the narrower plot: one more commit.
    EXPECT_EQ(renderer->width(), 504 - 78);
    EXPECT_EQ(state->getVisibleTimeEnd() - state->getVisibleTimeStart(), 53 * 60000);
    EXPECT_EQ(commits.count(), 2);
    page();
    root->setSize({1150, 931});
    page();
    page();
    renderer->view()->setViewport(1791769440000, 1791777600000, 83000, 84600);
    page();
    // The seed, its measured column, the first page's price fit, the wider chart and the request.
    EXPECT_EQ(commits.count(), 5);
    EXPECT_EQ(state->getViewportVersion() - initialVersion, 5U) << "one revision per commit";
    EXPECT_EQ(requests, (std::vector<std::pair<qint64, int>>{{1791782280, 102}, {1791776160, 162}, {1791766440, 86}}));
}

TEST_F(ChartAgentPin, FixedSceneViewportBytes) {
    const auto restoreLabelPx = pinAxisLabelPx();
    MainWindowGPU window;
    auto* renderer = MainWindowSymbolLifecyclePeer::renderer(window);
    ASSERT_TRUE(renderer);
    // The chart area under the header strip is the fixed 1000 x 600 scene.
    auto* header = chartRoot(renderer)->findChild<QQuickItem*>("chartHeader");
    ASSERT_TRUE(header);
    EXPECT_EQ(header->height(), 44) << "the window binds the header strip (41 px) and its 3 px gutter";
    chartRoot(renderer)->setSize({1000, 600 + header->height()});
    renderer->view()->setTimeframe(60000);
    renderer->view()->setAutoPriceScale(false);
    renderer->view()->enableAutoScroll(false);
    renderer->view()->setViewport(120000, 6120000, 100, 200);
    // The price column fits "200.0" at 13 px: 43 px of text and the 12 px inset.
    EXPECT_EQ(renderer->width(), 1000 - 55);
    auto snapshot = MainWindowSymbolLifecyclePeer::viewport(window);
    snapshot.meta = {"fixed", "BTC-USD", 7, 123456, false, "unknown", false};
    const auto bytes = QJsonDocument(AgentApi::viewportJson(snapshot)).toJson(QJsonDocument::Compact);
    EXPECT_EQ(bytes, QByteArray(R"PIN({"data":{"autoScale":false,"candleTimeframeMs":60000,"drawn":null,"endMs":6120000,"followLive":false,"heatmapTimeframeMs":60000,"heightPx":570,"lockMid":false,"priceMax":200,"priceMin":100,"startMs":120000,"viewportVersion":"2","widthPx":945,"zoom":{"msPerPx":6349.206349206349,"pricePerPx":0.17543859649122806}},"meta":{"coverage":"unknown","observedAtMs":123456,"selectionEpoch":"7","sessionId":"fixed","source":"gui-cache","stale":false,"symbol":"BTC-USD","truncated":false},"ok":true})PIN")) << bytes.constData();
}

TEST_F(ChartAgentPin, StoredDrawnAndCompletedRevisionStaySeparate) {
    UnifiedGridRenderer renderer;
    renderer.setSize({800, 600});
    renderer.view()->setTimeframe(60000);
    renderer.view()->setAutoPriceScale(false);
    renderer.view()->enableAutoScroll(false);
    renderer.view()->setViewport(120000, 6120000, 100, 200);
    chart::PublishedFrame published;
    MappingFrameContext drawn;
    drawn.raster.valid = true;
    drawn.raster.drawnStartMs = 150000;
    drawn.raster.drawnEndMs = 6000000;
    drawn.raster.drawnMinPrice = 110;
    drawn.raster.drawnMaxPrice = 190;
    drawn.raster.rowPx = 2;
    drawn.raster.colPx = 3;
    drawn.raster.dpr = 2;
    published.publish(drawn);
    chart::FrameAck ack;
    int updates = 0;
    ChartAgentPort port(renderer.view()->controller(), published, ack, [&] { ++updates; });
    const auto snapshot = port.snapshot();
    EXPECT_EQ(snapshot.startMs, 120000);
    EXPECT_EQ(snapshot.priceMin, 100);
    ASSERT_TRUE(snapshot.drawn);
    EXPECT_EQ(QJsonDocument(AgentApi::viewportJson(snapshot)["data"].toObject()["drawn"].toObject()).toJson(QJsonDocument::Compact),
              QByteArray(R"({"colPx":3,"dpr":2,"endMs":6000000,"priceMax":190,"priceMin":110,"rowPx":2,"startMs":150000})"));
    AgentApi::ControlBody body;
    body.priceMin = 120; body.priceMax = 180;
    const auto applied = port.applyViewport(body);
    EXPECT_EQ(applied.status, 200);
    EXPECT_EQ(applied.viewportVersion, snapshot.viewportVersion.value() + 1);
    EXPECT_EQ(port.snapshot().drawn->priceMin, 110);
    port.setControlRevision(9, 7);
    EXPECT_EQ(updates, 1);
    FrameContext frame;
    ack.stamp(frame);
    EXPECT_EQ(frame.controlRevision, 9);
    EXPECT_EQ(frame.selectionEpoch, 7);
    ack.submitted(frame);
    EXPECT_EQ(port.rendered().first, 0);
    ack.rendered();
    EXPECT_EQ(port.rendered(), (std::pair<quint64, quint64>{9, frame.frameId}));
    EXPECT_EQ(ChartAgentPort{}.applyViewport(body).status, 503);
}

TEST_F(MainWindowHealthIntegration, AckRefusalSupersedeTimeoutAndReconnectAgreeAcrossConsumers) {
    const bool previousHelp = TooltipHelp::instance().explanatory();
    const auto restoreHelp = qScopeGuard([previousHelp] { TooltipHelp::instance().setExplanatory(previousHelp); });
    TooltipHelp::instance().setExplanatory(true); // These assertions cover explanatory refusal details.
    MainWindowGPU window;
    auto* source = dynamic_cast<RemoteGridDataSource*>(ServiceLocator::dataSource());
    ASSERT_TRUE(source);
    source->streamClient()->disconnectFromServer(); // Unit client only: no recorder or GUI host.
    auto* health = source->marketHealth();
    auto* chart = window.findChild<ChartDock*>();
    auto* rail = window.findChild<WatchlistDock*>();
    auto* telemetry = window.findChild<HeatmapTelemetryDock*>();
    auto* status = window.findChild<StatusBar*>();
    ASSERT_TRUE(chart && rail && telemetry && status);
    EXPECT_TRUE(health->activeSymbol().isEmpty());
    ASSERT_TRUE(watchItem(rail, "BTC-USD"));
    EXPECT_FALSE(watchItem(rail, "BTC-USD")->data(WatchlistDock::ActiveRole).toBool());
    EXPECT_TRUE(watchItem(rail, "ETH-USD")->toolTip().contains("unverified"));

    // Expose only the QWidget consumer in an offscreen test surface; never show
    // MainWindow/QQuickView or trigger its GUI/service startup path.
    status->setParent(nullptr);
    std::unique_ptr<StatusBar> statusOwner(status);
    status->show();
    emit telemetry->visibilityChanged(true); // Same exposure signal as a selected dock tab.
    const auto agreement = [&](const QString& symbol, MarketHealth::State state) {
        health->refreshChartState();
        telemetry->refresh();
        EXPECT_EQ(health->activeSymbol(), symbol);
        EXPECT_EQ(health->snapshot().state, state);
        EXPECT_EQ(status->findChild<QLabel*>("marketSymbol")->text(), symbol.isEmpty() ? "No symbol" : symbol);
        EXPECT_EQ(status->findChild<QLabel*>("marketState")->text(), MarketHealth::stateText(state));
        EXPECT_EQ(telemetry->valueText("marketHealth"), symbol + " · " + MarketHealth::stateText(state));
    };
    source->streamClient()->connected(); deliver(source);
    agreement({}, MarketHealth::State::Initializing);
    EXPECT_TRUE(watchItem(rail, "BTC-USD")->text().startsWith("…"));
    acknowledge(source, "BTC-USD");
    agreement("BTC-USD", MarketHealth::State::WaitingForBook);
    book(source, "BTC-USD");
    agreement("BTC-USD", MarketHealth::State::Live);
    EXPECT_TRUE(watchItem(rail, "BTC-USD")->data(WatchlistDock::ActiveRole).toBool());
    const qint64 observed = QDateTime::currentMSecsSinceEpoch() - 500;
    window.heatmapDataService()->onData([fetcher = window.heatmapDataService()->fetcher(), observed] {
        emit fetcher->liveAccepted("BTC-USD", observed);
    });
    QCoreApplication::sendPostedEvents(health, QEvent::MetaCall);
    ASSERT_TRUE(health->snapshot("BTC-USD", observed + 1000).heatmapAgeMs);
    EXPECT_EQ(*health->snapshot("BTC-USD", observed + 1000).heatmapAgeMs, 1000);
    const auto bookAge = health->snapshot("BTC-USD", observed + 1000).bookAgeMs;

    select(window, chart->header(), "ETH-USD");
    agreement("BTC-USD", MarketHealth::State::Live);
    EXPECT_TRUE(watchItem(rail, "ETH-USD")->text().startsWith("…"));
    source->streamClient()->subscriptionRefused("ETH-USD", 8, "Connection cap reached"); deliver(source);
    agreement("BTC-USD", MarketHealth::State::Live);
    EXPECT_TRUE(watchItem(rail, "ETH-USD")->text().startsWith("!"));
    EXPECT_EQ(watchItem(rail, "ETH-USD")->toolTip(), "Connection cap reached");

    select(window, chart->header(), "ETH-USD");
    select(window, chart->header(), "SOL-USD");
    source->streamClient()->subscriptionRefused("ETH-USD", 8, "Obsolete refusal"); deliver(source);
    EXPECT_TRUE(watchItem(rail, "SOL-USD")->text().startsWith("…"));
    EXPECT_FALSE(rail->findChild<QLabel*>("watchStatus")->text().contains("Obsolete"));
    acknowledge(source, "ETH-USD"); // Superseded acknowledgement cannot activate it either.
    agreement("BTC-USD", MarketHealth::State::Live);
    EXPECT_TRUE(watchItem(rail, "SOL-USD")->text().startsWith("…"));
    MainWindowSymbolLifecyclePeer::fireSwitchTimeout(window);
    EXPECT_TRUE(watchItem(rail, "SOL-USD")->text().startsWith("!"));
    EXPECT_TRUE(watchItem(rail, "SOL-USD")->toolTip().contains("timed out"));
    agreement("BTC-USD", MarketHealth::State::Live);

    select(window, chart->header(), "DOGE-USD");
    source->streamClient()->disconnected(); deliver(source);
    agreement("BTC-USD", MarketHealth::State::Reconnecting);
    EXPECT_TRUE(watchItem(rail, "DOGE-USD")->toolTip().contains("disconnection"));
    EXPECT_EQ(health->snapshot("BTC-USD", observed + 1000).bookAgeMs, bookAge);
    EXPECT_EQ(health->snapshot("BTC-USD", observed + 1000).heatmapAgeMs, 1000);
    source->streamClient()->connected(); deliver(source);
    agreement("BTC-USD", MarketHealth::State::WaitingForSubscription);
    EXPECT_TRUE(watchItem(rail, "BTC-USD")->text().startsWith("…"));
    EXPECT_FALSE(rail->findChild<QLabel*>("watchStatus")->text().contains("disconnection"));
    acknowledge(source, "BTC-USD"); // Held lease: no Activate action or symbolChanged.
    agreement("BTC-USD", MarketHealth::State::WaitingForBook);
    book(source, "BTC-USD", 2);
    agreement("BTC-USD", MarketHealth::State::Live);
    select(window, chart->header(), "SOL-USD");
    acknowledge(source, "SOL-USD");
    agreement("SOL-USD", MarketHealth::State::WaitingForBook);
    EXPECT_TRUE(watchItem(rail, "SOL-USD")->data(WatchlistDock::ActiveRole).toBool());
    EXPECT_FALSE(health->snapshot().heatmapAgeMs);
    EXPECT_FALSE(health->snapshot().bookAgeMs);
    emit telemetry->visibilityChanged(false);
    EXPECT_FALSE(telemetry->timer()->isActive());
}

TEST_F(MainWindowHealthIntegration, ChartProviderKeepsMissingOldAndUnrenderedFactsUnknownAndSurvivesDeletion) {
    MainWindowGPU window;
    auto* source = dynamic_cast<RemoteGridDataSource*>(ServiceLocator::dataSource());
    ASSERT_TRUE(source);
    source->streamClient()->disconnectFromServer();
    source->streamClient()->connected(); deliver(source);
    acknowledge(source, "BTC-USD");
    book(source, "BTC-USD");
    auto* health = source->marketHealth();
    auto* renderer = MainWindowSymbolLifecyclePeer::renderer(window);
    ASSERT_TRUE(renderer);
    auto* layer = renderer->gpuHeatmapLayer(); // the chart's only heatmap renderer (S8a)
    ASSERT_TRUE(layer && layer->controller());
    health->refreshChartState();
    EXPECT_FALSE(health->snapshot().loading.has_value());
    EXPECT_FALSE(health->snapshot().holding.has_value());
    EXPECT_TRUE(health->snapshot().coverage.contains("unknown"));

    // Use the actual asynchronous controller publication, with no recorded
    // availability. Only the render-thread output atoms are injected; no GPU is
    // available here, and the test never interprets these as visual proof.
    renderer->view()->setViewport(1'000'000, 1'600'000, 100, 102);
    const auto waitSnapshot = [&](const QString& symbol, int64_t tf) {
        QElapsedTimer timer; timer.start();
        while (timer.elapsed() < 2000) {
            const auto snapshot = layer->snapshot();
            if (snapshot && snapshot->symbol == symbol.toStdString() && snapshot->tfMs == tf) return true;
            QTest::qWait(10);
        }
        return false;
    };
    ASSERT_TRUE(waitSnapshot("BTC-USD", layer->tfMs()));
    auto stats = layer->tileStatsPtr();
    // Deliberately inconsistent/retained renderer atoms must never invent
    // current GUI facts, even when frame counts look successful.
    stats->drawnTfMs.store(layer->tfMs());
    stats->holding.store(true);
    stats->loadingSlots.store(3);
    stats->partialSlots.store(1);
    stats->refusedSlots.store(2);
    for (uint64_t frames : {10, 12, 100}) {
        stats->frames.store(frames);
        stats->errors.fetch_add(1);
        health->refreshChartState();
        EXPECT_FALSE(health->snapshot().holding.has_value());
        EXPECT_FALSE(health->snapshot().loading.has_value());
        EXPECT_FALSE(health->snapshot().partial.has_value());
        EXPECT_EQ(health->snapshot().state, MarketHealth::State::Live);
        EXPECT_TRUE(health->snapshot().coverage.contains("unknown"));
        EXPECT_FALSE(health->snapshot().heatmapAgeMs);
    }
    renderer->view()->setViewport(1'100'000, 1'700'000, 100, 102);
    health->refreshChartState();
    EXPECT_FALSE(health->snapshot().partial.has_value()) << "the previous viewport cannot describe the new one";

    select(window, window.findChild<ChartDock*>()->header(), "SOL-USD");
    acknowledge(source, "SOL-USD");
    health->refreshChartState(); // Layer still holds BTC's snapshot until queued data publication.
    EXPECT_EQ(health->snapshot().symbol, "SOL-USD");
    EXPECT_FALSE(health->snapshot().loading.has_value());
    EXPECT_FALSE(health->snapshot().holding.has_value());
    ASSERT_TRUE(waitSnapshot("SOL-USD", layer->tfMs()));
    health->refreshChartState();
    EXPECT_FALSE(health->snapshot().holding.has_value());
    const auto oldTf = layer->tfMs();
    renderer->view()->setTimeframe(int(oldTf * 5));
    health->refreshChartState();
    EXPECT_FALSE(health->snapshot().loading.has_value());
    EXPECT_FALSE(health->snapshot().holding.has_value());
    ASSERT_TRUE(waitSnapshot("SOL-USD", layer->tfMs()));
    health->refreshChartState();
    stats->frames.fetch_add(2);
    health->refreshChartState();
    EXPECT_FALSE(health->snapshot().holding.has_value()) << "old drawn timeframe cannot label the new one";
    layer->setActive(false);
    layer->setActive(true);
    stats->frames.store(0); // Renderer reset; no completed publication.
    health->refreshChartState();
    EXPECT_FALSE(health->snapshot().loading.has_value());
    EXPECT_FALSE(health->snapshot().holding.has_value());
    EXPECT_FALSE(health->snapshot().partial.has_value());
    renderer->layers()->setHeatmapEnabled(false); // no heatmap drawn: no chart facts
    health->refreshChartState();
    EXPECT_FALSE(health->snapshot().loading.has_value());
    EXPECT_TRUE(health->snapshot().coverage.isEmpty());
    // Remove the QML scene through its owner; deleting one QML child directly
    // leaves the scene's sibling bindings pointing at a half-torn-down chart.
    QPointer<UnifiedGridRenderer> lifetime(renderer);
    MainWindowSymbolLifecyclePeer::clearChartScene(window);
    EXPECT_TRUE(lifetime.isNull());
    health->refreshChartState();
    EXPECT_FALSE(health->snapshot().holding.has_value());
    EXPECT_TRUE(health->snapshot().coverage.isEmpty());
}

TEST_F(MainWindowHealthIntegration, NewPublicationAndCapacityRefusalDoNotClaimRendererPreparation) {
    MainWindowGPU window;
    auto* source = dynamic_cast<RemoteGridDataSource*>(ServiceLocator::dataSource());
    ASSERT_TRUE(source);
    source->streamClient()->disconnectFromServer();
    source->streamClient()->connected(); deliver(source);
    acknowledge(source, "BTC-USD");
    book(source, "BTC-USD");
    auto* health = source->marketHealth();
    auto* renderer = MainWindowSymbolLifecyclePeer::renderer(window);
    FakeChunkTransport* transport = nullptr;
    heatmap::HeatmapDataService fixture([&](QObject*) {
        transport = new FakeChunkTransport;
        return transport;
    });
    renderer->setHeatmapService(&fixture);
    // This hidden window has no laid-out plot yet (its axis gutter can make the
    // item width negative). Give the capacity fixture a real surface first.
    chartRoot(renderer)->setSize({1000, 600});
    renderer->view()->setTimeframe(int(heatmap::kMinuteMs));
    constexpr auto tile = heatmap::tiles::kTileColumns * heatmap::kMinuteMs;
    constexpr auto start = ((recording::kHmc2MinMs / tile) + 3) * tile;
    // Stay inside density, as the old camera clamp did, including sub-tile widths.
    const auto span = int64_t(std::min(double(8 * tile), heatmap::maxTimeSpanMs(renderer->width(), heatmap::kMinuteMs)));
    ASSERT_GT(span, 0);
    renderer->view()->setViewport(start, start + span, 100, 102);
    auto* layer = renderer->gpuHeatmapLayer();
    const auto publishAvailability = [&](int64_t end) {
        fixture.onData([&] {
            heatmap::ChunkAvailability a;
            a.symbol = "BTC-USD";
            a.chunkWireVersion = heatmap::kChunkWireVersion;
            protocol::chunkwire::SourceInfo info;
            info.id = "deep";
            info.latestGrid = protocol::chunkwire::GridInfo{};
            info.latestGrid->priceScale = 100;
            info.levels.push_back({heatmap::kMinuteMs, heatmap::kHourMs, end, start, end - heatmap::kMinuteMs});
            a.sources.push_back(std::move(info));
            transport->goOnline();
            transport->push(std::move(a));
        });
    };
    const auto waitForSnapshot = [&](auto predicate) {
        QElapsedTimer timer; timer.start();
        while (timer.elapsed() < 2000) {
            const auto snapshot = layer->snapshot();
            if (snapshot && snapshot->symbol == "BTC-USD" && snapshot->tfMs == heatmap::kMinuteMs
                && predicate(*snapshot)) return true;
            QTest::qWait(10);
        }
        return false;
    };
    publishAvailability(start + 10 * tile);
    ASSERT_TRUE(waitForSnapshot([](const auto& s) { return !s.spans.empty() && s.refused.empty(); }));
    const auto previous = layer->snapshot();
    auto stats = layer->tileStatsPtr();
    stats->errors.store(7);
    stats->frames.store(100);
    stats->drawnTfMs.store(layer->tfMs());
    stats->holding.store(true);
    stats->loadingSlots.store(9);
    stats->partialSlots.store(9);
    // Establish, then cross, the retired frame-count fence while its error
    // count stays stable. The second refresh made the old provider accept the
    // injected flags as current for this snapshot.
    health->refreshChartState();
    stats->frames.store(103);
    health->refreshChartState();
    publishAvailability(start + 11 * tile); // Ordinary publication, same serial and viewport.
    ASSERT_TRUE(waitForSnapshot([&](const auto& s) { return s.version > previous->version; }));
    ASSERT_EQ(layer->snapshot()->serial, previous->serial);
    health->refreshChartState(); // The corresponding renderer preparation has not occurred.
    EXPECT_FALSE(health->snapshot().loading.has_value());
    EXPECT_FALSE(health->snapshot().holding.has_value());
    EXPECT_FALSE(health->snapshot().partial.has_value());

    // Actual controller capacity rejection, not an injected refusal flag.
    auto budgets = heatmap::HeatmapBudgets{};
    budgets.decodedChunks = budgets.spanSources = 64 * 1024;
    budgets.cpuCeiling = 128 * 1024;
    ASSERT_TRUE(fixture.setBudgets(budgets));
    ASSERT_TRUE(waitForSnapshot([](const auto& s) { return !s.refused.empty(); }));
    stats->loadingSlots.store(0);
    health->refreshChartState();
    EXPECT_EQ(health->snapshot().partial, true);
    EXPECT_EQ(health->snapshot().state, MarketHealth::State::HistoryPartial);
    EXPECT_TRUE(health->snapshot().reason.contains("CPU capacity limit"));
    EXPECT_FALSE(health->snapshot().loading.has_value());
    EXPECT_FALSE(health->snapshot().holding.has_value());
    EXPECT_FALSE(health->snapshot().heatmapAgeMs);
    stats->loadingSlots.store(9); // Hatch counters cannot distinguish denied content from work.
    health->refreshChartState();
    EXPECT_EQ(health->snapshot().state, MarketHealth::State::HistoryPartial);
    EXPECT_FALSE(health->snapshot().loading.has_value());
    renderer->setHeatmapService(window.heatmapDataService());
}

TEST_F(MainWindowHealthIntegration, LocalHostPolicyRefusalClearsOptimisticRailPendingWithoutCatalogClaim) {
    struct HostScope {
        ~HostScope() {
            AgentHostMode::resetForTests(); // also resets the default format to native (the owner's plist)
            QSettings::setDefaultFormat(QSettings::IniFormat); // later tests stay on the isolated INI files
            QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, isolatedSettingsPath);
            QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, isolatedSettingsPath);
        }
    } restore;
    QTemporaryDir host("/private/tmp/sentinel-health-host-XXXXXX");
    QString error;
    ASSERT_TRUE(AgentHostMode::activate(host.path(), {}, &error)) << error.toStdString();
    AgentHostMode::setSymbolAllowlist({"BTC-USD"});
    const bool previousHelp = TooltipHelp::instance().explanatory();
    const auto restoreHelp = qScopeGuard([previousHelp] { TooltipHelp::instance().setExplanatory(previousHelp); });
    TooltipHelp::instance().setExplanatory(true); // These assertions cover explanatory refusal details.
    MainWindowGPU window;
    auto* source = dynamic_cast<RemoteGridDataSource*>(ServiceLocator::dataSource());
    ASSERT_TRUE(source);
    source->streamClient()->disconnectFromServer();
    source->streamClient()->connected(); deliver(source);
    acknowledge(source, "BTC-USD");
    book(source, "BTC-USD");
    auto* rail = window.findChild<WatchlistDock*>();
    auto* row = watchItem(rail, "ETH-USD");
    ASSERT_TRUE(row);
    QSignalSpy selected(rail, &WatchlistDock::symbolSelected);
    for (int attempt = 0; attempt < 2; ++attempt) {
        ASSERT_TRUE(QMetaObject::invokeMethod(rail, "onRowActivated", Qt::DirectConnection,
                                             Q_ARG(QModelIndex, row->index())));
        EXPECT_EQ(selected.size(), attempt + 1) << "a rejected row must remain selectable";
        EXPECT_TRUE(row->text().startsWith("!"));
        EXPECT_TRUE(row->toolTip().contains("host session's symbol policy"));
        EXPECT_TRUE(rail->findChild<QLabel*>("watchStatus")->text().contains("excluded"));
        EXPECT_TRUE(watchItem(rail, "BTC-USD")->data(WatchlistDock::ActiveRole).toBool());
        EXPECT_EQ(source->marketHealth()->activeSymbol(), "BTC-USD");
        EXPECT_EQ(source->marketHealth()->snapshot().state, MarketHealth::State::Live);
        EXPECT_FALSE(MainWindowSymbolLifecyclePeer::switchTimeoutActive(window));
        EXPECT_TRUE(watchItem(rail, "SOL-USD")->toolTip().contains("unverified"));
    }
}

TEST_F(MainWindowHealthIntegration, StatusClusterIsAtTheLeftOfTheWindow) {
    MainWindowGPU window;
    auto* status = window.findChild<StatusBar*>();
    ASSERT_TRUE(status);
    // Expose the QWidget status host without starting the chart scene or GUI services.
    auto* host = window.statusBar();
    host->setParent(nullptr);
    std::unique_ptr<QStatusBar> owner(host);
    host->resize(1400, 28);
    host->show();
    QCoreApplication::processEvents();
    EXPECT_LT(status->x(), 16);
    auto* state = status->findChild<QLabel*>("marketState");
    auto* age = status->findChild<QLabel*>("marketBookAge");
    auto* message = status->findChild<QLabel*>("marketMessage");
    ASSERT_TRUE(state && age && message);
    // Startup has no loadable CA in this test tree. Assert the real MainWindow
    // wiring before simulating a connection for the temporary-message checks.
    EXPECT_EQ(state->text(), "Unavailable");
    EXPECT_TRUE(message->isVisible());
    EXPECT_TRUE(message->text().startsWith("TLS:"));
    EXPECT_TRUE(message->text().contains("client.server.ca_file"));
    EXPECT_TRUE(message->text().contains("refusing to connect"));
    auto* source = dynamic_cast<RemoteGridDataSource*>(ServiceLocator::dataSource());
    ASSERT_TRUE(source);
    EXPECT_EQ(message->text(), source->marketHealth()->snapshot().reason);
    source->streamClient()->connected(); deliver(source);
    for (const auto& text : {QString("Switching to ETH-USD..."), QString("Reconnecting..."),
                             QString("Order book stale: BTC-USD")}) {
        host->showMessage(text);
        QCoreApplication::processEvents();
        EXPECT_TRUE(status->isVisible());
        EXPECT_TRUE(state->isVisible());
        EXPECT_TRUE(age->isVisible());
        EXPECT_TRUE(message->isVisible());
        EXPECT_EQ(message->text(), text);
        EXPECT_GT(message->x(), age->geometry().right());
        EXPECT_GE(message->width(), message->fontMetrics().horizontalAdvance(text));
        EXPECT_LT(status->x(), 16);
    }
    host->clearMessage();
    EXPECT_TRUE(message->text().isEmpty());
    EXPECT_TRUE(state->isVisible());
    host->showMessage("Brief notice", 20);
    ASSERT_TRUE(QTest::qWaitFor([&] { return message->text().isEmpty(); }));
    EXPECT_TRUE(state->isVisible());
}

TEST_F(MainWindowHealthIntegration, DefaultLayoutKeepsNavigationRailUncappedAtNarrowAndWideWidths) {
    MainWindowGPU window;
    auto* rail = window.findChild<WatchlistDock*>();
    ASSERT_TRUE(rail);
    const int cap = rail->maximumWidth();
    EXPECT_EQ(cap, QWIDGETSIZE_MAX);
    for (int width : {960, 1920}) {
        window.resize(width, 800);
        MainWindowSymbolLifecyclePeer::arrange(window);
        EXPECT_EQ(rail->maximumWidth(), cap);
        EXPECT_GE(window.findChild<ChartDock*>()->minimumWidth(), 480);
    }
}

TEST_F(MainWindowMenus, ToolsAndLayoutsCarryOnlyWorkingCommands) {
    MainWindowGPU window;
    QMenu* tools = nullptr;
    QMenu* layouts = nullptr;
    for (auto* action : window.menuBar()->actions()) {
        if (action->text() == "&Tools") tools = action->menu();
        if (action->text() == "&Layouts") layouts = action->menu();
    }
    ASSERT_TRUE(tools && layouts);
    QStringList commands;
    for (auto* action : tools->actions()) {
        EXPECT_FALSE(action->isSeparator());
        EXPECT_TRUE(action->isEnabled()) << action->text().toStdString();
        commands << action->text();
    }
    EXPECT_EQ(commands, QStringList({"Open &SEC Filing Viewer", "Open Offline &BTC Tick Replay…", "Show explanatory tooltips", "Font Settings..."}));
    ASSERT_FALSE(layouts->actions().isEmpty());
    EXPECT_FALSE(layouts->actions().last()->isSeparator());
}

// Tools > Open Offline BTC Tick Replay, driven through its menu action and its real dialogs. A
// small synthetic file stands in for the recording; the process start is recorded, not made.
class OfflineReplayMenu : public IsolatedMainWindowSettings {
protected:
    QTemporaryDir dir;
    std::unique_ptr<MainWindowGPU> window;
    std::vector<std::pair<QString, QStringList>> started;
    bool canStart = true;
    QString good, wrong, message;

    void SetUp() override {
        IsolatedMainWindowSettings::SetUp();
        const auto bytes = tapefile::encode(tapefile::dense(500));
        auto changed = bytes;
        changed[changed.size() - 16] = char(changed[changed.size() - 16] ^ 1); // one size, one unit off
        good = dir.filePath("input.bin");
        wrong = dir.filePath("other.bin");
        ASSERT_TRUE(tapefile::write(good, bytes) && tapefile::write(wrong, changed));
        window = std::make_unique<MainWindowGPU>();
        auto* replay = MainWindowSymbolLifecyclePeer::offlineReplay(*window);
        ASSERT_TRUE(replay);
        EXPECT_EQ(replay->recording.sha256, approvedBtcReplay({}).identity.sha256);
        replay->recording = tapefile::identity(bytes);
        replay->start = [this](const QString& program, const QStringList& arguments) {
            started.emplace_back(program, arguments);
            return canStart;
        };
    }
    static QAction* action(MainWindowGPU& w) {
        for (auto* menu : w.menuBar()->actions())
            for (auto* item : menu->menu()->actions())
                if (item->text().contains("Offline &BTC")) return item;
        return nullptr;
    }
    // Empty: cancel. Returns when the request is over, with any error box read and closed.
    void choose(const QString& path, bool removeAfterwards = false) {
        message.clear();
        bool asked = false;
        QElapsedTimer hang;
        hang.start();
        QTimer hand;
        QObject::connect(&hand, &QTimer::timeout, &hand, [&] {
            auto* modal = QApplication::activeModalWidget();
            if (auto* dialog = qobject_cast<QFileDialog*>(modal); dialog && dialog->isVisible()) {
                asked = true;
                EXPECT_TRUE(dialog->windowTitle().contains("BTC-USD, 17-18 Dec 2026"));
                if (hang.elapsed() > 10'000) ADD_FAILURE() << "the dialog took no file";
                if (path.isEmpty() || hang.elapsed() > 10'000) return dialog->reject();
                dialog->findChild<QLineEdit*>("fileNameEdit")->setText(path);
                QMetaObject::invokeMethod(dialog, "accept");
                if (dialog->isVisible()) return; // it may still be reading the directory
                if (removeAfterwards) QFile::remove(path);
            } else if (auto* box = qobject_cast<QMessageBox*>(modal)) {
                message = box->text();
                box->accept();
            }
        });
        hand.start(10);
        const auto before = started.size();
        action(*window)->trigger();
        EXPECT_TRUE(asked);
        EXPECT_TRUE(QTest::qWaitFor([&] {
            return started.size() > before || !message.isEmpty() || notice().contains("cancelled");
        }, 30'000));
        QCoreApplication::processEvents();
    }
    QString notice() const { return window->statusBar()->currentMessage(); }
};

TEST_F(OfflineReplayMenu, TheApprovedFileStartsThisProgramAsAReplay) {
    choose(good);
    ASSERT_EQ(started.size(), 1u) << message.toStdString();
    EXPECT_EQ(started[0].first, QCoreApplication::applicationFilePath());
    EXPECT_EQ(started[0].second, QStringList({"--offline-btc-replay", good}));
    EXPECT_TRUE(message.isEmpty());
    EXPECT_TRUE(notice().contains("own window"));
    // The live window goes on as it was.
    EXPECT_EQ(MainWindowSymbolLifecyclePeer::state(*window).meta.symbol, "BTC-USD");
    EXPECT_FALSE(AgentHostMode::active());
    choose(good);
    EXPECT_EQ(started.size(), 2u) << "it can be opened again";
}

TEST_F(OfflineReplayMenu, CancelMissingAndWrongFilesStartNothingAndSayWhy) {
    choose({});
    EXPECT_TRUE(notice().contains("cancelled")) << notice().toStdString();
    EXPECT_TRUE(message.isEmpty()) << "cancelling is not an error";
    choose(wrong);
    EXPECT_TRUE(message.contains("not the approved recording")) << message.toStdString();
    EXPECT_TRUE(message.contains("SHA-256") && message.contains("17-18 December 2026") && message.contains("other.bin"));
    const QString text = dir.filePath("notes.bin");
    ASSERT_TRUE(tapefile::write(text, "not a recording at all, just some text that is long enough"));
    choose(text);
    EXPECT_TRUE(message.contains("not the approved recording")) << message.toStdString();
    const QString gone = dir.filePath("gone.bin");
    ASSERT_TRUE(QFile::copy(good, gone));
    choose(gone, true);
    EXPECT_TRUE(message.contains("Cannot read this file")) << message.toStdString();
    EXPECT_TRUE(started.empty());
    canStart = false;
    choose(good);
    EXPECT_EQ(started.size(), 1u);
    ASSERT_TRUE(QTest::qWaitFor([&] { return !message.isEmpty() || !QApplication::activeModalWidget(); }));
    EXPECT_TRUE(message.contains("could not be started")) << message.toStdString();
    EXPECT_TRUE(notice().contains("not opened"));
}

TEST_F(OfflineReplayMenu, AReplayWindowNamesItselfAndOffersNoReplay) {
    ASSERT_TRUE(action(*window));
    EXPECT_FALSE(window->windowTitle().contains("Offline"));
    window.reset();
    EventReplayOptions options;
    options.path = good;
    options.identity = tapefile::identity(tapefile::encode(tapefile::dense(500)));
    window = std::make_unique<MainWindowGPU>(nullptr, 4800, makeEventReplayFeed(options));
    window->show();
    QCoreApplication::processEvents();
    EXPECT_FALSE(action(*window));
    EXPECT_FALSE(MainWindowSymbolLifecyclePeer::offlineReplay(*window));
    EXPECT_TRUE(window->windowTitle().startsWith("Offline BTC replay"));
    auto* bar = window->findChild<StatusBar*>();
    ASSERT_TRUE(bar && bar->isVisible());
    const auto label = [&](const char* name) { return bar->findChild<QLabel*>(name); };
    EXPECT_EQ(label("marketSymbol")->text(), "BTC-USD");
    EXPECT_EQ(label("marketState")->text(), "Offline BTC replay");
    EXPECT_FALSE(label("marketBookAge")->isVisible());
    EXPECT_EQ(label("marketMessage")->text(), "No server connection");
    // The docks that repeat feed state do not claim one is on its way.
    auto* paper = window->findChild<PaperTradingDock*>();
    ASSERT_TRUE(paper);
    paper->show();
    paper->raise();
    QCoreApplication::processEvents();
    EXPECT_EQ(paper->findChild<QLabel*>("paperMarketHealth")->text(), "Unavailable");
    EXPECT_FALSE(MainWindowSymbolLifecyclePeer::book(*window)->toggleViewAction()->isEnabled());
}

void connected(MainWindowGPU& window) {
    // These tests inject lifecycle events. Retire the constructor's real client
    // and deliver any already queued down before simulating transport-up.
    auto* source = dynamic_cast<RemoteGridDataSource*>(ServiceLocator::dataSource());
    ASSERT_TRUE(source);
    source->streamClient()->disconnectFromServer();
    deliver(source);
    ASSERT_TRUE(QMetaObject::invokeMethod(&window, "onConnectionStatusChanged", Qt::DirectConnection,
                                          Q_ARG(bool, true)));
}

// The header's search field submits as Enter does (symbolSubmitted -> onSubscribe).
void select(MainWindowGPU&, HeaderStripModel* input, const QString& symbol) {
    input->submitSearch(symbol);
}

void waitForInput(HeaderStripModel* input, const QString& expected) {
    QElapsedTimer elapsed;
    elapsed.start();
    while (input->symbol() != expected && elapsed.elapsed() < 7000)
        QTest::qWait(20);
    EXPECT_EQ(input->symbol(), expected);
}

QByteArray apiRequest(quint16 port, const QByteArray& method, const QByteArray& path, const QByteArray& body = {}) {
    QTcpSocket socket;
    QEventLoop loop;
    QTimer timer;
    timer.setSingleShot(true);
    QObject::connect(&timer, &QTimer::timeout, &loop, &QEventLoop::quit);
    QObject::connect(&socket, &QTcpSocket::disconnected, &loop, &QEventLoop::quit);
    QObject::connect(&socket, &QTcpSocket::connected, &socket, [&] {
        QByteArray head = method + " " + path + " HTTP/1.1\r\nHost: localhost\r\n";
        if (method == "POST")
            head += "Content-Type: application/json\r\nContent-Length: " + QByteArray::number(body.size()) + "\r\n";
        socket.write(head + "\r\n" + body);
    });
    socket.connectToHost("127.0.0.1", port);
    timer.start(3000);
    loop.exec();
    return socket.readAll();
}

QJsonObject responseField(const QByteArray& response, const char* field) {
    return QJsonDocument::fromJson(response.mid(response.indexOf("\r\n\r\n") + 4)).object()
        .value(QLatin1String(field)).toObject();
}

struct LocalApiPort {
    ClientConfig saved = GuiConfigStore::instance().clientConfig();
    QTemporaryDir screenshots;
    quint16 port = 0;
    LocalApiPort() {
        QTcpServer reservation;
        if (!reservation.listen(QHostAddress::LocalHost, 0)) return;
        port = reservation.serverPort();
        reservation.close();
        auto config = saved;
        config.gui.apiPort = port;
        config.gui.screenshotDir = screenshots.path().toStdString();
        GuiConfigStore::instance().setClientConfig(config);
    }
    ~LocalApiPort() { GuiConfigStore::instance().setClientConfig(saved); }
};

// The strip marks the primary layer the mode controller holds, however it changed:
// from the strip's own layer toggle or from elsewhere.
TEST_F(MainWindowLayers, HeaderMarksTheModeControllersPrimaryField) {
    MainWindowGPU window;
    auto* modes = MainWindowSymbolLifecyclePeer::modeController(window);
    auto* dock = window.findChild<ChartDock*>();
    ASSERT_TRUE(modes && dock && dock->header());
    HeaderStripModel* header = dock->header();
    EXPECT_EQ(HeaderStripModel().primaryField(), -1) << "a model knows no primary layer until it is seeded";
    EXPECT_EQ(header->primaryField(), modes->primaryField()) << "the window seeds the controller's field";
    header->toggleLayer("footprint", true);
    EXPECT_EQ(modes->primaryField(), 1);
    EXPECT_EQ(header->primaryField(), 1) << "the strip's toggle round-trips through the mode controller";
    modes->setPrimaryField(ChartModeController::PrimaryField::Heatmap);
    EXPECT_EQ(header->primaryField(), 0);
}

TEST_F(MainWindowLayers, PartialMapKeepsUnspecifiedLayers) {
    MainWindowGPU window;
    auto* renderer = MainWindowSymbolLifecyclePeer::renderer(window);
    ASSERT_TRUE(renderer);
    renderer->layers()->setHeatmapEnabled(true);
    AgentApi::Request request;
    request.method = "POST";
    request.path = "/api/v1/layers";
    request.body = R"({"profiles":true})";
    const auto validated = AgentApi::validateControl(request, std::nullopt);
    ASSERT_EQ(validated.status, 200);
    const auto applied = MainWindowSymbolLifecyclePeer::applyLayers(window, validated.body);
    ASSERT_EQ(applied.status, 200);
    EXPECT_TRUE(renderer->layers()->profilesEnabled());
    EXPECT_TRUE(renderer->layers()->heatmapEnabled());
    EXPECT_TRUE(applied.data.value("layers").toObject().value("heatmap").toBool());

    request.body = R"({"heatmap":true,"footprint":true})";
    const auto mixed = AgentApi::validateControl(request, std::nullopt);
    ASSERT_EQ(mixed.status, 200);
    ASSERT_EQ(MainWindowSymbolLifecyclePeer::applyLayers(window, mixed.body).status, 200);
    EXPECT_TRUE(renderer->layers()->heatmapEnabled());
    EXPECT_TRUE(renderer->layers()->footprintEnabled());
    EXPECT_TRUE(renderer->layers()->profilesEnabled());

    request.body = R"({"footprint":false})";
    const auto disable = AgentApi::validateControl(request, std::nullopt);
    ASSERT_EQ(disable.status, 200);
    ASSERT_EQ(MainWindowSymbolLifecyclePeer::applyLayers(window, disable.body).status, 200);
    EXPECT_FALSE(renderer->layers()->footprintEnabled());
    EXPECT_TRUE(renderer->layers()->heatmapEnabled());
    EXPECT_TRUE(renderer->layers()->profilesEnabled());

    EXPECT_FALSE(renderer->layers()->ladderEnabled()) << "the ladder is off by default";
    EXPECT_FALSE(applied.data.value("layers").toObject().value("ladder").toBool());
    request.body = R"({"ladder":true})";
    const auto ladder = AgentApi::validateControl(request, std::nullopt);
    ASSERT_EQ(ladder.status, 200);
    const auto ladderOn = MainWindowSymbolLifecyclePeer::applyLayers(window, ladder.body);
    ASSERT_EQ(ladderOn.status, 200);
    EXPECT_TRUE(renderer->layers()->ladderEnabled());
    EXPECT_TRUE(ladderOn.data.value("layers").toObject().value("ladder").toBool());
    EXPECT_TRUE(renderer->layers()->heatmapEnabled()) << "independent of the primary layers";

    EXPECT_FALSE(renderer->layers()->wallRadarEnabled()) << "the wall radar is off by default";
    EXPECT_FALSE(ladderOn.data.value("layers").toObject().value("wallRadar").toBool());
    request.body = R"({"wallRadar":true})";
    const auto radar = AgentApi::validateControl(request, std::nullopt);
    ASSERT_EQ(radar.status, 200);
    const auto radarOn = MainWindowSymbolLifecyclePeer::applyLayers(window, radar.body);
    ASSERT_EQ(radarOn.status, 200);
    EXPECT_TRUE(renderer->layers()->wallRadarEnabled());
    EXPECT_TRUE(radarOn.data.value("layers").toObject().value("wallRadar").toBool());
    const auto state = AgentApi::stateJson(MainWindowSymbolLifecyclePeer::state(window));
    EXPECT_TRUE(state.value("data").toObject().value("layers").toObject().value("wallRadar").toBool())
        << "GET /api/v1/state reports it";
}

TEST_F(MainWindowLayers, PostProfilesKeepsHeatmap) {
    LocalApiPort api;
    if (!api.port) GTEST_SKIP() << "Loopback sockets blocked by sandbox";
    MainWindowGPU window;
    auto* renderer = MainWindowSymbolLifecyclePeer::renderer(window);
    ASSERT_TRUE(renderer);
    renderer->layers()->setHeatmapEnabled(true);
    const auto response = apiRequest(api.port, "POST", "/api/v1/layers", R"({"profiles":true})");
    ASSERT_TRUE(response.startsWith("HTTP/1.1 200")) << response.constData();
    EXPECT_TRUE(renderer->layers()->profilesEnabled());
    EXPECT_TRUE(renderer->layers()->heatmapEnabled());
    EXPECT_TRUE(responseField(response, "data").value("layers").toObject().value("heatmap").toBool());
}

TEST_F(MainWindowLayers, ApiLayerCombinationsRenderAndReportTheirState) {
    MainWindowGPU window;
    auto* dock = window.findChild<ChartDock*>();
    ASSERT_TRUE(dock);
    auto* renderer = MainWindowSymbolLifecyclePeer::renderer(window);
    ASSERT_TRUE(renderer);
    auto* view = dock->qquickView();
    ASSERT_TRUE(view);
    QSignalSpy sceneErrors(view, &QQuickWindow::sceneGraphError);
    window.resize(1100, 720);
    window.show(); // QT_QPA_PLATFORM=offscreen and the test's isolated QSettings.
    QCoreApplication::processEvents();
    ASSERT_EQ(view->status(), QQuickView::Ready);
    // Catch warnings caused by each layer transition.
    QSignalSpy qmlWarnings(view->engine(), &QQmlEngine::warnings);
    quint64 lastFrameId = renderer->agentPort().rendered().second;

    struct Combination {
        const char* name;
        bool heatmap, candles, footprint, profiles, ladder;
        bool volumeBars, bubbles;
        int cvdStripPx;
    };
    // The primary surfaces and the market profile share chart depth and camera state.
    // The last cases exercise their overlap with the independent candle/volume, CVD,
    // bubble and ladder paths, then clear every layer after a populated frame.
    const Combination cases[] = {
        {"empty", false, false, false, false, false, false, false, 0},
        {"heatmap_candles", true, true, false, false, false, true, false, 0},
        {"footprint_candles", false, true, true, false, false, true, true, 0},
        {"heatmap_footprint", true, false, true, false, false, false, true, 0},
        {"profiles", false, false, false, true, false, false, false, 0},
        {"profiles_candles", false, true, false, true, false, true, true, 96},
        {"all_primary", true, true, true, true, false, true, true, 96},
        {"all_with_ladder", true, true, true, true, true, true, true, 96},
        {"ladder_cvd_only", false, false, false, false, true, false, false, 96},
        {"cleared_again", false, false, false, false, false, false, false, 0},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(c.name);
        const QJsonObject patch{{"heatmap", c.heatmap}, {"candles", c.candles},
            {"footprint", c.footprint}, {"profiles", c.profiles},
            {"ladder", c.ladder}, {"cvdStripPx", c.cvdStripPx}};
        const auto validated = AgentApi::validateControl({"POST", "/api/v1/layers", {},
            QJsonDocument(patch).toJson(QJsonDocument::Compact)}, std::nullopt);
        ASSERT_EQ(validated.status, 200);
        const auto applied = MainWindowSymbolLifecyclePeer::applyLayers(window, validated.body);
        ASSERT_EQ(applied.status, 200);
        const auto reported = applied.data.value("layers").toObject();
        for (auto it = patch.begin(); it != patch.end(); ++it)
            EXPECT_EQ(reported.value(it.key()), it.value()) << qPrintable(it.key());

        const QJsonObject look{{"showVolumeBars", c.volumeBars}, {"showTrades", c.bubbles}, {"persist", false}};
        const auto validatedLook = AgentApi::validateControl({"POST", "/api/v1/heatmap/settings", {},
            QJsonDocument(look).toJson(QJsonDocument::Compact)}, std::nullopt);
        ASSERT_EQ(validatedLook.status, 200);
        const auto appliedLook = MainWindowSymbolLifecyclePeer::applyHeatmapSettings(window, validatedLook.body);
        ASSERT_EQ(appliedLook.status, 200);
        const auto stateLayers = AgentApi::stateJson(MainWindowSymbolLifecyclePeer::state(window))
            .value("data").toObject().value("layers").toObject();
        for (auto it = patch.begin(); it != patch.end(); ++it)
            EXPECT_EQ(stateLayers.value(it.key()), it.value()) << qPrintable(it.key());
        const auto settings = appliedLook.data.value("settings").toObject();
        EXPECT_EQ(settings.value("showVolumeBars"), c.volumeBars);
        EXPECT_EQ(settings.value("showTrades"), c.bubbles);

        QCoreApplication::processEvents();
        const QImage frame = view->grabWindow();
        ASSERT_FALSE(frame.isNull()) << "chart did not render a frame";
        EXPECT_GT(frame.width(), 0);
        EXPECT_GT(frame.height(), 0);
        const quint64 frameId = renderer->agentPort().rendered().second;
        EXPECT_GT(frameId, lastFrameId) << "layer change did not complete a new chart frame";
        lastFrameId = frameId;
        EXPECT_EQ(sceneErrors.size(), 0) << "scene graph reported a render error";
        EXPECT_EQ(qmlWarnings.size(), 0) << "QML reported a layer render warning";
    }
}

TEST(EquitySuggestions, DecodesSpyAndFiltersInvalidOrDuplicateMatches) {
    const auto rows = decodeEquitySuggestions(R"({"quotes":[
        {"symbol":"SPY","quoteType":"ETF","exchange":"PCX","shortname":"SPDR S&P 500 ETF Trust"},
        {"symbol":"SPY","quoteType":"ETF","exchange":"PCX"},
        {"symbol":"XYZ","quoteType":"EQUITY","exchange":"LSE"},
        {"symbol":"ABC","quoteType":"OPTION","exchange":"NMS"},
        null, {}
    ]})");
    ASSERT_TRUE(rows);
    ASSERT_EQ(rows->size(), 1);
    const auto spy = rows->first().toMap();
    EXPECT_EQ(spy.value("symbol").toString(), "EQ:SPY");
    EXPECT_EQ(spy.value("name").toString(), "SPDR S&P 500 ETF Trust");
    EXPECT_EQ(spy.value("venue").toString(), "ETF · PCX");
}

TEST(EquitySuggestions, SeparatesNoMatchesFromMalformedAndErrorReplies) {
    const auto empty = decodeEquitySuggestions(R"({"quotes":[]})");
    ASSERT_TRUE(empty);
    EXPECT_TRUE(empty->isEmpty());
    for (const auto* payload : {"{", "{}", R"({"quotes":{}})", R"({"quotes":null})",
                                R"({"finance":{"error":{"code":"Unauthorized"}}})",
                                R"({"quotes":[],"error":{"code":"Unavailable"}})"})
        EXPECT_FALSE(decodeEquitySuggestions(payload)) << payload;
}

TEST_F(MainWindowSymbolLifecycle, ResidentDailyHistoryPansToFirstDayWithoutRetuning) {
    CandleSeriesBuffer buffer;
    chart::CandleBufferSource source;
    source.setBuffer(&buffer);
    EquitySelection selection(makeEquityFeed(QCoreApplication::applicationFilePath()));
    selection.showStatus = [](const QString&) {};
    constexpr qint64 day = 86400000, first = 104400000;
    selection.select("EQ:LONG", day, &buffer);
    CandleSeriesBuffer::CandleBar last;
    ASSERT_TRUE(QTest::qWaitFor([&] { return source.newestBar("EQ:LONG", day, last); }, 10000));
    EXPECT_EQ(last.timeStartMs, first + 20000 * day);
    EXPECT_EQ(source.oldestTimeMs("EQ:LONG", day), first);
    std::vector<CandleSeriesBuffer::CandleBar> bars;
    for (int i : {0, 10000, 20000, 0}) {
        const auto start = first + i * day;
        source.visibleBars("EQ:LONG", day, start, start + day - 1, bars);
        ASSERT_EQ(bars.size(), 1u);
        EXPECT_EQ(bars.front().timeStartMs, start);
        EXPECT_EQ(bars.front().volume, 1);
    }
    selection.select({}, 0, nullptr);
    EXPECT_FALSE(source.newestBar("EQ:LONG", day, last));
}

TEST_F(MainWindowSymbolLifecycle, YahooPipeDecodesAndReusesTheProcess) {
    CandleSeriesBuffer buffer;
    EquitySelection selection(makeEquityFeed(QCoreApplication::applicationFilePath()));
    selection.showStatus = [](const QString&) {};
    int count = 0;
    for (qint64 ms : {86400000LL, 900000LL, 2592000000LL}) {
        selection.select("EQ:PIPE", ms, &buffer);
        CandleSeriesBuffer::CandleBar bar;
        ASSERT_TRUE(QTest::qWaitFor([&] { return buffer.newestBar("EQ:PIPE", ms, bar); }, 10000));
        EXPECT_EQ(buffer.oldestTimeMs("EQ:PIPE", ms), 200);
        EXPECT_EQ(bar.timeEndMs, ms + 200);
        EXPECT_EQ(bar.volume, ++count);
    }
}

TEST_F(MainWindowSymbolLifecycle, FifteenMinuteChoiceStaysWithItsTickerAndLeavesThePairAlone) {
    MainWindowGPU window;
    MainWindowSymbolLifecyclePeer::fixture(window, makeEquityFeed(QCoreApplication::applicationFilePath()));
    auto* renderer = MainWindowSymbolLifecyclePeer::renderer(window);
    ASSERT_TRUE(renderer);
    auto* buffer = qobject_cast<CandleSeriesBuffer*>(renderer->candleBuffer());
    ASSERT_TRUE(buffer);
    auto* input = window.findChild<ChartDock*>()->header();
    auto* source = ServiceLocator::dataSource();
    const auto arrives = [&](const QString& symbol, qint64 ms) {
        EXPECT_EQ(input->timeframeMs(), ms);
        EXPECT_EQ(MainWindowSymbolLifecyclePeer::state(window).activeTimeframeMs, ms);
        CandleSeriesBuffer::CandleBar bar;
        return QTest::qWaitFor([&] { return buffer->newestBar(symbol, ms, bar); }, 10000)
            && bar.timeEndMs - bar.timeStartMs == ms;
    };
    connected(window);
    emit source->subscriptionAcknowledged("BTC-USD");
    input->selectTimeframe(60000);
    select(window, input, "PIPE");
    EXPECT_TRUE(arrives("EQ:PIPE", 86400000)); // a first visit stays daily
    EXPECT_TRUE(input->submitTimeframe("15").isEmpty());
    EXPECT_TRUE(arrives("EQ:PIPE", 900000));
    EXPECT_FALSE(input->submitTimeframe("5").isEmpty());
    select(window, input, "LONG");
    EXPECT_TRUE(arrives("EQ:LONG", 86400000));
    select(window, input, "PIPE");
    EXPECT_TRUE(arrives("EQ:PIPE", 900000));
    select(window, input, "BTC-USD");
    emit source->subscriptionAcknowledged("BTC-USD");
    EXPECT_EQ(input->timeframeMs(), 60000);
    EXPECT_EQ(renderer->view()->getCurrentTimeframe(), 60000);
}

// Hours no page may draw. Each one arrives with a good candle.
constexpr const char* kUnusableHours[] = {
    R"([[200,300,"pre"],[250,400,"post"]])", R"([[300,400,"post"],[200,300,"pre"]])", R"([[300,200,"pre"]])",
    R"([[200,300,"lunch"]])", R"([[200,300]])", R"([["200",300,"pre"]])", R"([[200.5,300,"pre"]])", R"([[0,300,"pre"]])",
    R"([[200,4102444800001,"overnight"]])", R"([null])", R"({"pre":[200,300]})", R"("pre")", "null", "[]"};
const std::vector<StockSession> kChildHours{{200, 300, StockSession::Kind::Premarket},
                                            {300, 400, StockSession::Kind::AfterHours},
                                            {400, 700, StockSession::Kind::Overnight}};

TEST_F(MainWindowSymbolLifecycle, YahooHoursComeWithTheirBarsAndNeverCostOne) {
    CandleSeriesBuffer buffer;
    EquitySelection selection(makeEquityFeed(QCoreApplication::applicationFilePath()));
    selection.showStatus = [](const QString&) {};
    constexpr qint64 fifteen = 900000, four = 14400000;
    const auto arrives = [&](qint64 ms, int request) {
        CandleSeriesBuffer::CandleBar bar;
        return QTest::qWaitFor([&] { return buffer.newestBar("EQ:HOURS", ms, bar) && bar.volume == request; }, 10000);
    };
    selection.select("EQ:HOURS", fifteen, &buffer);
    ASSERT_TRUE(arrives(fifteen, 1));
    const auto hours = buffer.sessions("EQ:HOURS", fifteen);
    EXPECT_EQ(std::vector<StockSession>(hours.begin(), hours.end()), kChildHours);
    selection.select("EQ:HOURS", four, &buffer);
    EXPECT_TRUE(buffer.sessions("EQ:HOURS", fifteen).empty()) << "leaving an interval drops its hours at once";
    int request = 1;
    for (const auto* unusable : kUnusableHours) {
        SCOPED_TRACE(unusable);
        if (++request > 2) selection.retry();
        ASSERT_TRUE(arrives(four, request));
        EXPECT_TRUE(buffer.sessions("EQ:HOURS", four).empty());
    }
}

TEST_F(MainWindowSymbolLifecycle, StockHoursReachTheChartAndLeaveWithTheSelection) {
    MainWindowGPU window;
    MainWindowSymbolLifecyclePeer::fixture(window, makeEquityFeed(QCoreApplication::applicationFilePath()));
    auto* renderer = MainWindowSymbolLifecyclePeer::renderer(window);
    ASSERT_TRUE(renderer);
    auto* buffer = qobject_cast<CandleSeriesBuffer*>(renderer->candleBuffer());
    ASSERT_TRUE(buffer);
    auto* input = window.findChild<ChartDock*>()->header();
    const auto panes = renderer->paneRenderSource();
    const auto& shown = panes->sessions->published().sessions;
    const auto arrives = [&](const QString& symbol, qint64 ms) {
        CandleSeriesBuffer::CandleBar bar;
        return QTest::qWaitFor([&] { return buffer->newestBar(symbol, ms, bar); }, 10000);
    };
    connected(window);
    emit ServiceLocator::dataSource()->subscriptionAcknowledged("BTC-USD");
    EXPECT_TRUE(shown.empty());
    select(window, input, "HOURS");
    ASSERT_TRUE(arrives("EQ:HOURS", 86400000));
    EXPECT_TRUE(shown.empty()) << "a daily chart has no sessions";
    input->selectTimeframe(900000);
    ASSERT_TRUE(arrives("EQ:HOURS", 900000));
    EXPECT_EQ(shown, kChildHours);
    input->selectTimeframe(14400000);
    EXPECT_TRUE(shown.empty()) << "nothing stale before the new interval's page";
    ASSERT_TRUE(arrives("EQ:HOURS", 14400000));
    EXPECT_TRUE(shown.empty()) << "that page has unusable hours";
    input->selectTimeframe(900000);
    ASSERT_TRUE(arrives("EQ:HOURS", 900000));
    EXPECT_EQ(shown, kChildHours);
    select(window, input, "PIPE"); // another stock, still daily
    EXPECT_TRUE(shown.empty());
    select(window, input, "HOURS"); // returns to its own 15m choice
    ASSERT_TRUE(arrives("EQ:HOURS", 900000));
    EXPECT_EQ(shown, kChildHours);
    select(window, input, "BTC-USD");
    emit ServiceLocator::dataSource()->subscriptionAcknowledged("BTC-USD");
    EXPECT_EQ(input->symbol(), "BTC-USD");
    EXPECT_TRUE(shown.empty()) << "crypto trades around the clock";
}

TEST_F(MainWindowSymbolLifecycle, SameSelectionRestartsFinishedWorker) {
    class Worker final : public EquitySubscription {
        void run() override { emit status("stopped"); }
    };
    class Feed final : public EquityFeed {
    public:
        mutable int created = 0;
        mutable QPointer<Worker> latest;
        std::vector<int64_t> intervals() const override { return {86400000}; }
        EquitySubscription* create(const QString&, int64_t) const override {
            ++created;
            latest = new Worker;
            return latest;
        }
    };
    CandleSeriesBuffer buffer;
    auto provider = std::make_unique<Feed>();
    auto* feed = provider.get();
    EquitySelection selection(std::move(provider));
    selection.showStatus = [](const QString&) {};
    selection.select("EQ:AAPL", 86400000, &buffer);
    ASSERT_TRUE(feed->latest->wait(5000));
    selection.retry();
    EXPECT_EQ(feed->created, 2);
}

TEST_F(MainWindowSymbolLifecycle, RetuneRejectsStaleHistoryAndReapsWorker) {
    class Worker final : public EquitySubscription {
    public:
        quint64 token = 0;
        bool retune(quint64 id, qint64) override { token = id; return true; }
        void run() override { while (!isInterruptionRequested()) msleep(5); }
    };
    class Provider final : public EquityFeed {
    public:
        mutable Worker* worker = nullptr;
        mutable int created = 0;
        std::vector<int64_t> intervals() const override { return {86400000, 2592000000LL}; }
        EquitySubscription* create(const QString&, int64_t) const override {
            ++created;
            return worker = new Worker;
        }
    };
    CandleSeriesBuffer buffer;
    QPointer<Worker> worker;
    {
        auto provider = std::make_unique<Provider>();
        auto* fake = provider.get();
        EquitySelection selection(std::move(provider));
        selection.showStatus = [](const QString&) {};
        selection.select("EQ:AAPL", 86400000, &buffer);
        worker = fake->worker;
        const auto old = worker->token;
        selection.select("EQ:AAPL", 2592000000LL, &buffer);
        ASSERT_EQ(fake->created, 1);
        ASSERT_NE(old, worker->token);
        emit worker->page(old, {{1000, 2000, 1, 1, 1, 1, 1}}, {{1000, 1500, StockSession::Kind::Premarket}});
        QCoreApplication::sendPostedEvents(&selection, QEvent::MetaCall);
        CandleSeriesBuffer::CandleBar bar;
        EXPECT_FALSE(buffer.newestBar("EQ:AAPL", 2592000000LL, bar));
        EXPECT_TRUE(buffer.sessions("EQ:AAPL", 2592000000LL).empty());
        emit worker->page(worker->token, {{3000, 5000, 1, 1, 1, 1, 1}}, {{3000, 4000, StockSession::Kind::Premarket}});
        QCoreApplication::sendPostedEvents(&selection, QEvent::MetaCall);
        ASSERT_TRUE(buffer.newestBar("EQ:AAPL", 2592000000LL, bar));
        EXPECT_EQ(bar.timeEndMs, 5000);
        EXPECT_EQ(buffer.sessions("EQ:AAPL", 2592000000LL).size(), 1u);
    }
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    EXPECT_FALSE(worker);
}

class FixtureEquityFeed final : public EquityFeed {
    class Worker final : public EquitySubscription {
        void run() override {
            emit status("Cached · stale · Last 103");
            emit snapshot({{1700000040000LL, 1700000100000LL, 101, 104, 99, 103, 200}});
        }
    };
public:
    std::vector<int64_t> intervals() const override { return {86400000, 2592000000LL}; }
    EquitySubscription* create(const QString& ticker, int64_t ms) const override {
        EXPECT_TRUE(ticker == "AAPL" || ticker == "SPY");
        EXPECT_TRUE(ms == 86400000 || ms == 2592000000LL);
        return new Worker;
    }
};

TEST_F(MainWindowSymbolLifecycle, ResizedBookTabGroupSurvivesEquityAndNamedSave) {
    using Peer = MainWindowSymbolLifecyclePeer;
    MainWindowGPU window;
    Peer::fixture(window, std::make_unique<FixtureEquityFeed>());
    window.show();
    QTest::qWait(100);
    window.showNormal();
    window.resize(1900, 1100);
    window.setAnimated(false);
    connected(window);
    emit ServiceLocator::dataSource()->subscriptionAcknowledged("BTC-USD");
    auto* book = Peer::book(window);
    auto* rail = window.findChild<WatchlistDock*>();
    auto* input = window.findChild<ChartDock*>()->header();
    book->show();
    window.tabifyDockWidget(rail, book);
    for (bool activeBook : {false, true}) {
        SCOPED_TRACE(activeBook);
        book->raise();
        window.resizeDocks({book}, {320}, Qt::Horizontal);
        QTest::qWait(30);
        const auto previous = book->size();
        rail->raise();
        window.resizeDocks({rail, window.findChild<ChartDock*>()}, {900, 960}, Qt::Horizontal);
        QTest::qWait(30);
        const auto size = rail->size();
        qInfo() << "tab sizes: previous, inactive book, rail" << previous << book->size() << size;
        ASSERT_GT(size.width(), previous.width() + 150);
        QDockWidget* active = activeBook ? static_cast<QDockWidget*>(book) : rail;
        active->raise();
        QTest::qWait(30);
        auto check = [&] {
            QTest::qWait(30);
            EXPECT_TRUE(window.tabifiedDockWidgets(rail).contains(book));
            EXPECT_FALSE(active->visibleRegion().isEmpty());
            EXPECT_EQ(active->width(), size.width());
            EXPECT_EQ(active->height(), size.height());
        };
        check();
        select(window, input, "AAPL");
        QTest::qWait(30);
        auto group = window.tabifiedDockWidgets(rail);
        group.append(rail);
        QDockWidget* raised = nullptr;
        for (auto* dock : group)
            if (!dock->visibleRegion().isEmpty()) raised = dock;
        ASSERT_TRUE(raised);
        const auto maskedSize = raised->size();
        Peer::layouts(window)->saveLayout("wide-tabs");
        QTest::qWait(30);
        EXPECT_TRUE(book->isHidden());
        EXPECT_FALSE(raised->visibleRegion().isEmpty());
        EXPECT_EQ(raised->width(), maskedSize.width());
        EXPECT_EQ(raised->height(), maskedSize.height());
        select(window, input, "BTC-USD");
        emit ServiceLocator::dataSource()->subscriptionAcknowledged("BTC-USD");
        check();
        window.resizeDocks({active}, {330}, Qt::Horizontal);
        QTest::qWait(30);
        ASSERT_TRUE(Peer::layouts(window)->restoreLayout(Peer::widgets(window), "wide-tabs"));
        check();
    }
}

TEST_F(MainWindowSymbolLifecycle, EquityRefusesEntireBookShowOrFocusRequest) {
    using Peer = MainWindowSymbolLifecyclePeer;
    MainWindowGPU window;
    Peer::fixture(window, std::make_unique<FixtureEquityFeed>());
    window.show();
    QTest::qWait(100);
    connected(window);
    emit ServiceLocator::dataSource()->subscriptionAcknowledged("BTC-USD");
    select(window, window.findChild<ChartDock*>()->header(), "AAPL");
    const auto before = Peer::docks(window)->snapshot();
    for (bool focus : {false, true}) {
        AgentApi::ControlBody body;
        if (focus) body.dockFocus = "orderBook";
        else body.dockVisible = {{"orderBook", true}, {"watchlist", !before.value("watchlist").toBool()}};
        const auto result = Peer::applyDocks(window, body);
        EXPECT_EQ(result.status, 422);
        EXPECT_EQ(result.code, "candles_only");
        EXPECT_EQ(Peer::docks(window)->snapshot(), before);
    }
}

TEST_F(MainWindowSymbolLifecycle, EquitySwitchKeepsTabbedAndFloatingBookPlacement) {
    using Peer = MainWindowSymbolLifecyclePeer;
    MainWindowGPU window;
    Peer::fixture(window, std::make_unique<FixtureEquityFeed>());
    window.show();
    QTest::qWait(100);
    connected(window);
    emit ServiceLocator::dataSource()->subscriptionAcknowledged("BTC-USD");
    auto* book = Peer::book(window);
    auto* rail = window.findChild<WatchlistDock*>();
    auto* input = window.findChild<ChartDock*>()->header();
    book->show();
    window.tabifyDockWidget(rail, book);
    rail->raise();
    for (bool floating : {false, true}) {
        if (floating) book->setFloating(true);
        QCoreApplication::processEvents();
        const auto geometry = book->geometry();
        select(window, input, "AAPL");
        select(window, input, "SPY");
        EXPECT_TRUE(book->isHidden());
        select(window, input, "BTC-USD");
        emit ServiceLocator::dataSource()->subscriptionAcknowledged("BTC-USD");
        QCoreApplication::processEvents();
        EXPECT_FALSE(book->isHidden());
        EXPECT_EQ(book->isFloating(), floating);
        if (floating) EXPECT_EQ(book->geometry(), geometry);
        else {
            EXPECT_TRUE(window.tabifiedDockWidgets(rail).contains(book));
            EXPECT_FALSE(rail->visibleRegion().isEmpty());
        }
    }
}

TEST_F(MainWindowSymbolLifecycle, EquityMasksBookWithoutChangingSavedLayout) {
    using Peer = MainWindowSymbolLifecyclePeer;
    {
        MainWindowGPU window;
        Peer::fixture(window, std::make_unique<FixtureEquityFeed>());
        window.show();
        QTest::qWait(90);
        auto* book = Peer::book(window);
        auto* input = window.findChild<ChartDock*>()->header();
        connected(window);
        emit ServiceLocator::dataSource()->subscriptionAcknowledged("BTC-USD");
        book->show();
        QCoreApplication::processEvents();
        const int width = book->width();
        select(window, input, "AAPL");
        ASSERT_TRUE(book->isHidden());
        EXPECT_FALSE(book->toggleViewAction()->isEnabled());
        EXPECT_FALSE(Peer::docks(window)->apply({}, "orderBook", true)["orderBook"].toBool());
        EXPECT_FALSE(Peer::docks(window)->apply({{"orderBook", true}}, {}, true)["orderBook"].toBool());
        Peer::layouts(window)->saveLayout("equity-mask");
        EXPECT_TRUE(book->isHidden());
        select(window, input, "BTC-USD");
        emit ServiceLocator::dataSource()->subscriptionAcknowledged("BTC-USD");
        EXPECT_FALSE(book->isHidden());
        EXPECT_TRUE(book->toggleViewAction()->isEnabled());
        EXPECT_NEAR(book->width(), width, 3);
        book->hide();
        select(window, input, "AAPL");
        select(window, input, "BTC-USD");
        emit ServiceLocator::dataSource()->subscriptionAcknowledged("BTC-USD");
        EXPECT_TRUE(book->isHidden());
        select(window, input, "AAPL");
        ASSERT_TRUE(Peer::layouts(window)->restoreLayout(Peer::widgets(window), "equity-mask"));
        EXPECT_TRUE(book->isHidden());
        window.close();
    }
    MainWindowGPU reopened;
    reopened.show();
    QTest::qWait(100);
    EXPECT_FALSE(Peer::book(reopened)->isHidden());
}

TEST_F(MainWindowSymbolLifecycle, CryptoUsesLastGlobalChoiceAcrossPairsAndEquities) {
    MainWindowGPU window;
    MainWindowSymbolLifecyclePeer::fixture(window, std::make_unique<FixtureEquityFeed>());
    auto* input = window.findChild<ChartDock*>()->header();
    auto* source = ServiceLocator::dataSource();
    connected(window);
    emit source->subscriptionAcknowledged("BTC-USD");
    input->selectTimeframe(60000);
    ASSERT_EQ(input->timeframeMs(), 60000);
    select(window, input, "ETH-USD");
    emit source->subscriptionAcknowledged("ETH-USD");
    input->selectTimeframe(300000);
    ASSERT_EQ(input->timeframeMs(), 300000);
    select(window, input, "BTC-USD");
    emit source->subscriptionAcknowledged("BTC-USD");
    EXPECT_EQ(input->timeframeMs(), 300000);
    select(window, input, "AAPL");
    ASSERT_TRUE(QTest::qWaitFor([&] { return !input->waiting(); }, 5000));
    window.statusBar()->showMessage("Transient");
    auto* label = chartRoot(MainWindowSymbolLifecyclePeer::renderer(window))
                      ->findChild<QQuickItem*>("equityFeedStatus");
    ASSERT_TRUE(label);
    EXPECT_TRUE(label->property("text").toString().contains("stale"));
    EXPECT_TRUE(label->property("text").toString().contains("Last 103"));
    select(window, input, "BTC-USD");
    emit source->subscriptionAcknowledged("BTC-USD");
    EXPECT_EQ(input->timeframeMs(), 300000);
    EXPECT_TRUE(input->property("equityStatus").toString().isEmpty());
}

TEST_F(MainWindowSymbolLifecycle, WatchClicksRestorePairAfterEquityAndRefusal) {
    MainWindowGPU window;
    MainWindowSymbolLifecyclePeer::fixture(window, std::make_unique<FixtureEquityFeed>());
    auto* renderer = MainWindowSymbolLifecyclePeer::renderer(window);
    auto* input = window.findChild<ChartDock*>()->header();
    auto* rail = window.findChild<WatchlistDock*>();
    auto* tree = rail->findChild<QTreeView*>("watchRows");
    auto* preset = rail->findChild<QComboBox*>();
    auto* source = ServiceLocator::dataSource();
    connected(window);
    emit source->subscriptionAcknowledged("BTC-USD");
    renderer->layers()->setFootprintEnabled(true);
    renderer->layers()->setProfilesEnabled(true);
    const auto tf = renderer->view()->getCurrentTimeframe();
    rail->show();
    window.resize(1200, 800);
    window.show();
    auto click = [&](const QString& list, const QString& symbol, int column) {
        preset->setCurrentText(list);
        QCoreApplication::processEvents();
        auto* row = watchItem(rail, symbol);
        ASSERT_TRUE(row);
        auto index = row->index().siblingAtColumn(column);
        tree->scrollTo(index);
        QTest::mouseClick(tree->viewport(), Qt::LeftButton, {}, tree->visualRect(index).center());
    };
    click("Top Stocks", "AAPL", 1);
    ASSERT_EQ(input->symbol(), "EQ:AAPL");
    EXPECT_TRUE(watchItem(rail, "AAPL")->data(WatchlistDock::ActiveRole).toBool());
    EXPECT_FALSE(renderer->layers()->footprintEnabled());
    EXPECT_FALSE(renderer->layers()->profilesEnabled());
    click("Crypto", "ETH-USD", 0);
    EXPECT_EQ(input->symbol(), "EQ:AAPL");
    emit source->subscriptionRefused("ETH-USD", 8, "Connection cap reached");
    EXPECT_TRUE(watchItem(rail, "ETH-USD")->text().startsWith("!"));
    EXPECT_TRUE(input->equity());
    click("Crypto", "BTC-USD", 1);
    emit source->subscriptionAcknowledged("BTC-USD");
    EXPECT_EQ(input->symbol(), "BTC-USD");
    EXPECT_TRUE(renderer->layers()->footprintEnabled());
    EXPECT_TRUE(renderer->layers()->profilesEnabled());
    EXPECT_EQ(renderer->view()->getCurrentTimeframe(), tf);
}

// A weekly equity chart keeps months of padding after its last candle. Those months, scaled to
// hours, hold no pair data at all: the pair must not inherit them.
class WeeklyEquityFeed final : public EquityFeed {
    class Worker final : public EquitySubscription {
        void run() override { emit snapshot({{1797829200000LL, 1798434000000LL, 34, 36, 33, 34.74, 200}}); }
    };
public:
    std::vector<int64_t> intervals() const override { return {86400000, 604800000}; }
    EquitySubscription* create(const QString&, int64_t) const override { return new Worker; }
};

class PairAfterWeeklyEquity : public IsolatedMainWindowSettings, public testing::WithParamInterface<bool> {};
TEST_P(PairAfterWeeklyEquity, ShowsNowAndKeepsLaterPairHistory) {
    constexpr int64_t hour = 3600000, week = 604800000, now = 1798128349265;
    const bool follow = GetParam();
    const auto previous = GuiConfigStore::instance().serverConfig();
    const auto restoreConfig = qScopeGuard([&] { GuiConfigStore::instance().setServerConfig(previous); });
    ServerConfig config;
    config.chart.defaultTimeframeMs = hour;
    config.chart.servedTimeframesMs = {900000, hour};
    GuiConfigStore::instance().setServerConfig(config);
    MainWindowGPU window;
    MainWindowSymbolLifecyclePeer::fixture(window, std::make_unique<WeeklyEquityFeed>());
    auto* renderer = MainWindowSymbolLifecyclePeer::renderer(window);
    ASSERT_TRUE(renderer);
    chartRoot(renderer)->setSize({1000, 600});
    auto* input = window.findChild<ChartDock*>()->header();
    auto* source = ServiceLocator::dataSource();
    auto* view = renderer->view();
    auto& session = view->controller().session();
    const auto shows = [&](int64_t time) {
        return view->getVisibleTimeStart() < time && time < view->getVisibleTimeEnd();
    };
    const auto pair = [&](const QString& symbol) {
        select(window, input, symbol);
        emit source->subscriptionAcknowledged(symbol);
        ASSERT_EQ(session.symbol, symbol);
    };
    const auto weekly = [&] {
        select(window, input, "S");
        ASSERT_EQ(session.symbol, "EQ:S");
        input->selectTimeframe(week);
        ASSERT_EQ(session.timeframeMs, week);
        ASSERT_TRUE(QTest::qWaitFor([&] { return session.candleEndMs != 0; }, 5000));
        EXPECT_TRUE(shows(session.candleEndMs - 1));
    };
    connected(window);
    emit source->subscriptionAcknowledged("BTC-USD");
    view->setAutoPriceScale(false);
    input->selectTimeframe(hour);
    ASSERT_EQ(session.timeframeMs, hour);
    view->setViewport(now - 100 * hour, now + 8 * hour, 40000, 60000);
    view->controller().livePlacement().setTimingForTest([] { return now; }, {});
    view->enableAutoScroll(true);

    weekly();
    view->setViewport(1744790335584, 1813318827840, 31, 37); // zoomed, with now still in view
    view->enableAutoScroll(follow);
    ASSERT_TRUE(shows(now));

    pair("ETH-USD");
    EXPECT_EQ(session.timeframeMs, hour);
    EXPECT_TRUE(shows(now)) << view->getVisibleTimeStart() << ".." << view->getVisibleTimeEnd();
    EXPECT_EQ(view->autoScrollEnabled(), follow);
    view->controller().livePlacement().setLiveBookTop(1572.7, 1572.9);
    EXPECT_TRUE(shows(now));
    const auto start = view->getVisibleTimeStart(), end = view->getVisibleTimeEnd();
    pair("BTC-USD");
    EXPECT_EQ(view->getVisibleTimeStart(), start);
    EXPECT_EQ(view->getVisibleTimeEnd(), end);
    input->selectTimeframe(900000);
    ASSERT_EQ(session.timeframeMs, 900000);
    EXPECT_TRUE(shows(now));

    // A pair's history is chosen, and the next pair keeps it.
    view->enableAutoScroll(false);
    view->setViewport(now - 900 * hour, now - 800 * hour, 40000, 60000);
    pair("ETH-USD");
    EXPECT_EQ(view->getVisibleTimeStart(), now - 900 * hour);
    EXPECT_EQ(view->getVisibleTimeEnd(), now - 800 * hour);

    weekly(); // from pair history the equity still opens on its last candle
}
INSTANTIATE_TEST_SUITE_P(Follow, PairAfterWeeklyEquity, testing::Bool());

TEST_F(MainWindowSymbolLifecycle, EquitySearchSeedsChartWithoutServerOrBook) {
    MainWindowGPU window;
    MainWindowSymbolLifecyclePeer::fixture(window, std::make_unique<FixtureEquityFeed>());
    auto* renderer = MainWindowSymbolLifecyclePeer::renderer(window);
    ASSERT_TRUE(renderer);
    chartRoot(renderer)->setSize({1000, 600});
    auto* input = window.findChild<ChartDock*>()->header();
    select(window, input, "aapl");
    EXPECT_EQ(input->symbol(), "EQ:AAPL");
    ASSERT_EQ(renderer->view()->getCurrentTimeframe(), 86400000);
    EXPECT_FALSE(input->timeframeAvailable(100));
    EXPECT_FALSE(input->timeframeAvailable(60000));
    auto& session = renderer->view()->controller().session();
    ASSERT_TRUE(QTest::qWaitFor([&] { return session.candleEndMs != 0; }, 5000));
    EXPECT_EQ(session.candleEndMs, 1700000100000LL);
    EXPECT_EQ(session.tradePrice, 103);
    EXPECT_FALSE(session.bookMidValid);
    EXPECT_LT(renderer->view()->getVisibleTimeStart(), 1700000040000LL);
    EXPECT_GE(renderer->view()->getVisibleTimeEnd(), session.candleEndMs);
    auto* overlay = chartRoot(renderer)->findChild<CandlestickOverlayItem*>();
    ASSERT_TRUE(overlay);
    EXPECT_EQ(overlay->property("symbol").toString(), "EQ:AAPL");
    EXPECT_TRUE(overlay->isVisible());
    input->selectTimeframe(2592000000.0);
    EXPECT_EQ(session.timeframeMs, 2592000000LL);
    EXPECT_EQ(overlay->timeframeMs(), 2592000000LL);
    connected(window);
    select(window, input, "ETH-USD");
    emit ServiceLocator::dataSource()->subscriptionAcknowledged("ETH-USD");
    EXPECT_EQ(session.symbol, "ETH-USD");
    EXPECT_EQ(session.candleEndMs, 0);
    select(window, input, "aapl");
    EXPECT_EQ(session.timeframeMs, 2592000000LL);
}

TEST_F(MainWindowSymbolLifecycle, AcknowledgementRefusalTimeoutAndReconnect) {
    MainWindowGPU window(nullptr, 40);
    auto* source = ServiceLocator::dataSource();
    auto* dock = window.findChild<ChartDock*>();
    ASSERT_NE(source, nullptr);
    ASSERT_NE(dock, nullptr);
    auto* input = dock->header();
    ASSERT_NE(input, nullptr);
    QSignalSpy changes(&window, &MainWindowGPU::symbolChanged);
    connected(window);
    emit source->subscriptionAcknowledged("BTC-USD");
    ASSERT_EQ(changes.size(), 1);
    emit source->bookSnapshotStaleChanged("BTC-USD", true);
    EXPECT_TRUE(window.statusBar()->currentMessage().contains("Order book stale: BTC-USD"));
    emit source->bookSnapshotStaleChanged("ETH-USD", false);
    EXPECT_TRUE(window.statusBar()->currentMessage().contains("Order book stale: BTC-USD"));
    emit source->bookSnapshotStaleChanged("BTC-USD", false);
    EXPECT_TRUE(window.statusBar()->currentMessage().isEmpty());

    select(window, input, "ETH-USD");
    EXPECT_EQ(changes.size(), 1);
    EXPECT_EQ(input->symbol(), "ETH-USD");
    EXPECT_TRUE(window.statusBar()->currentMessage().contains("Switching to ETH-USD"));
    emit source->subscriptionRefused("", 8, "Connection cap reached");
    EXPECT_EQ(changes.size(), 1);
    EXPECT_EQ(input->symbol(), "BTC-USD");
    EXPECT_EQ(window.statusBar()->currentMessage(), "Connection cap reached");

    select(window, input, "SOL-USD");
    emit source->subscriptionAcknowledged("sol-usd");
    ASSERT_EQ(changes.size(), 2);
    EXPECT_EQ(input->symbol(), "SOL-USD");

    select(window, input, "ADA-USD");
    waitForInput(input, "SOL-USD");
    EXPECT_EQ(changes.size(), 2);
    EXPECT_EQ(window.statusBar()->currentMessage(), "Switch to ADA-USD timed out");

    select(window, input, "XRP-USD");
    select(window, input, "DOGE-USD");
    emit source->subscriptionRefused("XRP-USD", 8, "stale refusal");
    EXPECT_TRUE(window.statusBar()->currentMessage().contains("Switching to DOGE-USD"));
    ASSERT_TRUE(QMetaObject::invokeMethod(&window, "onConnectionStatusChanged", Qt::DirectConnection,
                                          Q_ARG(bool, false)));
    EXPECT_FALSE(MainWindowSymbolLifecyclePeer::subscriptionReady(window));
    EXPECT_EQ(input->symbol(), "SOL-USD");
    connected(window);
    EXPECT_FALSE(MainWindowSymbolLifecyclePeer::subscriptionReady(window));
    emit source->subscriptionRefused("SOL-USD", 8, "Cap of 8 reached");
    EXPECT_TRUE(window.statusBar()->currentMessage().contains("Retrying SOL-USD in 5 s"));
    EXPECT_TRUE(MainWindowSymbolLifecyclePeer::retryActive(window));
    EXPECT_EQ(MainWindowSymbolLifecyclePeer::retryInterval(window), 5000);
    select(window, input, "SOL-USD"); // manual retry while the backoff is armed
    EXPECT_FALSE(MainWindowSymbolLifecyclePeer::retryActive(window));
    emit source->subscriptionAcknowledged("SOL-USD");
    EXPECT_TRUE(MainWindowSymbolLifecyclePeer::subscriptionReady(window));
    EXPECT_EQ(changes.size(), 2);
    EXPECT_TRUE(window.statusBar()->currentMessage().isEmpty());

    ASSERT_TRUE(QMetaObject::invokeMethod(&window, "onConnectionStatusChanged", Qt::DirectConnection,
                                          Q_ARG(bool, false)));
    connected(window);
    emit source->subscriptionRefused("SOL-USD", 8, "Cap of 8 reached");
    EXPECT_EQ(MainWindowSymbolLifecyclePeer::retryInterval(window), 5000);
    MainWindowSymbolLifecyclePeer::fireRetry(window);
    emit source->subscriptionRefused("SOL-USD", 8, "Cap of 8 reached");
    EXPECT_EQ(MainWindowSymbolLifecyclePeer::retryInterval(window), 15000);
    MainWindowSymbolLifecyclePeer::fireRetry(window);
    emit source->subscriptionRefused("SOL-USD", 8, "Cap of 8 reached");
    EXPECT_EQ(MainWindowSymbolLifecyclePeer::retryInterval(window), 60000);
}

TEST_F(MainWindowSymbolLifecycle, ServerDefaultWinsAfterStartupAckUntilUserSelection) {
    MainWindowGPU window;
    auto* source = ServiceLocator::dataSource();
    auto* dock = window.findChild<ChartDock*>();
    ASSERT_NE(source, nullptr);
    ASSERT_NE(dock, nullptr);
    auto* input = dock->header();
    QSignalSpy changes(&window, &MainWindowGPU::symbolChanged);
    connected(window);
    emit source->subscriptionAcknowledged("BTC-USD");
    ASSERT_EQ(changes.size(), 1);
    ServerConfig config;
    config.defaultSymbols = {"ETH-USD"};
    GuiConfigStore::instance().setServerConfig(config);
    EXPECT_EQ(input->symbol(), "ETH-USD");
    EXPECT_EQ(changes.size(), 1);
    emit source->subscriptionAcknowledged("ETH-USD");
    ASSERT_EQ(changes.size(), 2);
    select(window, input, "SOL-USD");
    config.defaultSymbols = {"AVAX-USD"};
    GuiConfigStore::instance().setServerConfig(config);
    EXPECT_EQ(input->symbol(), "SOL-USD");
    emit source->subscriptionAcknowledged("SOL-USD");
    EXPECT_EQ(changes.size(), 3);
}

TEST_F(MainWindowSymbolLifecycle, UserSelectionBeforeDefaultAckWinsStartupRace) {
    MainWindowGPU window;
    auto* source = ServiceLocator::dataSource();
    auto* dock = window.findChild<ChartDock*>();
    ASSERT_NE(source, nullptr);
    ASSERT_NE(dock, nullptr);
    auto* input = dock->header();
    QSignalSpy changes(&window, &MainWindowGPU::symbolChanged);
    connected(window); // BTC is requested but not yet acknowledged
    select(window, input, "SOL-USD");
    ServerConfig config;
    config.defaultSymbols = {"ETH-USD"};
    GuiConfigStore::instance().setServerConfig(config);
    EXPECT_EQ(input->symbol(), "SOL-USD");
    emit source->subscriptionAcknowledged("BTC-USD");
    EXPECT_EQ(changes.size(), 0); // superseded startup ack must not activate
    emit source->subscriptionAcknowledged("SOL-USD");
    ASSERT_EQ(changes.size(), 1);
    EXPECT_EQ(input->symbol(), "SOL-USD");
}

TEST_F(MainWindowSymbolLifecycle, SupersededRefusalLeavesCurrentSwitchPending) {
    MainWindowGPU window;
    auto* source = ServiceLocator::dataSource();
    auto* dock = window.findChild<ChartDock*>();
    ASSERT_NE(source, nullptr);
    ASSERT_NE(dock, nullptr);
    auto* input = dock->header();
    connected(window);
    emit source->subscriptionAcknowledged("BTC-USD");
    select(window, input, "ETH-USD");
    select(window, input, "SOL-USD");
    emit source->subscriptionRefused("ETH-USD", 8, "stale refusal");
    EXPECT_EQ(input->symbol(), "SOL-USD");
    EXPECT_TRUE(window.statusBar()->currentMessage().contains("Switching to SOL-USD"));
}

TEST_F(MainWindowSymbolLifecycle, ReconnectReadinessAndRefusalBackoff) {
    MainWindowGPU window;
    auto* source = ServiceLocator::dataSource();
    auto* dock = window.findChild<ChartDock*>();
    ASSERT_NE(source, nullptr);
    ASSERT_NE(dock, nullptr);
    auto* input = dock->header();
    connected(window);
    emit source->subscriptionAcknowledged("BTC-USD");
    ASSERT_TRUE(MainWindowSymbolLifecyclePeer::subscriptionReady(window));
    ASSERT_TRUE(QMetaObject::invokeMethod(&window, "onConnectionStatusChanged", Qt::DirectConnection,
                                          Q_ARG(bool, false)));
    EXPECT_FALSE(MainWindowSymbolLifecyclePeer::subscriptionReady(window));
    connected(window);
    EXPECT_FALSE(MainWindowSymbolLifecyclePeer::subscriptionReady(window));
    emit source->subscriptionRefused("BTC-USD", 8, "Cap reached");
    EXPECT_EQ(MainWindowSymbolLifecyclePeer::retryInterval(window), 5000);
    EXPECT_TRUE(MainWindowSymbolLifecyclePeer::retryActive(window));
    MainWindowSymbolLifecyclePeer::fireRetry(window);
    emit source->subscriptionRefused("BTC-USD", 8, "Cap reached");
    EXPECT_EQ(MainWindowSymbolLifecyclePeer::retryInterval(window), 15000);
    MainWindowSymbolLifecyclePeer::fireRetry(window);
    emit source->subscriptionRefused("BTC-USD", 8, "Cap reached");
    EXPECT_EQ(MainWindowSymbolLifecyclePeer::retryInterval(window), 60000);
    select(window, input, "BTC-USD");
    EXPECT_FALSE(MainWindowSymbolLifecyclePeer::retryActive(window));
    emit source->subscriptionAcknowledged("BTC-USD");
    EXPECT_TRUE(MainWindowSymbolLifecyclePeer::subscriptionReady(window));
}

TEST_F(MainWindowSymbolLifecycle, MissingAckTimesOutAndRestoresInput) {
    MainWindowGPU window(nullptr, 40);
    auto* source = ServiceLocator::dataSource();
    auto* dock = window.findChild<ChartDock*>();
    ASSERT_NE(source, nullptr);
    ASSERT_NE(dock, nullptr);
    auto* input = dock->header();
    QSignalSpy changes(&window, &MainWindowGPU::symbolChanged);
    connected(window);
    emit source->subscriptionAcknowledged("BTC-USD");
    select(window, input, "ETH-USD");
    waitForInput(input, "BTC-USD");
    EXPECT_EQ(changes.size(), 1);
    EXPECT_EQ(window.statusBar()->currentMessage(), "Switch to ETH-USD timed out");
}

TEST_F(MainWindowSymbolLifecycle, OfflineSelectionStartsDeadlineOnlyAfterConnect) {
    MainWindowGPU window(nullptr, 40);
    auto* dock = window.findChild<ChartDock*>();
    ASSERT_NE(dock, nullptr);
    auto* input = dock->header();
    select(window, input, "ETH-USD");
    EXPECT_EQ(input->symbol(), "ETH-USD");
    EXPECT_FALSE(MainWindowSymbolLifecyclePeer::switchTimeoutActive(window));
    EXPECT_TRUE(window.statusBar()->currentMessage().contains("Waiting to connect"));
    QTest::qWait(100);
    EXPECT_EQ(input->symbol(), "ETH-USD");
    connected(window);
    EXPECT_TRUE(MainWindowSymbolLifecyclePeer::switchTimeoutActive(window));
    EXPECT_EQ(MainWindowSymbolLifecyclePeer::switchTimeoutInterval(window), 40);
    waitForInput(input, "BTC-USD");
    EXPECT_EQ(window.statusBar()->currentMessage(), "Switch to ETH-USD timed out");
}

TEST_F(MainWindowSymbolLifecycle, AgentOperationSurvivesSameSymbolReentryAndReportsEachFailureCode) {
    LocalApiPort api;
    if (!api.port) GTEST_SKIP() << "Loopback sockets blocked by sandbox";
    MainWindowGPU window(nullptr, 500);
    auto* source = ServiceLocator::dataSource();
    auto* dock = window.findChild<ChartDock*>();
    ASSERT_NE(source, nullptr);
    ASSERT_NE(dock, nullptr);
    auto* input = dock->header();
    connected(window);
    emit source->subscriptionAcknowledged("BTC-USD");
    const quint16 port = MainWindowSymbolLifecyclePeer::apiPort(window);
    ASSERT_EQ(port, api.port);
    const auto post = [port](const char* symbol) {
        return apiRequest(port, "POST", "/api/v1/symbol", QByteArray("{\"symbol\":\"") + symbol + "\"}");
    };
    const auto get = [port](const QString& id) {
        return apiRequest(port, "GET", "/api/v1/operations/" + id.toUtf8());
    };

    const auto first = post("ETH-USD");
    ASSERT_TRUE(first.startsWith("HTTP/1.1 200")) << first.toStdString();
    const QString firstId = responseField(first, "data").value("operationId").toString();
    ASSERT_EQ(responseField(first, "data").value("status"), "pending");
    select(window, input, "ETH-USD");
    const auto stillPending = get(firstId);
    EXPECT_TRUE(stillPending.startsWith("HTTP/1.1 200"));
    EXPECT_EQ(responseField(stillPending, "data").value("status"), "pending");
    emit source->subscriptionAcknowledged("ETH-USD");
    const auto activated = get(firstId);
    EXPECT_TRUE(activated.startsWith("HTTP/1.1 200"));
    EXPECT_NE(responseField(activated, "data").value("status"), "superseded");

    const auto refused = post("SOL-USD");
    const QString refusedId = responseField(refused, "data").value("operationId").toString();
    emit source->subscriptionRefused("SOL-USD", 8, "Cap reached");
    const auto refusedReply = get(refusedId);
    EXPECT_TRUE(refusedReply.startsWith("HTTP/1.1 409"));
    EXPECT_EQ(responseField(refusedReply, "error").value("code"), "connection_cap");

    const auto timedOut = post("ADA-USD");
    const QString timeoutId = responseField(timedOut, "data").value("operationId").toString();
    MainWindowSymbolLifecyclePeer::fireSwitchTimeout(window);
    const auto timeoutReply = get(timeoutId);
    EXPECT_TRUE(timeoutReply.startsWith("HTTP/1.1 409"));
    EXPECT_EQ(responseField(timeoutReply, "error").value("code"), "switch_timeout");

    const auto interrupted = post("DOT-USD");
    const QString interruptedId = responseField(interrupted, "data").value("operationId").toString();
    ASSERT_TRUE(QMetaObject::invokeMethod(&window, "onConnectionStatusChanged", Qt::DirectConnection,
                                          Q_ARG(bool, false)));
    const auto disconnectedReply = get(interruptedId);
    EXPECT_TRUE(disconnectedReply.startsWith("HTTP/1.1 409"));
    EXPECT_EQ(responseField(disconnectedReply, "error").value("code"), "disconnected");
}

TEST_F(MainWindowSymbolLifecycle, RefusedReplacementRearmsRetryForUnconfirmedHeldSymbol) {
    MainWindowGPU window;
    auto* source = ServiceLocator::dataSource();
    auto* dock = window.findChild<ChartDock*>();
    ASSERT_NE(source, nullptr);
    ASSERT_NE(dock, nullptr);
    auto* input = dock->header();
    connected(window);
    emit source->subscriptionAcknowledged("BTC-USD");
    ASSERT_TRUE(QMetaObject::invokeMethod(&window, "onConnectionStatusChanged", Qt::DirectConnection,
                                          Q_ARG(bool, false)));
    connected(window);
    emit source->subscriptionRefused("BTC-USD", 8, "Cap reached");
    ASSERT_TRUE(MainWindowSymbolLifecyclePeer::retryActive(window));
    select(window, input, "ETH-USD");
    EXPECT_FALSE(MainWindowSymbolLifecyclePeer::retryActive(window));
    emit source->subscriptionRefused("ETH-USD", 8, "Cap reached for ETH");
    EXPECT_EQ(input->symbol(), "BTC-USD");
    EXPECT_TRUE(MainWindowSymbolLifecyclePeer::retryActive(window));
    EXPECT_EQ(MainWindowSymbolLifecyclePeer::retryInterval(window), 5000);
    EXPECT_TRUE(window.statusBar()->currentMessage().contains("Retrying BTC-USD in 5 s"));
    MainWindowSymbolLifecyclePeer::fireRetry(window);
    emit source->subscriptionAcknowledged("BTC-USD");
    EXPECT_TRUE(MainWindowSymbolLifecyclePeer::subscriptionReady(window));
    EXPECT_FALSE(MainWindowSymbolLifecyclePeer::retryActive(window));
}

TEST_F(MainWindowSymbolLifecycle, TimedOutReplacementRearmsRetryForUnconfirmedHeldSymbol) {
    MainWindowGPU window(nullptr, 40);
    auto* source = ServiceLocator::dataSource();
    auto* dock = window.findChild<ChartDock*>();
    ASSERT_NE(source, nullptr);
    ASSERT_NE(dock, nullptr);
    auto* input = dock->header();
    connected(window);
    emit source->subscriptionAcknowledged("BTC-USD");
    ASSERT_TRUE(QMetaObject::invokeMethod(&window, "onConnectionStatusChanged", Qt::DirectConnection,
                                          Q_ARG(bool, false)));
    connected(window);
    emit source->subscriptionRefused("BTC-USD", 8, "Cap reached");
    select(window, input, "ETH-USD");
    waitForInput(input, "BTC-USD");
    EXPECT_TRUE(MainWindowSymbolLifecyclePeer::retryActive(window));
    EXPECT_EQ(MainWindowSymbolLifecyclePeer::retryInterval(window), 5000);
    EXPECT_TRUE(window.statusBar()->currentMessage().contains("Retrying BTC-USD in 5 s"));
}

TEST_F(MainWindowSymbolLifecycle, DisconnectAbandonsPendingSwitch) {
    MainWindowGPU window;
    auto* source = ServiceLocator::dataSource();
    auto* dock = window.findChild<ChartDock*>();
    ASSERT_NE(source, nullptr);
    ASSERT_NE(dock, nullptr);
    auto* input = dock->header();
    QSignalSpy changes(&window, &MainWindowGPU::symbolChanged);
    connected(window);
    emit source->subscriptionAcknowledged("BTC-USD");
    select(window, input, "ETH-USD");
    ASSERT_TRUE(QMetaObject::invokeMethod(&window, "onConnectionStatusChanged", Qt::DirectConnection,
                                          Q_ARG(bool, false)));
    EXPECT_EQ(input->symbol(), "BTC-USD");
    connected(window);
    emit source->subscriptionAcknowledged("BTC-USD");
    EXPECT_EQ(input->symbol(), "BTC-USD");
    EXPECT_EQ(changes.size(), 1);
}
} // namespace

int main(int argc, char** argv) {
    // Stand in for the interpreter before creating a GUI or a data source.
    if (argc == 4 && QByteArray(argv[1]) == "stocks/equity_feed.py" && QByteArray(argv[2]) == "LONG") {
        long long token, ms;
        int requests = 0;
        while (std::cin >> token >> ms) {
            ++requests;
            std::cout << R"({"generation":)" << token << R"(,"bars":[)";
            for (int i = 0; i <= 20000; ++i) {
                const auto start = 104400000LL + i * ms;
                if (i) std::cout << ',';
                std::cout << '[' << start << ',' << start + ms << ",10,12,8,11," << requests << ']';
            }
            std::cout << "]}" << std::endl;
        }
        return 0;
    }
    if (argc == 4 && QByteArray(argv[1]) == "stocks/equity_feed.py" && QByteArray(argv[2]) == "HOURS") {
        long long token, ms;
        int request = 0;
        size_t unusable = 0;
        while (std::cin >> token >> ms) {
            std::cout << R"({"generation":)" << token << R"(,"bars":[[200,)" << (ms + 200)
                      << R"(,10,12,8,11,)" << ++request << "]]";
            if (ms == 900000)
                std::cout << R"(,"sessions":[[200,300,"pre"],[300,400,"post"],[400,700,"overnight"]])";
            else if (ms == 14400000)
                std::cout << R"(,"sessions":)" << kUnusableHours[unusable++ % std::size(kUnusableHours)];
            std::cout << "}" << std::endl;
        }
        return 0;
    }
    if (argc == 4 && QByteArray(argv[1]) == "stocks/equity_feed.py" && QByteArray(argv[2]) == "PIPE") {
        long long token, ms;
        int request = 0;
        while (std::cin >> token >> ms) {
            std::cout << R"({"generation":)" << token
                      << R"(,"bars":[[100,99,1,1,1,1,1],[200,)" << (ms + 200)
                      << R"(,10,12,8,11,)" << ++request << "]]}" << std::endl;
        }
        return 0;
    }
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    qmlRegisterModule("Sentinel", 1, 0);
    qmlRegisterType<UnifiedGridRenderer>("Sentinel", 1, 0, "UnifiedGridRenderer");
    qmlRegisterType<TimeAxisModel>("Sentinel", 1, 0, "TimeAxisModel");
    qmlRegisterType<PriceAxisModel>("Sentinel", 1, 0, "PriceAxisModel");
    qmlRegisterType<AlgoOverlayRenderer>("Sentinel", 1, 0, "AlgoOverlayRenderer");
    qmlRegisterType<PaperTradeOverlayModel>("Sentinel", 1, 0, "PaperTradeOverlayModel");
    qmlRegisterType<PaperTradeOverlayRenderer>("Sentinel", 1, 0, "PaperTradeOverlayRenderer");
    QTemporaryDir settingsDir;
    isolatedSettingsPath = settingsDir.path();
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settingsDir.path());
    QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, settingsDir.path());
    ClientConfig client;
    client.server.host = "127.0.0.1";
    client.server.port = "1"; // no owner recorder; signals below are deterministic
    client.gui.apiPort = 0;
    GuiConfigStore::instance().setClientConfig(client);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}

TEST_F(MainWindowLayers, FootprintVariantsApplyThroughChartPort) {
    LocalApiPort api;
    if (!api.port) GTEST_SKIP() << "Loopback sockets blocked by sandbox";
    MainWindowGPU window;
    auto* renderer = MainWindowSymbolLifecyclePeer::renderer(window);
    ASSERT_TRUE(renderer);
    const auto validated = AgentApi::validateControl({"POST", "/api/v1/layers", {},
        R"({"footprintFill":"length","footprintIntensity":"window","footprintCandle":"full","footprintNumbers":false})"}, std::nullopt);
    ASSERT_EQ(validated.status, 200);
    const auto applied = MainWindowSymbolLifecyclePeer::applyLayers(window, validated.body);
    ASSERT_EQ(applied.status, 200);
    EXPECT_EQ(renderer->layers()->footprintFill(), "length");
    EXPECT_EQ(renderer->layers()->footprintIntensity(), "window");
    EXPECT_EQ(renderer->layers()->footprintCandle(), "full");
    EXPECT_FALSE(renderer->layers()->footprintNumbers());
    const auto layers = applied.data["layers"].toObject();
    EXPECT_FALSE(layers.contains("footprintSource"));
    EXPECT_EQ(layers["footprintFill"], "length");
    EXPECT_EQ(layers["footprintIntensity"], "window");
    EXPECT_EQ(layers["footprintNumbers"], false);
    const auto state = AgentApi::stateJson(MainWindowSymbolLifecyclePeer::state(window));
    EXPECT_EQ(state["data"].toObject()["layers"].toObject()["footprintFill"], "length");
    EXPECT_EQ(state["data"].toObject()["layers"].toObject()["footprintIntensity"], "window");
    const auto settings = AgentApi::validateControl({"POST", "/api/v1/heatmap/settings", {},
        R"({"footprintFill":"both","persist":false})"}, std::nullopt);
    ASSERT_EQ(settings.status, 200);
    const auto changed = MainWindowSymbolLifecyclePeer::applyHeatmapSettings(window, settings.body);
    ASSERT_EQ(changed.status, 200);
    EXPECT_EQ(changed.data["settings"].toObject()["footprintFill"], "both");
    EXPECT_EQ(renderer->layers()->footprintFill(), "both");
    const auto reset = AgentApi::validateControl({"POST", "/api/v1/layers", {},
        R"({"footprintFill":"brightness","footprintIntensity":"bar","footprintCandle":"spine","footprintNumbers":true})"}, std::nullopt);
    ASSERT_EQ(reset.status, 200);
    ASSERT_EQ(MainWindowSymbolLifecyclePeer::applyLayers(window, reset.body).status, 200);
    EXPECT_EQ(renderer->layers()->footprintFill(), "brightness");
}

TEST_F(MainWindowCandleViewport, CvdEnableResetAndSessionChangesRefreshTheFlowAnchor) {
    const auto restoreLabelPx = pinAxisLabelPx();
    const auto before = DisplayTime::instance().zoneId();
    const auto cleanup = qScopeGuard([&] { DisplayTime::instance().setZone(before); });
    MainWindowGPU window;
    auto* renderer = MainWindowSymbolLifecyclePeer::renderer(window);
    ASSERT_TRUE(renderer);
    auto source = std::make_unique<CandleViewportSource>();
    auto* captured = source.get();
    auto original = MainWindowSymbolLifecyclePeer::replaceSource(window, std::move(source));
    const auto restore = qScopeGuard([&] { MainWindowSymbolLifecyclePeer::replaceSource(window, std::move(original)); });
    MainWindowSymbolLifecyclePeer::historyReady(window);
    chartRoot(renderer)->setSize({1000, 600});
    renderer->view()->setAutoPriceScale(false); renderer->view()->enableAutoScroll(false);
    renderer->view()->setTimeframe(60000);
    constexpr int64_t hour = 3600000, day = 1800000000000LL / 86400000 * 86400000;
    renderer->view()->setViewport(day + 14 * hour, day + 17 * hour, 100, 200);
    ASSERT_FALSE(captured->flowRequests.empty());
    EXPECT_EQ(captured->flowRequests.back().anchor, -1);
    // Flow covers the drawn window: whole pixels about 15:30, 12 s each (5 px per 1m column).
    const auto expectDrawnWindow = [&](int plotPx) {
        EXPECT_EQ(renderer->width(), plotPx);
        ASSERT_FALSE(captured->flowRequests.empty());
        const auto& request = captured->flowRequests.back();
        EXPECT_EQ(request.start, day + 15 * hour + hour / 2 - plotPx / 2 * 12000);
        EXPECT_EQ(request.end, request.start + plotPx * 12000);
    };
    renderer->layers()->setFootprintEnabled(true); QCoreApplication::sendPostedEvents(&window, QEvent::MetaCall);
    ASSERT_FALSE(captured->flowRequests.empty()); EXPECT_TRUE(captured->flowRequests.back().rows);
    captured->flowRequests.clear();
    renderer->layers()->setFootprintEnabled(false); QCoreApplication::sendPostedEvents(&window, QEvent::MetaCall);
    ASSERT_FALSE(captured->flowRequests.empty()); EXPECT_FALSE(captured->flowRequests.back().rows);
    // The view's own request came before its prices had fitted the column (56 to 55 px).
    expectDrawnWindow(945);
    const auto originalWindow = captured->flowRequests.back();
    DisplayTime::instance().setZone("UTC");
    renderer->layers()->setCvdReset("visible");
    captured->flowRequests.clear();
    renderer->layers()->setCvdStripPx(96); QCoreApplication::sendPostedEvents(&window, QEvent::MetaCall);
    ASSERT_FALSE(captured->flowRequests.empty()); EXPECT_EQ(captured->flowRequests.back().anchor, -1);
    expectDrawnWindow(944); // the CVD values' 56 px column
    renderer->layers()->setCvdReset("day"); QCoreApplication::sendPostedEvents(&window, QEvent::MetaCall);
    EXPECT_EQ(captured->flowRequests.back().anchor, day);
    // Session follows the market profile session: day (default), week from Monday, month.
    renderer->layers()->setCvdReset("session"); QCoreApplication::sendPostedEvents(&window, QEvent::MetaCall);
    EXPECT_EQ(captured->flowRequests.back().anchor, day);
    captured->flowRequests.clear(); renderer->candles()->profiles.setSession("week");
    QCoreApplication::sendPostedEvents(&window, QEvent::MetaCall);
    ASSERT_FALSE(captured->flowRequests.empty()); EXPECT_EQ(captured->flowRequests.back().anchor, day - 4 * 24 * hour);
    captured->flowRequests.clear(); renderer->candles()->profiles.setSession("month");
    QCoreApplication::sendPostedEvents(&window, QEvent::MetaCall);
    ASSERT_FALSE(captured->flowRequests.empty()); EXPECT_EQ(captured->flowRequests.back().anchor, day - 14 * 24 * hour);
    renderer->layers()->setCvdStripPx(0); QCoreApplication::sendPostedEvents(&window, QEvent::MetaCall);
    EXPECT_EQ(captured->flowRequests.back().anchor, -1);
    expectDrawnWindow(945); // the pane's room is given back, and the window with it
    EXPECT_EQ(captured->flowRequests.back().start, originalWindow.start);
    EXPECT_EQ(captured->flowRequests.back().end, originalWindow.end);
}

// Native integration: the CPU preference tests cannot construct the window/header.
using MainWindowTimeframeMemory = IsolatedMainWindowSettings;
TEST_F(MainWindowTimeframeMemory, UnservedSavedTimeframeFallsBackInHeaderAndChart) {
    const auto previous = GuiConfigStore::instance().serverConfig();
    const auto restoreConfig = qScopeGuard([&] { GuiConfigStore::instance().setServerConfig(previous); });
    ServerConfig config;
    config.chart.defaultTimeframeMs = 60000;
    config.chart.servedTimeframesMs = {100, 60000};
    GuiConfigStore::instance().setServerConfig(config);
    QSettings settings(QSettings::defaultFormat(), QSettings::UserScope, "Sentinel", "SentinelTerminal");
    settings.setValue("heatmap/main/timeframeMs", 100);
    settings.sync();
    MainWindowGPU window;
    auto* renderer = MainWindowSymbolLifecyclePeer::renderer(window);
    auto* dock = window.findChild<ChartDock*>();
    ASSERT_TRUE(renderer && dock && dock->header());
    EXPECT_EQ(renderer->view()->getCurrentTimeframe(), 100);
    EXPECT_EQ(dock->header()->timeframeMs(), 100);
    config.chart.servedTimeframesMs = {60000};
    GuiConfigStore::instance().setServerConfig(config);
    EXPECT_EQ(renderer->view()->getCurrentTimeframe(), 60000);
    EXPECT_EQ(dock->header()->timeframeMs(), 60000);
    EXPECT_FALSE(settings.contains("heatmap/main/timeframeMs"));
}
