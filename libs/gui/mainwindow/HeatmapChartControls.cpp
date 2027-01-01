#include "HeatmapChartControls.hpp"
#include "ChartAgentPort.hpp"
#include "PerformanceMonitor.hpp"
#include "SentinelLogging.hpp"
#include "LogString.hpp"
#include "UnifiedGridRenderer.h"
#include "models/PriceUnits.hpp"
#include "models/ChartInstrument.hpp"
#include "chart/core/ProfileTimeframes.hpp"
#include "models/DisplayTime.hpp"
#include "render/heatmap/HeatmapGpuLayer.hpp"
#include "themes/HeaderMenuStyle.hpp"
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
#include <iterator>
#include <tuple>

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
    m_rowLoadingTimer = new QTimer(this);
    m_rowLoadingTimer->setSingleShot(true);
    m_rowLoadingTimer->setInterval(kIndicatorMs + 75);
    connect(m_rowLoadingTimer, &QTimer::timeout, this, [this] { syncFootprintRows(RowSync::LoadingExpired); });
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
            if (instrument::liveSeries(layer->symbol())) return context;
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
    m_rowLoadingTimer->stop();
    m_rowDisplay.reset();
    if (m_renderer) {
        m_renderer->layers()->setPaneModel(nullptr);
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
    renderer->candles()->setStockSessions(m_model->settings());
    renderer->view()->controller().timeAxis().setSkipWeekends(m_model->settings().skipStockWeekends);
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
    const auto hidden = m_model->store().hiddenPaneHeights(m_model->chartId());
    const auto& appearance = m_model->settings();
    renderer->layers()->rememberHeights(appearance.cvdStripPx ? appearance.cvdStripPx : hidden.cvd,
                                        appearance.rsiStripPx ? appearance.rsiStripPx : hidden.rsi);
    renderer->layers()->setPaneModel(m_model);
    connect(renderer->layers(), &chart::LayerVisibility::paneSettingsRequested, this, [this](const QString& section) {
        if (!liveTicks() && m_hooks.openSettings) m_hooks.openSettings(section);
    });
    connect(renderer->layers(), &chart::LayerVisibility::indicatorSettingsRequested, this, [this](const QJsonObject& patch) {
        if (liveTicks()) return;
        if (const auto error = m_model->apply(patch); !error.isEmpty()) sLog_Warning("Indicator settings rejected: " << error);
    });
    connect(renderer->layers(), &chart::LayerVisibility::layerVisibilityChanged, this, &HeatmapChartControls::scheduleSync);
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
    if (instrument::liveSeries(layer->symbol())) return;
    const bool wasUpdating = m_sensitivityContextUpdating;
    m_sensitivityContextUpdating = true;
    m_model->noteVisibleLiquidity(layer->symbol(), lo, hi);
    m_sensitivityContextUpdating = wasUpdating;
}

void HeatmapChartControls::updateSensitivityContext() {
    if (!m_renderer || !m_renderer->gpuHeatmapLayer()) return;
    const auto &symbol = m_renderer->gpuHeatmapLayer()->symbol();
    if (instrument::liveSeries(symbol)) return;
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
    auto *layers = m_renderer->layers();
    layers->setPaneOrder(QString::fromStdString(s.paneOrder));
    layers->setFooterMode(QString::fromStdString(s.footerMode));
    layers->setRsiStripPx(s.rsiStripPx);
    m_renderer->agentPort().applyFootprintSettings({
        {"flowFooter", s.flowFooter}, {"cvdStripPx", s.cvdStripPx}, {"cvdReset", QString::fromStdString(s.cvdReset)},
        {"cvdStyle", QString::fromStdString(s.cvdStyle)}, {"cvdFillAnchor", QString::fromStdString(s.cvdFillAnchor)},
        {"footprintFill", QString::fromStdString(s.footprintFill)}, {"footprintIntensity", QString::fromStdString(s.footprintIntensity)},
        {"footprintCandle", QString::fromStdString(s.footprintCandle)}, {"footprintDustNotional", s.footprintDustNotional}, {"footprintNumbers", s.footprintNumbers}});
    const AppliedLadder want{s.showLadder, s.ladderWidthPx, s.showWallRadar, s.wallMultiple};
    if (m_appliedLadder == want) return;
    m_appliedLadder = want;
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
    if (liveTicks()) return;
    if (m_renderer) m_renderer->layers()->setLayerEnabled("ladder", on); // also when the setting already says so
    if (const auto error = m_model->apply({{"showLadder", on}}); !error.isEmpty())
        sLog_Warning("Ladder toggle rejected: " << error);
}

