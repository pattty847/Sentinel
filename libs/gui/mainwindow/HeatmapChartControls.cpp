#include "HeatmapChartControls.hpp"
#include "ChartAgentPort.hpp"
#include "PerformanceMonitor.hpp"
#include "SentinelLogging.hpp"
#include "LogString.hpp"
#include "UnifiedGridRenderer.h"
#include "models/PriceUnits.hpp"
#include "chart/core/ProfileTimeframes.hpp"
#include "models/DisplayTime.hpp"
#include "render/heatmap/HeatmapGpuLayer.hpp"
#include "widgets/HeatmapSettingsDialog.hpp"
#include "widgets/HeaderStripModel.hpp"
#include "widgets/HeatmapTelemetryDock.hpp"
#include <QAction>
#include <QActionGroup>
#include <QJsonArray>
#include <QLocale>
#include <QMenu>
#include <QQuickWindow>
#include <QTimer>
#include <algorithm>
#include <cmath>

namespace {
// The saved candleStyle values, in ChartLookSettings' style order (0 Candle, 1 Hollow, 2 Line).
constexpr const char *kCandleStyleKeys[] = {"candle", "hollow", "line"};
int candleStyleIndex(const std::string &key) {
    for (int i = 0; i < 3; ++i)
        if (key == kCandleStyleKeys[i]) return i;
    return 0;
}
} // namespace

HeatmapChartControls::HeatmapChartControls(heatmap::HeatmapSettingsModel *model, QObject *parent)
    : QObject(parent), m_model(model) {
    m_syncTimer = new QTimer(this);
    m_syncTimer->setSingleShot(true);
    m_syncTimer->setInterval(0);
    connect(m_syncTimer, &QTimer::timeout, this, &HeatmapChartControls::syncNow);
    m_indicatorTimer = new QTimer(this);
    m_indicatorTimer->setSingleShot(true);
    m_indicatorTimer->setInterval(kIndicatorMs);
    connect(m_indicatorTimer, &QTimer::timeout, this, &HeatmapChartControls::syncNow);
    connect(m_model, &heatmap::HeatmapSettingsModel::changed, this, &HeatmapChartControls::onModelChanged);
    connect(m_model, &heatmap::HeatmapSettingsModel::manualTickReset, this, [this] {
        if (auto *layer = m_renderer ? m_renderer->gpuHeatmapLayer() : nullptr) layer->resetManualTick();
        syncNow();
    });
    applyTimeZone();
    // A system zone change in Local mode reaches the cached header text too.
    connect(&DisplayTime::instance(), &DisplayTime::zoneChanged, this, &HeatmapChartControls::scheduleSync);
    connect(&PriceUnits::instance(), &PriceUnits::unitChanged, this, &HeatmapChartControls::scheduleSync);
    // The Manual tick memory follows the chart's symbol and timeframe.
    m_model->setContextProvider([this] {
        heatmap::HeatmapSettingsModel::Context context;
        if (const auto *layer = m_renderer ? m_renderer->gpuHeatmapLayer() : nullptr) {
            context.symbol = layer->symbol();
            context.tfMs = layer->tfMs();
        }
        return context;
    });
    m_model->setCurrentPriceProvider([this] { return currentSymbolPrice(); });
    m_model->setVisibleLiquidityProvider([this](const std::string &symbol)
        -> std::optional<heatmap::HeatmapSettingsModel::VisibleLiquidity> {
        const auto *layer = m_renderer ? m_renderer->gpuHeatmapLayer() : nullptr;
        if (!layer || layer->symbol() != symbol) return std::nullopt;
        const auto range = layer->visibleLiquidityRange();
        if (!range.valid) return std::nullopt;
        return heatmap::HeatmapSettingsModel::VisibleLiquidity{range.lo, range.hi};
    });
}

