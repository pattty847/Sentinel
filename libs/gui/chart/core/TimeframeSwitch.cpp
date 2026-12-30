#include "models/ChartInstrument.hpp"
#include "chart/core/TimeframeSwitch.hpp"
#include "chart/core/ChartViewController.hpp"
#include "chart/core/PublishedFrame.hpp"
#include "render/FrameContextBuilder.hpp"
#include "chart/core/LiveEdge.hpp"
#include "SentinelLogging.hpp"
#include <algorithm>
#include <cmath>

namespace chart {
namespace {
std::optional<live_ticks::Anchor> detachedAnchor(ChartViewController& controller,
                                                  const TimeframeSwitchInputs& in) {
    const auto* view = controller.viewPtr();
    if (!instrument::liveTicks(controller.session().symbol) || !view || view->isAutoScrollEnabled() ||
        !view->isTimeWindowValid()) return std::nullopt;
    const auto& drawn = in.drawnBefore;
    const double start = drawn.valid ? drawn.drawnStartMs : double(view->getVisibleTimeStart());
    const double end = drawn.valid ? drawn.drawnEndMs : double(view->getVisibleTimeEnd());
    const auto range = live_ticks::visible(start, end);
    const auto* source = controller.priceFitter().candleSource();
    const auto observed = range && source ? source->nearestObservedId(in.previousTfMs, *range) : std::nullopt;
    return live_ticks::anchor(start, end, observed);
}
double nowCentre(int64_t end, int64_t tf) {
    return static_cast<double>(end) - static_cast<double>(tf) * 0.5;
}
std::optional<double> rightFraction(const TimeframeSwitchInputs& in) {
    if (in.previousLiveEndMs > 0 && in.nextLiveEndMs > 0 && in.oldEnd > in.oldStart && !in.following) {
        const double now = nowCentre(in.previousLiveEndMs, in.previousTfMs);
        if (in.drawnBefore.valid) {
            const double x = in.drawnBefore.xDev(now) / in.drawnBefore.widthDev;
            if (x >= 0.0 && x <= 1.0) return 1.0 - x;
        } else if (now >= double(in.oldStart) && now <= double(in.oldEnd)) {
            return (static_cast<double>(in.oldEnd) - now) / static_cast<double>(in.oldEnd - in.oldStart);
        }
    }
    return std::nullopt;
}
std::optional<LivePlacement::FollowPadding> followPadding(const TimeframeSwitchInputs& in, int64_t nominal,
                                                        int64_t span) {
    const auto& drawnBefore = in.drawnBefore;
    const int64_t tf = in.nextTfMs;
    if (!drawnBefore.valid || in.previousLiveEndMs <= 0 || in.nextLiveEndMs <= 0 || nominal <= 0) return std::nullopt;
    const auto dest = in.restAt(nominal, span);
    // A capped column width re-lays out at the nominal live end.
    if (!dest.valid || dest.colPxF != drawnBefore.colPxF) return std::nullopt;
    const double oldLiveEnd = double(in.previousLiveEndMs);
    const double liveEndX = drawnBefore.xDev(oldLiveEnd);
    const int64_t newLiveEnd = in.nextLiveEndMs;
    const double C = dest.colPxF, W = dest.widthDev;
    int64_t e = newLiveEnd + std::llround((W - liveEndX) * double(tf) / C);
    for (const int64_t candidate : {e, e - 1, e + 1})
        if (const auto cam = in.restAt(candidate, span); cam.valid && cam.colPxF == dest.colPxF &&
                                                       cam.xDev(double(newLiveEnd)) == liveEndX) {
            e = candidate;
            break;
        }
    return LivePlacement::FollowPadding{e - newLiveEnd, e - span, e, tf};
}
} // namespace

TimeframeSwitchPlan planTimeframeSwitch(const TimeframeSwitchInputs& in) {
    TimeframeSwitchPlan out;
    if (in.previousTfMs == in.nextTfMs || !in.keepColumns) return out;
    const double scaledSpan = static_cast<double>(in.oldEnd - in.oldStart) * static_cast<double>(in.nextTfMs) /
                              static_cast<double>(in.previousTfMs);
    const auto rightFrac = rightFraction(in);
    int64_t span = std::max<int64_t>(1, static_cast<int64_t>(std::llround(scaledSpan)));
    if (in.maxTimeSpanMs > 0)
        span = std::min(span, std::max<int64_t>(1, static_cast<int64_t>(std::floor(in.maxTimeSpanMs))));
    int64_t end = in.oldEnd;
    double anchorX = 1.0;
    if (in.following) {
        const int64_t nominal = in.nominalLiveEnd(span);
        if (nominal > 0) end = nominal;
        out.followPadding = followPadding(in, nominal, span);
        if (out.followPadding) end = out.followPadding->endMs;
    } else if (in.tradeAnchor) {
        end = live_ticks::endAt(*in.tradeAnchor, span);
        anchorX = in.tradeAnchor->fraction;
    } else if (rightFrac) {
        end = static_cast<int64_t>(std::llround(nowCentre(in.nextLiveEndMs, in.nextTfMs) + *rightFrac * double(span)));
        anchorX = 1.0 - *rightFrac;
    }
    out.apply = true;
    out.start = end - span;
    out.end = end;
    out.anchorFracX = anchorX;
    return out;
}

TimeframeSwitch::TimeframeSwitch(ChartViewController& controller, IChartEnvironment& environment,
                                 const PublishedFrame& published)
    : controller_(controller), environment_(environment), published_(published) {}

void TimeframeSwitch::setHooks(std::function<void(int64_t)> activeTimeframe, std::function<void(int64_t)> layerTimeframe) {
    activeTimeframe_ = std::move(activeTimeframe);
    layerTimeframe_ = std::move(layerTimeframe);
}

bool TimeframeSwitch::request(int64_t next) const {
    if (controller_.session().timeframeMs == next) {
        controller_.session().timeframeChosen = true;
        return false;
    }
    sLog_Render("timeframe changed: prevMs=" << controller_.session().timeframeMs << " tfMs=" << next);
    return true;
}

// Capture the old drawn span before new limits clamp it; forward processor queue, update, notice.
// A symbol switch reseeds before layer setSymbol, clear and refit; candle carry needs a source.
TimeframeSwitchInputs TimeframeSwitch::capture(int64_t next) {
    TimeframeSwitchInputs in;
    in.drawnBefore = controller_.camera().rasterCameraNow(false);
    in.previousTfMs = controller_.session().timeframeMs;
    in.nextTfMs = next;
    in.tradeAnchor = detachedAnchor(controller_, in);
    controller_.session().timeframeMs = next;
    controller_.session().candleEndMs = 0;
    if (instrument::candlesOnly(controller_.session().symbol)) controller_.session().tradePrice = 0;
    if (next > 0) activeTimeframe_(next);
    auto* view = controller_.viewPtr();
    // Read the span BEFORE the new limits can clamp it. An implicit startup
    // timeframe and a pristine clock placeholder do not express chosen columns.
    const bool chosen = in.previousTfMs >= 1000 || controller_.session().timeframeChosen;
    const bool provisional = controller_.flags().pristine && controller_.session().lastTradeMs == 0 &&
                             in.previousTfMs < LiveEdge::kMinuteMs;
    in.keepColumns = environment_.attached() && next > 0 && in.previousTfMs > 0 && chosen && !provisional &&
                     view && view->isTimeWindowValid();
    controller_.session().timeframeChosen = true;
    in.oldStart = in.keepColumns ? view->getVisibleTimeStart() : 0;
    in.oldEnd = in.keepColumns ? view->getVisibleTimeEnd() : 0;
    in.previousLiveEndMs = LiveEdge::endMs(controller_.session(), environment_, in.previousTfMs);
    in.nextLiveEndMs = LiveEdge::endMs(controller_.session(), environment_, in.nextTfMs);
    in.following = view && view->isAutoScrollEnabled();
    return in;
}

void TimeframeSwitch::updateLimits(const TimeframeSwitchInputs& in) {
    if (environment_.attached() && in.nextTfMs > 0) {
        controller_.flags().limitsDeferred = in.keepColumns;
        layerTimeframe_(in.nextTfMs);
        // The camera cap depends on the timeframe even when the layer's limit
        // stays zero and emits no notice (startup before a surface exists).
        // Kept columns still install their new cap atomically with the plan.
        controller_.applyGpuLimits();
        controller_.flags().limitsDeferred = false;
    }
}

TimeframeSwitchPlan TimeframeSwitch::plan(TimeframeSwitchInputs in) const {
    if (!in.keepColumns) return {};
    in.maxTimeSpanMs = heatmap::cameraTimeSpanMs(in.nextTfMs, environment_.limits().maxTimeMs);
    const auto surface = environment_.surface();
    const auto previous = published_.step();
    auto vp = FrameContextBuilder::viewportSnapshot(controller_.viewPtr());
    vp.dragging = false;
    vp.anchorFracX = 1.0;
    auto raster = controller_.camera().rasterInputs(vp, environment_.drawnTick(), surface);
    raster.maxTimeSpanMs = in.maxTimeSpanMs;
    in.restAt = [raster, previous](int64_t end, int64_t span) {
        auto probe = raster;
        probe.timeStart = end - span;
        probe.timeEnd = end;
        return chart_raster::computeRaster(probe, previous);
    };
    in.nominalLiveEnd = [this](int64_t span) { return controller_.priceFitter().gpuLiveEndMs(span); };
    return planTimeframeSwitch(in);
}

void TimeframeSwitch::apply(const TimeframeSwitchInputs& in, const TimeframeSwitchPlan& plan) {
    auto* view = controller_.viewPtr();
    auto& padding = controller_.livePlacement().followPadding();
    if (in.following) padding = plan.followPadding;
    const auto limits = environment_.limits();
    const auto price = controller_.priceLimits();
    view->setMinSpans(limits.minTimeMs, price.minSpan);
    view->setRasterAnchor(plan.anchorFracX, view->rasterAnchor().fracY);
    view->setViewportAndMaxSpans(plan.start, plan.end, view->getMinPrice(), view->getMaxPrice(),
                                 heatmap::cameraTimeSpanMs(in.nextTfMs, limits.maxTimeMs), price.maxSpan);
    if (in.following && padding) padding->placement = view->placementVersion();
}
} // namespace chart
