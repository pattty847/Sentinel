// The 1 BTC series follows its newest priced group. A slot is a place on the
// chart only, so the edge comes from the map and never from an id or a clock.
// A detached view is left alone: the map keeps the anchored execution's slot.
// The view entered on a placeholder at position zero, far from any slot, so
// the first priced groups place it once whether or not it follows.
#include "chart/core/ChartViewController.hpp"
#include "chart/core/LivePlacement.hpp"
#include "chart/core/LiveVolumeMap.hpp"

namespace chart {
void LivePlacement::observedVolumeChanged(const ICandleSource* source) {
  auto& session = controller_.session();
  const auto* map = source ? source->volumeMap() : nullptr;
  const auto edge = map ? map->pricedEnd() : std::nullopt;
  if (!edge) return unpriced();
  const int64_t previous = session.candleEndMs;
  session.candleEndMs = *edge * LiveVolumeMap::unit;
  const double close = double(map->newest()->close) / 100;
  auto* view = controller_.viewPtr();
  const bool first = !volumePlaced_;
  volumePlaced_ = true;
  if (!previous) seedPrice(close, close);
  if (first || (!previous && view->isAutoScrollEnabled())) {
    placeAtLive(true); // keeps the follow setting
  } else if (session.candleEndMs < previous && view->isAutoScrollEnabled() && !view->isDragging()) {
    placeAtLive(true); // a withdrawal moved the newest priced edge back
  } else {
    followGpuLiveTo(session.candleEndMs);
  }
}
} // namespace chart
