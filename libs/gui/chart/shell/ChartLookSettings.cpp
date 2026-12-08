#include "chart/shell/ChartLookSettings.hpp"
#include "chart/layers/ChartLayers.hpp"
#include "chart/core/ChartViewController.hpp"
#include "chart/shell/TpoStyleStore.hpp"
#include "render/AxisTextService.hpp"
#include "render/heatmap/HeatmapSettingsStore.hpp"
#include "servermodel/SessionManager.hpp"
#include "SentinelLogging.hpp"
#include <QSignalBlocker>
#include <algorithm>
#include <cmath>

namespace chart {
ChartLookSettings::ChartLookSettings(ChartLayers& layers) : profiles(layers.profiles.presentation()), layers_(layers) {
    profiles.setOutsideColor(profileOutside());
    profiles.setValueAreaColor(profileValueArea());
    profiles.setPocColor(profilePoc());
    layers.profileFeed.setLookSettings(&profiles);
    syncProfileTpo();
    connect(&profiles, &ProfileLookSettings::changed, this, [this] { update(); });
}
void ChartLookSettings::setInitialTone(const ClientConfig& config) {
    gamma_ = config.heatmap.gamma;
    contrast_ = config.heatmap.contrast;
    shaderFloor_ = config.heatmap.shaderFloor;
}

void ChartLookSettings::syncGpuTone() {
    if (applyTone) {
        applyTone(static_cast<float>(gamma_), static_cast<float>(contrast_),
                  static_cast<float>(shaderFloor_));
    }
}

void ChartLookSettings::setHeatmapGamma(double gamma) {
    const double clamped = std::clamp(gamma, 0.1, 5.0);
    if (std::abs(gamma_ - clamped) < 1e-6) return;
    gamma_ = clamped;
    syncGpuTone();
    update();
    changed(Notice::Gamma);
}

void ChartLookSettings::setHeatmapContrast(double contrast) {
    const double clamped = std::clamp(contrast, 0.1, 5.0);
    if (std::abs(contrast_ - clamped) < 1e-6) return;
    contrast_ = clamped;
    syncGpuTone();
    update();
    changed(Notice::Contrast);
}

void ChartLookSettings::setHeatmapShaderFloor(double floor) {
    const double clamped = std::clamp(floor, 0.0, 0.5);
    if (std::abs(shaderFloor_ - clamped) < 1e-6) return;
    shaderFloor_ = clamped;
    syncGpuTone();
    update();
    changed(Notice::ShaderFloor);
}

void ChartLookSettings::setCandleStyle(int style) {
    style = std::clamp(style, 0, 2);
    if (candleStyle_ == style) return;
    candleStyle_ = style;
    changed(Notice::CandleStyle);
}

void ChartLookSettings::setCandleAppearance(const heatmap::HeatmapChartSettings& settings) {
    const QColor up(QString::fromStdString(settings.candleUpColor));
    const QColor down(QString::fromStdString(settings.candleDownColor));
    const QString wick = QString::fromStdString(settings.candleWickColor);
    if (candleUpColor_ == up && candleDownColor_ == down && candleWickColor_ == wick &&
        candleBodyOpacity_ == settings.candleBodyOpacity && candleWickWidth_ == settings.candleWickWidth &&
        candleBodyFraction_ == settings.candleBodyFraction && candleMaxBodyPx_ == settings.candleMaxBodyPx &&
        showVolumeBars_ == settings.showVolumeBars && volumeBandPercent_ == settings.volumeBandPercent &&
        volumeOpacity_ == settings.volumeOpacity) return;
    candleUpColor_ = up;
    candleDownColor_ = down;
    candleWickColor_ = wick;
    candleBodyOpacity_ = settings.candleBodyOpacity;
    candleWickWidth_ = settings.candleWickWidth;
    candleBodyFraction_ = settings.candleBodyFraction;
    candleMaxBodyPx_ = settings.candleMaxBodyPx;
    showVolumeBars_ = settings.showVolumeBars;
    volumeBandPercent_ = settings.volumeBandPercent;
    volumeOpacity_ = settings.volumeOpacity;
    changed(Notice::CandleAppearance);
}

void ChartLookSettings::setPaperPositionStyle(const heatmap::HeatmapChartSettings& settings) {
    const QString style = QString::fromStdString(settings.paperPositionStyle);
    if (paperPositionStyle_ == style) return;
    paperPositionStyle_ = style;
    emit paperPositionStyleChanged();
}

void ChartLookSettings::setPriceLine(const heatmap::HeatmapChartSettings& settings) {
    if (layers_.priceLine.enabled() == settings.showPriceLine) return;
    layers_.priceLine.setEnabled(settings.showPriceLine);
    update();
}

bool ChartLookSettings::showPriceLine() const { return layers_.priceLine.enabled(); }

void ChartLookSettings::applyTpoConfig(const ClientTpoConfig& config) {
    TpoOverlayRenderer::Style style = layers_.tpo.renderer.style();
    style.layout = tpo::parseLayout(config.layout, tpo::Layout::Collapsed);
    tpoConfigTheme_ = tpo::parseTheme(config.theme, tpo::Theme::Rainbow);
    const auto saved = tpoStore_ ? tpoStore_->load() : std::nullopt;
    if (saved) style.look = *saved;
    else style.look.theme = tpoConfigTheme_;
    style.rowPx = config.rowPx;
    style.maxSessions = config.sessions;
    layers_.tpo.renderer.setStyle(style);
    syncProfileTpo();
    const int sessionType = tpo::parseSessionType(config.session, 4);
    const int period = static_cast<int>(tpo::resolvePeriodMs(
        sessionType, static_cast<int64_t>(std::max(1, config.periodMinutes)) * 60000));
    if (sessionType != tpoSessionType_ || period != tpoTimeframeMs_) {
        tpoSessionType_ = sessionType;
        tpoTimeframeMs_ = period;
        changed(Notice::TpoConfig);
    }
    sLog_Render("TPO config: layout=" << tpo::layoutName(style.layout)
                << " theme=" << tpo::themeName(style.look.theme)
                << " preset=" << tpoPreset() << " saved=" << saved.has_value()
                << " session=" << tpo::sessionTypeName(sessionType)
                << " periodMs=" << period << " sessions=" << layers_.tpo.renderer.style().maxSessions
                << " rowPx=" << layers_.tpo.renderer.style().rowPx);
    update();
}

void ChartLookSettings::setTpoTimeframeMs(int timeframeMs) {
    const int resolved = static_cast<int>(tpo::resolvePeriodMs(tpoSessionType_, timeframeMs));
    if (tpoTimeframeMs_ == resolved) return;
    tpoTimeframeMs_ = resolved;
    changed(Notice::TpoConfig);
}

void ChartLookSettings::setTpoSessionType(int sessionType) {
    const int clamped = (sessionType >= 0 &&
                         sessionType <= static_cast<int>(SessionManager::SessionType::M1)) ? sessionType : 4;
    const int period = static_cast<int>(tpo::resolvePeriodMs(clamped, tpoTimeframeMs_));
    if (tpoSessionType_ == clamped && tpoTimeframeMs_ == period) return;
    tpoSessionType_ = clamped;
    tpoTimeframeMs_ = period;
    changed(Notice::TpoConfig);
}

void ChartLookSettings::setTpoLayout(const QString& layout) {
    auto style = layers_.tpo.renderer.style();
    const auto next = tpo::parseLayout(layout.toStdString(), style.layout);
    if (next == style.layout) return;
    style.layout = next;
    layers_.tpo.renderer.setStyle(style);
    sLog_Render("TPO layout=" << tpo::layoutName(next));
    update();
    changed(Notice::TpoStyle);
}

void ChartLookSettings::setTpoTheme(const QString& theme) {
    auto look = tpoLook();
    look.theme = tpo::parseTheme(theme.toStdString(), look.theme);
    setTpoLook(look);
}

void ChartLookSettings::setTpoPreset(const QString& preset) {
    tpo::Preset parsed = tpo::Preset::Letters;
    if (!tpo::parsePreset(preset.toStdString(), parsed)) return;
    setTpoLook(tpo::presetStyle(parsed, tpoLook().theme));
}

void ChartLookSettings::setTpoLook(const tpo::StyleModel& look) {
    if (!applyTpoLook(look)) return;
    if (tpoStore_) tpoStore_->save(look);
}

void ChartLookSettings::resetTpoLook() {
    if (tpoStore_) tpoStore_->clear();
    applyTpoLook(tpo::presetStyle(tpo::Preset::Letters, tpoConfigTheme_));
}

bool ChartLookSettings::applyTpoLook(const tpo::StyleModel& look) {
    auto style = layers_.tpo.renderer.style();
    if (style.look == look) return false;
    style.look = look;
    layers_.tpo.renderer.setStyle(style);
    syncProfileTpo();
    sLog_Render("TPO style: preset=" << tpoPreset() << " theme=" << tpo::themeName(look.theme)
                << " letters=" << look.letters.visible << " reach=" << tpo::reachName(look.reach));
    update();
    changed(Notice::TpoStyle);
    return true;
}

void ChartLookSettings::setTpoStyleStore(std::shared_ptr<TpoStyleStore> store) { tpoStore_ = std::move(store); }

void ChartLookSettings::syncProfileTpo() {
    const auto rgba = [](const QColor& c) {
        return tpo::Rgba{uint8_t(c.red()), uint8_t(c.green()), uint8_t(c.blue()), 255};
    };
    // Every caller requests its own update, after its notices.
    const QSignalBlocker quiet(&profiles);
    profiles.setTpoLook(tpoLook(), rgba(footprintBuyAggr()), rgba(footprintSellAggr()));
}

tpo::StyleModel ChartLookSettings::tpoLook() const { return layers_.tpo.renderer.style().look; }

QString ChartLookSettings::tpoPreset() const {
    tpo::Preset preset = tpo::Preset::Letters;
    return tpo::matchPreset(tpoLook(), preset) ? QString::fromLatin1(tpo::presetName(preset)) : QStringLiteral("custom");
}

QString ChartLookSettings::tpoLayout() const {
    return QString::fromLatin1(tpo::layoutName(layers_.tpo.renderer.style().layout));
}

QString ChartLookSettings::tpoTheme() const {
    return QString::fromLatin1(tpo::themeName(tpoLook().theme));
}

int ChartLookSettings::tpoSessions() const { return layers_.tpo.renderer.style().maxSessions; }

// After the extra tone sync, apply view settings, refresh axes, then apply TPO
// config before reacting to the viewport; observers depend on this order.
void ChartLookSettings::applyClientConfig(const ClientConfig& config, ChartViewController& view,
                                          AxisTextService* axes) {
    setHeatmapGamma(config.heatmap.gamma);
    setHeatmapContrast(config.heatmap.contrast);
    setHeatmapShaderFloor(config.heatmap.shaderFloor);
    syncGpuTone();
    view.initialViewSettings().columnPx = std::clamp(config.heatmap.initialColumnPx, 2, 64);
    view.initialViewSettings().pricePct = std::clamp(config.heatmap.initialPricePct, 0, 100);
    if (axes) {
        axes->setAxisLabelPxOverride(config.gui.axisLabelPx);
        axes->refreshAxisLayout();
    }
    applyTpoConfig(config.tpo);
    if (onViewportChanged) onViewportChanged();
    update();
}

void ChartLookSettings::applyServerConfig(const ServerConfig& config, ChartViewController& view) {
    int64_t forcedTf = config.chart.defaultTimeframeMs;
    if (forcedTf <= 0 && !config.chart.timeframesMs.empty()) {
        forcedTf = config.chart.timeframesMs.front();
    }
    if (forcedTf > 0) view.setTimeframe(static_cast<int>(forcedTf));
}
} // namespace chart

void chart::ChartLookSettings::changed(Notice notice) {
    switch (notice) {
      case Notice::TpoConfig: emit tpo.tpoConfigChanged(); break;
      case Notice::TpoStyle: emit tpo.tpoStyleChanged(); break;
      case Notice::Gamma: emit heatmapGammaChanged(); break;
      case Notice::Contrast: emit heatmapContrastChanged(); break;
      case Notice::ShaderFloor: emit heatmapShaderFloorChanged(); break;
      case Notice::CandleStyle: emit candleStyleChanged(); break;
      case Notice::CandleAppearance: emit candleAppearanceChanged(); break;
    }
}
