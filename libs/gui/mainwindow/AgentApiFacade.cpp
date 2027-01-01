#include "AgentApiFacade.hpp"
#include "models/ChartInstrument.hpp"
#include "chart/core/ExecutionAxis.hpp"
#include "GuiApiServer.h"
#include "AgentApiSnapshots.hpp"
#include "SymbolSwitchController.hpp"
#include "HeatmapChartControls.hpp"
#include "UnifiedGridRenderer.h"
#include "PerformanceMonitor.hpp"
#include "SentinelLogging.hpp"
#include "config/AgentHostMode.hpp"
#include "config/GuiConfigStore.hpp"
#include "datasources/RemoteGridDataSource.hpp"
#include "render/heatmap/HeatmapDataService.hpp"
#include "render/heatmap/HeatmapGpuLayer.hpp"
#include "widgets/ChartDock.hpp"
#include "widgets/StockChartDock.hpp"
#include "widgets/StatusBar.hpp"
#include "widgets/HeaderStripModel.hpp"
#include <QQuickItem>
#include "widgets/HeatmapSettingsDialog.hpp"
#include "widgets/HeatmapTelemetryDock.hpp"
#include <QDateTime>
#include <QDir>
#include <QApplication>
#include <QMenu>
#include <QPainter>
#include <QUuid>

AgentApiFacade::AgentApiFacade(Context context)
    : m_context(std::move(context)),
      m_agentApiSessionId(QUuid::createUuid().toString(QUuid::WithoutBraces)) {}

AgentApiFacade::~AgentApiFacade() { stopServer(); }

void AgentApiFacade::stopServer() {
    // stop() closes the listener; destruction also cancels socket timers and wall callbacks.
    if (m_guiApiServer) m_guiApiServer->stop();
    m_guiApiServer.reset();
}

quint16 AgentApiFacade::port() const { return m_guiApiServer ? m_guiApiServer->port() : 0; }

void AgentApiFacade::supersede() {
    if (m_guiApiServer) m_guiApiServer->supersedePendingSymbolSwitch();
}
void AgentApiFacade::complete(const QString& symbol) {
    if (m_guiApiServer) m_guiApiServer->completeSymbolSwitch(symbol);
}
void AgentApiFacade::fail(const QString& symbol, const QString& code, const QString& message) {
    if (m_guiApiServer) m_guiApiServer->failSymbolSwitch(symbol, code, message);
}
void AgentApiFacade::selectionChanged() {
    ++m_agentApiSelectionEpoch;
    resetReceivedAt();
}
void AgentApiFacade::connectionChanged(bool connected) {
    if (connected != m_context.connected()) {
        ++m_agentApiSelectionEpoch;
        resetReceivedAt();
    }
}
void AgentApiFacade::timeframeChanged() {
    ++m_agentApiSelectionEpoch;
    m_candlesReceivedAtMs.reset();
}
void AgentApiFacade::candlesReceived() { m_candlesReceivedAtMs = QDateTime::currentMSecsSinceEpoch(); }
void AgentApiFacade::bookReceived() { m_bookReceivedAtMs = QDateTime::currentMSecsSinceEpoch(); }