void HeatmapChartControls::setRenderer(UnifiedGridRenderer *renderer) {
    if (m_renderer == renderer) return;
    disconnect(m_rowsAfterSync);
    m_waitingForRows = false;
    m_menuRows.reset();
    if (m_renderer) {
        disconnect(m_renderer, nullptr, this, nullptr);
        disconnect(m_renderer->layers(), nullptr, this, nullptr);
        disconnect(m_renderer->candles(), nullptr, this, nullptr);
        disconnect(&m_renderer->candles()->profiles, nullptr, this, nullptr);
        m_renderer->agentPort().bindFootprintRows(nullptr);
    }
    m_renderer = renderer;
    if (!renderer) {
        syncNow();
        return;
    }
    renderer->setHeatmapTickMemory(m_model->manualTicks());
    renderer->setHeatmapChartSettings(m_model->settings());
    renderer->candles()->setCandleAppearance(m_model->settings());
    renderer->candles()->setCandleStyle(candleStyleIndex(m_model->settings().candleStyle));
    renderer->candles()->setPaperPositionStyle(m_model->settings());
    renderer->candles()->setPriceLine(m_model->settings());
    renderer->candles()->setCrosshair(m_model->settings());
    connect(renderer, &QQuickItem::windowChanged, this, [this](QQuickWindow *window) {
        disconnect(m_rowsAfterSync);
        if (window) scheduleSync();
    });
    connect(renderer->view(), &chart::ChartViewQml::timeframeChanged, this, &HeatmapChartControls::scheduleSync);
    connect(renderer->view(), &chart::ChartViewQml::viewportChanged, this, [this] {
        updateSensitivityContext();
        scheduleIndicator();
    });
    connect(&renderer->view()->controller().livePlacement(), &chart::LivePlacement::priceSourceChanged,
            this, [this] { if (!m_model->settings().sensitivityReady) updateSensitivityContext(); });
    renderer->agentPort().bindFootprintRows(m_model);
    connect(renderer->layers(), &chart::LayerVisibility::footprintSnapshotPosted,
            this, &HeatmapChartControls::readWaitingRowsAfterSync);
    connect(renderer->layers(), &chart::LayerVisibility::footprintSettingsRequested, this, [this](const QJsonObject& patch) {
        if (const auto error = m_model->apply(patch); !error.isEmpty()) sLog_Warning("Footprint settings rejected: " << error);
    });
    connect(renderer->layers(), &chart::LayerVisibility::layerVisibilityChanged, this, &HeatmapChartControls::scheduleSync);
    connect(renderer->candles(), &chart::ChartLookSettings::paneHeightsRequested, this, [this](int volume, int cvd) {
        QJsonObject patch;
        if (volume > 0) patch.insert("volumePanePx", volume);
        if (cvd > 0) patch.insert("cvdStripPx", cvd);
        if (const auto error = m_model->apply(patch); !error.isEmpty()) sLog_Warning("Pane heights rejected: " << error);
    });
    connect(renderer->tpo(), &chart::ChartTpoQml::tpoStyleChanged, this, &HeatmapChartControls::scheduleSync);
    // A style set on the chart itself (the settings dialog, QML) is the saved one too.
    connect(renderer->candles(), &chart::ChartLookSettings::candleStyleChanged, this, [this] {
        if (m_renderer && m_renderer->candles()->candleStyle() != candleStyleIndex(m_model->settings().candleStyle))
            requestCandleStyle(m_renderer->candles()->candleStyle());
        scheduleSync();
    });
    connect(&renderer->candles()->profiles, &chart::ProfileLookSettings::changed, this, &HeatmapChartControls::scheduleSync);
    if (auto *layer = renderer->gpuHeatmapLayer()) {
        using Layer = heatmap::gpu::HeatmapGpuLayer;
        connect(layer, &Layer::symbolChanged, this, &HeatmapChartControls::updateSensitivityContext);
        connect(layer, &Layer::priceViewKnown, this, &HeatmapChartControls::updateSensitivityContext);
        connect(layer, &Layer::liveChanged, this,
                [this] { if (!m_model->settings().sensitivityReady) updateSensitivityContext(); });
        connect(layer, &Layer::tickChanged, this, &HeatmapChartControls::scheduleSync);
        connect(layer, &Layer::presetsChanged, this, &HeatmapChartControls::scheduleSync);
        connect(layer, &Layer::snapshotChanged, this, [this] {
            updateSensitivityContext();
            scheduleIndicator();
        });
        connect(layer, &Layer::liquidityRangeChanged, this, &HeatmapChartControls::scheduleIndicator);
        connect(layer, &Layer::noticeChanged, this, &HeatmapChartControls::scheduleIndicator);
        connect(layer, &Layer::visibleLiquiditySampled, this,
                [this](double lo, double hi) { fitVisibleLiquidity(lo, hi); });
    }
    if (m_dock) setTelemetryDock(m_dock); // the provider reads the new renderer
    m_appliedLadder.reset();
    applyLadderSettings();
    applyProfileSettings();
    updateSensitivityContext();
    if (const auto range = renderer->gpuHeatmapLayer()->visibleLiquidityRange(); range.valid)
        fitVisibleLiquidity(range.lo, range.hi);
    syncNow();
}

void HeatmapChartControls::fitVisibleLiquidity(double lo, double hi) {
    if (!m_renderer || !m_renderer->gpuHeatmapLayer()) return;
    const auto *layer = m_renderer->gpuHeatmapLayer();
    const bool wasUpdating = m_sensitivityContextUpdating;
    m_sensitivityContextUpdating = true;
    m_model->noteVisibleLiquidity(layer->symbol(), lo, hi);
    m_sensitivityContextUpdating = wasUpdating;
}

void HeatmapChartControls::updateSensitivityContext() {
    if (!m_renderer || !m_renderer->gpuHeatmapLayer()) return;
    const auto &symbol = m_renderer->gpuHeatmapLayer()->symbol();
    // A range drag belongs to the symbol it started on: end it before the context moves, so
    // its values never land on the new symbol (restored, nothing persisted).
    if (m_header && symbol != m_model->activeSymbol()) m_header->liquidityAbort();
    m_sensitivityContextUpdating = true;
    m_model->selectSymbol(symbol);
    m_model->notePrice(symbol, currentSymbolPrice());
    m_sensitivityContextUpdating = false;
}

double HeatmapChartControls::currentSymbolPrice() const {
    if (!m_renderer || !m_renderer->view()) return 0.0;
    const auto *layer = m_renderer->gpuHeatmapLayer();
    const auto &controller = m_renderer->view()->controller();
    const auto &session = controller.session();
    if (!layer || layer->symbol() != m_model->activeSymbol() ||
        session.symbol.toStdString() != m_model->activeSymbol()) return 0.0;
    const auto positive = [](double value) { return std::isfinite(value) && value > 0; };
    if (session.bookMidValid && positive(session.bookMid)) return session.bookMid;
    if (positive(session.lastTrade)) return session.lastTrade;
    const double snapshotMid = layer->recentMidPrice();
    if (positive(snapshotMid)) return snapshotMid;
    if (controller.flags().priceKnown && !controller.flags().reseedPrice) {
        const auto *view = m_renderer->getViewState();
        const double mid = (view->getMinPrice() + view->getMaxPrice()) * 0.5;
        if (positive(mid)) return mid;
    }
    return 0.0;
}

