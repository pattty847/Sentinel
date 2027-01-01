// Report stored and drawn bounds separately and use FrameAck for completion.
// QML notices belong on view/candles/tpo/debug/layers; mapping observers use
// viewNotifications while liveRenderTick and frame reads remain on the shell.
#include "ChartAgentPort.hpp"
#include "AgentApiSnapshots.hpp"
#include "chart/shell/CandleBufferSource.hpp"
#include "chart/shell/ChartTpoQml.hpp"
#include "chart/core/ChartViewController.hpp"
#include "chart/core/PublishedFrame.hpp"
#include "chart/core/FrameAck.hpp"
#include <algorithm>
#include <cmath>
#include "chart/feeds/FlowFeed.hpp"
#include "chart/feeds/ProfileFeed.hpp"
#include "chart/shell/ProfileLookSettings.hpp"
#include "chart/feeds/CvdFeed.hpp"
#include "chart/shell/LayerVisibility.hpp"
#include "render/heatmap/HeatmapSettingsModel.hpp"
#include <QPointer>

std::optional<AgentApi::CandleSnapshot> ChartAgentPort::liveCandles(const AgentApi::ValidationResult& query,
                                                                     AgentApi::Metadata meta) const {
    if (!view_ || !instrument::liveSeries(meta.symbol) || view_->session().symbol != meta.symbol ||
        query.timeframeMs != view_->session().timeframeMs) return std::nullopt;
    const auto* source = dynamic_cast<const chart::CandleBufferSource*>(view_->priceFitter().candleSource());
    if (!source || !source->buffer()) return std::nullopt;
    const QString series = meta.symbol; // the local key, never a provider symbol
    return AgentApi::captureCandles(*source->buffer(), series, query.startMs, query.endMs,
                                    query.timeframeMs, size_t(query.limit), std::move(meta));
}

AgentApi::ViewportSnapshot ChartAgentPort::snapshot(AgentApi::Metadata meta) const {
    AgentApi::ViewportSnapshot s;
    s.meta = std::move(meta);
    if (!view_) return s;
    const auto view = view_->snapshot();
    const int64_t tf = view.timeframeMs;
    const bool live = instrument::liveSeries(view_->session().symbol);
    const bool volume = instrument::liveVolume(view_->session().symbol);
    if (tf > 0) {
        if (!live) s.heatmapTimeframeMs = tf;
        s.candleTimeframeMs = tf; // v1 QML links candle cadence to renderer cadence.
    }
    s.followLive = view.followLive;
    s.autoScale = view.autoScale;
    s.lockMid = view.lockMid;
    if (view_->timeAxis().dailyStock()) s.skipsWeekends = view_->session().weekdays != nullptr;
    if (volume) {
        const auto* source = dynamic_cast<const chart::CandleBufferSource*>(view_->priceFitter().candleSource());
        const auto* buffer = source ? source->buffer() : nullptr;
        const auto* window = buffer ? buffer->volumeWindow() : nullptr;
        if (!window) return s;
        const auto* map = buffer->volumeMap();
        s.meta.volume = AgentApi::VolumeSource{window->stream, window->generation, window->revision,
            qint64(map->positions() - map->separators()), qint64(map->separators()),
            qint64(window->retained), window->cropped};
        if (!view_->flags().priceKnown || !view_->session().candleEndMs) return s;
    } else if (live) {
        const auto* source = view_->priceFitter().candleSource();
        const auto* window = source ? source->tickWindow(tf) : nullptr;
        if (!window) return s;
        s.meta.ticks = AgentApi::TickSource{window->stream, window->generation, window->revision};
        if (!view_->flags().priceKnown || !view_->session().candleEndMs) return s;
    }
    if (!view.timeWindowValid) return s;
    const qint64 start = view.start;
    const qint64 end = view.end;
    const double low = view.low;
    const double high = view.high;
    if (end > start) { s.startMs = start; s.endMs = end; s.axisSpanMs = view.axisSpanMs; }
    if (std::isfinite(low) && std::isfinite(high) && high > low) { s.priceMin = low; s.priceMax = high; }
    s.viewportVersion = view.viewportVersion;
    if (view.width > 0) s.widthPx = view.width;
    if (view.height > 0) s.heightPx = view.height;
    // What the last frame drew (the raster camera; the bounds above are the stored view).
    const auto frame = published_->current();
    // A previous projection can still be published while the new chart is
    // waiting for sync. Never report positions of one axis as those of another,
    // also when both have the same step (1 BTC slots and one-second candles).
    const bool compatible = frame.axis == instrument::positionAxis(view_->session().symbol) &&
                            (frame.activeTimeframeMs == tf || (!live && !frame.activeTimeframeMs));
    if (const auto& cam = frame.raster; cam.valid && compatible &&
        (!live || (frame.viewportTimeStart == start && frame.viewportTimeEnd == end &&
                   frame.viewportMinPrice == low && frame.viewportMaxPrice == high))) {
        const auto [from, to] = cam.drawnEpochWindow();
        s.drawn = AgentApi::ViewportSnapshot::Drawn{from, to, cam.drawnMinPrice, cam.drawnMaxPrice, cam.rowPx,
                                                    cam.free ? cam.colPxF : double(cam.colPx), cam.dpr};
    }
    return s;
}