AgentApiFacade::ServerConfig AgentApiFacade::resolveServerConfig() {
    const auto& clientConfig = GuiConfigStore::instance().clientConfig();
    const int defaultPort = clientConfig.gui.apiPort;
    int port = defaultPort;
    if (qEnvironmentVariableIsSet("SENTINEL_GUI_API_PORT")) {
        bool ok = false;
        const int envPort = qEnvironmentVariableIntValue("SENTINEL_GUI_API_PORT", &ok);
        if (ok) {
            port = envPort;
        } else {
            sLog_Warning("Invalid SENTINEL_GUI_API_PORT, using config port: value="
                         << qEnvironmentVariable("SENTINEL_GUI_API_PORT") << " port=" << defaultPort);
        }
    }

    if (port < 0 || port > 65535) {
        sLog_Warning("GUI API port out of range, using config port: port=" << port
                     << " configPort=" << defaultPort);
        port = defaultPort;
    }
    if (port == 0) {
        sLog_App("GUI API disabled (api_port=0)");
        return {true, 0, {}};
    }

    QString screenshotDir = QString::fromStdString(clientConfig.gui.screenshotDir);
    if (qEnvironmentVariableIsSet("SENTINEL_GUI_SCREENSHOT_DIR")) {
        const QString envDir = qEnvironmentVariable("SENTINEL_GUI_SCREENSHOT_DIR");
        if (!envDir.isEmpty()) {
            screenshotDir = envDir;
        }
    }
    if (screenshotDir.isEmpty()) {
        screenshotDir = QDir::currentPath() + "/screenshots";
    }
    // --agent-host: the host owns this directory; config and the env var must not redirect it.
    if (AgentHostMode::active()) screenshotDir = AgentHostMode::screenshotDir();

    return {false, port, screenshotDir};
}