void HeatmapChartControls::applyLadderSettings() {
    if (!m_renderer) return;
    const auto &s = m_model->settings();
    m_renderer->agentPort().applyFootprintSettings({
        {"flowFooter", s.flowFooter}, {"cvdStripPx", s.cvdStripPx}, {"cvdReset", QString::fromStdString(s.cvdReset)},
        {"cvdStyle", QString::fromStdString(s.cvdStyle)}, {"cvdFillAnchor", QString::fromStdString(s.cvdFillAnchor)},
        {"footprintFill", QString::fromStdString(s.footprintFill)}, {"footprintIntensity", QString::fromStdString(s.footprintIntensity)},
        {"footprintCandle", QString::fromStdString(s.footprintCandle)}, {"footprintDustNotional", s.footprintDustNotional}, {"footprintNumbers", s.footprintNumbers}});
    const AppliedLadder want{s.showLadder, s.ladderWidthPx, s.showWallRadar, s.wallMultiple};
    if (m_appliedLadder == want) return;
    m_appliedLadder = want;
    auto *layers = m_renderer->layers();
    layers->setLadderWidthPx(s.ladderWidthPx);
    layers->setWallMultiple(s.wallMultiple);
    layers->setLayerEnabled("wallRadar", s.showWallRadar);
    layers->setLayerEnabled("ladder", s.showLadder);
}

void HeatmapChartControls::applyProfileSettings() {
    if (!m_renderer) return;
    const auto &s = m_model->settings();
    auto &profiles = m_renderer->candles()->profiles;
    profiles.setSquares(QString::fromStdString(s.profileSquares));
    profiles.setSession(QString::fromStdString(s.profileSession));
    profiles.setNaked(QString::fromStdString(s.profileNaked));
}

void HeatmapChartControls::requestLadder(bool on) {
    if (m_renderer) m_renderer->layers()->setLayerEnabled("ladder", on); // also when the setting already says so
    if (const auto error = m_model->apply({{"showLadder", on}}); !error.isEmpty())
        sLog_Warning("Ladder toggle rejected: " << error);
}

void HeatmapChartControls::requestWallRadar(bool on) {
    if (m_renderer) { // also when the settings already say so
        m_renderer->layers()->setLayerEnabled("wallRadar", on);
        if (on) m_renderer->layers()->setLayerEnabled("ladder", true);
    }
    QJsonObject patch{{"showWallRadar", on}};
    if (on) patch["showLadder"] = true;
    if (const auto error = m_model->apply(patch); !error.isEmpty()) sLog_Warning("Wall radar toggle rejected: " << error);
}

void HeatmapChartControls::requestWallMultiple(double multiple) {
    if (const auto error = m_model->apply({{"wallMultiple", multiple}}); !error.isEmpty())
        sLog_Warning("Wall threshold rejected: " << error);
}

void HeatmapChartControls::requestLadderWidth(int px) {
    if (const auto error = m_model->apply({{"ladderWidthPx", px}}); !error.isEmpty())
        sLog_Warning("Ladder width rejected: " << error);
}

// A camera move may draw before the feed timer publishes. Even if the new
// window has identical coverage and row size, read it after the next sync.
// A frame alone never schedules another read or requests another frame.
void HeatmapChartControls::readWaitingRowsAfterSync() {
    if (!m_waitingForRows || m_rowsAfterSync || !m_header || !m_renderer || !m_renderer->window()) return;
    m_rowsAfterSync = connect(m_renderer->window(), &QQuickWindow::afterSynchronizing, this,
                              [this] { syncFootprintRows(RowSync::FrameReady); },
                              Qt::ConnectionType(Qt::QueuedConnection | Qt::SingleShotConnection));
}

void HeatmapChartControls::syncFootprintRows(RowSync source) {
    const bool opening = source == RowSync::MenuOpening;
    if (!m_header || (!opening && m_header->footprintMenu()->isVisible())) return;
    const auto current = m_renderer ? m_renderer->agentPort().footprintRows() : chart::FootprintSelection{};
    if (opening) m_menuRows = current;
    m_waitingForRows = current.rows.issue == chart::FootprintRowIssue::Loading;
    if (source != RowSync::FrameReady) readWaitingRowsAfterSync();
    const auto step = current.rows.step;
    QString price;
    if (step.units) {
        const auto unit = PriceUnits::instance().unitFor(current.symbol);
        if (unit.scaled()) price = chartheader::tickText(step.units, double(step.scale), unit);
        else if (step.scale == 1) price = QString::number(step.units);
        else price = QLocale::c().toString(step.price(), 'f', QLocale::FloatingPointShortest);
    }
    m_header->setFootprintRows(current.rows, price, current.reason(), opening);
}

