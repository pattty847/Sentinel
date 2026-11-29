#include <QQuickView>
#include <QLabel>
#include <QDoubleSpinBox>
#include <QLineEdit>
#include <QMessageBox>
#include <QMenuBar>
#include <QMenu>
#include <QAction>
#include <QShortcut>
#include <QInputDialog>
#include <QCloseEvent>
#include <QShowEvent>
#include <QWindowStateChangeEvent>
#include <QStatusBar>
#include <QPainter>
#include <QDateTime>
#include "ChartModeController.h"
#include "MainWindowGpu.h"
#include "mainwindow/ChartAgentPort.hpp"
#include "chart/shell/TpoStyleStore.hpp"
#include "UnifiedGridRenderer.h"
#include "render/DataProcessor.hpp"
#include "SentinelLogging.hpp"
#include "widgets/ChartDock.hpp"
#include "widgets/StatusBar.hpp"
#include "widgets/SecFilingDock.hpp"
#include "widgets/CopenetFeedDock.hpp"
#include "widgets/TopToolbar.hpp"
#include "widgets/HeatmapSettingsDialog.hpp"
#include "widgets/HeatmapTelemetryDock.hpp"
#include "mainwindow/HeatmapChartControls.hpp"
#include "widgets/WatchlistDock.hpp"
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
#include "mainwindow/DockVisibilityController.hpp"
#include "mainwindow/MenuBuilder.h"
#include "mainwindow/ShortcutBinder.h"
#include "render/heatmap/HeatmapDataService.hpp"
#include "render/heatmap/HeatmapGpuLayer.hpp"
#include "protocol/SentinelStreamClientTransport.hpp"
#include "datasources/RemoteGridDataSource.hpp"
#include "models/MarketHealth.hpp"
#include "TradeInputManager.hpp"
#include "config/GuiConfigStore.hpp"
#include "themes/ThemeBridge.hpp"
#include "themes/ThemeManager.hpp"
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
        const QString indicator = layer->resolutionIndicator();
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

void setLiquidityRangeUnits(HeatmapSettingsDialog *dialog, const QString &symbol) {
    const QString baseUnit = symbol.section('-', 0, 0);
    for (const char *name : {"sensitivityMin", "sensitivityMax"}) {
        if (auto *spin = dialog->findChild<QDoubleSpinBox *>(name)) {
            spin->setSuffix(QStringLiteral(" %1").arg(baseUnit));
            spin->setAccessibleDescription(QStringLiteral("Base-asset size per heatmap cell, in %1; independent of label currency").arg(baseUnit));
        }
    }
}
}

