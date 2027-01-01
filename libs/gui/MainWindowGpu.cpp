#include <QQuickView>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QMenuBar>
#include <QMenu>
#include <QAction>
#include <QShortcut>
#include <QInputDialog>
#include <QCloseEvent>
#include <QClipboard>
#include <QGuiApplication>
#include <QShowEvent>
#include <QWindowStateChangeEvent>
#include <QStatusBar>
#include <QPainter>
#include <QDateTime>
#include "ChartModeController.h"
#include "MainWindowGpu.h"
#include "datasources/EventReplayFeed.hpp"
#include "models/ChartInstrument.hpp"
#include "widgets/ResearchProcess.hpp"
#include "drawing/DrawingEditor.hpp"
#include "mainwindow/ChartAgentPort.hpp"
#include "chart/shell/TpoStyleStore.hpp"
#include "UnifiedGridRenderer.h"
#include "SentinelLogging.hpp"
#include "widgets/ChartDock.hpp"
#include "widgets/StatusBar.hpp"
#include "widgets/SecFilingDock.hpp"
#include "widgets/CopenetFeedDock.hpp"
#include "widgets/HeaderStripModel.hpp"
#include "widgets/HeatmapSettingsDialog.hpp"
#include "widgets/HeatmapTelemetryDock.hpp"
#include "mainwindow/HeatmapChartControls.hpp"
#include "widgets/WatchlistDock.hpp"
#include "widgets/PortfolioDock.hpp"
#include "widgets/StockChartDock.hpp"
#include "widgets/OrderBookDock.hpp"
#include "widgets/PaperTradingDock.hpp"
#include "widgets/FontSettingsDialog.hpp"
#include "render/AlgoOverlayRenderer.hpp"
#include "render/PaperTradeOverlayModel.hpp"
#include "widgets/LayoutManager.hpp"
#include "widgets/ServiceLocator.hpp"
#include "PerformanceMonitor.hpp"
#include "mainwindow/DockFactory.h"
#include "config/AgentHostMode.hpp"
#include "mainwindow/QmlSceneController.h"
#include "mainwindow/LayoutOrchestrator.h"
#include "mainwindow/MainChartPreferences.hpp"
#include "mainwindow/LiveTickChart.hpp"
#include "models/ChartTimeframes.hpp"
#include "chart/core/ExecutionAxis.hpp"
#include "mainwindow/DockVisibilityController.hpp"
#include "mainwindow/MenuBuilder.h"
#include "mainwindow/ShortcutBinder.h"
#include "mainwindow/OfflineReplay.hpp"
#include "render/heatmap/HeatmapDataService.hpp"
#include "render/heatmap/HeatmapGpuLayer.hpp"
#include "protocol/SentinelStreamClientTransport.hpp"
#include "datasources/RemoteGridDataSource.hpp"
#include "models/MarketHealth.hpp"
#include "TradeInputManager.hpp"
#include "config/GuiConfigStore.hpp"
#include "themes/ThemeBridge.hpp"
#include "themes/ThemeManager.hpp"
#include "themes/ThemePalette.hpp"
#include <QQmlContext>
#include <QMetaObject>
#include <QDir>
#include <QTimer>
#include <QPushButton>
#include <QGroupBox>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QApplication>
#include <QTabWidget>
#include <algorithm>
#include <cmath>

namespace {
std::function<MarketHealth::ChartFacts()> chartHealthProvider(UnifiedGridRenderer *renderer, MarketHealth *health) {
    QPointer<UnifiedGridRenderer> chart = renderer;
    QPointer<MarketHealth> model = health;
    return [chart, model] {
        MarketHealth::ChartFacts facts;
        if (!chart || !model || model->activeSymbol().isEmpty() || !chart->layers()->heatmapEnabled()) return facts;
        const auto *layer = chart->gpuHeatmapLayer();
        if (!layer || !layer->active() || !layer->controller()) return facts;
        facts.symbol = model->activeSymbol();
        facts.coverage = "Viewport history coverage unknown";
        const auto snapshot = layer->snapshot();
        if (QString::fromStdString(layer->symbol()) != facts.symbol || !snapshot
            || snapshot->symbol.empty()) return facts;
        if (snapshot->symbol != layer->symbol() || snapshot->tfMs != layer->tfMs()) {
            facts.coverage += "; current symbol/timeframe snapshot unavailable";
            return facts;
        }
        QStringList reasons;
        const QString indicator = !layer->densitySuspended() ? layer->resolutionIndicator() : QString{};
        if (!indicator.isEmpty()) {
            facts.partial = true;
            reasons << indicator;
        }
        if (!snapshot->refused.empty()) {
            facts.partial = true;
            reasons << "Heatmap spans refused by the CPU capacity limit";
        }
        facts.reason = reasons.join("; ");
        // Tile atoms are untagged and stored individually, with frames advancing
        // at prepare entry. Neither frame delays nor matching snapshot serial/
        // version can establish a coherent current report. Holding/loading and
        // renderer partial/unavailable therefore remain unknown, including
        // loading hatches that can represent denied or terminally failed work.
        // Snapshot availability and tile completeness do not prove coverage.
        return facts;
    };
}
}

MainWindowGPU::MainWindowGPU(QWidget* parent, int symbolSwitchTimeoutMs, std::unique_ptr<EquityFeed> replayFeed)
    : MainWindowGPU(parent, symbolSwitchTimeoutMs, std::move(replayFeed), {}, {}) {}