void HeatmapChartControls::setHeader(HeaderStripModel *header) {
    if (m_header) disconnect(m_header, nullptr, this, nullptr);
    disconnect(m_rowsAfterMenu);
    m_waitingForRows = false;
    m_menuRows.reset();
    m_header = header;
    if (!header) return;
    connect(header, &HeaderStripModel::tickPresetRequested, this, [this](qint64 units) { requestTickPreset(units); });
    connect(header, &HeaderStripModel::volumeSettingsRequested, this, [this](QQuickItem *anchor) {
        if (!m_hooks.openSettings) return;
        m_hooks.openSettings("Chart");
        if (m_dialog) m_dialog->focusVolume(anchor);
    });
    connect(header, &HeaderStripModel::liquidityRangeEdited, this, &HeatmapChartControls::requestLiquidityRange);
    connect(header, &HeaderStripModel::candlesToggled, this, &HeatmapChartControls::scheduleSync);
    connect(header, &HeaderStripModel::crosshairSelected, this, [this](bool on) {
        if (const auto error = m_model->apply({{"crosshair", on}}); !error.isEmpty())
            sLog_Warning("Pointer mode rejected: " << error);
    });
    connect(header, &HeaderStripModel::heatmapExtendToggled, this, [this](bool on) {
        if (const auto error = m_model->apply({{"extendHeatmap", on}}); !error.isEmpty())
            sLog_Warning("Heatmap extend toggle rejected: " << error);
    });
    connect(header, &HeaderStripModel::profilesToggled, this, [this](bool enabled) {
        if (m_renderer) m_renderer->layers()->setProfilesEnabled(enabled);
    });
    connect(header, &HeaderStripModel::profileMeasureSelected, this, [this](const QString& measure) {
        if (m_renderer) m_renderer->candles()->profiles.setMeasure(measure);
    });
    // Squares and session are saved chart settings; the model change applies them.
    connect(header, &HeaderStripModel::profileSquaresSelected, this, [this](const QString& squares) {
        if (const auto error = m_model->apply({{"profileSquares", squares}}); !error.isEmpty())
            sLog_Warning("Profile squares rejected: " << error);
    });
    connect(header, &HeaderStripModel::profileSessionSelected, this, [this](const QString& session) {
        if (const auto error = m_model->apply({{"profileSession", session}}); !error.isEmpty()) {
            sLog_Warning("Profile session rejected: " << error);
            return;
        }
        // Only a menu selection requests an interval. Restore and sync preserve manual choices.
        if (const auto ms = chart::profileDefaultTimeframe(session.toStdString()); ms && m_header)
            m_header->selectTimeframe(ms);
    });
    connect(header, &HeaderStripModel::profileNakedSelected, this, [this](const QString& naked) {
        if (const auto error = m_model->apply({{"profileNaked", naked}}); !error.isEmpty())
            sLog_Warning("Profile naked levels rejected: " << error);
    });
    connect(header, &HeaderStripModel::candleStyleSelected, this, &HeatmapChartControls::requestCandleStyle);
    connect(header, &HeaderStripModel::palettePresetSelected, this, [this](const QString &preset) {
        if (const auto error = m_model->apply({{"palettePreset", preset}}); !error.isEmpty())
            sLog_Warning("Palette preset rejected: " << error);
    });
    connect(header, &HeaderStripModel::footprintOptionSelected, this, [this](const QString &key, const QVariant &value) {
        if (const auto error = m_model->apply({{key, QJsonValue::fromVariant(value)}}); !error.isEmpty())
            sLog_Warning("Footprint option rejected: " << error);
    });
    connect(header, &HeaderStripModel::footprintRowsOpening, this, [this] { syncFootprintRows(RowSync::MenuOpening); });
    // Leave an open menu's selection intact until its action has run.
    m_rowsAfterMenu = connect(header->footprintMenu(), &QMenu::aboutToHide, this,
                              [this] { syncFootprintRows(); }, Qt::QueuedConnection);
    connect(header, &HeaderStripModel::footprintRowsToggled, this, [this](bool locked) {
        if (m_renderer && m_menuRows) {
            const QJsonObject patch{{"footprintRowMode", locked ? "fixed" : "auto"}};
            const auto error = m_renderer->agentPort().applyFootprintPatch(*m_model, patch, &*m_menuRows);
            if (!error.isEmpty()) sLog_Warning("Footprint row change rejected: " << error);
        }
        m_menuRows.reset();
        syncFootprintRows();
    });
    buildChartMenu();
    syncNow();
}

void HeatmapChartControls::setMenuHooks(MenuHooks hooks) {
    m_hooks = std::move(hooks);
    buildChartMenu();
}

chartheader::ModeState HeatmapChartControls::modeState() const {
    chartheader::ModeState mode;
    if (m_renderer) {
        mode.heatmap = m_renderer->layers()->heatmapEnabled();
        mode.footprint = m_renderer->layers()->footprintEnabled();
    }
    mode.candles = m_header ? m_header->candlesChecked() : true;
    return mode;
}

void HeatmapChartControls::requestLiquidityRange(double low, double high, bool persist) {
    // Process-only while dragging, persisted on release (one write per edit).
    if (const auto error = m_model->apply({{"sensitivityMin", low},
                                           {"sensitivityMax", high}}, persist); !error.isEmpty())
        sLog_Warning("Liquidity range rejected: " << error);
}

void HeatmapChartControls::requestLabels(bool show) {
    if (const auto error = m_model->apply({{"showLabels", show}}); !error.isEmpty())
        sLog_Warning("Labels toggle rejected: " << error);
    syncNow();
}

void HeatmapChartControls::requestLabelCurrency(bool usd) {
    if (const auto error = m_model->apply({{"labelCurrency", usd ? "usd" : "asset"}}); !error.isEmpty())
        sLog_Warning("Label currency rejected: " << error);
    syncNow();
}

void HeatmapChartControls::requestLabelSize(double minPx, double maxPx) {
    if (const auto error = m_model->apply({{"textMinPx", minPx}, {"textMaxPx", maxPx}}); !error.isEmpty())
        sLog_Warning("Label size rejected: " << error);
    syncNow();
}

void HeatmapChartControls::requestCandleStyle(int style) {
    // Saved; the model change reaches the chart (onModelChanged).
    if (const auto error = m_model->apply({{"candleStyle", kCandleStyleKeys[std::clamp(style, 0, 2)]}}); !error.isEmpty())
        sLog_Warning("Candle style rejected: " << error);
    syncNow();
}

// The chart text size presets the menu offers (textMinPx/textMaxPx; the dialog's
// Chart tab, Advanced, edits any values). Never below the 13 px MSDF floor.
namespace {
struct SizePreset {
    const char *name;
    double minPx, maxPx;
};
constexpr SizePreset kLabelSizes[] = {{"Small (13-15 px)", 13, 15}, {"Medium (13-18 px)", 13, 18},
                                      {"Large (16-22 px)", 16, 22}};
constexpr int kLadderWidths[] = {60, 90, 120, 180, 240};
constexpr double kWallMultiples[] = {2, 3, 4, 6, 8};
} // namespace