void AgentApiFacade::setupGuiApiServer() {
    const auto config = resolveServerConfig();
    if (config.disabled) return;
    const int port = config.port;
    const QString& screenshotDir = config.screenshotDir;

    m_guiApiServer = std::make_unique<GuiApiServer>(m_context.window,
                                                    m_context.heatmapDock() ? m_context.heatmapDock()->qquickView() : nullptr,
                                                    [this]() { return agentApiStateSnapshot(); },
                                                    [this]() { return chartAgentPort().snapshot(agentApiMetadata()); },
                                                    [this](const AgentApi::ValidationResult& q) { return agentApiCandlesSnapshot(q); },
                                                    [this](int levels) { return agentApiBookSnapshot(levels); },
                                                    [this](qint64 windowMs, int limit) { return agentApiTradesSnapshot(windowMs, limit); },
                                                    [this](const heatmap::WallQuery& query,
                                                           std::function<void(heatmap::WallsSnapshot)> complete) {
                                                        auto* renderer = m_context.renderer();
                                                        if (!renderer || !renderer->gpuHeatmapLayer() || instrument::liveSeries(m_context.currentSymbol())) {
                                                            heatmap::WallsSnapshot unavailable;
                                                            unavailable.status = 503;
                                                            complete(std::move(unavailable));
                                                            return;
                                                        }
                                                        renderer->gpuHeatmapLayer()->scanWalls(query, std::move(complete));
                                                    },
                                                    [this](const QString& kind, const AgentApi::ControlBody& body) { return agentApiApplyControl(kind, body); },
                                                    [this]() { return chartAgentPort().rendered(); },
                                                    [this](quint64 revision) {
                                                        chartAgentPort().setControlRevision(revision, m_agentApiSelectionEpoch);
                                                    },
                                                    m_context.window);
    m_guiApiServer->setProfileSnapshot([this] { return chartAgentPort().profileSnapshot(); });
    m_guiApiServer->setHeatmapSnapshot([this] { return agentApiHeatmapSnapshot(); });
    m_guiApiServer->setDocksSnapshot([this] { return m_context.docksSnapshot(); });
    // Window capture uses QWidget::grab with visible QQuickView images composited.
    // Never use the screen-region target main.
    // Grab only Sentinel widgets. QQuickView content needs its own image because
    // QWidget::grab does not paint native window containers.
    m_guiApiServer->setWidgetGrab([this](const QString& target, QString* error) -> QImage {
        if (target == "window") {
            if (!m_context.window->isVisible()) {
                if (error) *error = "window_not_visible";
                return {};
            }
            QImage image = m_context.window->grab().toImage();
            if (image.isNull()) {
                if (error) *error = "window_grab_failed";
                return {};
            }
            QPainter painter(&image);
            const auto drawQuick = [&](QWidget* container, QQuickView* view) {
                if (!container || !container->isVisible() || !view || !view->isVisible()) return true;
                const QImage quickImage = view->grabWindow();
                if (quickImage.isNull()) return false;
                painter.drawImage(QRect(container->mapTo(m_context.window, QPoint{}), container->size()), quickImage);
                return true;
            };
            if (!drawQuick(m_context.qmlContainer(), m_context.qquickView()) ||
                (m_context.stockChartDock() && !drawQuick(m_context.stockChartDock()->qmlContainer(), m_context.stockChartDock()->qquickView()))) {
                if (error) *error = "window_quick_grab_failed";
                return {};
            }
            return image;
        }
        if (target == "statusBar") {
            if (!m_context.statusBar() || !m_context.statusBar()->isVisible()) {
                if (error) *error = "statusBar_not_visible";
                return {};
            }
            return m_context.statusBar()->grab().toImage();
        }
        // A screenshot of a hidden dock returns a visibility error. Showing or focusing
        // it belongs only to the docks API, never to this capture path.
        for (const auto& [id, dock] : m_context.docks()) {
            if (id != target) continue;
            if (!dock || !dock->isVisible() ||
                (target == "telemetry" && !m_context.heatmapTelemetryDock()->exposed())) {
                if (error) *error = target + "_not_visible";
                return {};
            }
            if (target == "telemetry") m_context.heatmapTelemetryDock()->refresh();
            QImage image = dock->grab().toImage();
            if (image.isNull()) {
                if (error) *error = target + "_grab_failed";
                return {};
            }
            if (target == "stockChart") {
                auto* container = m_context.stockChartDock()->qmlContainer();
                auto* view = m_context.stockChartDock()->qquickView();
                if (!container || !container->isVisible() || !view || !view->isVisible()) {
                    if (error) *error = "stockChart_view_not_visible";
                    return {};
                }
                const QImage quickImage = view->grabWindow();
                if (quickImage.isNull()) {
                    if (error) *error = "stockChart_grab_failed";
                    return {};
                }
                QPainter painter(&image);
                painter.drawImage(QRect(container->mapTo(dock, QPoint{}), container->size()), quickImage);
            }
            return image;
        }
        if (target == "chartmenu") {
            auto* header = m_context.heatmapDock() ? m_context.heatmapDock()->header() : nullptr;
            if (!header || !header->chartMenu()) {
                if (error) *error = "toolbar_not_visible";
                return {};
            }
            // A header menu a click opened (a layer chevron's, through /input target header):
            // that popup as drawn, then the header's popups closed so the GUI takes input again.
            // Any other open menu is left alone.
            const auto headerPopup = [header] {
                auto* open = qobject_cast<QMenu*>(QApplication::activePopupWidget());
                return header->isHeaderMenu(open) ? open : nullptr;
            };
            if (QMenu* open = headerPopup()) {
                const QImage image = open->grab().toImage();
                while (QMenu* popup = headerPopup()) popup->close();
                return image;
            }
            m_context.heatmapControls()->refreshChartMenu();
            header->chartMenu()->ensurePolished();
            header->chartMenu()->adjustSize();
            return header->chartMenu()->grab().toImage();
        }
        if (target == "toolbar") {
            // The header strip is drawn in the chart's scene: its region of the chart's grab.
            auto* header = m_context.heatmapDock() ? m_context.heatmapDock()->header() : nullptr;
            auto* view = m_context.qquickView();
            QQuickItem* strip = header ? header->strip() : nullptr;
            if (!strip || !strip->isVisible() || !view || !view->isVisible()) {
                if (error) *error = "toolbar_not_visible";
                return {};
            }
            const QImage chart = view->grabWindow();
            if (chart.isNull()) {
                if (error) *error = "toolbar_grab_failed";
                return {};
            }
            const qreal dpr = chart.devicePixelRatio();
            const QRectF area = strip->mapRectToScene(QRectF(0, 0, strip->width(), strip->height()));
            QImage image = chart.copy(QRectF(area.topLeft() * dpr, area.size() * dpr).toAlignedRect());
            image.setDevicePixelRatio(dpr);
            return image;
        }
        auto* dialog = m_context.openSettingsDialog();
        if (!dialog) {
            if (error) *error = "settings_unavailable";
            return {};
        }
        if (target.startsWith("settings:") && !dialog->selectSection(target.mid(9))) {
            if (error) *error = "settings_section_unavailable";
            return {};
        }
        return dialog->grab().toImage();
    });
    if (!m_guiApiServer->start(static_cast<quint16>(port), screenshotDir)) {
        sLog_Error("GUI API failed to bind on port " << port << ": " << m_guiApiServer->errorString());
    }
}