MainWindowGPU::MainWindowGPU(QWidget* parent, int symbolSwitchTimeoutMs)
    : QMainWindow(parent) {
    setupAgentApiFacade();
    const auto& clientConfig = GuiConfigStore::instance().clientConfig();
    auto remote = std::make_unique<RemoteGridDataSource>(
        QString::fromStdString(clientConfig.server.host),
        QString::fromStdString(clientConfig.server.port),
        QString::fromStdString(clientConfig.server.caFile));
    m_heatmapSettings = std::make_unique<heatmap::HeatmapSettingsModel>(m_heatmapSettingsStore, "main",
                                                                         clientConfig.heatmap);
    m_heatmapControls = new HeatmapChartControls(m_heatmapSettings.get(), this);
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
    ServiceLocator::registerDataSource(m_dataSource.get());
    SymbolSwitchController::Sink symbolSink;
    symbolSink.connected = [this] { return m_connected; };
    symbolSink.currentSymbol = [this]() -> const QString& { return m_currentSymbol; };
    symbolSink.setCurrentSymbol = [this](const QString& symbol) { m_currentSymbol = symbol; };
    symbolSink.showMessage = [this](const QString& message) { statusBar()->showMessage(message); };
    symbolSink.clearMessage = [this] { statusBar()->clearMessage(); };
    symbolSink.inputText = [this](const QString& symbol) { if (m_symbolInput) m_symbolInput->setText(symbol); };
    symbolSink.chartSwitchState = [this](const QString& held, const QString& pending,
                                        const QString& failed, const QString& reason) {
        if (m_watchlistDock) m_watchlistDock->setChartSwitchState(held, pending, failed, reason);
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
        if (m_qmlController) m_qmlController->updateSymbolInContext(symbol);
        propagateSymbolChange(symbol);
        if (m_symbolInput) m_symbolInput->setText(symbol);
        if (m_connected) {
            requestConfiguredHistoryForSymbol(symbol);
            requestTpoHistoryForSymbol(symbol);
        }
    };
    symbolSink.configuredHistory = [this](const QString& symbol) { requestConfiguredHistoryForSymbol(symbol); };
    symbolSink.tpoHistory = [this](const QString& symbol) { requestTpoHistoryForSymbol(symbol); };
    symbolSink.connectionControls = [this](bool connected) {
        if (m_subscribeButton) {
            m_subscribeButton->setText(connected ? "Subscribe" : "Connect");
            m_subscribeButton->setEnabled(true);
        }

        if (!connected) {
            m_tpoPager.cancel();  // replies to in-flight pages are gone; reconnect restarts
        }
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
        m_qmlController->loadQmlSource();
        m_qmlController->verifyGpuAcceleration();
    }

    auto* configStore = &GuiConfigStore::instance();
    connect(configStore, &GuiConfigStore::serverConfigUpdated, this, [this](const ServerConfig& config) {
        m_serverConfigReady = true;
        if (m_qmlController) {
            if (auto* renderer = m_qmlController->getUnifiedGridRenderer()) {
                renderer->applyServerConfig(config);
                if (m_heatmapDock && m_heatmapDock->toolbar()) {
                    m_heatmapDock->toolbar()->setAvailableTimeframes(config.chart.servedTimeframesMs);
                    m_heatmapDock->toolbar()->setTimeframeMs(renderer->view()->getCurrentTimeframe());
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
    m_layoutOrchestrator = std::make_unique<LayoutOrchestrator>(this);
    m_dockVisibility = std::make_unique<DockVisibilityController>(this);
    for (const auto& [id, dock] : LayoutOrchestrator::apiDocks(getDockWidgets()))
        m_dockVisibility->add(id, dock);
    m_layoutOrchestrator->setHeatmapHooks(
        // Named workspaces only; the model ignores _last_session (INV-088). A
        // restore emits changed(): the chart, toolbar, dialog and dock follow.
        [this](const QString &name) { m_heatmapSettings->saveLayout(name); },
        [this](const QString &name) {
            m_heatmapSettings->restoreLayout(name);
            // The dock's saved Qt state may disagree with showTelemetry: the setting wins.
            m_heatmapControls->requestTelemetryVisible(m_heatmapSettings->settings().showTelemetry);
        });
    // Defer arrangeDefaultLayout() until after show: resizeDocks() fails at default 640x480.
    m_menuBuilder = std::make_unique<MenuBuilder>(menuBar());
    m_shortcutBinder = std::make_unique<ShortcutBinder>(this);
    setupMenuBar();
    setupShortcuts();
    
    setupConnections();
    if (m_qmlController) {
        if (auto* renderer = m_qmlController->getUnifiedGridRenderer()) {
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
    static_cast<RemoteGridDataSource *>(m_dataSource.get())->connectToServer();
    
    if (!validateComponents()) {
        sLog_Error("Component validation failed, app may not function: qmlController="
                   << (m_qmlController != nullptr)
                   << " qmlValid=" << (m_qmlController && m_qmlController->isValid())
                   << " renderer=" << (m_qmlController && m_qmlController->getUnifiedGridRenderer())
                   << " dataSource=" << (m_dataSource != nullptr));
        QMessageBox::critical(this, "Initialization Error", "Failed to initialize core components. Check logs.");
    }
}

// Detach the chart from HeatmapDataService while both still exist; clear service
// callbacks before their controllers die. QWidget destroys child docks later.
MainWindowGPU::~MainWindowGPU() {
    // Close HTTP and destroy its callbacks before any context dependency is dismantled.
    m_agentApi->stopServer();
    // Stop timers first, but retain subscription facts: detaching the chart can
    // synchronously emit viewport changes that query history readiness.
    m_symbolSwitch->stopTimers();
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
    if (m_heatmapDock) {
        m_symbolInput = m_heatmapDock->symbolInput();
        m_subscribeButton = m_heatmapDock->subscribeButton();
    }
    m_secDock = docks.secDock;
    m_copenetDock = docks.copenetDock;
    m_watchlistDock = docks.watchlistDock;
    m_stockChartDock = docks.stockChartDock;
    m_orderBookDock = docks.orderBookDock;
    m_paperTradingDock = new PaperTradingDock(this);
    m_paperTradingDock->setDataSource(m_dataSource.get());
    m_heatmapTelemetryDock = new HeatmapTelemetryDock(this);
    // In a dock area from the start (a _last_session restore that predates the dock
    // leaves it there); shown by the showTelemetry setting (HeatmapChartControls).
    addDockWidget(Qt::RightDockWidgetArea, m_heatmapTelemetryDock);
    m_heatmapTelemetryDock->hide();
    m_heatmapControls->setTelemetryDock(m_heatmapTelemetryDock);
    if (auto *remote = dynamic_cast<RemoteGridDataSource *>(m_dataSource.get())) {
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
    auto symbolControls = dockFactory.getSymbolControls();
    m_symbolInput = symbolControls.symbolInput;
    m_subscribeButton = symbolControls.subscribeButton;
    
    // Add status bar to main window
    // Temporary messages must not hide the market context.
    statusBar()->addPermanentWidget(m_statusBar, 1);
    connect(statusBar(), &QStatusBar::messageChanged, m_statusBar, &StatusBar::setMessage);
    m_statusBar->setMessage(statusBar()->currentMessage());
    statusBar()->setStyleSheet("QStatusBar { background-color: #1e1e1e; border-top: 1px solid #333; }");
    connect(this, &MainWindowGPU::symbolChanged, m_secDock, &SecFilingDock::onSymbolChanged);
    connect(this, &MainWindowGPU::symbolChanged, m_heatmapDock, &ChartDock::onSymbolChanged);
    if (m_orderBookDock) {
        connect(this, &MainWindowGPU::symbolChanged, m_orderBookDock, &OrderBookDock::onSymbolChanged);
        connect(m_heatmapControls, &HeatmapChartControls::heatmapTickShown, m_orderBookDock, &OrderBookDock::setHeatmapTick);
    }
    if (m_paperTradingDock) {
        connect(this, &MainWindowGPU::symbolChanged, m_paperTradingDock, &PaperTradingDock::setSymbol, Qt::QueuedConnection);
    }
    if (m_heatmapDock && m_heatmapDock->toolbar()) {
        connect(m_heatmapDock->toolbar(), &TopToolbar::primaryFieldRequested, this, [this](int field) {
            if (m_modeController) {
                m_modeController->setPrimaryField(field);
            }
        });
        connect(m_heatmapDock->toolbar(), &TopToolbar::heatmapToggled, this, [this](bool enabled) {
            if (!m_qmlController) return;
            if (auto* renderer = m_qmlController->getUnifiedGridRenderer()) {
                renderer->layers()->setHeatmapEnabled(enabled);
            }
        });
        connect(m_heatmapDock->toolbar(), &TopToolbar::footprintToggled, this, [this](bool enabled) {
            if (!m_qmlController) return;
            if (auto* renderer = m_qmlController->getUnifiedGridRenderer()) {
                renderer->layers()->setFootprintEnabled(enabled);
            }
        });
        connect(m_heatmapDock->toolbar(), &TopToolbar::tpoToggled, this, [this](bool enabled) {
            if (!m_qmlController) return;
            if (auto* renderer = m_qmlController->getUnifiedGridRenderer()) {
                renderer->layers()->setTpoEnabled(enabled);
            }
            if (enabled && m_connected && m_symbolSwitch->subscribed()) {
                requestTpoHistoryForSymbol(m_currentSymbol);
            }
        });
        connect(m_heatmapDock->toolbar(), &TopToolbar::volumeProfileToggled, this, [this](bool enabled) {
            if (!m_qmlController) return;
            if (auto* renderer = m_qmlController->getUnifiedGridRenderer()) {
                renderer->layers()->setVolumeProfileEnabled(enabled);
            }
            if (enabled && m_connected && m_symbolSwitch->subscribed()) {
                requestTpoHistoryForSymbol(m_currentSymbol);
            }
        });
        connect(m_heatmapDock->toolbar(), &TopToolbar::candlesToggled, this, [this](bool enabled) {
            if (m_modeController) {
                m_modeController->setCandlesEnabled(enabled);
            }
        });
        // Label currency, labels on/off and the GPU range slider go through the
        // chart settings model (HeatmapChartControls::setToolbar).
        connect(m_heatmapDock->toolbar(), &TopToolbar::colorPresetSelected, this, [this](const QString& preset) {
            // The chart palette is a persisted chart setting (S6b).
            if (const auto error = m_heatmapSettings->apply({{"palettePreset", preset}}); !error.isEmpty())
                sLog_Warning("Palette preset rejected: " << preset << " " << error);
        });
        // Candle style: HeatmapChartControls (the toolbar combo and the chart menu).
        connect(m_heatmapDock->toolbar(), &TopToolbar::subscribeRequested, this, &MainWindowGPU::onSubscribe);
        // The tick selector (S6c) reads and writes the chart settings model.
        m_heatmapControls->setToolbar(m_heatmapDock->toolbar());
        connect(m_heatmapDock->toolbar(), &TopToolbar::settingsRequested, this, [this]() {
            if (auto* dialog = openHeatmapSettingsDialog()) dialog->activateWindow();
        });
        connect(m_heatmapDock->toolbar(), &TopToolbar::liquidityRangeSettingsRequested, this, [this]() {
            if (auto* dialog = openHeatmapSettingsDialog()) {
                for (int i = 0; i < dialog->tabs()->count(); ++i)
                    if (dialog->tabs()->tabText(i) == QLatin1String("Look")) dialog->tabs()->setCurrentIndex(i);
                dialog->activateWindow();
            }
        });
        connect(m_heatmapDock->toolbar(), &TopToolbar::quickSearchRequested, this, [this]() {
            if (!m_symbolInput) return;
            m_heatmapDock->show();
            m_heatmapDock->raise();
            m_symbolInput->setFocus(Qt::ShortcutFocusReason);
            m_symbolInput->selectAll();
        });
        connect(m_heatmapDock->toolbar(), &TopToolbar::layoutsRequested,
                m_heatmapDock->toolbar(), &TopToolbar::showLayoutsMenu);
        connect(m_heatmapDock->toolbar(), &TopToolbar::fullscreenToggled, this, [this]() {
            if (isFullScreen()) {
                if (m_wasMaximizedBeforeFullscreen) showMaximized();
                else showNormal();
            } else {
                m_wasMaximizedBeforeFullscreen = isMaximized();
                showFullScreen();
            }
        });
        connect(m_heatmapDock->toolbar(), &TopToolbar::screenshotRequested, this, [this]() { saveChartScreenshot(); });
        // The chart settings menu (gear): the actions this window owns.
        HeatmapChartControls::MenuHooks hooks;
        hooks.openSettings = [this](const QString& tab) {
            if (auto* dialog = openHeatmapSettingsDialog()) {
                for (int i = 0; i < dialog->tabs()->count(); ++i)
                    if (dialog->tabs()->tabText(i) == tab) dialog->tabs()->setCurrentIndex(i);
                dialog->activateWindow();
            }
        };
        hooks.screenshot = [this]() { saveChartScreenshot(); };
        hooks.saveLayout = [this]() { onSaveLayout(); };
        hooks.restoreLayout = [this]() { onRestoreLayout(); };
        hooks.resetLayout = [this]() { onResetLayout(); };
        hooks.fontSettings = [this]() { onOpenFontSettings(); };
        m_heatmapControls->setMenuHooks(std::move(hooks));
        connect(m_heatmapDock->toolbar(), &TopToolbar::timeframeSelected, this, [this](qlonglong ms) {
            selectTimeframe(static_cast<int>(ms));
        });
    }
    
    setUpdatesEnabled(true);
}

// The toolbar camera and the chart menu: the chart's own scene-graph grab (never
// screen pixels) into the configured screenshot directory.
QString MainWindowGPU::saveChartScreenshot() {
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
                                      m_currentSymbol + ".png");
    if (image.isNull() || !dir.mkpath(".") || !image.save(path, "PNG")) {
        sLog_Warning("Chart screenshot failed: path=" << path);
        return {};
    }
    sLog_App("Saved chart screenshot to " << path);
    statusBar()->showMessage("Screenshot saved: " + path, 5000);
    return path;
}

HeatmapSettingsDialog* MainWindowGPU::openHeatmapSettingsDialog() {
    auto* renderer = m_qmlController ? m_qmlController->getUnifiedGridRenderer() : nullptr;
    if (!renderer) return nullptr;
    if (!m_heatmapSettingsDialog) {
        m_heatmapSettingsDialog = new HeatmapSettingsDialog(m_heatmapSettings.get(), renderer, this);
        m_heatmapSettingsDialog->setTpoDefaults(GuiConfigStore::instance().clientConfig().tpo);
        m_heatmapControls->setDialog(m_heatmapSettingsDialog);
        connect(this, &MainWindowGPU::symbolChanged, m_heatmapSettingsDialog,
                [dialog = m_heatmapSettingsDialog](const QString &symbol) { setLiquidityRangeUnits(dialog, symbol); });
    } else {
        m_heatmapSettingsDialog->setRenderer(renderer);
        m_heatmapSettingsDialog->refreshFromModel();
    }
    m_heatmapSettingsDialog->show();
    setLiquidityRangeUnits(m_heatmapSettingsDialog, m_currentSymbol);
    m_heatmapSettingsDialog->raise();
    return m_heatmapSettingsDialog;
}

void MainWindowGPU::setWindowProperties() {
    setWindowTitle("Sentinel - GPU Trading Terminal");
    setWindowState(Qt::WindowMaximized);
}

void MainWindowGPU::setupConnections() {
    if (m_subscribeButton) {
        connect(m_subscribeButton, &QToolButton::clicked, this, &MainWindowGPU::onSubscribe);
    }
    if (m_symbolInput) {
        connect(m_symbolInput, &QLineEdit::returnPressed, this, [this]() {
            if (!m_symbolInput) return;
            m_symbolInput->setText(m_symbolInput->text().trimmed().toUpper());
            onSubscribe();
        });
    }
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
                        if (!m_dataSource || m_currentSymbol.isEmpty()) {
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
                        m_dataSource->sendTradeCommand(cmd);
                    },
                    Qt::QueuedConnection);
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
    context.selectTimeframe = [this](int ms) { selectTimeframe(ms); };
    context.requestTpoHistory = [this](const QString& symbol) { requestTpoHistoryForSymbol(symbol); };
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
    if (assetType == QLatin1String("crypto") && m_symbolInput) {
        m_symbolInput->setText(symbol);
        onSubscribe();
    } else if (assetType == QLatin1String("stock") && m_stockChartDock) {
        m_stockChartDock->show();
        m_stockChartDock->raise();
        m_stockChartDock->loadSymbol(symbol);
    }
}

void MainWindowGPU::onSubscribe() {
    QString symbol = m_symbolInput->text().trimmed().toUpper();
    if (!subscribeSymbol(symbol)) {
        if (m_symbolSwitch->failureSymbol() == symbol && !m_symbolSwitch->failureReason().isEmpty()) return;
        sLog_App("ui: subscribe rejected, invalid symbol=" << symbol);
        QMessageBox::warning(this, "Invalid Input", "Enter a valid symbol like BTC-USD.");
    }
}

bool MainWindowGPU::subscribeSymbol(const QString& symbol) {
    return m_symbolSwitch->subscribeSymbol(symbol);
}

void MainWindowGPU::syncWatchlistChartState() {
    m_symbolSwitch->syncWatchlistChartState();
}

void MainWindowGPU::selectTimeframe(int ms) {
    auto* renderer = m_qmlController ? m_qmlController->getUnifiedGridRenderer() : nullptr;
    if (!renderer) return;
    sLog_App("ui: timeframe selected tfMs=" << ms << " symbol=" << m_currentSymbol);
    renderer->view()->setTimeframe(ms);
    if (m_heatmapDock && m_heatmapDock->toolbar()) m_heatmapDock->toolbar()->setTimeframeMs(ms);
    if (m_connected && m_symbolSwitch->subscribed()) {
        requestCandleHistoryForSymbol(m_currentSymbol);
        if (m_modeController && (m_modeController->primaryField() == 2 || m_modeController->primaryField() == 3))
            requestTpoHistoryForSymbol(m_currentSymbol);
    }
}

void MainWindowGPU::propagateSymbolChange(const QString& symbol) {
    if (m_currentSymbol != symbol) {
        m_agentApi->selectionChanged();
    }
    m_currentSymbol = symbol;
    if (m_qmlController) {
        if (auto* renderer = m_qmlController->getUnifiedGridRenderer()) {
            renderer->setActiveSymbol(symbol);
        }
    }
    requestCandleHistoryForSymbol(symbol);
    emit symbolChanged(symbol);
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

void MainWindowGPU::requestTpoHistoryForSymbol(const QString& symbol) {
    if (!m_dataSource || symbol.isEmpty()) {
        return;
    }
    int64_t timeframeMs = 1800000;
    int sessionType = 4;
    int sessions = 5;
    if (m_qmlController) {
        if (auto* renderer = m_qmlController->getUnifiedGridRenderer()) {
            timeframeMs = renderer->tpo()->tpoTimeframeMs();
            sessionType = renderer->tpo()->tpoSessionType();
            sessions = renderer->tpo()->tpoSessions();
        }
    }
    timeframeMs = tpo::resolvePeriodMs(sessionType, timeframeMs);
    if (m_qmlController) {
        if (auto* renderer = m_qmlController->getUnifiedGridRenderer()) {
            if (auto* processor = renderer->getDataProcessor()) {
                QMetaObject::invokeMethod(processor, [processor, timeframeMs, sessionType] {
                    processor->setTpoSelection(timeframeMs, sessionType);
                }, Qt::QueuedConnection);
            }
        }
    }
    // Long sessions (W1, M1) arrive in pages of <= 7 days; pages are sent one at a
    // time (the server rejects more than eight queued overlay history requests).
    const int64_t nowMs = QDateTime::currentMSecsSinceEpoch();
    const auto pages = tpo::historyPages(sessionType, timeframeMs, nowMs, sessions,
                                         tpo::historyPageBudget(sessionType, timeframeMs, sessions));
    const tpo::HistoryPager::Selection selection{symbol.toStdString(), timeframeMs, sessionType, sessions};
    const bool running = m_tpoPager.busy();
    const auto first = m_tpoPager.start(selection, pages, nowMs);
    sLog_Data("TPO history: symbol=" << symbol << " tfMs=" << timeframeMs
              << " session=" << tpo::sessionTypeName(sessionType) << " sessions=" << sessions
              << " pages=" << pages.size()
              << (running && !first ? " (already paging this selection)" : "")
              << " generation=" << m_tpoPager.generation());
    sendTpoHistoryPage(first);
}

void MainWindowGPU::sendTpoHistoryPage(const std::optional<tpo::HistoryPager::Request>& request) {
    if (m_dataSource) {
        for (const auto& abandoned : m_tpoPager.takeAbandoned()) {
            sLog_Probe("tpo.history", "cancel id=" << abandoned.requestId);
            m_dataSource->cancelTpoHistory(QString::fromStdString(abandoned.symbol),
                                           QString::fromStdString(abandoned.requestId));
        }
    }
    if (!request || !m_dataSource) {
        if (m_tpoPagerTimer && !m_tpoPager.busy()) m_tpoPagerTimer->stop();
        return;
    }
    sLog_Probe("tpo.history", "send id=" << request->requestId << " end=" << request->endMs
               << " count=" << request->count << " pending=" << m_tpoPager.pending());
    m_dataSource->requestTpoHistory(QString::fromStdString(request->symbol), request->periodMs,
                                    request->sessionType, request->endMs, request->count,
                                    QString::fromStdString(request->requestId));
    if (!m_tpoPagerTimer) {
        m_tpoPagerTimer = new QTimer(this);
        m_tpoPagerTimer->setInterval(5000);
        connect(m_tpoPagerTimer, &QTimer::timeout, this, [this] {
            const auto next = m_tpoPager.onTick(QDateTime::currentMSecsSinceEpoch());
            if (next) sLog_Warning("TPO history page timed out; continuing with the next page");
            sendTpoHistoryPage(next);
        });
    }
    if (!m_tpoPagerTimer->isActive()) m_tpoPagerTimer->start();
}

void MainWindowGPU::requestCandleHistoryForSymbol(const QString& symbol) {
    auto* renderer = m_qmlController ? m_qmlController->getUnifiedGridRenderer() : nullptr;
    if (!renderer || !m_dataSource) return;
    const int64_t tfMs = renderer->view()->getCurrentTimeframe();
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
        if (m_heatmapDock && m_heatmapDock->toolbar())
            m_heatmapDock->toolbar()->setFullscreen(isFullScreen());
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
            if (!m_layoutOrchestrator->restoreLayout(getDockWidgets(), "_last_session")) {
                m_layoutOrchestrator->arrangeDefaultLayout(getDockWidgets());
            }
            m_dockVisibility->restore();
        });
    }
}

void MainWindowGPU::setupMenuBar() {
    MenuBuilder::DockWidgets docks;
    docks.heatmapDock = m_heatmapDock;
    docks.secDock = m_secDock;
    docks.copenetDock = m_copenetDock;
    docks.watchlistDock = m_watchlistDock;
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
    const auto& configStore = GuiConfigStore::instance();
    m_serverConfigReady = configStore.hasServerConfig();
    if (m_heatmapDock && m_heatmapDock->toolbar()) {
        const auto& serverConfig = configStore.serverConfig();
        int64_t tf = m_serverConfigReady ? serverConfig.chart.defaultTimeframeMs : 0;
        if (tf <= 0 && m_serverConfigReady && !serverConfig.chart.timeframesMs.empty()) {
            tf = serverConfig.chart.timeframesMs.front();
        }
        if (tf > 0) {
            unifiedGridRenderer->view()->setTimeframe(static_cast<int>(tf));
        }
        if (m_serverConfigReady) {
            m_heatmapDock->toolbar()->setAvailableTimeframes(serverConfig.chart.servedTimeframesMs);
        }
        m_heatmapDock->toolbar()->setTimeframeMs(unifiedGridRenderer->view()->getCurrentTimeframe());
        sLog_App("Chart timeframe init: serverTfMs=" << tf
                 << " rendererTfMs=" << unifiedGridRenderer->view()->getCurrentTimeframe());
        auto* toolbar = m_heatmapDock->toolbar();
        toolbar->setLayerToggleStates(unifiedGridRenderer->layers()->heatmapEnabled(),
                                      unifiedGridRenderer->layers()->footprintEnabled(),
                                      unifiedGridRenderer->layers()->tpoEnabled(),
                                      unifiedGridRenderer->layers()->volumeProfileEnabled());
        connect(unifiedGridRenderer->layers(),
                &chart::LayerVisibility::layerVisibilityChanged,
                this,
                [toolbar, unifiedGridRenderer]() {
                    toolbar->setLayerToggleStates(unifiedGridRenderer->layers()->heatmapEnabled(),
                                                  unifiedGridRenderer->layers()->footprintEnabled(),
                                                  unifiedGridRenderer->layers()->tpoEnabled(),
                                                  unifiedGridRenderer->layers()->volumeProfileEnabled());
                },
                Qt::QueuedConnection);
    }

    if (m_modeController && m_heatmapDock && m_heatmapDock->toolbar()) {
        // Candles toggled elsewhere (the Agent API layers route) show on the toolbar too.
        connect(m_modeController, &ChartModeController::candlesEnabledChanged, m_heatmapDock->toolbar(),
                &TopToolbar::setCandlesChecked);
    }
    if (m_modeController) {
        connect(m_modeController,
                &ChartModeController::primaryFieldChanged,
                unifiedGridRenderer->layers(),
                &chart::LayerVisibility::setPrimaryField,
                Qt::QueuedConnection);
        unifiedGridRenderer->layers()->setPrimaryField(m_modeController->primaryField());
    }

    connect(unifiedGridRenderer->tpo(),
            &chart::ChartTpoQml::tpoConfigChanged,
            this,
            [this]() {
                if (!m_connected || !m_symbolSwitch->subscribed()) {
                    return;
                }
                if (m_currentSymbol.isEmpty()) {
                    return;
                }
                requestTpoHistoryForSymbol(m_currentSymbol);
            },
            Qt::QueuedConnection);

    unifiedGridRenderer->tpo()->setStyleStore(std::make_shared<chart::TpoStyleStore>());
    unifiedGridRenderer->applyClientConfig(GuiConfigStore::instance().clientConfig());
    if (GuiConfigStore::instance().hasServerConfig()) {
        unifiedGridRenderer->applyServerConfig(GuiConfigStore::instance().serverConfig());
    }
    
    auto dataProcessor = unifiedGridRenderer->getDataProcessor();
    unifiedGridRenderer->setActiveSymbol(m_currentSymbol);
    // S6b: the GPU heatmap layer shares the process service (attached before the
    // stream client connected, INV-088).
    unifiedGridRenderer->setHeatmapService(m_heatmapDataService.get());
    if (auto *remote = dynamic_cast<RemoteGridDataSource *>(m_dataSource.get()))
        remote->marketHealth()->setChartProvider(chartHealthProvider(unifiedGridRenderer, remote->marketHealth()));
    // S6c: the controls apply the tick memory and settings, then keep the
    // chart, toolbar, dialog and telemetry dock on the settings model.
    m_heatmapControls->setRenderer(unifiedGridRenderer);
    if (m_heatmapDock && m_heatmapDock->toolbar()) {
        auto* toolbar = m_heatmapDock->toolbar();
        toolbar->setColorPreset(QString::fromStdString(m_heatmapSettings->settings().palettePreset));
        connect(m_heatmapSettings.get(), &heatmap::HeatmapSettingsModel::changed, toolbar, [this, toolbar] {
            toolbar->setColorPreset(QString::fromStdString(m_heatmapSettings->settings().palettePreset));
        });
    }
    if (dataProcessor) {
        connect(m_dataSource.get(), &IGridDataSource::tpoSliceReceived,
                dataProcessor, &DataProcessor::onTpoSliceReceived, Qt::QueuedConnection);
        connect(m_dataSource.get(), &IGridDataSource::volumeProfileSliceReceived,
                dataProcessor, &DataProcessor::onVolumeProfileSliceReceived, Qt::QueuedConnection);
    }
    
    // Trade connection (simplified, assume UnifiedGridRenderer has a slot)
    connect(m_dataSource.get(), &IGridDataSource::tradeReceived,
            unifiedGridRenderer, &UnifiedGridRenderer::onTradeReceived, Qt::QueuedConnection);
    
    // Agent API lastReceivedAtMs of the trade overlays (FM-079: they stay live on
    // the server's trade-overlay publisher, without the legacy heatmap stream).
    connect(m_dataSource.get(), &IGridDataSource::tpoSliceReceived, this,
            [this](const TpoSlice& slice) {
                if (slice.symbol == m_currentSymbol) m_agentApi->tpoReceived();
            });
    connect(m_dataSource.get(), &IGridDataSource::volumeProfileSliceReceived, this,
            [this](const VolumeProfileSlice& slice) {
                if (slice.symbol == m_currentSymbol) m_agentApi->volumeProfileReceived();
            });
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
    connect(m_dataSource.get(), &IGridDataSource::tpoHistoryChunkReceived, this,
            [this](const QString& symbol, const QString& requestId, qint64 timeframeMs, int sessionType,
                   qint64 lastEndMs, int columns) {
                sLog_Probe("tpo.history", "reply id=" << requestId << " lastEnd=" << lastEndMs
                           << " columns=" << columns);
                sendTpoHistoryPage(m_tpoPager.onChunk(symbol.toStdString(), requestId.toStdString(),
                                                      timeframeMs, sessionType,
                                                      QDateTime::currentMSecsSinceEpoch()));
            });
    connect(m_dataSource.get(), &IGridDataSource::tpoHistoryFailed, this,
            [this](const QString& symbol, const QString& requestId, const QString& message) {
                sLog_Warning("TPO history page failed: symbol=" << symbol << " id=" << requestId
                             << " message=" << message);
                sendTpoHistoryPage(m_tpoPager.onError(requestId.toStdString(),
                                                      QDateTime::currentMSecsSinceEpoch()));
            });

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
