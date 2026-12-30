#include "chart/layers/StockSessionLayer.hpp"
#include "chart/core/ChartFrame.hpp"
#include "chart/layers/CrosshairBadge.hpp"
#include "chart/layers/PaneMesh.hpp"
#include "render/CandlePixelGeometry.hpp"

namespace chart {
void StockSessionLayer::onRootRebuilt() {
    mesh_ = nullptr;
    key_.reset();
    capacity_ = 0;
}
QSGNode* StockSessionLayer::createContainer() {
    if (state_->current().sessions.empty() || !state_->current().style.visible()) return nullptr;
    return mesh_ = CrosshairBadge::colouredMesh(capacity_ = pane_mesh::kQuad);
}
void StockSessionLayer::render(const ChartFrame& frame) {
    if (!mesh_) return;
    const auto& f = frame.context;
    const auto& map = f.mapping;
    const auto interval = f.time.activeTimeframeMs;
    // Hours published for another interval never reach this one, whichever side switched first.
    const bool shown = f.viewport.valid && f.raster.valid && interval > 0 &&
        state_->current().timeframeMs == interval && f.raster.tfMs == double(interval);
    // The candles' plot: never the value axis, its gutter or a fraction of a device pixel past them.
    const SessionPlot plot{std::max(map.drawRect.left(), f.surfaceBounds.left()),
                           std::min({map.drawRect.right(), f.surfaceBounds.right(), f.itemBounds.right()}),
                           f.surfaceDpr, candle_pixels::axisSnap(f.raster).x};
    const Key next{state_->revision(), plot, f.surfaceBounds.top(), f.surfaceBounds.bottom(),
                   map.drawRect.left(), map.drawRect.width(), map.dataStartMs, map.appendMs,
                   map.srcRect.x(), map.srcRect.width(), shown};
    if (key_ == next) return;
    key_ = next;
    rebuild(map);
}
void StockSessionLayer::rebuild(const TimeAxisMapping& map) {
    const auto& data = state_->current();
    auto& geometry = *mesh_->geometry();
    const int room = int(data.sessions.size()) * pane_mesh::kQuad;
    if (room > capacity_) geometry.allocate(capacity_ = room);
    auto* const begin = geometry.vertexDataAsColoredPoint2D();
    auto* out = begin;
    if (key_->shown && key_->top < key_->bottom)
        forEachSessionBand(data.sessions, map, key_->plot, [&](const StockSession& session, double left, double right) {
            const auto& fill = data.style.of(session.kind);
            if (fill.alpha() == 0) return;
            const QPointF bottomLeft(left, key_->bottom), topRight(right, key_->top);
            pane_mesh::triangle(out, {left, key_->top}, bottomLeft, topRight, fill);
            pane_mesh::triangle(out, topRight, bottomLeft, {right, key_->bottom}, fill);
        });
    pane_mesh::submit(*mesh_, int(out - begin), capacity_);
    ++rebuilds_;
}
} // namespace chart