AgentApi::Metadata AgentApiFacade::agentApiMetadata() const {
    AgentApi::Metadata meta;
    meta.sessionId = m_agentApiSessionId;
    meta.symbol = m_context.currentSymbol();
    meta.selectionEpoch = m_agentApiSelectionEpoch;
    meta.observedAtMs = QDateTime::currentMSecsSinceEpoch();
    meta.stale = !m_context.connected();
    meta.coverage = "unknown";
    return meta;
}

AgentApi::StateSnapshot AgentApiFacade::agentApiStateSnapshot() const {
    AgentApi::StateSnapshot s;
    s.meta = agentApiMetadata();
    const auto frameStats = PerformanceMonitor::instance().frameStats();
    s.frameIdle = frameStats.idle;
    s.renderRateHz = frameStats.window.renderRateHz;
    if (frameStats.window.samples > 0) {
        s.frameP50Ms = frameStats.window.p50Ms;
        s.frameP95Ms = frameStats.window.p95Ms;
    }
    s.connected = m_context.connected();
    s.lastSubscriptionRefusal = m_context.symbolSwitch()->lastSubscriptionRefusal();
    s.serverConfigReady = m_context.serverConfigReady();
    const auto& client = GuiConfigStore::instance().clientConfig();
    s.serverHost = QString::fromStdString(client.server.host);
    bool portOk = false;
    const int port = QString::fromStdString(client.server.port).toInt(&portOk);
    if (portOk && port > 0 && port <= 65535) s.serverPort = port;
    if (m_context.serverConfigReady())
        AgentApi::applyAdvertisedServerConfig(s, GuiConfigStore::instance().serverConfig());
    if (instrument::liveVolume(s.meta.symbol)) {
        // The slot step that candle and viewport reads use. It is a position unit, never a duration.
        s.servedTimeframesMs = QList<qint64>{instrument::unitsPerVolumeSlot};
    } else if (instrument::liveTicks(s.meta.symbol)) {
        QList<qint64> steps;
        for (auto ticks : ChartInterval::liveSizes) steps << ticks * instrument::unitsPerTradeId;
        s.servedTimeframesMs = steps;
    } else if (instrument::candlesOnly(s.meta.symbol)) {
        const auto served = instrument::executionAxis(s.meta.symbol) ? chart::ExecutionAxis::intervals()
                                                                     : instrument::equityIntervals;
        s.servedTimeframesMs = QList<qint64>(served.begin(), served.end());
    }
    if (auto* renderer = m_context.renderer();
        renderer && renderer->gpuHeatmapLayer() && !instrument::candlesOnly(s.meta.symbol)) {
        // The newest live frame of the chart's symbol/timeframe.
        const qint64 at = renderer->gpuHeatmapLayer()->liveReceivedAtMs();
        s.heatmapReceivedAtMs = at > 0 ? std::optional<qint64>(at) : std::nullopt;
    }
    if (instrument::candlesOnly(s.meta.symbol) && m_context.renderer())
        s.activeTimeframeMs = chartAgentPort().snapshot().candleTimeframeMs;
    s.candlesReceivedAtMs = m_candlesReceivedAtMs;
    s.bookReceivedAtMs = m_bookReceivedAtMs;
    s.tradesReceivedAtMs = m_tradesReceivedAtMs;
    {
        if (auto* renderer = m_context.renderer()) {
            s.heatmapLayer = renderer->layers()->heatmapEnabled();
            s.footprintLayer = renderer->layers()->footprintEnabled();
            s.footprintSettings = chartAgentPort().footprintSettings();
            s.profilesLayer = renderer->layers()->profilesEnabled();
            const auto profileLook = chartAgentPort().profileLook();
            s.profileMeasure = profileLook["profileMeasure"].toString();
            s.profileSquares = profileLook["profileSquares"].toString();
            s.profileSession = profileLook["profileSession"].toString();
            s.profileNaked = profileLook["profileNaked"].toString();
            s.tpoTheme = renderer->tpo()->tpoTheme();
            s.ladderLayer = renderer->layers()->ladderEnabled();
            s.wallRadarLayer = renderer->layers()->wallRadarEnabled();
        }
    }
    s.candlesLayer = instrument::candlesOnly(s.meta.symbol) ? true : m_context.candlesEnabled();
    return s;
}