MainWindowGPU::MainWindowGPU(QWidget* parent, int symbolSwitchTimeoutMs, std::unique_ptr<EquityFeed> replayFeed,
                             std::unique_ptr<IGridDataSource> source, LiveExecutionFeed::Clock clock)
    : QMainWindow(parent), m_replay(replayFeed != nullptr), m_dataSource(std::move(source)) {
    setupAgentApiFacade();
    const auto& clientConfig = GuiConfigStore::instance().clientConfig();
    m_heatmapSettings = std::make_unique<heatmap::HeatmapSettingsModel>(m_heatmapSettingsStore, "main",
                                                                         clientConfig.heatmap, nullptr,
                                                                         AgentHostMode::active());
    m_heatmapControls = new HeatmapChartControls(m_heatmapSettings.get(), this);
    if (!m_dataSource) {
        auto remote = std::make_unique<RemoteGridDataSource>(
            QString::fromStdString(clientConfig.server.host),
            QString::fromStdString(clientConfig.server.port),
            QString::fromStdString(clientConfig.server.caFile));
        // Attach BEFORE connect: the adapter learns connection state only from the
        // signal, and subscribe immediately pushes availability. No chart/controller
        // is created here.
        m_heatmapDataService = std::make_unique<heatmap::HeatmapDataService>(
            [client = remote->streamClient()](QObject *) {
                return new protocol::SentinelStreamClientTransport(*client);
            }, m_heatmapSettings->budgets());
        remote->marketHealth()->observeHeatmapFetcher(m_heatmapDataService->fetcher());
        // Budgets tab: the process tiers apply to the live service at once.
        m_heatmapSettings->setBudgetSink([this](const heatmap::HeatmapBudgets &budgets) {
            return m_heatmapDataService && m_heatmapDataService->setBudgets(budgets);
        });
        m_dataSource = std::move(remote);
    }
    m_equities = std::make_unique<EquitySelection>(m_replay ? std::move(replayFeed) : makeEquityFeed());
    m_equities->loading = [this](bool wait) { if (m_header) m_header->setWaiting(wait); };
    m_equities->received = [this] { m_agentApi->candlesReceived(); };
    m_equities->showStatus = [this](const QString& text) { if (m_header) m_header->setEquityStatus(text); };
    ServiceLocator::registerDataSource(m_dataSource.get());
    SymbolSwitchController::Sink symbolSink;
    symbolSink.connected = [this] { return m_connected; };
    symbolSink.currentSymbol = [this]() -> const QString& { return instrument::marketSymbol(m_currentSymbol); };
    symbolSink.setCurrentSymbol = [this](const QString& symbol) { m_currentSymbol = symbol; };
    symbolSink.showMessage = [this](const QString& message) { statusBar()->showMessage(message); };
    symbolSink.clearMessage = [this] { statusBar()->clearMessage(); };
    symbolSink.inputText = [this](const QString& symbol) {
        if (m_header) m_header->setSymbolText(instrument::candlesOnly(m_currentSymbol)
            ? instrument::marketSymbol(m_currentSymbol) : symbol);
    };
    symbolSink.chartSwitchState = [this](const QString& held, const QString& pending,
                                        const QString& failed, const QString& reason) {
        if (m_watchlistDock) m_watchlistDock->setChartSwitchState(held, pending, failed, reason);
        syncLiveIntervals();
    };
    // Resolve the current source on every call; tests and adapters may replace it.
    symbolSink.subscribe = [this](const QString& symbol) { if (m_dataSource) m_dataSource->subscribe(symbol); };
    symbolSink.unsubscribe = [this](const QString& symbol) { if (m_dataSource) m_dataSource->unsubscribe(symbol); };
    symbolSink.supersede = [this] { m_agentApi->supersede(); };
    symbolSink.complete = [this](const QString& symbol) { m_agentApi->complete(symbol); };
    symbolSink.fail = [this](const QString& symbol, const QString& code, const QString& message) {
        m_agentApi->fail(symbol, code, message);
    };
    symbolSink.activated = [this](const QString& symbol) {
        if (instrument::liveSeries(m_currentSymbol) && symbol == instrument::btc) {
            syncLiveIntervals();
            return;
        }
        propagateSymbolChange(symbol);
        if (m_header) m_header->setSymbolText(symbol);
        if (m_connected) requestConfiguredHistoryForSymbol(symbol);
    };
    symbolSink.configuredHistory = [this](const QString& symbol) {
        if (instrument::liveSeries(m_currentSymbol)) syncLiveIntervals();
        else requestConfiguredHistoryForSymbol(symbol);
    };
    m_symbolSwitch = std::make_unique<SymbolSwitchController>(std::move(symbolSink), symbolSwitchTimeoutMs);
    setupUI();
    if (m_qquickView) {
        m_qmlController = std::make_unique<QmlSceneController>(m_qquickView);
    }
    if (m_qmlController) {
        m_themeBridge = new ThemeBridge(this);
        m_themeBridge->applyTheme(ThemeManager::instance().currentTheme());
        m_qmlController->setThemeBridge(m_themeBridge);
        m_qmlController->setDataSource(m_dataSource.get());
        if (m_header) m_qmlController->setHeaderModel(m_header);
        m_qmlController->loadQmlSource();
        m_qmlController->verifyGpuAcceleration();
    }

    auto* configStore = &GuiConfigStore::instance();
    connect(configStore, &GuiConfigStore::serverConfigUpdated, this, [this](const ServerConfig& config) {
        m_serverConfigReady = true;
        if (instrument::liveSeries(m_currentSymbol) && m_header)
            m_header->setAvailableTimeframes(config.chart.servedTimeframesMs);
        if (instrument::candlesOnly(m_currentSymbol)) return;
        if (m_qmlController) {
            if (auto* renderer = m_qmlController->getUnifiedGridRenderer()) {
                renderer->applyServerConfig(config);
                if (m_header) {
                    m_header->setAvailableTimeframes(config.chart.servedTimeframesMs);
                    m_header->setTimeframeMs(renderer->view()->getCurrentTimeframe());
                }
            }
        }
        m_symbolSwitch->serverConfigUpdated(config.defaultSymbols);
        if (m_connected && m_symbolSwitch->subscribed()) {
            requestConfiguredHistoryForSymbol(m_currentSymbol);
        }
    });

    // Track render-thread frame work and chart interaction for telemetry and frame stats.
    if (m_qquickView) {
        PerformanceMonitor::instance().attachToWindow(m_qquickView);
    }

    m_modeController = new ChartModeController(this);
    if (m_qmlController) {
        m_qmlController->setChartModeController(m_modeController);
        // --agent-host: start on an allowlisted symbol, or on none (stay unsubscribed).
        const QString defaultSymbol = AgentHostMode::startupSymbol(QStringLiteral("BTC-USD"));
        m_qmlController->updateSymbolInContext(defaultSymbol);  // Default symbol
        m_currentSymbol = defaultSymbol;
    }
    m_modeController->setPrimaryField(ChartModeController::PrimaryField::Heatmap);
    m_modeController->setCandlesEnabled(true);
    m_dockVisibility = std::make_unique<DockVisibilityController>(this);
    m_layoutOrchestrator = std::make_unique<LayoutOrchestrator>(this, m_dockVisibility.get());
    for (const auto& [id, dock] : LayoutOrchestrator::apiDocks(getDockWidgets()))
        m_dockVisibility->add(id, dock);
    m_layoutOrchestrator->setHeatmapHooks(
        // Named workspaces only; the model ignores _last_session (INV-088). A
        // restore emits changed(): the chart, header, dialog and dock follow.
        [this](const QString &name) { m_heatmapSettings->saveLayout(name); },
        [this](const QString &name) {
            m_heatmapSettings->restoreLayout(name);
            // The dock's saved Qt state may disagree with showTelemetry: the setting wins.
            m_heatmapControls->requestTelemetryVisible(m_heatmapSettings->settings().showTelemetry);
        });
    // Defer arrangeDefaultLayout() until after show: resizeDocks() fails at default 640x480.
    m_menuBuilder = std::make_unique<MenuBuilder>(this);
    m_shortcutBinder = std::make_unique<ShortcutBinder>(this);
    setupMenuBar();
    setupShortcuts();
    
    setupConnections();
    if (m_qmlController) {
        if (auto* renderer = m_qmlController->getUnifiedGridRenderer()) {
            if (!m_replay && m_header) {
                m_liveTicks = std::make_unique<LiveTickChart>(renderer->view()->controller(), *m_header, std::move(clock));
                m_liveTicks->setPointer([renderer] { return renderer->view()->readout().pointedPosition(); });
                connect(m_liveTicks.get(), &LiveTickChart::received, this, [this](bool priced) {
                    if (priced) m_agentApi->candlesReceived();
                    else m_agentApi->clearCandleReceipt();
                });
            }
            connect(renderer->view(), &chart::ChartViewQml::timeframeChanged, this, [this]() {
                m_agentApi->timeframeChanged();
                requestCandleHistoryForSymbol(m_currentSymbol);
            });
            connect(renderer->layers(), &chart::LayerVisibility::cvdHistoryChanged, this, [this]() {
                requestCandleHistoryForSymbol(m_currentSymbol);
            }, Qt::QueuedConnection);
            connect(renderer->layers(), &chart::LayerVisibility::layerVisibilityChanged, this, [this]() {
                requestCandleHistoryForSymbol(m_currentSymbol);
            }, Qt::QueuedConnection);
            connect(renderer->view(), &chart::ChartViewQml::viewportChanged, this, [this]() {
                requestCandleHistoryForSymbol(m_currentSymbol);
            });
        }
    }
    setWindowProperties();
    m_agentApi->setupGuiApiServer();
    // Register serverConfigUpdated and the other GUI consumers before starting
    // the client too. A hello/setTimeframe may still precede chunk availability;
    // it must not synchronously construct a GPU layer from availability (S6b).
    if (m_replay) startReplay();
    else if (auto* remote = dynamic_cast<RemoteGridDataSource*>(m_dataSource.get())) remote->connectToServer();
    
    if (!validateComponents()) {
        sLog_Error("Component validation failed, app may not function: qmlController="
                   << (m_qmlController != nullptr)
                   << " qmlValid=" << (m_qmlController && m_qmlController->isValid())
                   << " renderer=" << (m_qmlController && m_qmlController->getUnifiedGridRenderer())
                   << " dataSource=" << (m_dataSource != nullptr));
        QMessageBox::critical(this, "Initialization Error", "Failed to initialize core components. Check logs.");
    }
}

