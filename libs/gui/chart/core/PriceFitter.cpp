#include "chart/core/PriceFitter.hpp"
#include "models/ChartInstrument.hpp"
#include "chart/core/LiveEdge.hpp"
#include "chart/core/ChartViewController.hpp"
#include "chart/core/CandleInterval.hpp"
#include "SentinelLogging.hpp"
#include "servermodel/RecordingCodec.hpp"
#include <algorithm>
#include <cmath>
#include <tuple>

namespace chart {
namespace {
int64_t firstAvailable(const QString& symbol, int64_t tf, const IChartEnvironment& environment,
                       const ICandleSource* candles) {
    const bool equity = instrument::candlesOnly(symbol);
    int64_t oldest = equity ? 0 : environment.oldestAvailableMs();
    if (oldest <= 0 && candles) oldest = candles->oldestTimeMs(symbol, tf);
    if (equity) return oldest;
    return oldest > 0 ? recording::floorDiv(oldest, tf) * tf : 0;
}

qint64 barEnd(const CandleBar& bar, int64_t tf) {
    return bar.timeEndMs > bar.timeStartMs ? bar.timeEndMs : bar.timeStartMs + tf;
}

bool undrawn(const CandleBar& bar, int64_t tf) {
    return !std::isfinite(bar.high) || !std::isfinite(bar.low) || !(bar.low > 0) || bar.high < bar.low ||
        !drawsCandle(tf, bar.volume);
}

bool skipBar(const CandleBar& bar, int64_t tf, double drawnStart, double drawnEnd) {
    return double(bar.timeStartMs) >= drawnEnd || double(barEnd(bar, tf)) <= drawnStart || undrawn(bar, tf);
}

// The span that shows dataSpan plus the follow-live padding (max(tf, span * pad)) after it.
int64_t paddedSpan(int64_t data, int64_t tf) {
    const double pad = PriceFitter::kAutoScrollPaddingFrac;
    const double dataSpan = static_cast<double>(data);
    const double padded = pad > 0 && pad < 1 && dataSpan / (1 - pad) * pad >= double(tf) ? dataSpan / (1 - pad)
                                                                                          : dataSpan + double(tf);
    return static_cast<int64_t>(std::ceil(padded));
}
} // namespace

PriceFitter::PriceFitter(ChartViewController& controller, IChartEnvironment& environment, ITickOracle& ticks)
    : controller_(controller), environment_(environment), ticks_(ticks) {}

qint64 PriceFitter::gpuLiveEndMs(qint64 spanMs) const {
  const int64_t tf = controller_.session().timeframeMs;
  const int64_t liveEnd = LiveEdge::endMs(controller_.session(), environment_, tf);
  if (liveEnd <= 0) return 0;
  return liveEnd + std::max<int64_t>(tf, static_cast<int64_t>(static_cast<double>(spanMs) * kAutoScrollPaddingFrac));
}

PriceFitter::SpanBounds PriceFitter::timeSpanBounds(int64_t tf) const {
  const double maxTime = controller_.viewPtr()->maxTimeSpanMs();
  const int64_t most = maxTime > 0 ? std::max<int64_t>(1, static_cast<int64_t>(std::floor(maxTime))) : INT64_MAX / 4;
  const int64_t least = std::max<int64_t>(tf, static_cast<int64_t>(std::ceil(controller_.viewPtr()->minTimeSpanMs())));
  return {std::min(least, most), most};
}

std::optional<std::pair<qint64, qint64>> PriceFitter::gpuFitTimeWindow() const {
  const int64_t tf = std::max<int64_t>(1, controller_.session().timeframeMs);
  const int64_t dataEnd = LiveEdge::endMs(controller_.session(), environment_, tf);
  if (dataEnd <= 0) return std::nullopt;
  int64_t dataStart = firstAvailable(controller_.session().symbol, tf, environment_, candles_);
  if (dataStart > 0) dataStart = axisTime(controller_.session().weekdays, dataStart);
  const auto [minSpan, maxSpan] = timeSpanBounds(tf);
  int64_t span = maxSpan;
  bool fits = false;
  if (dataStart > 0 && dataEnd > dataStart) {
    const int64_t wanted = paddedSpan(dataEnd - dataStart, tf);
    fits = wanted <= maxSpan;
    span = std::min(wanted, maxSpan);
  }
  span = std::max(span, minSpan);
  const bool following = controller_.viewPtr()->isAutoScrollEnabled();
  if (fits || following || dataStart <= 0) {
    const int64_t end = gpuLiveEndMs(span);
    if (end <= 0) return std::nullopt;
    return std::make_pair<qint64, qint64>(end - span, qint64(end));
  }
  // History that does not fit: keep the view centre, inside the data.
  const int64_t centre = controller_.viewPtr()->getVisibleTimeStart() +
                         (controller_.viewPtr()->getVisibleTimeEnd() - controller_.viewPtr()->getVisibleTimeStart()) / 2;
  const int64_t lastStart = gpuLiveEndMs(span) - span;
  const int64_t start = std::clamp<int64_t>(centre - span / 2, dataStart, std::max(dataStart, lastStart));
  return std::make_pair<qint64, qint64>(qint64(start), start + span);
}

// The drawn candles up to `newest` in bars_, oldest first: at least kRecentCandles, or all that are
// held within the widest view. The lookup doubles, so a dense series copies little.
void PriceFitter::collectRecentBars(const CandleBar& newest, int64_t tf) {
  const auto& symbol = controller_.session().symbol;
  const qint64 end = barEnd(newest, tf);
  // The widest view back from the newest candle, on the axis: skipped weekends take none of it.
  const auto* axis = controller_.session().weekdays;
  const qint64 newestEnd = axisTime(axis, end);
  const qint64 widest = realWindow<qint64>(axis, newestEnd - timeSpanBounds(tf).most, newestEnd).first;
  const qint64 limit = std::max<qint64>(candles_->oldestTimeMs(symbol, tf), widest);
  bars_.clear();
  qint64 start = end;
  for (int64_t back = kRecentCandles * tf; start > limit && bars_.size() < size_t(kRecentCandles); back *= 2) {
    start = std::max<qint64>(limit, end - back);
    bars_.clear();
    candles_->visibleBars(symbol, tf, start, end, bars_);
    std::erase_if(bars_, [tf](const CandleBar& bar) { return undrawn(bar, tf); });
  }
}

std::optional<std::pair<qint64, qint64>> PriceFitter::recentCandleWindow() {
  const auto& session = controller_.session();
  const int64_t tf = std::max<int64_t>(1, session.timeframeMs);
  CandleBar newest;
  if (!candles_ || instrument::executionAxis(session.symbol) || !candles_->newestBar(session.symbol, tf, newest))
    return std::nullopt;
  collectRecentBars(newest, tf);
  if (bars_.empty()) return std::nullopt;
  const qint64 first = axisTime(session.weekdays, bars_[bars_.size() - std::min(bars_.size(), size_t(kRecentCandles))].timeStartMs);
  qint64 dataEnd = axisTime(session.weekdays, barEnd(bars_.back(), tf));
  // Following: end where the next live step would put the view, so that it does not move again.
  if (controller_.viewPtr()->isAutoScrollEnabled())
    dataEnd = std::max<qint64>(dataEnd, LiveEdge::endMs(session, environment_, tf));
  const auto [least, most] = timeSpanBounds(tf);
  const int64_t span = std::clamp(paddedSpan(dataEnd - first, tf), least, most);
  const qint64 end = dataEnd + std::max<int64_t>(tf, static_cast<int64_t>(static_cast<double>(span) *
                                                                         kAutoScrollPaddingFrac));
  return std::make_pair(end - span, end);
}

// Auto price scale fits the candles in the drawn time window and follows time zoom.
// Keep this behavior enabled by the chart default and controlled by the corner toggle.
std::optional<std::pair<double, double>> PriceFitter::gpuFitPriceWindow(qint64 start, qint64 end,
                                                                     bool candlesOnly,
                                                                     std::optional<double> anchorFracX) {
  const int64_t tf = std::max<int64_t>(1, controller_.session().timeframeMs);
  PriceRange range;
  auto& [lo, hi, centre, span] = range;
  // The candles the window draws: the raster camera's time window (wider or narrower
  // than [start, end] by the column rounding), as the candle overlay selects them.
  const auto [drawnStart, drawnEnd] = controller_.camera().drawnTimeWindow(start, end, anchorFracX);
  const auto used = collectVisibleBars(tf, drawnStart, drawnEnd, lo, hi).used;
  const double current = controller_.viewPtr()->getMaxPrice() - controller_.viewPtr()->getMinPrice();
  if (!centreAndSpan(range, used, current, candlesOnly)) return std::nullopt;
  applySpanLimits(range);
  return snapToRows(range, {drawnStart, drawnEnd});
}

PriceFitter::VisibleBars PriceFitter::collectVisibleBars(int64_t tf, double cameraStart, double cameraEnd,
                                                       double& lo, double& hi) {
  // Bars keep their real times: compare them with the window's.
  const auto [drawnStart, drawnEnd] = realWindow(controller_.session().weekdays, cameraStart, cameraEnd);
  const qint64 first = static_cast<qint64>(std::floor(drawnStart)), last = static_cast<qint64>(std::ceil(drawnEnd));
  // From the bucket that contains the view start: visibleBars selects by bar
  // start, and the candle that starts before the view and ends inside it counts.
  const int64_t alignedStart = instrument::candlesOnly(controller_.session().symbol)
      ? first - 2 * tf : recording::floorDiv(first, tf) * tf;
  auto& bars = bars_; // reused: the auto price scale runs this on every change in view
  bars.clear();
  if (candles_ && last > first)
    candles_->visibleBars(controller_.session().symbol, tf, alignedStart, last, bars);
  size_t used = 0;
  double newestClose = 0;
  qint64 newestStart = 0;
  for (const auto& bar : bars) {
    if (skipBar(bar, tf, drawnStart, drawnEnd))
      continue;
    lo = used ? std::min(lo, bar.low) : bar.low;
    hi = used ? std::max(hi, bar.high) : bar.high;
    if (!used || bar.timeStartMs >= newestStart) {
      newestStart = bar.timeStartMs;
      newestClose = std::isfinite(bar.close) && bar.close > 0 ? bar.close : (bar.low + bar.high) * 0.5;
    }
    ++used;
  }
  return {used, newestClose};
}

bool PriceFitter::centreAndSpan(PriceRange& range, size_t used, double current, bool candlesOnly) const {
  auto& [lo, hi, centre, span] = range;
  if (used) {
    centre = (lo + hi) * 0.5;
    span = hi > lo ? (hi - lo) * (1.0 + 2.0 * kFitPriceMargin) : current;
  } else {
    if (candlesOnly) return false;
    centre = controller_.gpuLivePrice();
    span = current;
  }
  if (!(centre > 0) || !std::isfinite(centre)) return false;
  return true;
}

void PriceFitter::applySpanLimits(PriceRange& range) const {
  auto& [lo, hi, centre, span] = range;
  if (!(span > 0) || !std::isfinite(span) || span > centre * 4) span = centre * 0.01; // e.g. a span from another symbol
  // A minimum span wider than the price itself is another symbol's (the layer's limits
  // follow the new symbol's data a moment after a switch): not applied. No tick crops
  // the candles: the drawn tick coarsens instead (rows of at least one device pixel).
  if (const double minSpan = controller_.viewPtr()->minPriceSpan(); minSpan < centre) span = std::max(span, minSpan);
  lo = centre - span * 0.5;
  hi = centre + span * 0.5;
  floorPriceWindow(lo, hi);
}

std::pair<double, double> PriceFitter::snapToRows(PriceRange& range, const FitContext& context) {
  auto& [lo, hi, centre, span] = range;
  const int H = chart_raster::devicePixels(environment_.surface().heightLogical, environment_.surface().dpr);
  fitPredictedRows(range, context, H);
  floorPriceWindow(lo, hi);
  return std::make_pair(lo, hi);
}

// Whole rows of the Manual tick the frame
// draws over the fitted window, containing the margined candles (fitToPredictedTick from the
// prediction over the raw window). Without such a fit the raw window stays: the frame still
// draws rows of at least one device pixel over it, so it contains the candles.
void PriceFitter::fitPredictedRows(PriceRange& range, const FitContext& context, int H) {
  auto& [lo, hi, centre, span] = range;
  const double scale = environment_.priceScale();
  const auto predict = [&](double low, double high) {
    floorPriceWindow(low, high);
    return ticks_.predictTickUnits({context.drawnStart, context.drawnEnd, low, high});
  };
  int64_t units = predict(lo, hi);
  if (units <= 0 || !(scale > 0)) return; // no tick yet: the raw window (rows of one pixel of it)
  chart_raster::fitToPredictedTick(lo, hi, H, scale, units, chart_raster::kMaxCellPx,
                                   [&](int64_t, double low, double high) { return predict(low, high); });
}

bool PriceFitter::autoPriceFit(qint64 start, qint64 end, double& priceMin, double& priceMax) {
  ++autoPriceFitRevision_;
  if (!environment_.attached() || !controller_.viewPtr()) return false;
  const auto window = gpuFitPriceWindow(start, end, true);
  if (!window) {
    return false; // no visible candle: the given price stays
  }
  std::tie(priceMin, priceMax) = *window;
  controller_.flags().markPriceKnown();
  priceCarry_.reset();
  return true;
}

void PriceFitter::refitAutoPrice() {
  if (!controller_.viewPtr() || !controller_.viewPtr()->autoPriceScale() || !controller_.viewPtr()->isTimeWindowValid() ||
      controller_.flags().limitsDeferred)
    return;
  const bool known = controller_.flags().priceKnown;
  controller_.setGpuViewportSelf(controller_.viewPtr()->getVisibleTimeStart(), controller_.viewPtr()->getVisibleTimeEnd(), controller_.viewPtr()->getMinPrice(),
                     controller_.viewPtr()->getMaxPrice(), true);
  if (controller_.flags().priceKnown != known) controller_.syncGpuView();
}

bool PriceFitter::priceOutsideView() {
  auto* view = controller_.viewPtr();
  if (!view || !view->isTimeWindowValid()) return false;
  const double low = view->getMinPrice(), high = view->getMaxPrice();
  double lo = 0, hi = 0;
  const auto [drawnStart, drawnEnd] = controller_.camera().drawnTimeWindow(view->getVisibleTimeStart(),
                                                                          view->getVisibleTimeEnd());
  const size_t used =
      collectVisibleBars(std::max<int64_t>(1, controller_.session().timeframeMs), drawnStart, drawnEnd, lo, hi).used;
  if (!used) lo = hi = controller_.gpuLivePrice();
  return lo > 0 && (lo < low || hi > high);
}

double PriceFitter::newestClose() {
  auto* view = controller_.viewPtr();
  if (!view || !view->isTimeWindowValid()) return 0;
  double lo = 0, hi = 0;
  return collectVisibleBars(std::max<int64_t>(1, controller_.session().timeframeMs),
                            double(view->getVisibleTimeStart()), double(view->getVisibleTimeEnd()), lo, hi)
      .newestClose;
}

void PriceFitter::candlesDirty(const QString& symbol, int64_t timeframeMs, qint64 dirtyStart, qint64 dirtyEnd) {
  if (!controller_.viewPtr() || !controller_.viewPtr()->autoPriceScale() ||
      !controller_.viewPtr()->isTimeWindowValid() || symbol != controller_.session().symbol)
    return;
  const int64_t tf = std::max<int64_t>(1, controller_.session().timeframeMs);
  if (timeframeMs != tf) return;
  // The window drawn on screen (a drag commits only at release).
  const auto [shownStart, shownEnd] = controller_.viewPtr()->displayedTimeWindow();
  const auto [cameraStart, cameraEnd] = controller_.camera().drawnTimeWindow(shownStart, shownEnd);
  const auto [drawnStart, drawnEnd] = realWindow(controller_.session().weekdays, cameraStart, cameraEnd);
  const qint64 viewStart =
      recording::floorDiv(static_cast<qint64>(std::floor(drawnStart)), tf) * tf;
  if (std::max(dirtyEnd, dirtyStart + tf) <= viewStart || double(dirtyStart) >= drawnEnd)
    return;
  refitAutoPrice();
}

} // namespace chart