ChartAgentPort AgentApiFacade::chartAgentPort() const {
    auto* renderer = m_context.renderer();
    return renderer ? renderer->agentPort() : ChartAgentPort{};
}

QJsonObject AgentApiFacade::agentApiHeatmapSnapshot() const {
    const auto &s = m_context.heatmapSettings()->settings();
    const QJsonValue missing(QJsonValue::Null);
    auto* renderer = m_context.renderer();
    const auto* layer = renderer ? renderer->gpuHeatmapLayer() : nullptr;
    QJsonObject out{{"tickUnits", missing},
        {"offeredPresets", missing}, {"settled", missing}, {"drawnTimeframeMs", missing},
        {"drawnTickUnits", missing}, {"indicatorText", missing}, {"residentBytes", missing},
        {"gpuBytes", missing}, {"liveVersion", missing}, {"liveAgeMs", missing}, {"controllerStats", missing},
        {"settings", heatmap::settingsJson(s)}};
    out["ui"] = m_context.heatmapControls()->uiState();
    if (instrument::liveSeries(m_context.currentSymbol())) return out;
    if (m_context.heatmapDataService()) {
        const auto stats = m_context.heatmapDataService()->stats();
        out["service"] = QJsonObject{{"connected", m_context.heatmapDataService()->connected()},
            {"availabilityReady", m_context.heatmapDataService()->availability(m_context.currentSymbol().toStdString()).has_value()},
            {"committedCpuBytes", qint64(stats.committedCpuBytes)},
            {"chunkRequests", qint64(stats.fetcher.requests)}};
    } else out["service"] = missing;
    if (layer) {
        // Live layer state replaces the S6a placeholders (plan section 5).
        const auto state = layer->state();
        for (auto it = state.begin(); it != state.end(); ++it) out[it.key()] = it.value();
        if (renderer->tradeBubbleRenderFrame()->referencePending.load()) out["settled"] = false;
        out["tickUnits"] = state["tickUnits"];
    }
    return out;
}