bool HeatmapChartControls::orderFlowAvailable() const {
    return m_renderer && m_renderer->layers()->supportsFlowPanes() && m_header && m_header->chartAttached() &&
           !m_header->equity() && !m_header->symbol().startsWith("TICK:");
}

void HeatmapChartControls::addOrderFlowMenu() {
    auto *flow = m_header->chartMenu()->addMenu("Order flow");
    flow->setObjectName("chartMenuOrderFlow");
    flow->setToolTipsVisible(true);
    auto toggle = [this, flow](const char *label, const char *name, auto setter) {
        auto *entry = flow->addAction(label);
        entry->setObjectName(name);
        entry->setCheckable(true);
        connect(entry, &QAction::triggered, this, [this, setter](bool checked) {
            if (orderFlowAvailable()) (m_renderer->layers()->*setter)(checked);
        });
    };
    toggle("Flow footer", "chartMenuFlowFooter", &chart::LayerVisibility::writeFlowFooter);
    toggle("CVD", "chartMenuCvd", &chart::LayerVisibility::showCvd);
    toggle("RSI 14", "chartMenuRsi", &chart::LayerVisibility::showRsi);
    flow->addSeparator();
    auto *modes = new QActionGroup(flow);
    auto addMode = [&](const char *label, const char *name, const QString &mode, const char *tip) {
        auto *entry = flow->addAction(label);
        entry->setObjectName(name);
        entry->setCheckable(true);
        entry->setToolTip(tip);
        modes->addAction(entry);
        connect(entry, &QAction::triggered, this, [this, mode] {
            if (!orderFlowAvailable()) return;
            auto *layers = m_renderer->layers();
            layers->setFooterMode(mode);
            if (!layers->flowFooter()) layers->writeFlowFooter(true);
        });
    };
    addMode("Colored cells", "chartMenuFlowCells", "exact",
            "Point at a cell to see its interval and exact values. Flow uses one-second totals on 100 ms charts.");
    addMode("Adaptive", "chartMenuFlowAdaptive", "adaptive",
            "Show fewer text columns as you zoom out.");
}

