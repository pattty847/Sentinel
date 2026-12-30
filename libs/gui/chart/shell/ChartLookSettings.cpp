#include "chart/shell/ChartLookSettings.hpp"
#include "chart/layers/ChartLayers.hpp"
#include "chart/core/ChartViewController.hpp"
#include "chart/shell/TpoStyleStore.hpp"
#include "render/AxisTextService.hpp"
#include "render/heatmap/HeatmapSettingsStore.hpp"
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
    setStockSessions({}); // the defaults, until the chart's settings arrive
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

static QColor volumeColor(const std::string& value, const QColor& candle) {
    return value == "auto" ? candle : QColor(QString::fromStdString(value));
}

bool ChartLookSettings::updateVolumeAppearance(const heatmap::HeatmapChartSettings& s, const QColor& up, const QColor& down) {
    const QColor volUp = volumeColor(s.volumeUpColor, up);
    const QColor volDown = volumeColor(s.volumeDownColor, down);
    const double fraction = s.volumeCustomWidth ? s.volumeBodyFraction : s.candleBodyFraction;
    const int cap = s.volumeCustomWidth ? s.volumeMaxBodyPx : s.candleMaxBodyPx;
    const bool connected = s.volumeConnected && !s.volumeCustomWidth;
    const QString placement = QString::fromStdString(s.volumePlacement);
    if (volumeUpColor_ == volUp && volumeDownColor_ == volDown && volumeBodyFraction_ == fraction &&
        volumeMaxBodyPx_ == cap && volumeConnected_ == connected && showVolumeBars_ == s.showVolumeBars &&
        volumePlacement_ == placement && volumePanePx_ == s.volumePanePx &&
        volumeBandPercent_ == s.volumeBandPercent && volumeOpacity_ == s.volumeOpacity) return false;
    volumeUpColor_ = volUp;
    volumeDownColor_ = volDown;
    volumeBodyFraction_ = fraction;
    volumeConnected_ = connected;
    volumeMaxBodyPx_ = cap;
    showVolumeBars_ = s.showVolumeBars;
    volumePlacement_ = placement;
    volumePanePx_ = s.volumePanePx;
    volumeBandPercent_ = s.volumeBandPercent;
    volumeOpacity_ = s.volumeOpacity;
    return true;
}

void ChartLookSettings::setCandleAppearance(const heatmap::HeatmapChartSettings& settings) {
    const QColor up(QString::fromStdString(settings.candleUpColor));
    const QColor down(QString::fromStdString(settings.candleDownColor));
    const QString wick = QString::fromStdString(settings.candleWickColor);
    const bool volumeChanged = updateVolumeAppearance(settings, up, down);
    if (!volumeChanged && candleUpColor_ == up && candleDownColor_ == down && candleWickColor_ == wick &&
        candleBodyOpacity_ == settings.candleBodyOpacity && candleWickWidth_ == settings.candleWickWidth &&
        candleBodyFraction_ == settings.candleBodyFraction && candleMaxBodyPx_ == settings.candleMaxBodyPx) return;
    candleUpColor_ = up;
    candleDownColor_ = down;
    candleWickColor_ = wick;
    candleBodyOpacity_ = settings.candleBodyOpacity;
    candleWickWidth_ = settings.candleWickWidth;
    candleBodyFraction_ = settings.candleBodyFraction;
    candleMaxBodyPx_ = settings.candleMaxBodyPx;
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

void ChartLookSettings::setCrosshair(const heatmap::HeatmapChartSettings& settings) {
    if (!layers_.input || layers_.input->crosshair() == settings.crosshair) return;
    layers_.input->setCrosshair(settings.crosshair);
}

bool ChartLookSettings::crosshair() const { return layers_.crosshair.enabled(); }

void ChartLookSettings::setStockSessions(const heatmap::HeatmapChartSettings& s) {
    const auto fill = [](const std::string& color, double opacity) {
        QColor out(QString::fromStdString(color));
        out.setAlpha(int(std::lround(std::clamp(opacity, 0.0, 1.0) * 255)));
        return out;
    };
    StockSessionStyle style; // transparent: off
    if (s.showStockSessions)
        style.fill = {fill(s.stockPremarketColor, s.stockPremarketOpacity),
                      fill(s.stockAfterHoursColor, s.stockAfterHoursOpacity),
                      fill(s.stockOvernightColor, s.stockOvernightOpacity)};
    layers_.stockSessionFeed.setStyle(style); // requests its own frame
}

const StockSessionStyle& ChartLookSettings::stockSessionStyle() const {
    return layers_.stockSessionFeed.published().style;
}

void ChartLookSettings::applyTpoConfig(const ClientTpoConfig& config) {
    tpoConfigTheme_ = tpo::parseTheme(config.theme, tpo::Theme::Rainbow);
    const auto saved = tpoStore_ ? tpoStore_->load() : std::nullopt;
    auto look = tpoLook_;
    if (saved) look = *saved;
    else look.theme = tpoConfigTheme_;
    applyTpoLook(look);
    sLog_Render("TPO config: theme=" << tpo::themeName(tpoLook_.theme)
                << " preset=" << tpoPreset() << " saved=" << saved.has_value());
    update();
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
    if (tpoLook_ == look) return false;
    tpoLook_ = look;
    syncProfileTpo();
    sLog_Render("TPO style: preset=" << tpoPreset() << " theme=" << tpo::themeName(look.theme)
                << " letters=" << look.letters.visible);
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

tpo::StyleModel ChartLookSettings::tpoLook() const { return tpoLook_; }

QString ChartLookSettings::tpoPreset() const {
    tpo::Preset preset = tpo::Preset::Letters;
    return tpo::matchPreset(tpoLook(), preset) ? QString::fromLatin1(tpo::presetName(preset)) : QStringLiteral("custom");
}

QString ChartLookSettings::tpoTheme() const {
    return QString::fromLatin1(tpo::themeName(tpoLook().theme));
}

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
    if (view.session().timeframeRemembered) {
        const auto &served = config.chart.servedTimeframesMs;
        if (std::find(served.begin(), served.end(), view.session().timeframeMs) != served.end()) return;
        view.session().timeframeRemembered = false;
        if (forgetUnavailableTimeframe) forgetUnavailableTimeframe();
    }
    int64_t forcedTf = config.chart.defaultTimeframeMs;
    if (forcedTf <= 0 && !config.chart.timeframesMs.empty()) {
        forcedTf = config.chart.timeframesMs.front();
    }
    if (forcedTf > 0) view.setTimeframe(static_cast<int>(forcedTf));
}
} // namespace chart

void chart::ChartLookSettings::changed(Notice notice) {
    switch (notice) {
      case Notice::TpoStyle: emit tpo.tpoStyleChanged(); break;
      case Notice::Gamma: emit heatmapGammaChanged(); break;
      case Notice::Contrast: emit heatmapContrastChanged(); break;
      case Notice::ShaderFloor: emit heatmapShaderFloorChanged(); break;
      case Notice::CandleStyle: emit candleStyleChanged(); break;
      case Notice::CandleAppearance: emit candleAppearanceChanged(); break;
    }
}