void MainWindowGPU::startReplay() {
    if (m_header) m_header->searchProvider = [](const QString&) { return QtFuture::makeReadyValueFuture(QVariantList{}); };
    if (!subscribeSymbol(kEventReplaySymbol)) sLog_Error("event replay: instrument refused symbol=" << kEventReplaySymbol);
    statusBar()->showMessage("No server connection"); // a symbol switch clears the message
}

// Detach the chart from HeatmapDataService while both still exist; clear service
// callbacks before their controllers die. QWidget destroys child docks later.
MainWindowGPU::~MainWindowGPU() {
    // Close HTTP and destroy its callbacks before any context dependency is dismantled.
    m_agentApi->stopServer();
    // Stop timers first, but retain subscription facts: detaching the chart can
    // synchronously emit viewport changes that query history readiness.
    m_symbolSwitch->stopTimers();
    if (m_liveTicks) m_liveTicks->stop();
    if (auto *remote = dynamic_cast<RemoteGridDataSource *>(m_dataSource.get())) {
        remote->marketHealth()->setChartProvider({});
        remote->marketHealth()->observeHeatmapFetcher(nullptr);
    }
    // Members (the heatmap data service) die before the base QWidget deletes the
    // docks and the chart: detach the chart's GPU layer while both are alive.
    if (auto* renderer = m_qmlController ? m_qmlController->getUnifiedGridRenderer() : nullptr)
        renderer->setHeatmapService(nullptr);
    // The controls point at the settings model (a member): end them first.
    delete m_heatmapControls;
    m_heatmapControls = nullptr;
    // No sink survives into member or QObject child-dock destruction.
    m_symbolSwitch.reset();
}

void MainWindowGPU::setupUI() {
    setUpdatesEnabled(false);
    setTabPosition(Qt::AllDockWidgetAreas, QTabWidget::North);
    DockFactory dockFactory(this);
    auto docks = dockFactory.createDocks();
    m_heatmapDock = docks.heatmapDock;
    m_statusBar = docks.statusBar;
    if (m_heatmapDock) m_header = m_heatmapDock->header();
    m_secDock = docks.secDock;
    m_copenetDock = docks.copenetDock;
    m_watchlistDock = docks.watchlistDock;
    auto* portfolioDock = new PortfolioDock(this);
    m_portfolioDock = portfolioDock;
    addDockWidget(Qt::RightDockWidgetArea, portfolioDock);
    portfolioDock->hide();
    connect(portfolioDock, &PortfolioDock::symbolSelected, this, &MainWindowGPU::onAssetSymbolSelected);
    m_stockChartDock = docks.stockChartDock;
    m_orderBookDock = docks.orderBookDock;
    m_paperTradingDock = new PaperTradingDock(this);
    if (!m_replay) m_paperTradingDock->setDataSource(m_dataSource.get());
    m_heatmapTelemetryDock = new HeatmapTelemetryDock(this);
    // In a dock area from the start (a _last_session restore that predates the dock
    // leaves it there); shown by the showTelemetry setting (HeatmapChartControls).
    addDockWidget(Qt::RightDockWidgetArea, m_heatmapTelemetryDock);
    m_heatmapTelemetryDock->hide();
    m_heatmapControls->setTelemetryDock(m_heatmapTelemetryDock);
    if (m_replay) {
        // No feed: its connection state and book age would say nothing about the replay.
        m_statusBar->setOffline(instrument::providerSymbol(kEventReplaySymbol), QStringLiteral("Offline BTC replay"));
    } else if (auto *remote = dynamic_cast<RemoteGridDataSource *>(m_dataSource.get())) {
        auto *health = remote->marketHealth();
        m_statusBar->setMarketHealth(health);
        m_heatmapTelemetryDock->setMarketHealth(health);
        connect(this, &MainWindowGPU::symbolChanged, health, &MarketHealth::setActiveSymbol);
    }
    if (m_watchlistDock) {
        m_watchlistDock->setCryptoAvailability({}, false, "No authoritative runtime market catalog; presets are navigation suggestions");
        syncWatchlistChartState();
        connect(m_watchlistDock, &WatchlistDock::symbolSelected,
                this, &MainWindowGPU::onAssetSymbolSelected);
    }
    
    m_qquickView = m_heatmapDock->qquickView();
    m_qmlContainer = m_heatmapDock->qmlContainer();
    if (m_qquickView) {
    }
    
    // Add status bar to main window
    // Temporary messages must not hide the market context.
    statusBar()->addPermanentWidget(m_statusBar, 1);
    connect(statusBar(), &QStatusBar::messageChanged, m_statusBar, &StatusBar::setMessage);
    m_statusBar->setMessage(statusBar()->currentMessage());
    statusBar()->setStyleSheet(theme::themed("QStatusBar { background-color: @surface; border-top: 1px solid @divider; }"));
    connect(this, &MainWindowGPU::symbolChanged, m_secDock, [this](const QString& key) {
        m_secDock->onSymbolChanged(instrument::providerSymbol(key));
    });
    connect(this, &MainWindowGPU::symbolChanged, m_heatmapDock, &ChartDock::onSymbolChanged);
    if (m_orderBookDock) {
        connect(this, &MainWindowGPU::symbolChanged, m_orderBookDock, &OrderBookDock::onSymbolChanged);
        connect(m_heatmapControls, &HeatmapChartControls::heatmapTickShown, m_orderBookDock, &OrderBookDock::setHeatmapTick);
    }
    if (m_paperTradingDock) {
        connect(this, &MainWindowGPU::symbolChanged, m_paperTradingDock, [this](const QString& symbol) {
            if (symbol == instrument::marketSymbol(m_currentSymbol)) m_paperTradingDock->setSymbol(symbol);
        }, Qt::QueuedConnection);
    }
    if (m_header) {
        connect(m_header, &HeaderStripModel::primaryFieldRequested, this, [this](int field) {
            if (m_modeController) {
                m_modeController->setPrimaryField(field);
            }
        });
        connect(m_header, &HeaderStripModel::heatmapToggled, this, [this](bool enabled) {
            if (!m_qmlController) return;
            if (auto* renderer = m_qmlController->getUnifiedGridRenderer()) {
                renderer->layers()->setHeatmapEnabled(enabled);
            }
        });
        connect(m_header, &HeaderStripModel::footprintToggled, this, [this](bool enabled) {
            if (!m_qmlController) return;
            if (auto* renderer = m_qmlController->getUnifiedGridRenderer()) {
                renderer->layers()->setFootprintEnabled(enabled);
            }
        });
        connect(m_header, &HeaderStripModel::candlesToggled, this, [this](bool enabled) {
            if (m_modeController) {
                m_modeController->setCandlesEnabled(enabled);
            }
        });
        // Candle style, the tick selector, the liquidity range and the profile menus go
        // through the chart settings model and renderer (HeatmapChartControls::setHeader).
        connect(m_header, &HeaderStripModel::symbolSubmitted, this, &MainWindowGPU::onSubscribe);
        m_heatmapControls->setHeader(m_header);
        connect(m_header, &HeaderStripModel::liquidityRangeSettingsRequested, this, [this]() {
            if (auto* dialog = openHeatmapSettingsDialog()) {
                dialog->selectSection("Heatmap");
                dialog->activateWindow();
            }
        });
        connect(m_header, &HeaderStripModel::quickSearchRequested, this, [this]() {
            m_heatmapDock->show();
            m_heatmapDock->raise();
            m_qmlContainer->setFocus(Qt::ShortcutFocusReason);
            m_header->openSearch();
        });
        connect(m_header, &HeaderStripModel::layoutsRequested, m_header, &HeaderStripModel::showLayoutsMenu);
        connect(m_header, &HeaderStripModel::fullscreenToggled, this, [this]() {
            if (isFullScreen()) {
                if (m_wasMaximizedBeforeFullscreen) showMaximized();
                else showNormal();
            } else {
                m_wasMaximizedBeforeFullscreen = isMaximized();
                showFullScreen();
            }
        });
        connect(m_header, &HeaderStripModel::screenshotRequested, this, [this] {
            // A replay launched from Tools isolates its settings via AgentHostMode.
            // Explicit agent hosts stay file-only, even when replaying.
            const auto args = QCoreApplication::arguments();
            const bool toolsReplay = m_replay && args.contains(kOfflineBtcReplayFlag) && !args.contains("--agent-host");
            const bool manual = (!AgentHostMode::active() || toolsReplay) && !AgentApi::InputDispatcher::deliveringInput();
            saveChartScreenshot(manual ? ScreenshotTarget::FileAndClipboard : ScreenshotTarget::File);
        });
        // The chart settings menu (gear): the actions this window owns.
        HeatmapChartControls::MenuHooks hooks;
        hooks.openSettings = [this](const QString& tab) {
            if (auto* dialog = openHeatmapSettingsDialog()) {
                dialog->selectSection(tab);
                dialog->activateWindow();
            }
        };
        hooks.screenshot = [this]() { saveChartScreenshot(); };
        hooks.saveLayout = [this]() { onSaveLayout(); };
        hooks.restoreLayout = [this]() { onRestoreLayout(); };
        hooks.resetLayout = [this]() { onResetLayout(); };
        hooks.fontSettings = [this]() { onOpenFontSettings(); };
        m_heatmapControls->setMenuHooks(std::move(hooks));
        connect(m_header, &HeaderStripModel::intervalSelected, this, &MainWindowGPU::selectInterval);
    }
    
    setUpdatesEnabled(true);
}