AgentApi::ControlApply AgentApiFacade::agentApiApplyControl(const QString& kind, const AgentApi::ControlBody& body) {
    AgentApi::ControlApply out;
    if (kind == "docks") {
        if (instrument::candlesOnly(m_context.currentSymbol()) &&
            (body.dockFocus == "orderBook" || body.dockVisible.value("orderBook").toBool())) {
            out.status = 422;
            out.code = "candles_only";
            out.message = "Order Book is unavailable for this instrument";
            return out;
        }
        const bool persist = AgentHostMode::dockChangesPersist(body.persistDocks);
        out.data["visible"] = m_context.applyDocks(body.dockVisible, body.dockFocus, persist);
        out.data["persist"] = persist;
        out.viewportVersion = chartAgentPort().snapshot(agentApiMetadata()).viewportVersion.value_or(0);
        return out;
    }
    auto* renderer = m_context.renderer();
    if (!renderer) {
        out.status = 503; out.code = "chart_unavailable"; out.message = "Chart renderer is unavailable";
        return out;
    }
    if (instrument::liveSeries(m_context.currentSymbol()) &&
        (kind == "timeframe" || kind == "layers" || kind == "heatmap/settings" ||
         (kind == "viewport" && body.lockMid.value_or(false)))) {
        out.status = 422;
        out.code = "candles_only";
        out.message = instrument::liveVolume(m_context.currentSymbol())
            ? "The live 1 BTC interval is selected in the chart. Only candle viewport controls are available."
            : "Live tick intervals are selected in the chart. Only candle viewport controls are available.";
        return out;
    }
    const bool unlock = kind == "layers" && body.layers.size() == 1 && body.layers.value("footprintRowMode") == "auto"
        && chartAgentPort().footprintRows().rows.fixed;
    if (!unlock && instrument::candlesOnly(m_context.currentSymbol()) && (kind == "layers" || kind == "heatmap/settings")) {
        out.status = 422;
        out.code = "candles_only";
        out.message = "This instrument only serves candles";
        return out;
    }
    if (kind == "heatmap/settings") {
        // The settings model is the single source of truth: its changed() signal
        // drives the chart (tick policy, palette), the header, the
        // settings dialog and the telemetry dock (S6c).
        const auto error = m_context.heatmapSettings()->apply(body.heatmapSettings, body.persistHeatmapSettings);
        if (!error.isEmpty()) {
            out.status = 422; out.code = "invalid_settings"; out.message = error;
            return out;
        }
        sLog_App("Heatmap settings applied chart=main persist=" << body.persistHeatmapSettings);
        out.data = agentApiHeatmapSnapshot();
        out.data["persist"] = body.persistHeatmapSettings;
    } else if (kind == "input") {
        auto *view = m_context.heatmapDock() ? m_context.heatmapDock()->qquickView() : nullptr;
        out = m_agentInput.apply(view, renderer->mapRectToScene(renderer->boundingRect()), body.input);
        if (out.status != 200) return out;
    } else if (kind == "symbol") {
        if (!m_context.selectSymbol(body.symbol)) {
            out.status = 422; out.code = "invalid_symbol"; out.message = "Invalid symbol";
            return out;
        }
        out.data["symbol"] = body.symbol;
        if (m_context.symbolSwitch()->pendingSymbol() == body.symbol) out.pendingSymbol = body.symbol;
    } else if (kind == "timeframe") {
        m_context.selectTimeframe(body.timeframeMs);
        out.data["linked"] = true;
        out.data["heatmapTimeframeMs"] = body.timeframeMs;
        out.data["candleTimeframeMs"] = body.timeframeMs;
    } else if (kind == "viewport") {
        out = chartAgentPort().applyViewport(body);
        if (out.status != 200) return out;
    } else if (kind == "layers") {
        const auto patch = ChartAgentPort::footprintPatch(body.layers);
        if (!patch.isEmpty()) {
            const bool stale = patch.contains("footprintRowMode") && chartAgentPort().footprintRows().symbol != m_context.currentSymbol();
            const auto error = stale ? QStringLiteral("Footprint selection changed")
                                     : chartAgentPort().applyFootprintPatch(*m_context.heatmapSettings(), patch);
            if (!error.isEmpty()) { out.status = 422; out.code = "invalid_settings"; out.message = error; return out; }
        }
        auto* header = m_context.heatmapDock() ? m_context.heatmapDock()->header() : nullptr;
        chartAgentPort().applyTpoLook(body.layers);
        chartAgentPort().applyProfileLook(body.layers);
        for (auto it = body.layers.begin(); it != body.layers.end(); ++it) {
            if (it.key() == "footprintRowMode") continue;
            const bool enabled = it.value().toBool();
            if (ChartAgentPort::isTpoLookKey(it.key()) || AgentApi::isLayerKey(it.key(), AgentApi::LayerKeyKind::ProfileLook)) continue;
            if (it.key() == "candles") {
                m_context.setCandlesEnabled(enabled);
            } else {
                m_context.setLayerEnabled(it.key(), enabled);
            }
        }
        if (header) header->setLayerToggleStates(renderer->layers()->heatmapEnabled(), renderer->layers()->footprintEnabled());
        const auto state = agentApiStateSnapshot();
        auto layerState = chartAgentPort().footprintSettings();
        const QJsonObject toggles{{"heatmap", state.heatmapLayer.value_or(false)},
                                          {"candles", state.candlesLayer.value_or(false)},
                                          {"footprint", state.footprintLayer.value_or(false)},
                                          {"ladder", state.ladderLayer.value_or(false)},
                                          {"wallRadar", state.wallRadarLayer.value_or(false)}};
        for (auto it = toggles.begin(); it != toggles.end(); ++it) layerState[it.key()] = it.value();
        const auto look = chartAgentPort().tpoLook();
        for (auto it = look.begin(); it != look.end(); ++it) layerState[it.key()] = it.value();
        const auto profiles = chartAgentPort().profileLook();
        for (auto it = profiles.begin(); it != profiles.end(); ++it) layerState[it.key()] = it.value();
        out.data["layers"] = layerState;
    }
    if (!out.viewportVersion) out.viewportVersion = chartAgentPort().snapshot(agentApiMetadata()).viewportVersion.value_or(0);
    return out;
}