void HeatmapChartControls::buildChartMenu() {
    QMenu *menu = m_header ? m_header->chartMenu() : nullptr;
    if (!menu) return;
    menu->clear();
    // clear() removes actions but retains submenu QObjects. Rebuilding for host
    // hooks must not leave findChild() pointing to an old, disabled layout menu.
    qDeleteAll(menu->findChildren<QMenu *>(QString(), Qt::FindDirectChildrenOnly));
    disconnect(menu, &QMenu::aboutToShow, this, nullptr);
    connect(menu, &QMenu::aboutToShow, this, &HeatmapChartControls::refreshChartMenu);
    auto add = [&](QMenu *parent, const QString &text, const char *name, std::function<void()> fn) {
        QAction *a = parent->addAction(text);
        a->setObjectName(name);
        a->setEnabled(bool(fn));
        if (fn) connect(a, &QAction::triggered, this, [fn] { fn(); });
        return a;
    };
    const auto hook = [](const std::function<void()> &f) { return f ? f : std::function<void()>{}; };
    // One entry for the one settings dialog (MENU-2); its tabs reach the rest.
    add(menu, "Chart settings...", "chartMenuSettings",
        m_hooks.openSettings ? std::function<void()>([this] { m_hooks.openSettings("Chart"); }) : nullptr);
    addOrderFlowMenu();
    // Each overlay switch heads one group with its parameters (MENU-4).
    menu->addSeparator();
    QAction *trades = add(menu, "Trades", "chartMenuTrades", [this] {
        const auto error = m_model->apply({{"showTrades", !m_model->settings().showTrades}});
        if (!error.isEmpty()) sLog_Warning("Trades toggle rejected: " << error);
    });
    trades->setCheckable(true);
    trades->setToolTip("Live session trades; buy uses the bid colour, sell the ask colour. No backfill.");
    QMenu *tradeSize = menu->addMenu("Minimum trade notional (quote)");
    tradeSize->setObjectName("chartMenuTradeSize");
    auto *tradeGroup = new QActionGroup(tradeSize);
    for (double value : {0., -1., 100., 1000., 10000., 100000.}) {
        QAction *a = add(tradeSize, value == 0 ? "All trades" : value < 0 ? "Auto (visible median)" : QString::number(value, 'f', 0),
                         "chartMenuTradeSizePreset", [this, value] {
            const auto error = m_model->apply({{"tradeMinNotional", value}});
            if (!error.isEmpty()) sLog_Warning("Trade size rejected: " << error);
        });
        a->setCheckable(true);
        a->setData(value);
        tradeGroup->addAction(a);
    }
    menu->addSeparator();
    QAction *ladder = add(menu, "Order book ladder", "chartMenuLadder", [this] {
        requestLadder(!(m_renderer && m_renderer->layers()->ladderEnabled()));
    });
    ladder->setCheckable(true);
    ladder->setToolTip("Resting book size per chart row in a strip at the right edge (needs the heatmap tick grid).");
    QMenu *ladderWidth = menu->addMenu("Ladder width");
    ladderWidth->setObjectName("chartMenuLadderWidth");
    auto *ladderGroup = new QActionGroup(ladderWidth);
    for (int px : kLadderWidths) {
        QAction *a = add(ladderWidth, QString("%1 px").arg(px), "chartMenuLadderWidthPreset", [this, px] { requestLadderWidth(px); });
        a->setCheckable(true);
        a->setData(px);
        ladderGroup->addAction(a);
    }
    menu->addSeparator();
    QAction *radar = add(menu, "Wall radar", "chartMenuWallRadar", [this] {
        requestWallRadar(!(m_renderer && m_renderer->layers()->wallRadarEnabled()));
    });
    radar->setCheckable(true);
    radar->setToolTip("Mark bins at or above the wall threshold; point at walls outside the window");
    QMenu *wallMultiple = menu->addMenu("Wall threshold");
    wallMultiple->setObjectName("chartMenuWallMultiple");
    auto *wallGroup = new QActionGroup(wallMultiple);
    for (double multiple : kWallMultiples) {
        QAction *a = add(wallMultiple, QString("%1x side median").arg(multiple), "chartMenuWallMultiplePreset",
                         [this, multiple] { requestWallMultiple(multiple); });
        a->setCheckable(true);
        a->setData(multiple);
        wallGroup->addAction(a);
    }
    menu->addSeparator();
    QAction *labels = add(menu, "Liquidity labels", "chartMenuLabels", [this] {
        requestLabels(!m_model->settings().showLabels);
    });
    labels->setCheckable(true);
    QMenu *currency = menu->addMenu("Label currency");
    currency->setObjectName("chartMenuCurrency");
    auto *currencyGroup = new QActionGroup(currency);
    for (const auto &[text, usd] : {std::pair{"USD ($1.24M)", true}, std::pair{"Asset (12.5)", false}}) {
        QAction *a = add(currency, text, usd ? "chartMenuCurrencyUsd" : "chartMenuCurrencyAsset",
                         [this, usd = usd] { requestLabelCurrency(usd); });
        a->setCheckable(true);
        currencyGroup->addAction(a);
    }
    QMenu *size = menu->addMenu("Label size");
    size->setObjectName("chartMenuLabelSize");
    auto *sizeGroup = new QActionGroup(size);
    for (size_t i = 0; i < std::size(kLabelSizes); ++i) {
        const auto preset = kLabelSizes[i];
        QAction *a = add(size, preset.name, "chartMenuLabelSizePreset",
                         [this, preset] { requestLabelSize(preset.minPx, preset.maxPx); });
        a->setCheckable(true);
        a->setData(int(i));
        sizeGroup->addAction(a);
    }
    menu->addSeparator();
    add(menu, "Save chart screenshot", "chartMenuScreenshot", hook(m_hooks.screenshot));
    QMenu *layouts = menu->addMenu("Layouts");
    layouts->setObjectName("chartMenuLayouts");
    add(layouts, "Save current layout...", "chartMenuSaveLayout", hook(m_hooks.saveLayout));
    add(layouts, "Restore layout...", "chartMenuRestoreLayout", hook(m_hooks.restoreLayout));
    add(layouts, "Reset to default layout", "chartMenuResetLayout", hook(m_hooks.resetLayout));
    add(menu, "Font...", "chartMenuFont", hook(m_hooks.fontSettings));
    QMenu *debug = menu->addMenu("Diagnostics");
    debug->setObjectName("chartMenuDiagnostics");
    QAction *telemetry = add(debug, "Heatmap telemetry", "chartMenuTelemetry", [this] {
        requestTelemetryVisible(!m_model->settings().showTelemetry);
    });
    telemetry->setCheckable(true);
    add(debug, "Advanced settings...", "chartMenuDebugSettings",
        m_hooks.openSettings ? std::function<void()>([this] { m_hooks.openSettings("Debug"); }) : nullptr);
    refreshChartMenu();
}

void HeatmapChartControls::refreshChartMenu() {
    QMenu *menu = m_header ? m_header->chartMenu() : nullptr;
    if (!menu) return;
    const auto &s = m_model->settings();
    if (auto *flow = menu->findChild<QMenu *>("chartMenuOrderFlow")) {
        flow->menuAction()->setVisible(orderFlowAvailable());
        const auto *layers = m_renderer ? m_renderer->layers() : nullptr;
        flow->findChild<QAction *>("chartMenuFlowFooter")->setChecked(layers && layers->flowFooter());
        flow->findChild<QAction *>("chartMenuCvd")->setChecked(layers && layers->cvdStripPx() > 0);
        flow->findChild<QAction *>("chartMenuRsi")->setChecked(layers && layers->rsiStripPx() > 0);
        flow->findChild<QAction *>("chartMenuFlowCells")->setChecked(layers && layers->footerCells());
        flow->findChild<QAction *>("chartMenuFlowAdaptive")->setChecked(layers && !layers->footerCells());
    }
    for (QAction *a : menu->findChildren<QAction *>()) {
        const QString name = a->objectName();
        if (name == "chartMenuTelemetry") {
            a->setChecked(s.showTelemetry);
            a->setEnabled(bool(m_dock));
            a->setToolTip(m_dock ? "Show detailed heatmap diagnostics" : "Heatmap telemetry is unavailable without its dock");
        } else if (name == "chartMenuTrades") {
            a->setChecked(s.showTrades);
        } else if (name == "chartMenuTradeSizePreset") {
            a->setChecked(s.tradeMinNotional == a->data().toDouble());
        } else if (name == "chartMenuLabels") {
            a->setChecked(s.showLabels);
        } else if (name == "chartMenuLadder") {
            a->setChecked(m_renderer && m_renderer->layers()->ladderEnabled());
            a->setEnabled(bool(m_renderer));
        } else if (name == "chartMenuLadderWidthPreset") {
            a->setChecked(s.ladderWidthPx == a->data().toInt());
        } else if (name == "chartMenuWallRadar") {
            a->setChecked(m_renderer && m_renderer->layers()->wallRadarEnabled());
            a->setEnabled(bool(m_renderer));
        } else if (name == "chartMenuWallMultiplePreset") {
            a->setChecked(s.wallMultiple == a->data().toDouble());
        }
        else if (name == "chartMenuCurrencyUsd") a->setChecked(s.labelCurrency == "usd");
        else if (name == "chartMenuCurrencyAsset") a->setChecked(s.labelCurrency == "asset");
        else if (name == "chartMenuLabelSizePreset") {
            const auto &p = kLabelSizes[a->data().toInt()];
            a->setChecked(p.minPx == s.textMinPx && p.maxPx == s.textMaxPx);
        }
    }
}