// The header camera and the chart menu: the chart's own scene-graph grab (never
// screen pixels) into the configured screenshot directory.
QString MainWindowGPU::saveChartScreenshot(ScreenshotTarget target) {
    QQuickView* view = m_heatmapDock ? m_heatmapDock->qquickView() : nullptr;
    if (!view || !view->isVisible()) {
        sLog_Warning("Chart screenshot skipped: the chart is not visible");
        return {};
    }
    const auto& clientConfig = GuiConfigStore::instance().clientConfig();
    QString dirPath = qEnvironmentVariable("SENTINEL_GUI_SCREENSHOT_DIR");
    if (dirPath.isEmpty()) dirPath = QString::fromStdString(clientConfig.gui.screenshotDir);
    if (dirPath.isEmpty()) dirPath = QDir::currentPath() + "/screenshots";
    QDir dir(dirPath);
    const QImage image = view->grabWindow();
    const QString path = dir.filePath(QDateTime::currentDateTimeUtc().toString("yyyyMMdd_HHmmss_zzz") + "_chart_" +
                                      instrument::marketSymbol(m_currentSymbol) + ".png");
    if (image.isNull() || !dir.mkpath(".") || !image.save(path, "PNG")) {
        sLog_Warning("Chart screenshot failed: path=" << path);
        return {};
    }
    sLog_App("Saved chart screenshot to " << path);
    if (target == ScreenshotTarget::FileAndClipboard) {
        QGuiApplication::clipboard()->setImage(image);
        statusBar()->showMessage("Screenshot saved and copied: " + path, 5000);
    } else {
        statusBar()->showMessage("Screenshot saved: " + path, 5000);
    }
    return path;
}

HeatmapSettingsDialog* MainWindowGPU::openHeatmapSettingsDialog() {
    auto* renderer = m_qmlController ? m_qmlController->getUnifiedGridRenderer() : nullptr;
    if (!renderer) return nullptr;
    if (!m_heatmapSettingsDialog) {
        m_heatmapSettingsDialog = new HeatmapSettingsDialog(m_heatmapSettings.get(), renderer, this);
        m_heatmapSettingsDialog->setTpoDefaults(GuiConfigStore::instance().clientConfig().tpo);
        m_heatmapControls->setDialog(m_heatmapSettingsDialog);
    } else {
        m_heatmapSettingsDialog->setRenderer(renderer);
        m_heatmapSettingsDialog->refreshFromModel();
    }
    m_heatmapSettingsDialog->show();
    m_heatmapSettingsDialog->raise();
    return m_heatmapSettingsDialog;
}

void MainWindowGPU::setWindowProperties() {
    setWindowTitle(m_replay ? "Offline BTC replay - Sentinel" : "Sentinel - GPU Trading Terminal");
    setWindowState(Qt::WindowMaximized);
}

void MainWindowGPU::setupConnections() {
    connectMarketDataSignals();
    if (m_paperTradingDock) {
        connect(m_dataSource.get(), &IGridDataSource::tradeReceived,
                m_paperTradingDock, &PaperTradingDock::onTradeReceived, Qt::QueuedConnection);
        connect(m_dataSource.get(), &IGridDataSource::orderUpdated,
                m_paperTradingDock, &PaperTradingDock::onOrderUpdated, Qt::QueuedConnection);
        connect(m_dataSource.get(), &IGridDataSource::positionUpdated,
                m_paperTradingDock, &PaperTradingDock::onPositionUpdated, Qt::QueuedConnection);
        connect(m_dataSource.get(), &IGridDataSource::algoOrderEventReceived,
                m_paperTradingDock, &PaperTradingDock::onAlgoOrderEvent, Qt::QueuedConnection);
        connect(m_dataSource.get(), &IGridDataSource::pnlSnapshotReceived,
                m_paperTradingDock, &PaperTradingDock::onPnlSnapshot, Qt::QueuedConnection);
    }

    if (m_qquickView && m_qquickView->rootObject()) {
        if (auto* overlay = m_qquickView->rootObject()->findChild<AlgoOverlayRenderer*>("algoOverlayRenderer")) {
            connect(m_dataSource.get(), &IGridDataSource::algoOrderEventReceived,
                    overlay, &AlgoOverlayRenderer::onAlgoOrderEvent, Qt::QueuedConnection);
            connect(m_dataSource.get(), &IGridDataSource::tradingSnapshotReceived,
                    overlay, &AlgoOverlayRenderer::onTradingSnapshot, Qt::QueuedConnection);
        }
        if (auto* overlayModel = m_qquickView->rootObject()->findChild<PaperTradeOverlayModel*>("paperTradeOverlayModel")) {
            connect(m_dataSource.get(), &IGridDataSource::tradeReceived,
                    overlayModel, &PaperTradeOverlayModel::onTradeReceived, Qt::QueuedConnection);
            connect(m_dataSource.get(), &IGridDataSource::orderUpdated,
                    overlayModel, &PaperTradeOverlayModel::onOrderUpdated, Qt::QueuedConnection);
            connect(m_dataSource.get(), &IGridDataSource::positionUpdated,
                    overlayModel, &PaperTradeOverlayModel::onPositionUpdated, Qt::QueuedConnection);
            connect(m_dataSource.get(), &IGridDataSource::riskOrderUpdated,
                    overlayModel, &PaperTradeOverlayModel::onRiskOrderUpdated, Qt::QueuedConnection);
            connect(m_dataSource.get(), &IGridDataSource::tradingSnapshotReceived,
                    overlayModel, &PaperTradeOverlayModel::onTradingSnapshot, Qt::QueuedConnection);
            connect(overlayModel, &PaperTradeOverlayModel::applyAttachedRiskRequested,
                    this,
                    [this](bool hasTakeProfit, double takeProfitPrice, bool hasStopLoss, double stopLossPrice) {
                        if (!m_dataSource || m_currentSymbol.isEmpty() || instrument::candlesOnly(m_currentSymbol)) {
                            return;
                        }
                        trading::TradeCommand cmd;
                        cmd.commandId = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
                        cmd.action = trading::TradeAction::SetAttachedRisk;
                        cmd.symbol = m_currentSymbol.toStdString();
                        cmd.timestamp = QDateTime::currentMSecsSinceEpoch();
                        cmd.hasTakeProfit = hasTakeProfit;
                        cmd.takeProfitPrice = takeProfitPrice;
                        cmd.hasStopLoss = hasStopLoss;
                        cmd.stopLossPrice = stopLossPrice;
                        // Check the chart at the GUI intent and again on queued delivery.
                        QMetaObject::invokeMethod(this, [this, product = m_currentSymbol, cmd = std::move(cmd)] {
                            if (m_dataSource && m_currentSymbol == product) m_dataSource->sendTradeCommand(cmd);
                        }, Qt::QueuedConnection);
                    });
        }
    }
}

