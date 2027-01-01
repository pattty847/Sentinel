// Shell reactions bind Heatmap, ViewState, then Ready so seed/follow precede refit;
// preserve direct forwarding and teardown order. Trade seeding compares UTF-8,
// independently of the shell last-trade comparison using Latin-1.
#include "chart/core/LivePlacement.hpp"
#include "models/ChartInstrument.hpp"
#include "chart/core/LiveEdge.hpp"
#include "chart/core/ExecutionAxis.hpp"
#include "chart/core/ChartViewController.hpp"
#include "servermodel/RecordingCodec.hpp"
#include "SentinelLogging.hpp"
#include <QDateTime>
#include <QTimer>
#include <algorithm>
#include <cmath>

namespace chart {
namespace {
int64_t followDistance(const ChartSession& session, int64_t end, int64_t target, double columnPx) {
  if (instrument::candlesOnly(session.symbol)) return target - end;
  return chart_raster::followShift(end, target, session.timeframeMs, columnPx);
}

int64_t followOpenEnd(const ChartSession& session, const IChartEnvironment& environment, int64_t openEnd) {
  if (instrument::liveSeries(session.symbol)) return session.candleEndMs;
  if (session.timeframeMs < LiveEdge::kMinuteMs || instrument::candlesOnly(session.symbol))
    return std::max(LiveEdge::endMs(session, environment, session.timeframeMs), environment.openBookEndMs());
  return openEnd;
}

bool hasSessionPrice(const ChartSession& session) {
  return (session.bookMidValid && session.bookMid > 0) || session.lastTrade > 0;
}
class BootstrapTimer final : public ILivePlacementTimer {
public:
    explicit BootstrapTimer(std::function<void()> timeout) {
        QObject::connect(&timer_, &QTimer::timeout, &timer_, std::move(timeout));
    }
    void setInterval(int ms) override { timer_.setInterval(ms); }
    bool isActive() const override { return timer_.isActive(); }
    void start() override { timer_.start(); }
    void stop() override { timer_.stop(); }
private:
    QTimer timer_;
};
}

LivePlacement::LivePlacement(ChartViewController& controller, IChartEnvironment& environment)
    : controller_(controller), environment_(environment), clock_(QDateTime::currentMSecsSinceEpoch),
      timerFactory_([](std::function<void()> timeout) { return std::make_unique<BootstrapTimer>(std::move(timeout)); }) {}

int64_t LivePlacement::liveEndCeil(int64_t x, int64_t tf) {
    return recording::floorDiv(x + tf - 1, tf) * tf;
}

void LivePlacement::setTimingForTest(std::function<qint64()> clock, TimerFactory timerFactory) {
    bootstrapTimer_.reset();
    clock_ = std::move(clock);
    timerFactory_ = std::move(timerFactory);
}

void LivePlacement::stopBootstrap() {
    if (bootstrapTimer_) bootstrapTimer_->stop();
}

// Follow-live keeps the view end one padding past the live bucket's end.
void LivePlacement::followGpuLive() {
  if (environment_.attached()) followGpuLiveTo(environment_.liveOpenEndMs());
}

void LivePlacement::followGpuLiveTo(int64_t openEnd) {
  if (!environment_.attached() || !controller_.viewPtr() || !controller_.viewPtr()->isTimeWindowValid() ||
      !controller_.viewPtr()->isAutoScrollEnabled() || controller_.viewPtr()->isDragging())
    return;
  const int64_t tf = controller_.session().timeframeMs;
  openEnd = followOpenEnd(controller_.session(), environment_, openEnd);
  if (openEnd <= 0 || tf <= 0) return;
  const int64_t start = controller_.viewPtr()->getVisibleTimeStart(), end = controller_.viewPtr()->getVisibleTimeEnd();
  const int64_t span = end - start;
  const int64_t liveEnd = instrument::candlesOnly(controller_.session().symbol) ? openEnd : liveEndCeil(openEnd, tf);
  // The padding a timeframe switch kept (the Now column where it was drawn), while the
  // span and timeframe are the switch's; else the nominal one.
  // Only while the view is still the placement the switch made (follow updates move it
  // along); any other write of the time window (return to live, reset, the API, an
  // explicit view, a pan) is a new placement with the nominal padding.
  const bool kept = keepsFollowPadding(start, end, tf);
  const int64_t pad = kept ? followPadding_->padMs
                           : std::max<int64_t>(tf, static_cast<int64_t>(static_cast<double>(span) *
                                                                         kAutoScrollPaddingFrac));
  const int64_t target = liveEnd + pad;
  // Whole buckets, and nothing while the end is within one drawn pixel of the padding:
  // the drawn phase never changes, a live step moves the picture by whole columns.
  const auto cam = controller_.camera().restCameraNow(false);
  const int64_t shift = followDistance(controller_.session(), end, target, cam.valid ? cam.colPxF : 0);
  if (shift <= 0) return; // the live bucket is inside the padded view
  // A glide in flight on time moves with the view (the same world shift at both ends).
  controller_.zoomGlide().shiftTime(shift);
  controller_.setGpuViewportSelf(start + shift, end + shift, controller_.viewPtr()->getMinPrice(), controller_.viewPtr()->getMaxPrice(), true);
  if (kept) { // the follow update keeps the switch's placement
    followPadding_->startMs = controller_.viewPtr()->getVisibleTimeStart();
    followPadding_->endMs = controller_.viewPtr()->getVisibleTimeEnd();
  }
  emit liveRenderTick();
}

// The first price places the view; the loading hatch stays until the newest span lands.
// The price band uses initial_price_pct of kSeedBandRows rows at kSeedBandTick.
// Seed immediately from book top, then trade or decoded median; do not wait for history.
// An untouched seed follows layout size while preserving its initial column width.
void LivePlacement::seedGpuViewport(double bestBid, double bestAsk) {
  if (!instrument::liveSeries(controller_.session().symbol)) seedPrice(bestBid, bestAsk);
}

void LivePlacement::seedPrice(double bestBid, double bestAsk) {
  if (!shouldSeed(bestBid, bestAsk)) return;
  const bool timeValid = controller_.viewPtr()->isTimeWindowValid();
  qint64 start = controller_.viewPtr()->getVisibleTimeStart(), end = controller_.viewPtr()->getVisibleTimeEnd();
  if (!timeValid) {
    const int64_t span = gpuInitialSpanMs(environment_.surface().widthLogical);
    controller_.flags().pristine = true;
    end = clockViewEndMs(span);
    start = end - span;
  }
  const int pct = controller_.initialViewSettings().pricePct;
  const double full = kSeedBandTick * kSeedBandRows;
  const double span = pct > 0 && pct < 100 ? full * pct / 100.0 : full;
  const double mid = (bestBid + bestAsk) * 0.5;
  // The band is a default, not a request: a tiny symbol's rows may hold only part of it.
  const auto [lo, hi] = controller_.viewPtr()->nearestPrices(mid - span * 0.5, mid + span * 0.5, mid);
  const bool carry = controller_.priceFitter().priceCarry() && timeValid && controller_.flags().reseedPrice;
  if (!carry) controller_.priceFitter().priceCarry().reset();
  controller_.flags().markPriceKnown();
  sLog_Render("GPU viewport seeded: mid=" << mid << " time=[" << start << ".." << end
              << "] carry=" << carry << " autoPriceScale=" << controller_.viewPtr()->autoPriceScale());
  // A symbol switch with auto price scale off: the carried zoom; else the default band
  // (auto price scale on: the visible candles win inside setViewport).
  // The raster camera's anchor: the seeded price centred, a seeded time at its end.
  controller_.viewPtr()->setRasterAnchor(timeValid ? controller_.viewPtr()->rasterAnchor().fracX : 1.0, 0.5);
  if (!carry || !applyPriceCarry_(mid)) controller_.setGpuViewportSelf(start, end, lo, hi);
  controller_.syncGpuView(); // also when the viewport did not change (priceKnown flips)
  emit updateRequested();
}

void LivePlacement::returnGpuToLive() {
  placeAtLive(false);
}

int64_t LivePlacement::clockViewEndMs(int64_t span) const {
  const int64_t tf = std::max<int64_t>(1, controller_.session().timeframeMs);
  const int64_t liveEnd = tf >= LiveEdge::kMinuteMs
      ? axisTime(controller_.session().weekdays, liveEndCeil(clock_(), tf)) : initialLiveEndMs();
  return liveEnd + std::max<int64_t>(tf, static_cast<int64_t>(static_cast<double>(span) * kAutoScrollPaddingFrac));
}

void LivePlacement::enterLiveSeries(int64_t step) {
  const auto prior = controller_.snapshot();
  if (!clockView_)
    clockView_ = ClockView{prior.start, prior.end, prior.low, prior.high,
                           prior.followLive, prior.autoScale, prior.lockMid};
  stopBootstrap();
  followPadding_.reset();
  controller_.midLock().release("live tick chart");
  controller_.priceCarry().stop();
  controller_.priceFitter().priceCarry().reset();
  flags_.priceKnown = false;
  flags_.reseedPrice = true;
  flags_.pristine = false;
  volumePlaced_ = false;
  auto* view = controller_.viewPtr();
  controller_.setTimeframe(step);
  view->enableAutoScroll(true);
  view->setAutoPriceScale(true);
  view->setRasterAnchor(1.0, 0.5);
  controller_.setGpuViewportSelf(0, gpuInitialSpanMs(environment_.surface().widthLogical), 0, 1);
  controller_.syncGpuView();
}

void LivePlacement::returnFromLiveSeries(bool sameProduct) {
  const bool detached = leaveLiveSeries();
  if (!detached || !sameProduct) placeAtClock();
}

bool LivePlacement::leaveLiveSeries() {
  if (!clockView_) return false;
  const auto prior = *clockView_;
  clockView_.reset();
  followPadding_.reset();
  controller_.priceCarry().stop();
  controller_.priceFitter().priceCarry().reset();
  auto* view = controller_.viewPtr();
  view->enableAutoScroll(prior.follow);
  view->setAutoPriceScale(prior.autoScale);
  if (prior.end > prior.start)
    controller_.setGpuViewportSelf(prior.start, prior.end, prior.low, prior.high);
  controller_.midLock().setEnabled(prior.lock);
  return prior.end > prior.start && !prior.follow;
}

void LivePlacement::placeAtClock() {
  auto* view = controller_.viewPtr();
  if (!environment_.attached() || !view || !view->isTimeWindowValid()) return; // the first seed places it
  const int64_t span = view->getVisibleTimeEnd() - view->getVisibleTimeStart();
  const int64_t end = clockViewEndMs(span);
  sLog_Render("GPU heatmap placed at the clock: symbol=" << controller_.session().symbol << " time=[" << end - span
              << ".." << end << "]");
  view->setRasterAnchor(1.0, view->rasterAnchor().fracY); // the live edge
  controller_.setGpuViewportSelf(end - span, end, view->getMinPrice(), view->getMaxPrice());
  controller_.syncGpuView();
  emit liveRenderTick();
}

void LivePlacement::placeAtLive(bool automatic) {
  if (!environment_.attached() || !controller_.viewPtr() || !controller_.viewPtr()->isTimeWindowValid()) return;
  const int64_t span = controller_.viewPtr()->getVisibleTimeEnd() - controller_.viewPtr()->getVisibleTimeStart();
  const int64_t end = controller_.priceFitter().gpuLiveEndMs(span);
  if (end <= 0) return; // nothing known yet: the next live frame steps forward
  sLog_Render("GPU heatmap returns to live: anchor=" << LiveEdge::anchorMs(controller_.session(), environment_, controller_.session().timeframeMs) << " end=" << end);
  controller_.viewPtr()->setRasterAnchor(1.0, controller_.viewPtr()->rasterAnchor().fracY); // the live edge
  if (automatic)
    controller_.setGpuViewportSelf(end - span, end, controller_.viewPtr()->getMinPrice(), controller_.viewPtr()->getMaxPrice());
  else
    controller_.viewPtr()->setViewport(end - span, end, controller_.viewPtr()->getMinPrice(), controller_.viewPtr()->getMaxPrice());
  controller_.syncGpuView(); // publishes the view even when it was already there
  emit liveRenderTick();
}

void LivePlacement::bootstrapGpuTimeView() {
  if (instrument::liveSeries(controller_.session().symbol) || !environment_.attached() ||
      !controller_.viewPtr() || controller_.viewPtr()->isTimeWindowValid()) {
    if (bootstrapTimer_) bootstrapTimer_->stop();
    return;
  }
  const int64_t anchor = initialLiveEndMs();
  const int64_t tf = std::max<int64_t>(1, controller_.session().timeframeMs);
  if (anchor <= 0) {
    // Availability arrives on the data thread: look again shortly (stops once
    // a view exists, from here, a book top, a trade or the API).
    if (!bootstrapTimer_) {
      bootstrapTimer_ = timerFactory_([this] { bootstrapGpuTimeView(); });
      bootstrapTimer_->setInterval(50);
    }
    if (!bootstrapTimer_->isActive()) bootstrapTimer_->start();
    return;
  }
  if (bootstrapTimer_) bootstrapTimer_->stop();
  const int64_t span = gpuInitialSpanMs(environment_.surface().widthLogical);
  const int64_t end = anchor +
                      std::max<int64_t>(tf, static_cast<int64_t>(static_cast<double>(span) * kAutoScrollPaddingFrac));
  sLog_Render("GPU time-only bootstrap: liveEnd=" << anchor << " time=[" << end - span
              << ".." << end << "] (price from the first decoded data)");
  controller_.flags().priceKnown = false;
  controller_.flags().pristine = true;
  controller_.viewPtr()->setRasterAnchor(1.0, 0.5);
  controller_.setGpuViewportSelf(end - span, end, 0.0, 1.0); // placeholder price: nothing draws until it is known
  controller_.syncGpuView();
}

// The first view uses initial_column_px per column, with at least 16 columns.
qint64 LivePlacement::gpuInitialSpanMs(double widthPx) const {
  const int64_t tf = std::max<int64_t>(1, controller_.session().timeframeMs);
  const double width = widthPx > 0.0 ? widthPx : 800.0;
  if (instrument::executionAxis(controller_.session().symbol))
    return ExecutionAxis::initialSpan(tf, kAutoScrollPaddingFrac, width * environment_.surface().dpr);
  return static_cast<int64_t>(std::max(16, static_cast<int>(width / controller_.initialViewSettings().columnPx))) * tf;
}

void LivePlacement::enableAutoScroll(bool enabled) {
  if (!controller_.viewPtr()) return;
  controller_.viewPtr()->enableAutoScroll(enabled);
  if (enabled) returnGpuToLive(); // back to the live edge from history or the future, same span
  emit updateRequested();
  emit autoScrollEnabledChanged();
  sLog_Render("auto-scroll enabled=" << enabled << " reason=request");
}

void LivePlacement::setLiveBookTop(double bestBid, double bestAsk) {
  if (instrument::liveSeries(controller_.session().symbol)) return;
  // The book top seeds the first viewport (and the price window after a symbol switch).
  auto& session = controller_.session();
  const bool hadPrice = hasSessionPrice(session);
  session.bookMidValid = std::isfinite(bestBid) && std::isfinite(bestAsk) && bestBid > 0 && bestAsk >= bestBid;
  if (session.bookMidValid) session.bookMid = (bestBid + bestAsk) * 0.5;
  seedGpuViewport(bestBid, bestAsk);
  controller_.applyGpuLimits(); // keeps the reference price current
  controller_.midLock().targetChanged();
  if (!hadPrice && session.bookMidValid) emit priceSourceChanged();
}
bool LivePlacement::matchesUtf8Product(QStringView symbol, std::string_view product) {
  // QString::fromUtf8 consumes one initial BOM; the non-owning UTF-8 comparison
  // otherwise uses the same decoder, including replacement of malformed bytes.
  if (product.starts_with("\xef\xbb\xbf")) product.remove_prefix(3);
  return symbol == QUtf8StringView(product.data(), static_cast<qsizetype>(product.size()));
}

void LivePlacement::onTrade(const std::string& product, double price, int64_t timeMs) {
  if (instrument::liveSeries(controller_.session().symbol)) return;
  if (!tradeTimeAllowed(timeMs)) return;
  const bool hadPrice = hasSessionPrice(controller_.session());
  // The live price for auto-fit compares the ASCII product id without conversion.
  if (std::isfinite(price) && price > 0 &&
      controller_.session().symbol == QLatin1String(product.data(), static_cast<qsizetype>(product.size())))
    controller_.session().lastTrade = price;
  const int64_t previousTradeMs = controller_.session().lastTradeMs;
  const bool accepted = std::isfinite(price) && price > 0 &&
      matchesUtf8Product(controller_.session().symbol, product) && acceptTradeTime(timeMs);
  // A trade seeds the price window only when no book top has (yet) for this symbol.
  if ((controller_.flags().reseedPrice || !controller_.flags().priceKnown) && matchesUtf8Product(controller_.session().symbol, product))
    seedGpuViewport(price, price);
  if (accepted) {
    controller_.session().tradePrice = price; // the newest by exchange time only
    emit lineMayMove();
    followTrade(previousTradeMs);
  }
  controller_.applyGpuLimits(); // keeps the reference price current
  controller_.midLock().targetChanged(); // the lock's target while the book is one-sided
  if (!hadPrice && controller_.session().lastTrade > 0) emit priceSourceChanged();
}

// A change of the shown stream's candles (an update, a history page, an ownership reset)
// may move the line, in the same GUI event that moves the drawn candle. The line keeps no
// candle state and no "asked" price: the frame reads it from the buffer
// (ChartViewController::linePrice) and the shell compares it with the drawn one.
void LivePlacement::candlesDirty(const QString& symbol, int64_t timeframeMs) {
  auto& session = controller_.session();
  if (symbol != session.symbol || timeframeMs != session.timeframeMs) return;
  if (instrument::liveTicks(symbol)) {
    observedTicksChanged(controller_.priceFitter().candleSource());
  } else if (instrument::liveVolume(symbol)) {
    observedVolumeChanged(controller_.priceFitter().candleSource());
  } else if (instrument::candlesOnly(symbol)) {
    const auto* source = controller_.priceFitter().candleSource();
    CandleBar bar;
    if (!source || !source->newestBar(symbol, timeframeMs, bar)) {
      session.candleEndMs = 0;
      session.tradePrice = 0;
      emit lineMayMove();
      return;
    }
    const bool first = session.candleEndMs == 0;
    session.candleEndMs = bar.timeEndMs;
    session.tradePrice = bar.close;
    if (first) {
      seedGpuViewport(bar.close, bar.close);
      // A new candle size keeps the executions a detached view shows.
      const bool detached = instrument::executionAxis(symbol) && !controller_.viewPtr()->isAutoScrollEnabled();
      if (!detached) placeAtLive(true);
    }
    else followGpuLiveTo(bar.timeEndMs);
  }
  emit lineMayMove();
}

void LivePlacement::observedTicksChanged(const ICandleSource* source) {
  auto& session = controller_.session();
  const auto step = session.timeframeMs;
  const auto* window = source ? source->tickWindow(step) : nullptr;
  CandleBar bar;
  if (!window || !window->extent || !source->newestBar(session.symbol, step, bar)) return unpriced();
  const bool first = !session.candleEndMs;
  // The newest slot may itself be quarantined. Reserve its position,
  // but do not carry the previous close forward as a current price.
  session.candleEndMs = int64_t(window->extent->last / bar.ticks.expected + 1) * step;
  if (first) {
    seedPrice(bar.close, bar.close);
    if (controller_.viewPtr()->isAutoScrollEnabled()) placeAtLive(true);
  } else {
    followGpuLiveTo(session.candleEndMs);
  }
}

void LivePlacement::unpriced() {
  controller_.session().candleEndMs = 0;
  flags_.priceKnown = false;
  flags_.reseedPrice = true;
  controller_.syncGpuView();
  emit updateRequested();
}

void LivePlacement::followTrade(int64_t previousTradeMs) {
  const auto& session = controller_.session();
  const int64_t tf = session.timeframeMs;
  if (tf <= 0 || tf >= LiveEdge::kMinuteMs || !controller_.viewPtr()->isAutoScrollEnabled() ||
      controller_.viewPtr()->isDragging()) return;
  if (previousTradeMs == 0) placeAtLive(true); // replace the clock placeholder, even backwards
  else if (LiveEdge::bucketEnd(previousTradeMs, tf) != LiveEdge::bucketEnd(session.lastTradeMs, tf))
    followGpuLive();
}

bool LivePlacement::awaitingTimeframe() const {
  const auto& session = controller_.session();
  return session.timeframeMs == 100 && !session.timeframeChosen;
}

int64_t LivePlacement::initialLiveEndMs() const {
  const auto& session = controller_.session();
  const int64_t tf = std::max<int64_t>(1, session.timeframeMs);
  if (awaitingTimeframe() || (tf < LiveEdge::kMinuteMs && session.symbol.isEmpty())) return 0;
  const int64_t end = LiveEdge::endMs(session, environment_, tf);
  // No trade yet: a frozen provisional view, never a minute edge or a running clock.
  return end > 0 || tf >= LiveEdge::kMinuteMs ? end : LiveEdge::bucketEnd(clock_(), tf);
}

bool LivePlacement::tradeTimeAllowed(int64_t timeMs) const {
  const int64_t now = clock_();
  // Subtract unsigned only after ordering: also safe for a malformed INT64_MAX timestamp.
  return timeMs <= now || uint64_t(timeMs) - uint64_t(now) <= uint64_t(kMaxTradeLeadMs);
}

bool LivePlacement::acceptTradeTime(int64_t timeMs) {
  auto& session = controller_.session();
  if (timeMs <= session.lastTradeMs) return false;
  session.lastTradeMs = timeMs;
  return true;
}

void LivePlacement::symbolSwitched() { controller_.flags().pristine = false; }

void LivePlacement::resize(double w) {
    if (controller_.flags().pristine && controller_.viewPtr() && controller_.viewPtr()->isTimeWindowValid() &&
        w > 0) {
      // Untouched seeded view: keep initial_column_px on the laid-out width.
      const qint64 end = controller_.viewPtr()->getVisibleTimeEnd();
      controller_.setGpuViewportSelf(end - gpuInitialSpanMs(w), end, controller_.viewPtr()->getMinPrice(),
                         controller_.viewPtr()->getMaxPrice());
    }
}

bool LivePlacement::keepsFollowPadding(int64_t start, int64_t end, int64_t tf) const {
  return followPadding_ && followPadding_->startMs == start && followPadding_->endMs == end &&
                    followPadding_->tfMs == tf && followPadding_->placement == controller_.viewPtr()->placementVersion();
}

bool LivePlacement::shouldSeed(double bestBid, double bestAsk) const {
  if (!controller_.viewPtr() || !std::isfinite(bestBid) || !std::isfinite(bestAsk) || bestBid <= 0 || bestAsk < bestBid) return false;
  const bool timeValid = controller_.viewPtr()->isTimeWindowValid();
  if (!timeValid && awaitingTimeframe()) return false;
  if (timeValid && controller_.flags().priceKnown && !controller_.flags().reseedPrice) return false;
  return true;
}

} // namespace chart