void HeatmapChartControls::setDialog(HeatmapSettingsDialog *dialog) {
    if (m_dialog) disconnect(m_dialog, nullptr, this, nullptr);
    m_dialog = dialog;
    if (!dialog) return;
    // One path for tick actions: the dialog's are the header's.
    connect(dialog, &HeatmapSettingsDialog::tickPresetRequested, this, [this](qint64 units) { requestTickPreset(units); });
    syncNow();
}

void HeatmapChartControls::setTelemetryDock(HeatmapTelemetryDock *dock) {
    if (m_dock && m_dock != dock) disconnect(m_dock, nullptr, this, nullptr);
    m_dock = dock;
    if (!dock) return;
    disconnect(dock, nullptr, this, nullptr);
    disconnect(dock->toggleViewAction(), nullptr, this, nullptr);
    QPointer<UnifiedGridRenderer> renderer = m_renderer;
    dock->setProvider([renderer]() -> std::optional<QVariantMap> {
        if (!renderer || !renderer->gpuHeatmapLayer()) return std::nullopt;
        auto m = renderer->gpuHeatmapLayer()->metrics();
        const auto frames = PerformanceMonitor::instance().frameStats().window;
        m["fps"] = frames.renderRateHz;
        m["frameMs"] = frames.p50Ms;
        m["frameP95Ms"] = frames.p95Ms;
        return m;
    });
    // The user's choice (View menu or the close button) is the persisted setting;
    // layout changes that hide a tabbed dock are not.
    connect(dock, &HeatmapTelemetryDock::closedByUser, this, [this] { requestTelemetryVisible(false); });
    connect(dock->toggleViewAction(), &QAction::triggered, this, [this](bool on) { requestTelemetryVisible(on); });
    syncTelemetryVisibility();
}

void HeatmapChartControls::requestTelemetryVisible(bool visible) {
    if (m_model->settings().showTelemetry != visible) {
        if (const auto error = m_model->apply({{"showTelemetry", visible}}); !error.isEmpty())
            sLog_Warning("Telemetry visibility rejected: " << error);
    }
    syncTelemetryVisibility();
}

void HeatmapChartControls::syncTelemetryVisibility() {
    if (!m_dock) return;
    const bool want = m_model->settings().showTelemetry;
    if (m_dock->isHidden() != want) return; // already shown (or hidden) as the setting says
    m_dock->setVisible(want);
    if (want) m_dock->raise();
}

void HeatmapChartControls::applyTimeZone() {
    auto& display = DisplayTime::instance();
    const auto id = QByteArray::fromStdString(m_model->settings().timeZoneId);
    if (display.setZone(id)) return;
    sLog_Warning("Chart time zone unavailable id=" << sentinel::logging::logString(id.toStdString())
                 << "; using Local (system)");
    display.setZone("local");
    if (const auto error = m_model->apply({{"timeZoneId", "local"}}); !error.isEmpty())
        sLog_Warning("Chart time zone fallback rejected: " << error);
}

void HeatmapChartControls::onModelChanged(bool explicitManualTick) {
    applyTimeZone(); // labels, calendar resets and the saved setting agree
    const auto &s = m_model->settings();
    if (m_sensitivityContextUpdating) {
        if (m_renderer && m_renderer->gpuHeatmapLayer()) {
            m_renderer->gpuHeatmapLayer()->setSettings(s);
            m_renderer->update();
        }
        syncNow();
        return;
    }
    if (m_renderer) {
        m_renderer->setHeatmapChartSettings(s, explicitManualTick);
        m_renderer->candles()->setCandleAppearance(s);
        m_renderer->candles()->setCandleStyle(candleStyleIndex(s.candleStyle));
        m_renderer->candles()->setPaperPositionStyle(s);
        m_renderer->candles()->setPriceLine(s);
        m_renderer->candles()->setCrosshair(s);
    }
    applyLadderSettings();
    applyProfileSettings();
    syncTelemetryVisibility();
    syncNow(); // the header and dialog follow every change at once (API, dialog, header)
}

void HeatmapChartControls::scheduleSync() {
    if (!m_syncTimer->isActive()) m_syncTimer->start();
}

// Throttled, not debounced: a continuous pan still refreshes every kIndicatorMs.
void HeatmapChartControls::scheduleIndicator() {
    if (!m_indicatorTimer->isActive()) m_indicatorTimer->start();
}

chartheader::TickSelectorState HeatmapChartControls::tickSelectorState() const {
    chartheader::TickSelectorState st;
    const auto *layer = m_renderer ? m_renderer->gpuHeatmapLayer() : nullptr;
    st.enabled = layer != nullptr;
    st.manualUnits = layer ? layer->manualTickUnits() : m_model->settings().manualTick;
    if (!layer) {
        st.disabledReason = QStringLiteral("No chart is attached");
        return st;
    }
    st.drawnUnits = layer->tickUnits();
    st.offeredUnits = layer->offeredTickUnits();
    st.shownBuildable = layer->manualTickBuildable();
    st.priceScale = layer->priceScale();
    if (m_renderer->layers()->heatmapEnabled()) st.indicator = layer->resolutionIndicator();
    if (layer->symbol() != m_unitSymbol) { // converted once per symbol, not on every view change
        m_unitSymbol = layer->symbol();
        m_unitSymbolText = QString::fromStdString(m_unitSymbol);
    }
    st.unit = PriceUnits::instance().unitFor(m_unitSymbolText);
    return st;
}