AgentApi::ControlApply ChartAgentPort::applyViewport(const AgentApi::ControlBody& body) const {
    AgentApi::ControlApply out;
    const auto current = snapshot();
    if (!current.startMs || !current.endMs || !current.priceMin || !current.priceMax) {
        out.status = 503; out.code = "viewport_unavailable"; out.message = "Chart viewport is not ready";
        return out;
    }
    const QString error = applyViewportRequest(
        {body.startMs, body.endMs, body.priceMin, body.priceMax, body.followLive, body.autoScale, body.lockMid, body.fit});
    if (error == "fit_unavailable") {
        out.status = 409; out.code = "fit_unavailable";
        out.message = "Auto-fit needs known data (a live anchor or a price)";
        return out;
    }
    if (!body.fit.isEmpty()) out.data["fit"] = body.fit;
    const auto after = snapshot();
    out.viewportVersion = after.viewportVersion.value_or(0);
    out.data["viewportVersion"] = QString::number(out.viewportVersion);
    out.data["followLive"] = after.followLive.value_or(false);
    out.data["autoScale"] = after.autoScale.value_or(false);
    out.data["lockMid"] = after.lockMid.value_or(false);
    return out;
}

QString ChartAgentPort::applyViewportRequest(const chart::ViewportRequest& request) const {
    return view_ ? view_->applyViewportRequest(request) : QStringLiteral("viewport_unavailable");
}

std::pair<quint64, quint64> ChartAgentPort::rendered() const {
    return {ack_ ? ack_->renderedControlRevision() : 0, ack_ ? ack_->renderedFrameId() : 0};
}

void ChartAgentPort::setControlRevision(quint64 revision, quint64 selectionEpoch) const {
    if (!ack_) return;
    ack_->setAgentControlRevision(revision, selectionEpoch);
    update_();
}

std::pair<int64_t, int64_t> ChartAgentPort::flowViewWindow() const {
    if (!view_) return {};
    const auto camera = view_->camera().rasterCameraNow();
    const auto view = view_->snapshot();
    if (!camera.valid) return {view.start, view.end};
    const auto [from, to] = camera.drawnEpochWindow();
    return {std::min<int64_t>(view.start, std::floor(from)), std::max<int64_t>(view.end, std::ceil(to))};
}