void MainWindowGPU::setupAgentApiFacade() {
    AgentApiFacade::Context context;
    context.window = this;
    context.renderer = [this] { return m_qmlController ? m_qmlController->getUnifiedGridRenderer() : nullptr; };
    context.dataSource = [this] { return m_dataSource.get(); };
    context.currentSymbol = [this] { return m_currentSymbol; };
    context.connected = [this] { return m_connected; };
    context.serverConfigReady = [this] { return m_serverConfigReady; };
    context.symbolSwitch = [this] { return m_symbolSwitch.get(); };
    context.heatmapSettings = [this] { return m_heatmapSettings.get(); };
    context.heatmapDataService = [this] { return m_heatmapDataService.get(); };
    context.heatmapControls = [this] { return m_heatmapControls; };
    context.heatmapDock = [this] { return m_heatmapDock; };
    context.stockChartDock = [this] { return m_stockChartDock; };
    context.statusBar = [this] { return m_statusBar; };
    context.heatmapTelemetryDock = [this] { return m_heatmapTelemetryDock; };
    context.qmlContainer = [this] { return m_qmlContainer; };
    context.qquickView = [this] { return m_qquickView; };
    context.docks = [this] { return LayoutOrchestrator::apiDocks(getDockWidgets()); };
    context.docksSnapshot = [this] { return m_dockVisibility->snapshot(); };
    context.applyDocks = [this](const QJsonObject& visible, const QString& focus, bool persist) {
        return m_dockVisibility->apply(visible, focus, persist);
    };
    context.openSettingsDialog = [this] { return openHeatmapSettingsDialog(); };
    context.selectSymbol = [this](const QString& symbol) { return subscribeSymbol(symbol); };
    context.selectTimeframe = [this](qint64 ms) { selectTimeframe(ms); };
    context.candlesEnabled = [this]() -> std::optional<bool> {
        return m_modeController ? std::optional<bool>(m_modeController->candlesEnabled()) : std::nullopt;
    };
    context.setCandlesEnabled = [this](bool enabled) {
        if (m_modeController) m_modeController->setCandlesEnabled(enabled);
    };
    context.setLayerEnabled = [this](const QString& layer, bool enabled) {
        m_qmlController->getUnifiedGridRenderer()->layers()->setLayerEnabled(layer.toStdString(), enabled);
    };
    m_agentApi = std::make_unique<AgentApiFacade>(std::move(context));
}

void MainWindowGPU::onAssetSymbolSelected(const QString& symbol, const QString& assetType) {
    if ((assetType == QLatin1String("crypto") || assetType == QLatin1String("stock")) && m_header) {
        subscribeSymbol(assetType == "stock" ? "EQ:" + symbol : symbol);
    }
}

void MainWindowGPU::onSubscribe() {
    const QString symbol = m_header ? m_header->symbol().trimmed().toUpper() : QString();
    const QString key = ResearchProcess::isEquityTicker(symbol) ? "EQ:" + symbol : symbol;
    if (!subscribeSymbol(key)) {
        m_header->setSymbolText(instrument::marketSymbol(m_currentSymbol));
        if (m_replay) return; // the status bar says what a replay serves
        if (m_symbolSwitch->failureSymbol() == key && !m_symbolSwitch->failureReason().isEmpty()) return;
        sLog_App("ui: subscribe rejected, invalid symbol=" << symbol);
        QMessageBox::warning(this, "Invalid Input", "Enter an equity ticker like AAPL or a pair like BTC-USD.");
    }
}

bool MainWindowGPU::subscribeSymbol(const QString& symbol) {
    if (m_replay ? symbol != kEventReplaySymbol : instrument::executionAxis(symbol)) {
        statusBar()->showMessage(m_replay ? QStringLiteral("Offline replay serves only BTC-USD tick candles")
                                          : QStringLiteral("Tick candles: use Tools > Open Offline BTC Tick Replay"));
        return false;
    }
    const bool retry = instrument::candlesOnly(symbol) && symbol == m_currentSymbol;
    if (!m_symbolSwitch->subscribeSymbol(symbol)) return false;
    if (retry) m_equities->retry();
    return true;
}

void MainWindowGPU::syncWatchlistChartState() {
    m_symbolSwitch->syncWatchlistChartState();
}

bool MainWindowGPU::liveTicksAllowed() const {
    return m_liveTicks && m_symbolSwitch->confirmedMain(instrument::btc) &&
           AgentHostMode::symbolAllowed(instrument::btc);
}

void MainWindowGPU::syncLiveIntervals() {
    if (!m_header || !m_liveTicks || m_switchingChart) return;
    const bool held = liveTicksAllowed();
    const bool active = instrument::liveSeries(m_currentSymbol);
    m_header->setLiveIntervals(held, active ? m_liveTicks->ticks() : 0, active && m_liveTicks->volume());
    if (active && m_connected && !m_symbolSwitch->subscribed()) m_liveTicks->revoke();
    if (held && active) {
        auto* renderer = m_qmlController->getUnifiedGridRenderer();
        if (renderer) m_liveTicks->reconfirm(m_dataSource.get(), qobject_cast<CandleSeriesBuffer*>(renderer->candleBuffer()));
    }
}