namespace {
HeaderStripModel::DepthScale depthScale(const heatmap::gpu::HeatmapGpuLayer *layer,
                                       const heatmap::HeatmapSettingsModel &model) {
    HeaderStripModel::DepthScale out;
    if (!layer) return out;
    out.notice = layer->depthNotice();
    out.manual = model.manualSensitivity();
    out.fitted = model.settings().sensitivityReady;
    out.factor = heatmap::gpu::tickSizeFactor(layer->tickPrice(), layer->drawStyle().tick);
    if (const auto palette = layer->palette()) {
        const auto sample = [&](int index) {
            const auto *p = palette->texels.data() + 4 * index;
            return QColor(p[0], p[1], p[2], p[3]);
        };
        out.bid = sample(heatmap::gpu::kPaletteWidth / 2 - 1);
        out.ask = sample(heatmap::gpu::kPaletteWidth - 1);
    }
    return out;
}
} // namespace

void HeatmapChartControls::syncNow() {
    m_syncTimer->stop();
    m_indicatorTimer->stop();
    const auto st = tickSelectorState();
    if (m_header) {
        m_header->setTickSelectorState(st);
        m_header->setModeState(modeState());
        const auto &s = m_model->settings();
        const auto *layer = m_renderer ? m_renderer->gpuHeatmapLayer() : nullptr;
        const auto range = layer ? layer->liquidityRange() : heatmap::gpu::HeatmapGpuLayer::LiquidityRange{};
        // The handles show the window the picture is drawn with: a pending range is
        // scaled to the symbol's display scale (non-BTC products) as the layer draws it.
        const auto drawn = layer ? layer->drawnSensitivity()
                                 : heatmap::gpu::HeatmapGpuLayer::SensitivityRange{s.sensitivityMin, s.sensitivityMax};
        m_header->setLiquidityRange(range.valid ? range.lo : 0, range.valid ? range.hi : 0, drawn.min, drawn.max);
        m_header->setDepthScale(depthScale(layer, *m_model));
        m_header->setChartAttached(bool(m_renderer));
        m_header->setProfileState(m_renderer && m_renderer->layers()->profilesEnabled(),
                                  m_renderer ? m_renderer->candles()->profiles.measure() : QStringLiteral("time"));
        m_header->setProfileLook(QString::fromStdString(s.profileSquares), QString::fromStdString(s.profileSession));
        m_header->setHeatmapExtend(s.extendHeatmap);
        m_header->setCrosshair(s.crosshair);
        m_header->setProfileNaked(QString::fromStdString(s.profileNaked));
        m_header->setCandleStyle(candleStyleIndex(s.candleStyle));
        m_header->setPalettePreset(QString::fromStdString(s.palettePreset));
        m_header->setFootprintOptions(QString::fromStdString(s.footprintFill), QString::fromStdString(s.footprintIntensity),
                                      QString::fromStdString(s.footprintCandle), s.footprintDustNotional, s.footprintNumbers);
        syncFootprintRows();
    }
    if (m_dialog) m_dialog->setTickSelectorState(st);
    const int64_t shown = st.enabled && st.priceScale > 0 ? std::max<int64_t>(0, st.manualUnits) : 0;
    if (shown != m_shownUnits || st.priceScale != m_shownScale) {
        m_shownUnits = shown;
        m_shownScale = st.priceScale;
        emit heatmapTickShown(qint64(shown), st.priceScale);
    }
}

void HeatmapChartControls::requestTickPreset(int64_t units) {
    if (const auto error = m_model->apply({{"manualTick", qint64(units)}}); !error.isEmpty())
        sLog_Warning("Tick preset rejected: " << error);
    syncNow();
}

QJsonObject HeatmapChartControls::uiState() const {
    const auto st = tickSelectorState();
    QJsonArray presets;
    for (const int64_t u : st.offeredUnits) presets.append(qint64(u));
    QJsonObject toolbar{{"enabled", st.enabled},
                        {"shownTickUnits", qint64(st.shownUnits())},
                        {"presets", presets}, {"veiled", !st.indicator.isEmpty()}};
    if (m_header) {
        const auto shown = m_header->shownControls();
        toolbar["shown"] = QJsonObject{{"tickSelector", shown.tickSelector}, {"palette", shown.palette},
                                       {"liquidity", shown.liquidity}, {"rangeSlider", shown.rangeSlider},
                                       {"candleStyle", shown.candleStyle},
                                       {"labelsToggle", shown.labelsToggle}};
        const auto &range = m_header->liquidityRange();
        toolbar["liquidityRange"] = QJsonObject{{"low", range.low()}, {"high", range.high()},
                                                {"endLo", range.endLo()}, {"endHi", range.endHi()}};
        toolbar["presetText"] = m_header->presetText();
    }
    const auto b = m_model->budgets();
    return {{"toolbar", toolbar},
            {"telemetryVisible", m_dock && m_dock->exposed()}, // on screen, not the preference
            {"telemetryPreferred", m_model->settings().showTelemetry},
            {"settingsDialogOpen", m_dialog && m_dialog->isVisible()},
            {"budgets", QJsonObject{{"decodedChunkBytes", qint64(b.decodedChunks)},
                                    {"spanSourceBytes", qint64(b.spanSources)},
                                    {"cpuCeilingBytes", qint64(b.cpuCeiling)}}}};
}
