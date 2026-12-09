#include "chart/core/ZoomGlide.hpp"

#include "SentinelLogging.hpp"
#include "chart/core/ChartCamera.hpp"

#include <algorithm>

namespace chart {

ZoomGlide::ZoomGlide(ZoomGlideState& state, const ChartCamera& camera)
    : state_(state), camera_(camera) {}

void ZoomGlide::land() {
    endZoomGlide();
    state_.gesture = false;
}

void ZoomGlide::endZoomGlide(bool time, bool price) {
  bool ended = false;
  if (time && state_.time.active) ended = true, state_.time.active = false;
  if (price && state_.price.active) ended = true, state_.price.active = false;
  if (ended) emit updateRequested();
}

// Read the start clock after intendedEndNow; read glide clocks only while active.
// Preserve direct raster/viewport/polish/update order; stop timers and disconnect
// policy forwarding before the shell detaches the chart port.
void ZoomGlide::startAxisGlides(const chart_raster::RasterCamera& drawn,
                                 const chart_raster::RasterCamera& restBefore, double anchorTime,
                                 PriceAnchor priceAnchor, bool forceTime, bool forcePrice) {
  const auto end = camera_.intendedEndNow();
  if (!end.valid || !drawn.valid) return;
  const qint64 now = now_();
  bool started = false;
  auto start = [&](AxisGlide& g, bool time, bool force) {
    // The end this axis had: its glide's, or the rest camera it was drawn at.
    const auto& before = g.active ? g.end : restBefore;
    const bool same = time ? chart_raster::sameTimeAxis(end, before) : chart_raster::samePriceAxis(end, before);
    if (same && !force) return; // unchanged: a running glide keeps going, a rest axis stays
    g.active = true;
    g.holding = false;
    g.coverageHold = false;
    g.from = drawn;
    g.end = end;
    g.anchorTime = anchorTime;
    g.priceAnchor = priceAnchor;
    g.beganMs = g.startMs = now;
    g.deadlineMs = now + chart_raster::kZoomGlideMs;
    g.progress = 0.0;
    started = true;
  };
  start(state_.time, true, forceTime);
  start(state_.price, false, forcePrice);
  if (state_.time.active) state_.colPx = state_.time.end.colPx;
  if (state_.price.active) state_.row = {state_.price.end.tick, state_.price.end.rowPx};
  if (!started) return;
  sLog_Probe("zoom.glide", "start time=" << state_.time.active << " colPx=" << drawn.colPxF << "->" << end.colPx
             << " price=" << state_.price.active << " rows=" << drawn.pxPerPrice() << "->" << end.rowPx << "@"
             << end.tick);
  emit rasterChanged();
  emit viewportChanged();
  emit polishRequested(); // the next frame's updatePolish advances it
  emit updateRequested();
}

void ZoomGlide::rebaseAxisGlide(AxisGlide& g, bool time, const chart_raster::RasterCamera& intended, qint64 now, qint64 cap) {
  auto anchor = g.priceAnchor;
  if (!time) {
    const auto shown = camera_.rasterCameraNow(false);
    if (shown.valid) anchor.price = shown.priceAtYDev(anchor.yLogical * shown.dpr);
  }
  g.from = chart::glidePart(g.from, g.end, g.anchorTime, g.priceAnchor, g.progress, g.holding);
  g.end = intended;
  g.priceAnchor = anchor;
  g.holding = g.coverageHold = false;
  g.deadlineMs = std::min(cap, std::max(g.deadlineMs, now + chart_raster::kZoomGlideMs / 2));
  g.startMs = now;
  g.progress = 0.0;
  ++state_.rebases;
  if (time) state_.colPx = g.end.colPx;
  else state_.row = {g.end.tick, g.end.rowPx};
  sLog_Probe("zoom.glide", "rebased " << (time ? "time" : "price") << " to colPx=" << g.end.colPx << " rowPx="
             << g.end.rowPx << "@" << g.end.tick << " dpr=" << g.end.dpr << " leftMs=" << g.deadlineMs - now);
}

// Wheel clicks set stored rungs while each axis glides independently. Translations
// shift both ends; other target changes rebase with a cap of two glide durations.
void ZoomGlide::advanceAxisGlide(AxisGlide& g, bool time, const chart_raster::RasterCamera& rest,
                                  const chart_raster::RasterCamera& intended, qint64 now) {
  if (!g.active) return;
  const qint64 cap = g.beganMs + 2 * chart_raster::kZoomGlideMs;
  // The end is fixed at the click. A change of it that the user did not ask for (a
  // refit, another device pixel ratio or size, a tick that differs from the
  // predicted one) continues from what the last frame drew: no jump, no reverse
  // movement. A drag, a pan commit and a follow-live step move both ends instead.
  const bool same = time ? chart_raster::sameTimeAxis(intended, g.end) : chart_raster::samePriceAxis(intended, g.end);
  if (intended.valid && !same) rebaseAxisGlide(g, time, intended, now, cap);
  // At the cap, a fine tick can still hold coverage. Keep that picture until the
  // tick commits, without polling for frames; landing on the fine rest would shrink it.
  if (now >= cap) {
    g.progress = 1.0;
    g.coverageHold = !time && rest.valid && g.end.pxPerPrice() * rest.tick < chart_raster::kMinCoverageRowPx;
    g.active = g.holding = g.coverageHold;
    sLog_Probe("zoom.glide", "cap time=" << time << " holdingForCoverage=" << g.coverageHold);
    return;
  }
  const double t = double(now - g.startMs) / double(std::max<qint64>(1, g.deadlineMs - g.startMs));
  if (t < 1.0) {
    g.progress = chart_raster::easeZoom(t);
    return;
  }
  g.progress = 1.0;
  // The end is reached. It lands when the frame's rest camera is the end (the landing
  // frame is the rest frame); until then (the end's tick not committed yet) it holds
  // the end, drawn with coverage.
  const bool landed = time ? chart_raster::sameTimeAxis(rest, g.end) : chart_raster::samePriceAxis(rest, g.end);
  g.holding = !landed;
  if (landed) {
    g.active = false;
    sLog_Probe("zoom.glide", "landed " << (time ? "time" : "price"));
  }
}

void ZoomGlide::advanceZoomGlide(qint64 now) {
  if (!gliding()) return;
  const auto rest = camera_.restCameraNow(false), intended = camera_.intendedEndNow();
  advanceAxisGlide(state_.time, true, rest, intended, now);
  advanceAxisGlide(state_.price, false, rest, intended, now);
  // This frame's camera for every layer: the axis models recalculate, the sibling
  // overlays (candles, paper, algo) redraw in this synchronization.
  emit rasterChanged();
  emit viewportChanged();
  emit updateRequested();
}

void ZoomGlide::shiftTime(qint64 shift) {
  if (state_.time.active) {
    auto& g = state_.time;
    g.from = chart_raster::shiftedRaster(g.from, -double(shift) * g.from.pxPerMs(), 0);
    g.end = chart_raster::shiftedRaster(g.end, -double(shift) * g.end.pxPerMs(), 0);
    g.anchorTime += double(shift);
  }
}

void ZoomGlide::shiftBoth(double dx, double dy) {
  const auto surface = camera_.restCameraNow(false);
  const auto shown = chart_raster::shiftedRaster(camera_.rasterCameraNow(false), dx, dy);
  const auto onSurface = [&surface](chart_raster::RasterCamera cam) {
    return surface.valid ? chart_raster::onSurface(cam, surface.dpr, surface.widthDev, surface.heightDev) : cam;
  };
  for (AxisGlide* g : {&state_.time, &state_.price}) {
    if (!g->active) continue;
    const auto baseFrom = onSurface(g->from), baseEnd = onSurface(g->end);
    auto from = chart_raster::shiftedRaster(baseFrom, dx, dy);
    const auto end = chart_raster::shiftedRaster(baseEnd, dx, dy);
    if (g == &state_.price && (g->end.drawnMinPrice == 0 || from.drawnMinPrice == 0 || end.drawnMinPrice == 0)) {
      // At zero, continue from the translated picture. Clipping translated endpoints
      // before interpolation would change that picture when the drag commits.
      from = chart_raster::shiftedRaster(glidePart(baseFrom, baseEnd, g->anchorTime, g->priceAnchor, g->progress, g->holding), dx, dy);
      g->startMs = now_();
      g->progress = 0;
      g->holding = false;
      g->coverageHold = false;
      const auto anchor = g->priceAnchor;
      g->priceAnchor = {anchor.price, shown.valid ? shown.yDev(anchor.price) / shown.dpr
                                                : anchor.yLogical + dy / baseFrom.dpr};
    } else {
      g->priceAnchor.yLogical += dy / baseFrom.dpr;
    }
    g->from = from;
    g->end = end;
  }
}

} // namespace chart