void MainWindowGPU::selectInterval(ChartInterval interval) {
    using Kind = ChartInterval::Kind;
    if (interval.kind == Kind::LiveTicks || interval.kind == Kind::LiveVolume) {
        // Both are local views of the one confirmed BTC-USD lease. A change
        // between them retunes the same feed and never touches a subscription.
        const bool volume = interval.kind == Kind::LiveVolume;
        if (!liveTicksAllowed() || !(volume ? interval.value == ChartInterval::oneBtc
                                            : ChartInterval::liveSize(interval.value))) return;
        auto* renderer = m_qmlController->getUnifiedGridRenderer();
        if (!renderer) return;
        auto* buffer = qobject_cast<CandleSeriesBuffer*>(renderer->candleBuffer());
        const auto selection = volume ? LiveTickChart::Selection::oneBtc()
                                      : LiveTickChart::Selection::everyTicks(uint32_t(interval.value));
        if (!m_liveTicks->select(m_dataSource.get(), buffer, selection)) return;
        if (m_currentSymbol != m_liveTicks->key()) propagateSymbolChange(m_liveTicks->key());
        syncLiveIntervals();
    } else if (interval.kind == Kind::Replay) {
        constexpr auto allowed = chart::ExecutionAxis::kCandleSizes;
        if (m_replay && std::count(allowed.begin(), allowed.end(), interval.value))
            selectTimeframe(chart::ExecutionAxis::interval(interval.value));
    } else if (!m_replay) {
        if (instrument::liveSeries(m_currentSymbol)) {
            if (!std::count(std::begin(chartheader::kTimeframesMs), std::end(chartheader::kTimeframesMs), interval.value) ||
                !m_header->timeframeAvailable(interval.value)) return;
            propagateSymbolChange(instrument::btc);
        }
        selectTimeframe(interval.value);
    }
}

void MainWindowGPU::selectTimeframe(qint64 ms) {
    if (instrument::liveSeries(m_currentSymbol)) return;
    auto* renderer = m_qmlController ? m_qmlController->getUnifiedGridRenderer() : nullptr;
    if (!renderer) return;
    sLog_App("ui: timeframe selected tfMs=" << ms << " symbol=" << m_currentSymbol);
    if (instrument::candlesOnly(m_currentSymbol)) {
        const auto intervals = m_equities->feed->intervals();
        if (std::find(intervals.begin(), intervals.end(), ms) == intervals.end()) return;
        m_equities->choices.insert(m_currentSymbol, ms);
        renderer->view()->controller().setTimeframe(ms);
    } else if (!mainchart::selectTimeframe(m_heatmapSettings->store(), renderer->view()->controller(), ms)) return;

    if (m_header) m_header->setTimeframeMs(ms);
    if (instrument::candlesOnly(m_currentSymbol) || (m_connected && m_symbolSwitch->subscribed())) requestCandleHistoryForSymbol(m_currentSymbol);
}

void MainWindowGPU::propagateSymbolChange(const QString& symbol) {
    if (m_currentSymbol != symbol) {
        m_agentApi->selectionChanged();
    }
    const bool wasEquity = instrument::candlesOnly(m_currentSymbol);
    const bool equity = instrument::candlesOnly(symbol);
    const bool ticks = instrument::liveSeries(symbol); // a trade ID grid or the 1 BTC groups
    const bool wasTicks = instrument::liveSeries(m_currentSymbol);
    const bool leavingTicks = wasTicks && !ticks;
    const bool heldProduct = leavingTicks && symbol == instrument::marketSymbol(m_currentSymbol);
    m_switchingChart = true;
    if (leavingTicks) {
        m_liveTicks->stop();
        m_header->setLiveIntervals(false, 0);
    }
    if (ticks) {
        m_dataSource->setCandleHistoryViewport({}, 0, 0, 0);
        m_dataSource->subscribeFlowLive({}, 0);
        m_equities->select({}, 0, nullptr);
    }
    m_currentSymbol = symbol;
    if (m_qmlController) m_qmlController->updateSymbolInContext(symbol);
    if (!equity && m_header) m_header->setEquityStatus({});
    m_dockVisibility->maskBook(equity);
    if (m_paperTradingDock) m_paperTradingDock->setEnabled(!equity);
    if (m_qmlController) {
        if (auto* renderer = m_qmlController->getUnifiedGridRenderer()) {
            renderer->layers()->setCandlesOnly(equity);
            renderer->setActiveSymbol(symbol);
            if (equity || wasEquity) {
                auto& view = renderer->view()->controller();
                const auto& config = GuiConfigStore::instance().serverConfig();
                if (ticks) {
                    // Between two local series the clock interval to return to is already saved.
                    if (!wasTicks) m_equities->pairInterval = view.session().timeframeMs;
                    m_liveTicks->enter();
                    m_header->setSymbolText(instrument::btc);
                } else if (equity) {
                    if (leavingTicks) view.livePlacement().leaveLiveSeries();
                    if (!wasEquity) m_equities->pairInterval = view.session().timeframeMs;
                    const auto allowed = m_equities->feed->intervals();
                    const bool daily = std::count(allowed.begin(), allowed.end(), 86400000) > 0;
                    const qint64 fallback = daily ? 86400000 : allowed.front();
                    const auto saved = m_equities->choices.value(symbol, fallback);
                    view.setTimeframe(std::count(allowed.begin(), allowed.end(), saved) ? saved : fallback);
                } else {
                    view.setTimeframe(m_equities->pairInterval);
                    if (m_serverConfigReady) renderer->applyServerConfig(config);
                    view.livePlacement().returnFromLiveSeries(heldProduct); // at the pair's final timeframe
                }
                if (m_header && !ticks) {
                    if (instrument::executionAxis(symbol)) m_header->setSymbolText(symbol); // names the intervals
                    m_header->setAvailableTimeframes(equity ? m_equities->feed->intervals() : config.chart.servedTimeframesMs, equity);
                    m_header->setTimeframeMs(view.session().timeframeMs);
                }
            }
        }
    }
    m_switchingChart = false;
    syncLiveIntervals();
    requestCandleHistoryForSymbol(symbol);
    emit symbolChanged(instrument::marketSymbol(symbol));
    if (ticks || leavingTicks)
        if (auto* remote = dynamic_cast<RemoteGridDataSource*>(m_dataSource.get()))
            remote->marketHealth()->refreshChartState();
}

bool MainWindowGPU::canRequestConfiguredHistoryForSymbol(const QString& symbol) const {
    return m_connected && m_symbolSwitch->subscribed() && m_serverConfigReady && m_dataSource &&
           !symbol.isEmpty() && symbol == m_currentSymbol;
}

void MainWindowGPU::requestConfiguredHistoryForSymbol(const QString& symbol) {
    if (!canRequestConfiguredHistoryForSymbol(symbol)) {
        return;
    }
    requestCandleHistoryForSymbol(symbol);
}

void MainWindowGPU::requestCandleHistoryForSymbol(const QString& symbol) {
    auto* renderer = m_qmlController ? m_qmlController->getUnifiedGridRenderer() : nullptr;
    if (m_switchingChart || !renderer || !m_dataSource || instrument::liveSeries(symbol)) return;
    const int64_t tfMs = renderer->view()->getCurrentTimeframe();
    if (instrument::candlesOnly(symbol)) {
        m_dataSource->setCandleHistoryViewport({}, tfMs, 0, 0);
        m_dataSource->subscribeFlowLive({}, 0);
        if (tfMs >= 1000)
            m_equities->select(symbol, tfMs, qobject_cast<CandleSeriesBuffer*>(renderer->candleBuffer()));
        return;
    }
    m_equities->select({}, 0, nullptr);
    const bool ready = canRequestConfiguredHistoryForSymbol(symbol);
    // Selection is updated even before readiness/viewport initialization, so a
    // queued reply from the previous selection can never enter the new series.
    m_dataSource->setCandleHistoryViewport(symbol, tfMs,
        ready ? renderer->view()->getVisibleTimeStart() : 0,
        ready ? renderer->view()->getVisibleTimeEnd() : 0);
    // Sub-second charts consume 1 s flow; there is no sub-second flow protocol.
    const int64_t flowTf = std::max<int64_t>(1000, tfMs);
    m_dataSource->subscribeFlowLive(ready ? symbol : QString{}, flowTf);
    const auto [flowFrom, flowTo] = renderer->agentPort().flowViewWindow();
    if (ready) m_dataSource->setFlowViewport(symbol, flowTf, flowFrom, flowTo,
        renderer->agentPort().cvdHistoryAnchor(flowFrom, flowTf),
        renderer->layers()->footprintEnabled());
}