int64_t ChartAgentPort::cvdHistoryAnchor(int64_t start, int64_t timeframe) const {
    return cvd_ ? cvd_->historyAnchor(start, timeframe) : -1;
}
void ChartAgentPort::bindFlowSource(IGridDataSource& source) const {
    if (profiles_) profiles_->bindSource(source);
    if (flow_) flow_->bindSource(source);
    if (cvd_) cvd_->bindSource(source);
}
QJsonObject ChartAgentPort::profileSnapshot() const {
    if (view_ && instrument::liveSeries(view_->session().symbol)) return {{"status", "unavailable"}};
    return profiles_ ? profiles_->snapshot() : QJsonObject{{"status", "unavailable"}};
}
void ChartAgentPort::applyProfileLook(const QJsonObject& patch) const {
    if (profiles_ && patch.contains("profileMeasure")) profiles_->setMeasure(patch["profileMeasure"].toString());
}
QJsonObject ChartAgentPort::profileLook() const {
    const auto* look = profiles_ ? profiles_->lookSettings() : nullptr;
    return {{"profiles", layers_ && layers_->profilesEnabled()},
            {"profileMeasure", profiles_ ? profiles_->measure() : QStringLiteral("time")},
            {"profileSquares", look ? look->squares() : QStringLiteral("15m")},
            {"profileSession", look ? look->session() : QStringLiteral("day")},
            {"profileNaked", look ? look->naked() : QStringLiteral("off")}};
}
void ChartAgentPort::bindFootprintRows(heatmap::HeatmapSettingsModel* model) const {
    if (!flow_) return;
    flow_->setRowLookup([settings = QPointer(model)](const QString& symbol, int64_t tf) {
        return settings && !instrument::liveSeries(symbol) ? settings->store().loadFootprintRows(settings->chartId(), symbol, tf) : chart::FootprintStep{};
    });
}
chart::FootprintSelection ChartAgentPort::footprintRows() const {
    return flow_ ? flow_->rowSelection() : chart::FootprintSelection{};
}
std::vector<chart::FootprintStep> ChartAgentPort::manualFootprintSteps() const {
    return flow_ ? flow_->manualRowSteps() : std::vector<chart::FootprintStep>{};
}
QString ChartAgentPort::selectFootprintStep(heatmap::HeatmapSettingsModel& model, const chart::FootprintSelection& shown,
                                           chart::FootprintStep step) const {
    if (!step.units) return applyFootprintPatch(model, {{"footprintRowMode", "auto"}}, &shown);
    if (!view_ || shown.symbol != view_->session().symbol || shown.timeframeMs != view_->session().timeframeMs ||
        !footprintRows().matches(shown)) return QStringLiteral("Footprint selection changed. Reopen the menu");
    const auto choices = manualFootprintSteps();
    if (std::find(choices.begin(), choices.end(), step) == choices.end())
        return QStringLiteral("The visible trades no longer support this price per row");
    const auto error = model.applyFootprintRows(shown.symbol, shown.timeframeMs, step, {});
    if (error.isEmpty()) flow_->refreshRows();
    return error;
}
QString ChartAgentPort::applyFootprintPatch(heatmap::HeatmapSettingsModel& model, QJsonObject patch,
                                           const chart::FootprintSelection* shown) const {
    if (view_ && instrument::liveSeries(view_->session().symbol))
        return QStringLiteral("Footprint is unavailable on a trade ID chart");
    const auto mode = patch.take("footprintRowMode");
    if (mode.isUndefined()) return patch.isEmpty() ? QString{} : model.apply(patch);
    if (mode != "fixed" && mode != "auto") return QStringLiteral("Invalid Footprint row mode");
    const auto current = footprintRows();
    if (!flow_ || !view_ || current.symbol != view_->session().symbol || current.timeframeMs != view_->session().timeframeMs ||
        (shown && !current.matches(*shown)))
        return QStringLiteral("Footprint selection changed. Reopen the menu");
    const bool fixed = mode == "fixed";
    if (fixed == current.rows.fixed) return patch.isEmpty() ? QString{} : model.apply(patch);
    if (fixed && !current.rows.canLock()) return current.reason();
    const auto step = fixed ? current.rows.step : chart::FootprintStep{};
    const auto error = model.applyFootprintRows(current.symbol, current.timeframeMs, step, patch);
    if (error.isEmpty()) flow_->refreshRows();
    return error;
}
QJsonObject ChartAgentPort::footprintSettings() const {
    if (!layers_) return {};
    const auto selection = footprintRows();
    const auto& rows = selection.rows;
    QJsonValue price(QJsonValue::Null);
    if (rows.step.units)
        price = rows.step.scale == 1 ? QJsonValue(qint64(rows.step.units)) : QJsonValue(rows.step.price());
    return {{"flowFooter", layers_->flowFooter()}, {"cvdStripPx", layers_->cvdStripPx()}, {"cvdReset", layers_->cvdReset()}, {"cvdStyle", layers_->cvdStyle()}, {"cvdFillAnchor", layers_->cvdFillAnchor()},
            {"footprintRowMode", rows.fixed ? "fixed" : "auto"},
            {"footprintRowStep", price},
            {"footprintRowReason", selection.reason()},
            {"footprintFill", layers_->footprintFill()}, {"footprintIntensity", layers_->footprintIntensity()},
            {"footprintDustNotional", layers_->footprintDustNotional()}, {"footprintCandle", layers_->footprintCandle()}, {"footprintNumbers", layers_->footprintNumbers()}};
}
void ChartAgentPort::applyFootprintSettings(const QJsonObject& patch) const {
    if (!layers_) return;
    if (patch.contains("flowFooter")) layers_->setFlowFooter(patch["flowFooter"].toBool());
    if (patch.contains("cvdStripPx")) layers_->setCvdStripPx(int(std::clamp(patch["cvdStripPx"].toDouble(), 0.0, 400.0)));
    if (patch.contains("cvdReset")) layers_->setCvdReset(patch["cvdReset"].toString());
    if (patch.contains("cvdStyle")) layers_->setCvdStyle(patch["cvdStyle"].toString());
    if (patch.contains("cvdFillAnchor")) layers_->setCvdFillAnchor(patch["cvdFillAnchor"].toString());
    if (patch.contains("footprintFill")) layers_->setFootprintFill(patch["footprintFill"].toString());
    if (patch.contains("footprintIntensity")) layers_->setFootprintIntensity(patch["footprintIntensity"].toString());
    if (patch.contains("footprintCandle")) layers_->setFootprintCandle(patch["footprintCandle"].toString());
    if (patch.contains("footprintDustNotional")) layers_->setFootprintDustNotional(patch["footprintDustNotional"].toDouble());
    if (patch.contains("footprintNumbers")) layers_->setFootprintNumbers(patch["footprintNumbers"].toBool());
}

bool ChartAgentPort::isTpoLookKey(const QString& key) {
    return AgentApi::isLayerKey(key, AgentApi::LayerKeyKind::TpoLook);
}
void ChartAgentPort::applyTpoLook(const QJsonObject& patch) const {
    if (!tpo_) return;
    if (patch.contains("tpoTheme")) tpo_->setTpoTheme(patch["tpoTheme"].toString());
    if (patch.contains("tpoPreset")) tpo_->setTpoPreset(patch["tpoPreset"].toString());
}
QJsonObject ChartAgentPort::tpoLook() const {
    if (!tpo_) return {};
    return {{"tpoTheme", tpo_->tpoTheme()}, {"tpoPreset", tpo_->tpoPreset()}};
}

QJsonObject ChartAgentPort::footprintPatch(const QJsonObject& patch) {
    QJsonObject out;
    for (auto it = patch.begin(); it != patch.end(); ++it)
        if (it.key() == "footprintRowMode" || AgentApi::isLayerKey(it.key(), AgentApi::LayerKeyKind::Setting))
            out[it.key()] = it.value();
    return out;
}