void HeatmapChartControls::requestWallRadar(bool on) {
    if (liveTicks()) return;
    if (m_renderer) { // also when the settings already say so
        m_renderer->layers()->setLayerEnabled("wallRadar", on);
        if (on) m_renderer->layers()->setLayerEnabled("ladder", true);
    }
    QJsonObject patch{{"showWallRadar", on}};
    if (on) patch["showLadder"] = true;
    if (const auto error = m_model->apply(patch); !error.isEmpty()) sLog_Warning("Wall radar toggle rejected: " << error);
}

void HeatmapChartControls::requestWallMultiple(double multiple) {
    if (liveTicks()) return;
    if (const auto error = m_model->apply({{"wallMultiple", multiple}}); !error.isEmpty())
        sLog_Warning("Wall threshold rejected: " << error);
}

void HeatmapChartControls::requestLadderWidth(int px) {
    if (liveTicks()) return;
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

// During a pan the camera leads the trade publication by a frame or two.
// Keep the last key only on the same grid. The menu and API always see the
// current selection, including Loading. A stationary wait must still surface.
bool HeatmapChartControls::deferRowLoading(const chart::FootprintSelection &current, RowSync source) {
    const auto frame = m_renderer ? m_renderer->currentFrameContext() : MappingFrameContext{};
    const auto &cam = frame.raster;
    const RowDisplay next{current.generation, cam.tick, cam.colPxF, cam.rowPxF, cam.drawnStartMs, cam.drawnMinPrice, cam.tickSupplied};
    if (m_waitingForRows && m_rowDisplay && source != RowSync::MenuOpening && source != RowSync::LoadingExpired) {
        const auto &last = *m_rowDisplay;
        if (last.generation == next.generation && last.tick == next.tick && last.supplied == next.supplied &&
            qFuzzyCompare(last.columnPixels, next.columnPixels) && qFuzzyCompare(last.rowPixels, next.rowPixels)) {
            const bool moved = last.start != next.start || last.low != next.low;
            if (!m_rowLoadingTimer->isActive() || (frame.viewportDragging && moved)) m_rowLoadingTimer->start();
            m_rowDisplay = next;
            return true;
        }
    }
    m_rowLoadingTimer->stop();
    m_rowDisplay.reset();
    if (current.rows.issue == chart::FootprintRowIssue::None && current.rows.step.units) m_rowDisplay = next;
    return false;
}

void HeatmapChartControls::syncFootprintRows(RowSync source) {
    const bool opening = source == RowSync::MenuOpening;
    if (!m_header || (!opening && m_header->footprintMenu()->isVisible())) return;
    const auto current = m_renderer ? m_renderer->agentPort().footprintRows() : chart::FootprintSelection{};
    if (opening) m_menuRows = current;
    m_waitingForRows = current.rows.issue == chart::FootprintRowIssue::Loading;
    if (source != RowSync::FrameReady) readWaitingRowsAfterSync();
    if (deferRowLoading(current, source)) return;
    const auto unit = PriceUnits::instance().unitFor(current.symbol);
    const auto price = [unit](chart::FootprintStep step) -> QString {
        if (!step.units) return {};
        if (unit.scaled()) return chartheader::tickText(step.units, double(step.scale), unit);
        if (step.scale == 1) return QString::number(step.units);
        return QLocale::c().toString(step.price(), 'f', QLocale::FloatingPointShortest);
    };
    std::vector<HeaderStripModel::RowChoice> choices;
    if (opening && m_renderer)
        for (const auto step : m_renderer->agentPort().manualFootprintSteps())
            choices.push_back({step.units, step.scale, price(step)});
    m_header->setFootprintRows(current.rows, price(current.rows.step), current.reason(), opening, choices);
}

void HeatmapChartControls::setHeader(HeaderStripModel *header) {
    if (m_header) disconnect(m_header, nullptr, this, nullptr);
    disconnect(m_rowsAfterMenu);
    m_waitingForRows = false;
    m_menuRows.reset();
    m_rowLoadingTimer->stop();
    m_rowDisplay.reset();
    m_header = header;
    if (!header) return;
    connect(header, &HeaderStripModel::tickPresetRequested, this, [this](qint64 units) { requestTickPreset(units); });
    connect(header, &HeaderStripModel::volumeSettingsRequested, this, [this](QQuickItem *anchor) {
        if (liveTicks() || !m_hooks.openSettings) return;
        m_hooks.openSettings("Volume");
        if (m_dialog) m_dialog->focusVolume(anchor);
    });
    // The last entry of each layer menu: that feature's section of the settings.
    connect(header, &HeaderStripModel::settingsSectionRequested, this, &HeatmapChartControls::openSettings);
    connect(header, &HeaderStripModel::liquidityRangeEdited, this, &HeatmapChartControls::requestLiquidityRange);
    connect(header, &HeaderStripModel::candlesToggled, this, &HeatmapChartControls::scheduleSync);
    connect(header, &HeaderStripModel::crosshairSelected, this, [this](bool on) {
        if (const auto error = m_model->apply({{"crosshair", on}}); !error.isEmpty())
            sLog_Warning("Pointer mode rejected: " << error);
    });
    connect(header, &HeaderStripModel::heatmapExtendToggled, this, [this](bool on) {
        if (liveTicks()) return;
        if (const auto error = m_model->apply({{"extendHeatmap", on}}); !error.isEmpty())
            sLog_Warning("Heatmap extend toggle rejected: " << error);
    });
    connect(header, &HeaderStripModel::profilesToggled, this, [this](bool enabled) {
        if (liveTicks()) return;
        if (m_renderer) m_renderer->layers()->setProfilesEnabled(enabled);
    });
    connect(header, &HeaderStripModel::profileMeasureSelected, this, [this](const QString& measure) {
        if (liveTicks()) return;
        if (m_renderer) m_renderer->candles()->profiles.setMeasure(measure);
    });
    // Squares and session are saved chart settings; the model change applies them.
    connect(header, &HeaderStripModel::profileSquaresSelected, this, [this](const QString& squares) {
        if (liveTicks()) return;
        if (const auto error = m_model->apply({{"profileSquares", squares}}); !error.isEmpty())
            sLog_Warning("Profile squares rejected: " << error);
    });
    connect(header, &HeaderStripModel::profileSessionSelected, this, [this](const QString& session) {
        if (liveTicks()) return;
        if (const auto error = m_model->apply({{"profileSession", session}}); !error.isEmpty()) {
            sLog_Warning("Profile session rejected: " << error);
            return;
        }
        // Only a menu selection requests an interval. Restore and sync preserve manual choices.
        if (const auto ms = chart::profileDefaultTimeframe(session.toStdString()); ms && m_header)
            m_header->selectTimeframe(ms);
    });
    connect(header, &HeaderStripModel::profileNakedSelected, this, [this](const QString& naked) {
        if (liveTicks()) return;
        if (const auto error = m_model->apply({{"profileNaked", naked}}); !error.isEmpty())
            sLog_Warning("Profile naked levels rejected: " << error);
    });
    connect(header, &HeaderStripModel::candleStyleSelected, this, &HeatmapChartControls::requestCandleStyle);
    connect(header, &HeaderStripModel::palettePresetSelected, this, [this](const QString &preset) {
        if (liveTicks()) return;
        if (const auto error = m_model->apply({{"palettePreset", preset}}); !error.isEmpty())
            sLog_Warning("Palette preset rejected: " << error);
    });
    connect(header, &HeaderStripModel::footprintOptionSelected, this, [this](const QString &key, const QVariant &value) {
        if (liveTicks()) return;
        if (const auto error = m_model->apply({{key, QJsonValue::fromVariant(value)}}); !error.isEmpty())
            sLog_Warning("Footprint option rejected: " << error);
    });
    connect(header, &HeaderStripModel::footprintRowsOpening, this, [this] { syncFootprintRows(RowSync::MenuOpening); });
    // Leave an open menu's selection intact until its action has run.
    m_rowsAfterMenu = connect(header->footprintMenu(), &QMenu::aboutToHide, this,
                              [this] { syncFootprintRows(); }, Qt::QueuedConnection);
    connect(header, &HeaderStripModel::footprintStepRequested, this, [this](qint64 units, qint64 scale) {
        if (m_renderer && m_menuRows && !liveTicks()) {
            const auto error = m_renderer->agentPort().selectFootprintStep(*m_model, *m_menuRows, {units, scale});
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
    if (liveTicks()) return;
    // Process-only while dragging, persisted on release (one write per edit).
    if (const auto error = m_model->apply({{"sensitivityMin", low},
                                           {"sensitivityMax", high}}, persist); !error.isEmpty())
        sLog_Warning("Liquidity range rejected: " << error);
}

void HeatmapChartControls::requestLabels(bool show) {
    if (liveTicks()) return;
    if (const auto error = m_model->apply({{"showLabels", show}}); !error.isEmpty())
        sLog_Warning("Labels toggle rejected: " << error);
    syncNow();
}

void HeatmapChartControls::requestLabelCurrency(bool usd) {
    if (liveTicks()) return;
    if (const auto error = m_model->apply({{"labelCurrency", usd ? "usd" : "asset"}}); !error.isEmpty())
        sLog_Warning("Label currency rejected: " << error);
    syncNow();
}

void HeatmapChartControls::requestLabelSize(double minPx, double maxPx) {
    if (liveTicks()) return;
    if (const auto error = m_model->apply({{"textMinPx", minPx}, {"textMaxPx", maxPx}}); !error.isEmpty())
        sLog_Warning("Label size rejected: " << error);
    syncNow();
}

void HeatmapChartControls::requestCandleStyle(int style) {
    if (liveTicks()) return;
    // Saved; the model change reaches the chart (onModelChanged).
    if (const auto error = m_model->apply({{"candleStyle", kCandleStyleKeys[std::clamp(style, 0, 2)]}}); !error.isEmpty())
        sLog_Warning("Candle style rejected: " << error);
    syncNow();
}

void HeatmapChartControls::openSettings(const QString &section) {
    if (!liveTicks() && m_hooks.openSettings) m_hooks.openSettings(section);
}

// The chart text size presets the menu offers (textMinPx/textMaxPx; Chart settings takes any
// values). Never below the 13 px MSDF floor.
namespace {
struct SizePreset {
    const char *name;
    double minPx, maxPx;
};
constexpr SizePreset kLabelSizes[] = {{"Small", 13, 15}, {"Medium", 13, 18}, {"Large", 16, 22}};
constexpr int kLadderWidths[] = {60, 90, 120, 180, 240};
constexpr double kWallMultiples[] = {2, 3, 4, 6, 8};
constexpr double kTradeMinimums[] = {0, -1, 100, 1000, 10000, 100000}; // -1: the visible median

// The sections "More settings" lists, by the names the settings dialog knows them.
struct SettingsEntry {
    const char *name, *text, *section;
};
constexpr SettingsEntry kSettingsSections[] = {
    {"chartMenuSettingsCandles", "Candles…", "Candles"},
    {"chartMenuSettingsVolume", "Volume…", "Volume"},
    {"chartMenuSettingsHeatmap", "Heatmap…", "Heatmap"},
    {"chartMenuSettingsFootprint", "Footprint…", "Footprint"},
    {"chartMenuSettingsOrderFlow", "Order flow…", "Order Flow"},
    {"chartMenuSettingsTrades", "Trade bubbles…", "Trades"},
    {"chartMenuSettingsTpo", "Market profile…", "TPO"},
    {"chartMenuSettingsTick", "Tick and live data…", "Tick"},
    {"chartMenuSettingsAdvanced", "Advanced…", "Advanced"}};

QMenu *addSubmenu(QMenu *parent, const char *title, const char *name, const QString &tip = {}) {
    auto *menu = new HeaderMenu(QString::fromUtf8(title), parent);
    menu->setObjectName(name);
    menu->setToolTipsVisible(true);
    if (!tip.isEmpty()) menu->menuAction()->setToolTip(tip);
    parent->addMenu(menu);
    return menu;
}

QString number(double value) { return QLocale::c().toString(value, 'g', 6); }
QString widthText(int px) { return QStringLiteral("%1 px").arg(px); }
QString sizeText(double minPx, double maxPx) { return QStringLiteral("%1–%2 px").arg(number(minPx), number(maxPx)); }
QString wallText(double multiple) { return QStringLiteral("%1× side median").arg(number(multiple)); }
QString tradeMinimumText(double value, const QString &quote) {
    if (value == 0) return QStringLiteral("All trades");
    if (value < 0) return QStringLiteral("Auto (median in view)");
    return LiquidityRangeScale::amountText(value) + QLatin1Char(' ') + quote;
}

// Marks the preset (its data) equal to `current` and shows `text` on the submenu's own row. A
// value no preset has (the settings and the Agent API take any) is a marked row in its place
// among them, there only while it is current and not a choice.
void showPreset(QMenu *menu, double current, const QString &text) {
    delete menu->findChild<QAction *>("chartMenuCustomValue", Qt::FindDirectChildrenOnly);
    QAction *next = nullptr; // the first larger preset
    bool preset = false;
    for (QAction *action : menu->actions()) {
        const double value = action->data().toDouble();
        action->setChecked(value == current);
        preset = preset || value == current;
        if (!next && value > current) next = action;
    }
    setHeaderMenuValue(menu->menuAction(), text);
    if (preset) return;
    auto *custom = new QAction(text + QStringLiteral(" (current)"), menu);
    custom->setObjectName("chartMenuCustomValue");
    custom->setCheckable(true);
    custom->setEnabled(false);
    menu->findChild<QActionGroup *>()->addAction(custom);
    custom->setChecked(true);
    menu->insertAction(next, custom);
}
} // namespace

// An entry of the chart menu; without an action it is disabled (the host has no such hook).
QAction *HeatmapChartControls::addMenuEntry(QMenu *menu, const QString &text, const char *name, std::function<void()> run) {
    QAction *action = menu->addAction(text);
    action->setObjectName(name);
    action->setEnabled(bool(run));
    if (run) connect(action, &QAction::triggered, this, [run = std::move(run)] { run(); });
    return action;
}

QAction *HeatmapChartControls::addSettingsEntry(QMenu *menu, const QString &text, const char *name, const QString &section) {
    return addMenuEntry(menu, text, name, m_hooks.openSettings ? [this, section] { openSettings(section); }
                                                               : std::function<void()>());
}

bool HeatmapChartControls::liveTicks() const {
    return m_renderer && instrument::liveSeries(m_renderer->view()->controller().session().symbol);
}

bool HeatmapChartControls::orderFlowAvailable() const {
    return m_renderer && m_renderer->layers()->supportsFlowPanes() && m_header && m_header->chartAttached() &&
           !m_header->equity() && !m_header->symbol().startsWith("TICK:");
}

// The panes under price: which are on, then how the flow footer looks. Neither changes the other.
void HeatmapChartControls::addOrderFlowMenu(QMenu *menu) {
    auto *flow = addSubmenu(menu, "Order flow", "chartMenuOrderFlow", "Panes under price: the flow footer, CVD and RSI");
    auto toggle = [this, flow](const char *label, const char *name, const char *tip, auto setter) {
        auto *entry = flow->addAction(label);
        entry->setObjectName(name);
        entry->setCheckable(true);
        entry->setToolTip(tip);
        connect(entry, &QAction::triggered, this, [this, setter](bool checked) {
            if (orderFlowAvailable()) (m_renderer->layers()->*setter)(checked);
        });
    };
    addHeaderMenuHeading(flow, "Panes", "chartMenuFlowPanes");
    toggle("Flow footer", "chartMenuFlowFooter", "Delta, cumulative delta and volume in a table under the candles",
           &chart::LayerVisibility::writeFlowFooter);
    toggle("CVD", "chartMenuCvd", "Cumulative volume delta: the running total of buy minus sell volume",
           &chart::LayerVisibility::showCvd);
    toggle("RSI 14", "chartMenuRsi", "Relative strength index over 14 closed candles", &chart::LayerVisibility::showRsi);
    flow->addSeparator();
    addHeaderMenuHeading(flow, "Footer style", "chartMenuFlowStyle");
    auto *modes = new QActionGroup(flow);
    auto addMode = [&](const char *label, const char *name, const QString &mode, const char *tip) {
        auto *entry = flow->addAction(label);
        entry->setObjectName(name);
        entry->setCheckable(true);
        entry->setToolTip(tip);
        modes->addAction(entry);
        connect(entry, &QAction::triggered, this, [this, mode] {
            if (orderFlowAvailable()) m_renderer->layers()->writeFooterMode(mode);
        });
    };
    addMode("Colored cells", "chartMenuFlowCells", "exact",
            "A coloured cell for every interval. Point at a cell to see its interval and exact values. "
            "100 ms charts use one-second totals.");
    addMode("Adaptive text", "chartMenuFlowAdaptive", "adaptive",
            "Numbers only. As you zoom out it prints fewer intervals so the text never overlaps. "
            "Each number is still one interval, not a sum of the ones left out.");
    flow->addSeparator();
    addSettingsEntry(flow, "Order flow settings…", "chartMenuFlowSettings", "Order Flow");
}

// Each overlay switch heads its own parameters, whose rows show the current value.
void HeatmapChartControls::addOverlayGroups(QMenu *menu) {
    auto toggle = [&](const char *text, const char *name, const char *tip, std::function<void()> run) {
        QAction *action = addMenuEntry(menu, text, name, std::move(run));
        action->setCheckable(true);
        action->setToolTip(QString::fromUtf8(tip));
    };
    auto presets = [&](const char *title, const char *name, const QString &tip, const char *presetName, const auto &values,
                       const auto &text, const auto &pick) {
        QMenu *submenu = addSubmenu(menu, title, name, tip);
        auto *group = new QActionGroup(submenu);
        for (const auto value : values) {
            QAction *action = addMenuEntry(submenu, text(value), presetName, [pick, value] { pick(value); });
            action->setCheckable(true);
            action->setData(value);
            group->addAction(action);
        }
    };
    toggle("Trade bubbles", "chartMenuTrades",
           "Live trades of this session at their price; buys use the bid colour, sells the ask colour. No history.", [this] {
        if (liveTicks()) return;
        const auto error = m_model->apply({{"showTrades", !m_model->settings().showTrades}});
        if (!error.isEmpty()) sLog_Warning("Trades toggle rejected: " << error);
    });
    const auto tradeText = [this](double value) { return tradeMinimumText(value, m_header->quoteAsset()); };
    presets("Minimum trade value", "chartMenuTradeSize", {}, "chartMenuTradeSizePreset", kTradeMinimums, tradeText,
            [this](double value) {
        if (liveTicks()) return;
        const auto error = m_model->apply({{"tradeMinNotional", value}});
        if (!error.isEmpty()) sLog_Warning("Trade size rejected: " << error);
    });
    menu->addSeparator();
    toggle("Order book ladder", "chartMenuLadder",
           "Resting book size per chart row in a strip at the right edge (needs the heatmap tick grid)",
           [this] { requestLadder(!(m_renderer && m_renderer->layers()->ladderEnabled())); });
    presets("Ladder width", "chartMenuLadderWidth", "The length of the ladder's longest bar", "chartMenuLadderWidthPreset",
            kLadderWidths, widthText, [this](int px) { requestLadderWidth(px); });
    toggle("Wall radar", "chartMenuWallRadar",
           "Mark ladder rows at or above the wall threshold and point at walls outside the view. "
           "Turning it on also shows the ladder it draws on.",
           [this] { requestWallRadar(!(m_renderer && m_renderer->layers()->wallRadarEnabled())); });
    presets("Wall threshold", "chartMenuWallMultiple",
            "How large a ladder row must be to count as a wall. Side median is the middle size of the rows on the same side "
            "(bids or asks), taken from the 32 rows nearest the best price, empty ones left out.",
            "chartMenuWallMultiplePreset", kWallMultiples, wallText, [this](double multiple) { requestWallMultiple(multiple); });
    menu->addSeparator();
    toggle("Liquidity labels", "chartMenuLabels",
           "The resting size inside each coloured heatmap cell. They show once every label in view fits: zoom in if none do.",
           [this] { requestLabels(!m_model->settings().showLabels); });
    QMenu *currency = addSubmenu(menu, "Label currency", "chartMenuCurrency",
                                 "Liquidity labels as value (size × price) or as an amount of the asset");
    auto *currencyGroup = new QActionGroup(currency);
    for (const bool usd : {true, false}) {
        QAction *action = addMenuEntry(currency, usd ? "USD ($1.24M)" : "Asset (12.5)",
                                       usd ? "chartMenuCurrencyUsd" : "chartMenuCurrencyAsset",
                                       [this, usd] { requestLabelCurrency(usd); });
        action->setCheckable(true);
        action->setData(usd ? 1 : 0);
        currencyGroup->addAction(action);
    }
    QMenu *size = addSubmenu(menu, "Cell text size", "chartMenuLabelSize",
                             "The smallest and largest text in chart cells: liquidity labels, footprint numbers and profile letters. "
                             "Text grows with its cell between the two.");
    auto *sizeGroup = new QActionGroup(size);
    for (int i = 0; i < int(std::size(kLabelSizes)); ++i) {
        const auto preset = kLabelSizes[i];
        QAction *action = addMenuEntry(size, QStringLiteral("%1 (%2)").arg(preset.name, sizeText(preset.minPx, preset.maxPx)),
                                       "chartMenuLabelSizePreset", [this, preset] { requestLabelSize(preset.minPx, preset.maxPx); });
        action->setCheckable(true);
        action->setData(i);
        sizeGroup->addAction(action);
    }
}

// What is not about reading the chart: workspace, commands, diagnostics.
void HeatmapChartControls::addWorkspaceMenus(QMenu *menu) {
    QMenu *layouts = addSubmenu(menu, "Layouts", "chartMenuLayouts", "Save, restore or reset a workspace layout");
    addMenuEntry(layouts, "Save current layout…", "chartMenuSaveLayout", m_hooks.saveLayout);
    addMenuEntry(layouts, "Restore layout…", "chartMenuRestoreLayout", m_hooks.restoreLayout);
    addMenuEntry(layouts, "Reset to default layout", "chartMenuResetLayout", m_hooks.resetLayout);
    // The header adds its own commands above these (Quick Search, Screenshot, Keyboard Shortcuts).
    QMenu *utilities = addSubmenu(menu, "Utilities", "chartMenuUtilities", "Search, screenshot, shortcuts and font");
    // The host's file-only screenshot, for callers that find it by name: the visible entry is the header's.
    addMenuEntry(utilities, "Save chart screenshot", "chartMenuScreenshot", m_hooks.screenshot)->setVisible(false);
    utilities->addSeparator();
    addMenuEntry(utilities, "Font…", "chartMenuFont", m_hooks.fontSettings);
    QMenu *debug = addSubmenu(menu, "Diagnostics", "chartMenuDiagnostics", "Heatmap telemetry and advanced rendering settings");
    addMenuEntry(debug, "Heatmap telemetry", "chartMenuTelemetry",
                 [this] { requestTelemetryVisible(!m_model->settings().showTelemetry); })->setCheckable(true);
    addSettingsEntry(debug, "Advanced settings…", "chartMenuDebugSettings", "Advanced");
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
    addSettingsEntry(menu, "Chart settings…", "chartMenuSettings", "Chart");
    QMenu *sections = addSubmenu(menu, "More settings", "chartMenuSettingsSections", "Open the settings at one feature");
    for (const auto &[name, text, section] : kSettingsSections)
        addSettingsEntry(sections, QString::fromUtf8(text), name, QString::fromLatin1(section));
    menu->addSeparator();
    addOrderFlowMenu(menu);
    menu->addSeparator();
    addOverlayGroups(menu);
    menu->addSeparator();
    addWorkspaceMenus(menu);
    refreshChartMenu();
}

void HeatmapChartControls::refreshOrderFlowMenu(QMenu *flow) {
    const auto action = [flow](const char *name) { return flow->findChild<QAction *>(name); };
    const auto *layers = m_renderer ? m_renderer->layers() : nullptr;
    flow->menuAction()->setVisible(orderFlowAvailable());
    QStringList shown;
    for (const auto &[name, text, on] : {std::tuple{"chartMenuFlowFooter", "Footer", layers && layers->flowFooter()},
                                         std::tuple{"chartMenuCvd", "CVD", layers && layers->cvdStripPx() > 0},
                                         std::tuple{"chartMenuRsi", "RSI", layers && layers->rsiStripPx() > 0}}) {
        action(name)->setChecked(on);
        if (on) shown << text;
    }
    setHeaderMenuValue(flow->menuAction(), shown.isEmpty() ? QStringLiteral("Off") : shown.join(QStringLiteral(", ")));
    // The style can be set while the footer is hidden: say why nothing on the chart changes.
    setHeaderMenuValue(action("chartMenuFlowStyle"), layers && layers->flowFooter() ? QString() : QStringLiteral("Footer off"));
    action("chartMenuFlowCells")->setChecked(layers && layers->footerCells());
    action("chartMenuFlowAdaptive")->setChecked(layers && !layers->footerCells());
}

void HeatmapChartControls::refreshChartMenu() {
    QMenu *menu = m_header ? m_header->chartMenu() : nullptr;
    if (!menu || !menu->findChild<QMenu *>("chartMenuOrderFlow")) return;
    const auto &s = m_model->settings();
    const auto submenu = [menu](const char *name) { return menu->findChild<QMenu *>(name); };
    const auto show = [menu](const char *name, bool on, const QString &value = {}) {
        auto *action = menu->findChild<QAction *>(name);
        action->setChecked(on);
        setHeaderMenuValue(action, value);
        return action;
    };
    refreshOrderFlowMenu(submenu("chartMenuOrderFlow"));

    const QString quote = m_header->quoteAsset();
    show("chartMenuTrades", s.showTrades);
    for (QAction *preset : submenu("chartMenuTradeSize")->actions())
        if (preset->objectName() == "chartMenuTradeSizePreset") preset->setText(tradeMinimumText(preset->data().toDouble(), quote));
    showPreset(submenu("chartMenuTradeSize"), s.tradeMinNotional,
               s.tradeMinNotional < 0 ? QStringLiteral("Auto") : tradeMinimumText(s.tradeMinNotional, quote));
    submenu("chartMenuTradeSize")->menuAction()->setToolTip(
        QStringLiteral("Hide bubbles worth less than this (size × price, in %1). Auto hides those below the median of the trades "
                       "in view. The trades still count everywhere else.").arg(quote));

    const auto *layers = m_renderer ? m_renderer->layers() : nullptr;
    const bool ladder = layers && layers->ladderEnabled(), radar = layers && layers->wallRadarEnabled();
    show("chartMenuLadder", ladder)->setEnabled(layers && !liveTicks());
    showPreset(submenu("chartMenuLadderWidth"), s.ladderWidthPx, widthText(s.ladderWidthPx));
    show("chartMenuWallRadar", radar, radar && !ladder ? QStringLiteral("Ladder off") : QString())->setEnabled(layers && !liveTicks());
    showPreset(submenu("chartMenuWallMultiple"), s.wallMultiple, wallText(s.wallMultiple));

    show("chartMenuLabels", s.showLabels, layers && !layers->heatmapEnabled() ? QStringLiteral("Heatmap off") : QString());
    const bool usd = s.labelCurrency == "usd";
    menu->findChild<QAction *>("chartMenuCurrencyAsset")->setText(m_header->baseAsset() + QStringLiteral(" (12.5)"));
    showPreset(submenu("chartMenuCurrency"), usd ? 1 : 0, usd ? QStringLiteral("USD") : m_header->baseAsset());
    const auto size = std::find_if(std::begin(kLabelSizes), std::end(kLabelSizes),
                                   [&](const SizePreset &p) { return p.minPx == s.textMinPx && p.maxPx == s.textMaxPx; });
    showPreset(submenu("chartMenuLabelSize"), size == std::end(kLabelSizes) ? -1 : double(size - std::begin(kLabelSizes)),
               sizeText(s.textMinPx, s.textMaxPx));

    const bool supported = !liveTicks();
    for (const char* name : {"chartMenuTradeSize", "chartMenuLadderWidth", "chartMenuWallMultiple",
                             "chartMenuCurrency", "chartMenuLabelSize", "chartMenuSettingsSections"})
        submenu(name)->menuAction()->setEnabled(supported);
    for (const char* name : {"chartMenuTrades", "chartMenuLabels"})
        menu->findChild<QAction*>(name)->setEnabled(supported);
    menu->findChild<QAction*>("chartMenuSettings")->setEnabled(supported && bool(m_hooks.openSettings));
    show("chartMenuTelemetry", s.showTelemetry)->setEnabled(bool(m_dock));
    menu->findChild<QAction *>("chartMenuTelemetry")->setToolTip(
        m_dock ? "Show detailed heatmap diagnostics" : "Heatmap telemetry is unavailable without its dock");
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
        m_renderer->candles()->setStockSessions(s);
        m_renderer->view()->controller().timeAxis().setSkipWeekends(s.skipStockWeekends);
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
    if (liveTicks()) {
        st.disabledReason = QStringLiteral("Heatmap unavailable for tick candles");
        return st;
    }
    st.enabled = layer != nullptr;
    st.manualUnits = layer ? layer->manualTickUnits() : m_model->settings().manualTick;
    if (!layer) {
        st.disabledReason = QStringLiteral("No chart is attached");
        return st;
    }
    st.drawnUnits = layer->tickUnits();
    st.suggested = layer->tickSuggested();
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
        // Clock choices must fit the profile session that will return with them.
        const bool profiles = m_renderer && (liveTicks() ? m_renderer->layers()->profilesRequested()
                                                         : m_renderer->layers()->profilesEnabled());
        m_header->setProfileState(profiles, m_renderer ? m_renderer->candles()->profiles.measure() : QStringLiteral("time"));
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
    if (liveTicks()) return;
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