void MainWindowGPU::closeEvent(QCloseEvent* event) {
    m_dockVisibility->restoreBeforeSessionSave();
    m_layoutOrchestrator->saveLayout("_last_session");
    QMainWindow::closeEvent(event);
}

void MainWindowGPU::changeEvent(QEvent* event) {
    QMainWindow::changeEvent(event);
    if (event->type() == QEvent::WindowStateChange) {
        const auto oldState = static_cast<QWindowStateChangeEvent *>(event)->oldState();
        if (isFullScreen() && !(oldState & Qt::WindowFullScreen))
            m_wasMaximizedBeforeFullscreen = oldState & Qt::WindowMaximized;
        if (m_header) m_header->setFullscreen(isFullScreen());
    }
}

void MainWindowGPU::showEvent(QShowEvent* event) {
    QMainWindow::showEvent(event);

    if (m_firstShow) {
        m_firstShow = false;

        if (const auto screen = QApplication::primaryScreen()) {
            setGeometry(screen->availableGeometry());
        }

        if (windowState() != Qt::WindowMaximized) {
            showMaximized();
        }

        QTimer::singleShot(50, this, [this]() {
            m_dockVisibility->maskBook(false);
            if (!m_layoutOrchestrator->restoreLayout(getDockWidgets(), "_last_session")) {
                m_layoutOrchestrator->arrangeDefaultLayout(getDockWidgets());
            }
            m_dockVisibility->restore();
            m_dockVisibility->maskBook(instrument::candlesOnly(m_currentSymbol));
        });
    }
}

void MainWindowGPU::setupMenuBar() {
    MenuBuilder::DockWidgets docks;
    docks.heatmapDock = m_heatmapDock;
    docks.secDock = m_secDock;
    docks.copenetDock = m_copenetDock;
    docks.watchlistDock = m_watchlistDock;
    docks.portfolioDock = m_portfolioDock;
    docks.stockChartDock = m_stockChartDock;
    docks.orderBookDock = m_orderBookDock;
    docks.paperTradingDock = m_paperTradingDock;
    docks.heatmapTelemetryDock = m_heatmapTelemetryDock;

    MenuBuilder::Callbacks callbacks;
    callbacks.saveLayout = [this]() { onSaveLayout(); };
    callbacks.restoreLayout = [this]() { onRestoreLayout(); };
    callbacks.resetLayout = [this]() { onResetLayout(); };
    callbacks.openSecFilingViewer = [this]() { onOpenSecFilingViewer(); };
    callbacks.openFontSettings = [this]() { onOpenFontSettings(); };
    callbacks.toggleSidePanel = [this]() { toggleSidePanel(); };
    if (!m_replay) {
        m_offlineReplay = std::make_unique<OfflineReplayLauncher>(this);
        callbacks.openOfflineReplay = [this]() { m_offlineReplay->open(); };
    }
    m_menuBuilder->setChartDock(m_heatmapDock);

    m_menuBuilder->buildMenus(docks, callbacks);
}

void MainWindowGPU::setupShortcuts() {
    ShortcutBinder::Callbacks callbacks;
    callbacks.saveLayout = [this]() { onSaveLayout(); };
    callbacks.restoreLayout = [this]() { onRestoreLayout(); };
    callbacks.resetLayout = [this]() { onResetLayout(); };
    
    ShortcutBinder::DockWidgets docks;
    docks.heatmapDock = m_heatmapDock;
    docks.secDock = m_secDock;
    
    m_shortcutBinder->bindShortcuts(callbacks, docks);
}


void MainWindowGPU::connectMarketDataSignals() {
    if (!m_qmlController) {
        sLog_Error("Cannot connect signals: QML controller not initialized");
        return;
    }
    auto unifiedGridRenderer = m_qmlController->getUnifiedGridRenderer();
    if (!m_dataSource || !unifiedGridRenderer) {
        sLog_Error("Cannot connect signals: missing components dataSource=" << (m_dataSource != nullptr)
                   << " renderer=" << (unifiedGridRenderer != nullptr));
        return;
    }

    unifiedGridRenderer->agentPort().bindFlowSource(*m_dataSource);
    if (auto* drawings=qobject_cast<chart::DrawingEditor*>(unifiedGridRenderer->view()->drawings()))
        drawings->bindFlowSource(*m_dataSource);
    const auto& configStore = GuiConfigStore::instance();
    m_serverConfigReady = configStore.hasServerConfig();
    mainchart::restoreTimeframe(m_heatmapSettings->store(), unifiedGridRenderer->view()->controller(),
                                *unifiedGridRenderer->candles());
    mainchart::bindPrimaryLayers(m_heatmapSettings->store(), *m_modeController, *unifiedGridRenderer->layers(), this);
    mainchart::bindSimpleLayers(m_heatmapSettings->store(), *m_modeController, *unifiedGridRenderer->layers(), this);
    if (m_header) {
        const auto& serverConfig = configStore.serverConfig();
        if (m_serverConfigReady) unifiedGridRenderer->applyServerConfig(serverConfig);
        if (m_serverConfigReady) {
            m_header->setAvailableTimeframes(serverConfig.chart.servedTimeframesMs);
        }
        m_header->setTimeframeMs(unifiedGridRenderer->view()->getCurrentTimeframe());
        sLog_App("Chart timeframe init: rendererTfMs=" << unifiedGridRenderer->view()->getCurrentTimeframe());
        auto* header = m_header;
        header->setLayerToggleStates(unifiedGridRenderer->layers()->heatmapEnabled(),
                                      unifiedGridRenderer->layers()->footprintEnabled());
        connect(unifiedGridRenderer->layers(),
                &chart::LayerVisibility::layerVisibilityChanged,
                this,
                [header, unifiedGridRenderer]() {
                    header->setLayerToggleStates(unifiedGridRenderer->layers()->heatmapEnabled(),
                                                  unifiedGridRenderer->layers()->footprintEnabled());
                },
                Qt::QueuedConnection);
    }

    if (m_modeController && m_header) {
        // Candles toggled elsewhere (the Agent API layers route) show on the header too.
        connect(m_modeController, &ChartModeController::candlesEnabledChanged, m_header,
                &HeaderStripModel::setCandlesChecked);
        m_header->setCandlesChecked(m_modeController->candlesEnabled());
        connect(m_modeController, &ChartModeController::primaryFieldChanged, m_header,
                &HeaderStripModel::setPrimaryField, Qt::UniqueConnection);
        m_header->setPrimaryField(m_modeController->primaryField());
    }
    unifiedGridRenderer->tpo()->setStyleStore(std::make_shared<chart::TpoStyleStore>());
    unifiedGridRenderer->applyClientConfig(GuiConfigStore::instance().clientConfig());
    if (GuiConfigStore::instance().hasServerConfig()) {
        unifiedGridRenderer->applyServerConfig(GuiConfigStore::instance().serverConfig());
    }
    
    unifiedGridRenderer->setActiveSymbol(m_currentSymbol);
    // S6b: the GPU heatmap layer shares the process service (attached before the
    // stream client connected, INV-088).
    unifiedGridRenderer->setHeatmapService(m_heatmapDataService.get());
    if (auto *remote = dynamic_cast<RemoteGridDataSource *>(m_dataSource.get()))
        remote->marketHealth()->setChartProvider(chartHealthProvider(unifiedGridRenderer, remote->marketHealth()));
    // S6c: the controls apply the tick memory and settings, then keep the
    // chart, header, dialog and telemetry dock on the settings model.
    m_heatmapControls->setRenderer(unifiedGridRenderer);
    
    // Trade connection (simplified, assume UnifiedGridRenderer has a slot)
    connect(m_dataSource.get(), &IGridDataSource::tradeReceived,
            unifiedGridRenderer, &UnifiedGridRenderer::onTradeReceived, Qt::QueuedConnection);
    
    connect(m_dataSource.get(), &IGridDataSource::tradeReceived, this,
            [this](const Trade& trade) {
                m_agentApi->tradeReceived(trade);
            });
    connect(m_dataSource.get(), &IGridDataSource::liveOrderBookUpdated, this,
            [this](const QString& symbol, const std::vector<BookDelta>& deltas) {
                if (symbol != m_currentSymbol) return;
                if (!deltas.empty()) m_agentApi->bookReceived();
                auto* renderer = m_qmlController ? m_qmlController->getUnifiedGridRenderer() : nullptr;
                // The chart takes the global top on every update and bins rows only while its ladder is on.
                if (renderer) renderer->setLiveBook(m_dataSource->getDirectLiveOrderBook(symbol.toStdString()));
            });
    if (auto* remote = dynamic_cast<RemoteGridDataSource*>(m_dataSource.get())) {
        connect(remote->streamClient(), &SentinelStreamClient::candleBarUpdateReceived, this,
                [this](const QString& symbol, int64_t, int64_t, int64_t, const SentinelStreamClient::CandleBar&) {
                    if (symbol == m_currentSymbol) m_agentApi->candlesReceived();
                });
        connect(remote->streamClient(), &SentinelStreamClient::candleBarClosedReceived, this,
                [this](const QString& symbol, int64_t, int64_t, int64_t, const SentinelStreamClient::CandleBar&) {
                    if (symbol == m_currentSymbol) m_agentApi->candlesReceived();
                });
    }

    connect(m_dataSource.get(), &IGridDataSource::connectionStatusChanged,
            this, &MainWindowGPU::onConnectionStatusChanged);
    connect(m_dataSource.get(), &IGridDataSource::subscriptionAcknowledged, this,
            [this](const QString& symbol) {
                m_symbolSwitch->subscriptionAcknowledged(symbol);
            });
    connect(m_dataSource.get(), &IGridDataSource::subscriptionRefused, this,
            [this](const QString& symbol, int cap, const QString& message) {
                m_symbolSwitch->subscriptionRefused(symbol, cap, message);
            });
    connect(m_dataSource.get(), &IGridDataSource::errorOccurred,
            this, [this](const QString& error) {
                sLog_Warning("DataSource error: error=" << error << " symbol=" << m_currentSymbol
                             << " connected=" << m_connected);
            });
    connect(m_dataSource.get(), &IGridDataSource::bookSnapshotStaleChanged,
            this, [this](const QString& symbol, bool stale) {
                if (symbol != m_currentSymbol) return;
                const QString message = QStringLiteral("Order book stale: %1 (waiting for a fresh snapshot)").arg(symbol);
                if (stale) statusBar()->showMessage(message);
                else if (statusBar()->currentMessage() == message) statusBar()->clearMessage();
            });
}

