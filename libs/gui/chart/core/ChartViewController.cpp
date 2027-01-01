#include "chart/core/ChartViewController.hpp"
#include "render/FrameContextBuilder.hpp"
#include "models/ChartInstrument.hpp"
#include <cmath>

namespace chart {

// Own camera and glide state here; rendering consumes captured CameraInputs and one BinView.
// Preserve window-dependent effective DPR and pan each axis against its active glide endpoint.
FrameInputs ChartViewController::frameInputs(const QRectF& bounds, double dpr, int64_t activeTimeframeMs,
                                           const std::function<int64_t()>& clock, FrameContext::OverlayActivationSet overlays) const {
    FrameInputs inputs;
    inputs.context = FrameContextBuilder::build(bounds, dpr, activeTimeframeMs, clock, view_.get(),
                                                overlays);
    inputs.context.time.axis = instrument::positionAxis(session_.symbol);
    inputs.camera.raster = camera_.rasterInputs(inputs.context.viewport, 0, {bounds.width(), bounds.height(), dpr});
    inputs.camera.glide = glide_;
    inputs.timeframeMs = session_.timeframeMs;
    inputs.linePrice = linePrice();
    return inputs;
}

double ChartViewController::linePrice() const {
    const auto* candles = priceFitter_.candleSource();
    if (instrument::liveSeries(session_.symbol))
        return candles ? candles->liveClose(session_.symbol, session_.timeframeMs).value_or(0) : 0;
    CandleBar bar;
    if (candles && candles->available() && candles->newestBar(session_.symbol, session_.timeframeMs, bar) &&
        bar.seq > 0 && std::isfinite(bar.close) && bar.close > 0)
        return bar.close;
    return session_.tradePrice;
}

namespace {
struct LivePricePolicy {
    static double choose(const ChartSession& session, const IChartEnvironment& environment) {
        if (session.bookMid > 0) return session.bookMid;
        if (session.lastTrade > 0) return session.lastTrade;
        return environment.attached() ? environment.recentMidPrice() : 0.0;
    }
};
} // namespace

ChartViewController::ChartViewController(IChartEnvironment& environment, IHeatmapViewSink& sink,
                                         ITickOracle& ticks, PublishedFrame& published, QObject* parent)
    : QObject(parent), environment_(environment), sink_(sink), view_(std::make_unique<GridViewState>(parent)),
      camera_(*view_, session_, environment, ticks, published, glide_), zoomGlide_(glide_, camera_), zoom_(*this, environment),
      priceFitter_(*this, environment, ticks), livePlacement_(*this, environment),
      priceCarry_(*this, environment), timeframeSwitch_(*this, environment, published), commands_(*this, environment),
      midLock_(*this, environment), keyboardPan_(*this, environment), timeAxis_(*this, published) {
    livePlacement_.setApplyPriceCarry([this](double mid) { return priceCarry_.apply(mid); });
}

void ChartViewController::setTimeframe(int64_t next) {
    if (!timeframeSwitch_.request(next)) return;
    zoomGlide_.land();
    timeAxis_.leave();
    const auto inputs = timeframeSwitch_.capture(next);
    timeframeSwitch_.updateLimits(inputs);
    const auto plan = timeframeSwitch_.plan(inputs);
    if (plan.apply) {
        timeframeSwitch_.apply(inputs, plan);
        syncGpuView();
        if (view_->isAutoScrollEnabled()) emit liveRenderTick();
    }
    timeAxis_.enter();
    emit livePlacement_.lineMayMove();
    emit timeframeChanged(next);
}

void ChartViewController::leaveSymbol() {
    zoomGlide_.land();
    timeAxis_.leave();
}

void ChartViewController::symbolSwitched() {
    timeAxis_.enter();
    // Before the new price seeds or carries the view: the previous symbol's rows do not bound it.
    if (environment_.attached()) installPriceRange(environment_.limits());
    livePlacement_.symbolSwitched();
    emit livePlacement_.lineMayMove();
    syncGpuView(); // the layer plans the inherited view for the new symbol
    emit symbolChanged();
}

void ChartViewController::applyGpuLimits() {
    if (!environment_.attached() || flags().limitsDeferred) return;
    const auto limits = environment_.limits();
    const double reference = referencePriceNow();
    view_->setMinSpans(limits.minTimeMs, minPriceSpan(limits.finestTick));
    view_->setMaxTimeSpan(heatmap::cameraTimeSpanMs(session_.timeframeMs, limits.maxTimeMs));
    installPriceRange(limits);
    sink_.setReferencePrice(reference);
}

// Until the symbol's own scale arrives the environment still holds the previous symbol's.
// Until its price does, the stored window is the previous symbol's: the seed or carry replaces
// it in one change, so a bound it does not fit leaves it and only withholds it from the heatmap.
void ChartViewController::installPriceRange(const SpanLimits& limits) {
    const bool pending = flags().reseedPrice;
    view_->setMaxPriceMagnitude(maxPriceMagnitude(limits.finestNativeTick,
                                                  environment_.priceScaleCurrent() ? environment_.priceScale() : 0),
                                pending);
    if (pending && !view_->representsPrices(view_->getMinPrice(), view_->getMaxPrice())) syncGpuView();
}

double ChartViewController::referencePriceNow() {
    if (instrument::liveSeries(session_.symbol)) return priceFitter_.newestClose();
    const PriceReferenceInputs inputs{flags().reseedPrice, priceFitter_.priceCarry().has_value(), session_.bookMid,
                                      session_.lastTrade};
    return referencePrice(
        inputs, [this] { return environment_.attached() ? environment_.recentMidPrice() : 0.0; },
        [this] { return priceFitter_.newestClose(); });
}

void ChartViewController::syncGpuView() {
    if (!environment_.attached() || !view_->isTimeWindowValid()) return;
    const auto [start, end] = realWindow({view_->getVisibleTimeStart(), view_->getVisibleTimeEnd()});
    heatmap::gpu::ViewWindow view{static_cast<double>(start), static_cast<double>(end), view_->getMinPrice(),
                                  view_->getMaxPrice()};
    // Source admission uses the stored integer-ms span, never a rounded rest/glide.
    sink_.setView(view, flags().priceKnown && view_->representsPrices(view.priceLo, view.priceHi));
}

void ChartViewController::setGpuViewportSelf(qint64 start, qint64 end, double priceMin, double priceMax,
                                              bool preservePlacement) {
    flags().selfViewport = true;
    view_->setViewport(start, end, priceMin, priceMax, preservePlacement);
    flags().selfViewport = false;
}

double ChartViewController::gpuLivePrice() const {
    if (instrument::liveSeries(session_.symbol)) return 0;
    return LivePricePolicy::choose(session_, environment_);
}

} // namespace chart

chart::ViewSnapshot chart::ChartViewController::snapshot() const {
    const auto size = environment_.surface();
    const auto [start, end] = realWindow({view_->getVisibleTimeStart(), view_->getVisibleTimeEnd()});
    return {start, end, session_.timeframeMs,
            view_->getMinPrice(), view_->getMaxPrice(), size.widthLogical, size.heightLogical,
            view_->getViewportVersion(), view_->isTimeWindowValid(), view_->isAutoScrollEnabled(),
            view_->autoPriceScale(), midLock_.enabled(),
            view_->getVisibleTimeEnd() - view_->getVisibleTimeStart()};
}
