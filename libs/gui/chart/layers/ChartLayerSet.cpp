#include "chart/layers/ChartLayers.hpp"
#include "chart/core/ChartViewController.hpp"
#include "chart/shell/ChartLookSettings.hpp"
#include "chart/shell/LayerVisibility.hpp"
#include "models/PriceAxisModel.hpp"
#include "models/PriceUnits.hpp"
#include "render/heatmap/HeatmapGpuLayer.hpp"
#include <QQuickItem>

namespace chart {
void ChartLayers::setHeatmapSettings(const heatmap::HeatmapChartSettings& settings, bool explicitManualTick,
                                     const ChartLookSettings& look) {
    heatmap.gpu->setSettings(settings, explicitManualTick);
    text.setLabelCandles(settings.showLabels, look);
}

void ChartLayers::bindFlowFeeds(ChartViewController& view, const PublishedFrame& frames, LayerVisibility& visibility,
                                ChartLookSettings& look, CandleBufferSource& candles, QQuickItem& item) {
    const auto syncCandles = [this, &look, &item] {
        if (heatmap.gpu)
            text.setLabelCandles(heatmap.gpu->settings().showLabels, look);
        item.update();
    };
    QObject::connect(&look, &chart::ChartLookSettings::candleStyleChanged, &item, syncCandles);
    QObject::connect(&look, &chart::ChartLookSettings::candleAppearanceChanged, &item, syncCandles);
    syncCandles();
    // Both changes already request a frame: the look above, the visibility in its setter.
    const auto syncGuide = [this, &look, &visibility] {
        crosshair.setCandles({visibility.candlesVisible(), look.candleStyle() == 2, look.candleWickWidth(),
                              look.candleBodyFraction(), double(look.candleMaxBodyPx())});
    };
    QObject::connect(&look, &ChartLookSettings::candleStyleChanged, &item, syncGuide);
    QObject::connect(&look, &ChartLookSettings::candleAppearanceChanged, &item, syncGuide);
    QObject::connect(&visibility, &LayerVisibility::layerVisibilityChanged, &item, syncGuide);
    syncGuide();
    heatmap.bindView(view);
    profileFeed.bind(view);
    profiles.bind(profileFeed, visibility);
    flowFeed.bind(view, frames, visibility, footprintCells.presentation());
    cvdFeed.bind(view, frames, visibility, look.profiles);
    text.bindCandles(view, candles, visibility);
    rsiFeed.bind(view, visibility, candles);
    stockSessionFeed.bind(view, candles, [&item] { item.update(); });
    bindAxisLabels(view, visibility, item);
}

// The price column fits both badges. The last price counts whether it is shown or not.
static void fitLastPrice(const ChartTextLayer& text, double price) {
    if (auto* axis = text.axes ? text.axes->priceColumn() : nullptr) axis->setLastPrice(price);
}

// An enabled countdown keeps its room while it has nothing to count.
static void fitCountdown(const ChartTextLayer& text, const BarCountdown& countdown) {
    if (countdown.enabled() && countdown.text().isEmpty()) return;
    if (auto* axis = text.axes ? text.axes->priceColumn() : nullptr)
        axis->setCountdownChars(int(LastPriceLabel::kCountdownScale * countdown.text().size()));
}

void ChartLayers::bindAxisLabels(ChartViewController& view, LayerVisibility& visibility, QQuickItem& item) {
    const auto redraw = [this, &view, &item] {
        lastPriceLabel.setCountdown(barCountdown.text());
        fitCountdown(text, barCountdown);
        const auto& symbol = view.session().symbol;
        lastPriceLabel.setFormat({PriceUnits::instance().unitFor(symbol)});
        item.update();
    };
    barCountdown.bind(view, redraw);
    const auto apply = [this, &view, &visibility, redraw] {
        fitLastPrice(text, view.linePrice());
        // Standalone plot surfaces can have text metrics but no price axis.
        const bool hasAxis = text.axes && text.axes->priceAxisSource();
        lastPriceLabel.setShowPrice(hasAxis && visibility.lastPrice());
        barCountdown.setEnabled(hasAxis && visibility.barCountdown());
        redraw();
    };
    if (text.axes) QObject::connect(text.axes.get(), &AxisTextService::axisSourcesChanged, &item, apply);
    QObject::connect(&visibility, &LayerVisibility::axisLabelsChanged, &item, apply);
    apply();
    // The line decides the frame when on, else the label. Neither requests one while hidden.
    QObject::connect(&view.livePlacement(), &LivePlacement::lineMayMove, &item, [this, &view, &item] {
        const double price = view.linePrice();
        fitLastPrice(text, price);
        if (barCountdown.enabled()) barCountdown.refresh();
        if (priceLine.enabled() ? priceLine.needsFrame(price)
                                : lastPriceLabel.enabled() && lastPriceLabel.needsFrame(price)) item.update();
    });
    QObject::connect(&view, &ChartViewController::symbolChanged, &item, [this, redraw] {
        if (lastPriceLabel.enabled()) redraw();
    });
    QObject::connect(&PriceUnits::instance(), &PriceUnits::unitChanged, &item, [this, &view, redraw](const QString& symbol) {
        if (lastPriceLabel.enabled() && symbol == view.session().symbol) redraw();
    });
}

void registerChartLayers(LayerRegistry& registry, ChartLayers& owned) {
    registry.add(owned.heatmap, FrameProfiler::Uploads);
    registry.add(owned.stockSessions, FrameProfiler::Overlays);
    registry.add(owned.footprintCells, FrameProfiler::Overlays);
    registry.add(owned.profiles, FrameProfiler::Overlays, LayerPlane::Profiles);
    registry.add(owned.drawings, FrameProfiler::Overlays, LayerPlane::Foreground);
    registry.add(owned.priceLine, FrameProfiler::Overlays, LayerPlane::Foreground);
    registry.add(owned.ladder, FrameProfiler::Overlays, LayerPlane::Foreground);
    registry.add(owned.text, FrameProfiler::TextEnd, LayerPlane::Foreground);
    registry.add(owned.readouts, FrameProfiler::Overlays, LayerPlane::Foreground);
    registry.add(owned.lastPriceLabel, FrameProfiler::Overlays, LayerPlane::Foreground);
    registry.add(owned.crosshair, FrameProfiler::Overlays, LayerPlane::Foreground);
}
} // namespace chart