void MainWindowGPU::onConnectionStatusChanged(bool connected) {
    const bool wasConnected = m_connected;
    sLog_Data("Server connection status: connected=" << connected << " wasConnected=" << m_connected
              << " symbol=" << m_currentSymbol << " userSubscribed=" << m_symbolSwitch->subscribed());
    if (m_statusBar) {
        if (connected) {
            m_statusBar->setConnectionStatus(true);
        } else {
            // Show "Connecting..." immediately on disconnect — we always attempt reconnect.
            m_statusBar->setConnectionConnecting();
        }
    }
    m_agentApi->connectionChanged(connected);
    m_connected = connected;
    if (!connected) m_serverConfigReady = false;
    m_symbolSwitch->onConnectionStatusChanged(connected, wasConnected);
}

bool MainWindowGPU::validateComponents() {
    if (!m_qmlController || !m_qmlController->isValid()) return false;
    if (!m_qmlController->getUnifiedGridRenderer()) return false;
    if (!m_dataSource) return false;
    return true;
}

void MainWindowGPU::resetLayoutToDefault() {
    m_layoutOrchestrator->resetLayoutToDefault(getDockWidgets());
}


void MainWindowGPU::onSaveLayout() {
    bool ok;
    QString name = QInputDialog::getText(this, "Save Layout", "Layout name:",
                                        QLineEdit::Normal, "", &ok);
    if (ok && !name.isEmpty()) {
        m_layoutOrchestrator->saveLayout(name);
    }
}

void MainWindowGPU::onRestoreLayout() {
    QStringList layouts = LayoutManager::availableLayouts();
    if (layouts.isEmpty()) {
        QMessageBox::information(this, "No Layouts", "No saved layouts found.");
        return;
    }

    bool ok;
    QString selected = QInputDialog::getItem(this, "Restore Layout", "Select layout:",
                                            layouts, 0, false, &ok);
    if (ok && !selected.isEmpty()) {
        if (!m_layoutOrchestrator->restoreLayout(getDockWidgets(), selected)) {
            QMessageBox::warning(this, "Restore Failed",
                                "Failed to restore layout. Using default arrangement.");
        }
    }
}

void MainWindowGPU::onResetLayout() {
    resetLayoutToDefault();
}

void MainWindowGPU::onOpenSecFilingViewer() {
    if (m_secDock && !m_secDock->isVisible()) {
        m_secDock->show();
        m_secDock->raise();
    }
}

void MainWindowGPU::onOpenFontSettings() {
    if (!m_fontDialog) {
        m_fontDialog = new FontSettingsDialog(this);
    }
    m_fontDialog->show();
    m_fontDialog->raise();
    m_fontDialog->activateWindow();
}


LayoutOrchestrator::DockWidgets MainWindowGPU::getDockWidgets() const {
    LayoutOrchestrator::DockWidgets docks;
    docks.heatmapDock = m_heatmapDock;
    docks.secDock = m_secDock;
    docks.copenetDock = m_copenetDock;
    docks.watchlistDock = m_watchlistDock;
    docks.portfolioDock = m_portfolioDock;
    docks.stockChartDock = m_stockChartDock;
    docks.orderBookDock = m_orderBookDock;
    docks.paperTradingDock = m_paperTradingDock;
    docks.heatmapTelemetryDock = m_heatmapTelemetryDock;
    docks.heatmapTelemetryVisible = m_heatmapSettings && m_heatmapSettings->settings().showTelemetry;
    return docks;
}

void MainWindowGPU::toggleSidePanel() {
    // Hide every visible right-area dock, or restore exactly the ones that were hidden.
    if (m_sidePanelHidden.isEmpty()) {
        for (auto* dock : findChildren<QDockWidget*>(QString(), Qt::FindDirectChildrenOnly)) {
            if (dockWidgetArea(dock) == Qt::RightDockWidgetArea && dock->isVisible() && !dock->isFloating()) {
                m_sidePanelHidden.push_back(dock);
                dock->hide();
            }
        }
        sLog_App("ui: side panel hidden docks=" << m_sidePanelHidden.size());
    } else {
        for (const auto& dock : std::as_const(m_sidePanelHidden))
            if (dock) dock->show();
        sLog_App("ui: side panel restored docks=" << m_sidePanelHidden.size());
        m_sidePanelHidden.clear();
    }
}