std::optional<AgentApi::CandleSnapshot> AgentApiFacade::agentApiCandlesSnapshot(
    const AgentApi::ValidationResult& query) const {
    if (instrument::liveSeries(m_context.currentSymbol()))
        return chartAgentPort().liveCandles(query, agentApiMetadata());
    const auto* remote = dynamic_cast<const RemoteGridDataSource*>(m_context.dataSource());
    const auto* buffer = remote ? qobject_cast<const CandleSeriesBuffer*>(remote->candleBuffer()) : nullptr;
    if (!buffer) return std::nullopt;
    return AgentApi::captureCandles(*buffer, m_context.currentSymbol(), query.startMs, query.endMs,
                                    query.timeframeMs, static_cast<size_t>(query.limit), agentApiMetadata());
}

AgentApi::BookSnapshot AgentApiFacade::agentApiBookSnapshot(int levels) const {
    AgentApi::Metadata meta = agentApiMetadata();
    if (instrument::liveSeries(meta.symbol) || !m_context.dataSource() || meta.symbol.isEmpty() || !m_bookReceivedAtMs) {
        AgentApi::BookSnapshot out;
        out.meta = std::move(meta);
        return out;
    }
    const LiveOrderBook& book = m_context.dataSource()->getDirectLiveOrderBook(m_context.currentSymbol().toStdString());
    return AgentApi::captureBook(book, static_cast<size_t>(levels), m_bookReceivedAtMs, std::move(meta));
}

AgentApi::TradesSnapshot AgentApiFacade::agentApiTradesSnapshot(qint64 windowMs, int limit) const {
    return m_agentApiTradeTape.snapshot(agentApiMetadata(), windowMs, static_cast<size_t>(limit));
}

void AgentApiFacade::resetReceivedAt() {
    m_candlesReceivedAtMs.reset();
    m_bookReceivedAtMs.reset();
    m_tradesReceivedAtMs.reset();
}

void AgentApiFacade::tradeReceived(const Trade& trade) {
    if (QString::fromStdString(trade.product_id) != m_context.currentSymbol()) return;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    m_tradesReceivedAtMs = now;
    AgentApi::TradeRow row;
    row.receivedAtMs = now;
    const auto eventMs = std::chrono::duration_cast<std::chrono::milliseconds>(trade.timestamp.time_since_epoch()).count();
    if (eventMs > 0) row.eventTimeMs = eventMs;
    row.selectionEpoch = m_agentApiSelectionEpoch;
    row.id = QString::fromStdString(trade.trade_id);
    row.side = trade.side == AggressorSide::Buy ? "buy" :
               trade.side == AggressorSide::Sell ? "sell" : "unknown";
    row.price = trade.price;
    row.qty = trade.size;
    m_agentApiTradeTape.append(std::move(row));
}
