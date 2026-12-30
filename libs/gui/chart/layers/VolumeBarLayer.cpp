#include "chart/layers/VolumeBarLayer.hpp"
#include "chart/core/ChartFrame.hpp"
#include "chart/core/PaneValueAxis.hpp"
#include "render/CandlePixelGeometry.hpp"
#include <QSGGeometryNode>
#include <QSGVertexColorMaterial>
#include <limits>

namespace chart {
namespace {
using Vertex = QSGGeometry::ColoredPoint2D;
bool validSurface(const FrameContext& f) {
    const auto& r = f.surfaceBounds;
    const auto& m = f.mapping;
    return r.isValid() && std::isfinite(r.left()) && std::isfinite(r.right()) &&
        std::isfinite(r.top()) && std::isfinite(r.bottom()) && std::isfinite(m.dataStartMs) &&
        std::isfinite(m.srcRect.x()) && std::isfinite(m.srcRect.width()) && m.srcRect.width() > 0 &&
        std::isfinite(m.drawRect.left()) && std::isfinite(m.drawRect.right()) && m.drawRect.width() > 0;
}
bool drawable(const FrameContext& f, const VolumeSnapshot& snapshot) {
    return !snapshot.bars.empty() && f.viewport.valid && f.viewport.timeEnd > f.viewport.timeStart &&
        f.raster.valid && f.raster.tfMs == f.time.activeTimeframeMs && validSurface(f) &&
        f.surfaceDpr > 0 && std::isfinite(f.surfaceDpr) &&
        snapshot.window.columnMs == f.time.activeTimeframeMs &&
        snapshot.window == VolumeWindow::visible(f.mapping, snapshot.window.seriesMs);
}
double volumeCeiling(PaneValueAxis* axis, double peak, double height, double bottom) {
    if (!axis) return peak;
    const auto map = axis->volumeMap(peak, bottom - height, bottom);
    axis->publish(map);
    return map.valid() ? map.range.max : peak;
}
void quad(Vertex*& out, const QRectF& rect, const QColor& color, double opacity) {
    const auto alpha = candle_pixels::bodyAlpha(opacity);
    const uchar r = color.red() * alpha / 255;
    const uchar g = color.green() * alpha / 255;
    const uchar b = color.blue() * alpha / 255;
    for (const auto p : {rect.topLeft(), rect.bottomLeft(), rect.topRight(),
                         rect.topRight(), rect.bottomLeft(), rect.bottomRight()})
        (out++)->set(float(p.x()), float(p.y()), r, g, b, alpha);
}
// A one-device-pixel rim stays inside the true bar. Leave at least two pixels
// of colour, never darken a tiny mark, and don't draw over a cropped edge.
struct Border {
    double px, opacity;
    bool snap; // uncut bars span whole device columns
    QRectF previous; // when valid, its right edge is the last quad written
    void draw(Vertex*& out, const QRectF& bar, bool cutRight, bool cutTop);
};
void Border::draw(Vertex*& out, const QRectF& bar, bool cutRight, bool cutTop) {
    // Float edges can put a snapped four-column bar a hair under 4 * px, so
    // count its columns. Heights and moving or cut widths are continuous.
    const bool narrow = snap && !cutRight ? std::lround(bar.width() / px) < 4 : bar.width() < 4 * px;
    if (narrow || bar.height() < 4 * px) {
        previous = {};
        return;
    }
    // Two touching bars share one straight seam. The taller bar draws all of
    // it, so it never steps sideways; between equals the earlier bar keeps it.
    const bool touching = previous.isValid() && previous.right() == bar.left();
    const bool ownsLeft = !touching || bar.top() < previous.top();
    if (touching && ownsLeft) out -= 6;
    const double top = cutTop ? 0. : px;
    const double ink = std::min(.86, opacity * 1.6);
    if (!cutTop) quad(out, {bar.left(), bar.top(), bar.width(), px}, Qt::black, ink);
    quad(out, {bar.left(), bar.bottom() - px, bar.width(), px}, Qt::black, ink);
    const double h = bar.height() - top - px;
    if (ownsLeft) quad(out, {bar.left(), bar.top() + top, px, h}, Qt::black, ink);
    if (!cutRight) quad(out, {bar.right() - px, bar.top() + top, px, h}, Qt::black, ink);
    previous = cutRight ? QRectF{} : bar;
}
candle_pixels::Span column(const VolumeSnapshot::Bar& bar, const FrameContext& f, const VolumeStyle& style, bool snap) {
    const auto& m = f.mapping;
    const double end = bar.explicitEnd ? double(bar.explicitEnd) : bar.start + m.appendMs;
    const double left = m.timeToScreenX(bar.start), right = m.timeToScreenX(end);
    if (!style.connected)
        return candle_pixels::body(left, right, 0, 0, f.surfaceDpr, snap, true, style.fraction, style.maxBodyPx).x;
    // Project each actual boundary independently. Never infer a missing
    // interval's volume from the start of a later bar.
    const auto edge = [&](double x) { return float(snap ? std::round(x * f.surfaceDpr) / f.surfaceDpr : x); };
    return {edge(left), edge(right)};
}
QSGGeometryNode* makeBatch() {
    auto* node = new QSGGeometryNode;
    auto* geometry = new QSGGeometry(QSGGeometry::defaultAttributes_ColoredPoint2D(), 0);
    geometry->setDrawingMode(QSGGeometry::DrawTriangles);
    geometry->setVertexDataPattern(QSGGeometry::DynamicPattern);
    node->setGeometry(geometry); node->setFlag(QSGNode::OwnsGeometry);
    node->setMaterial(new QSGVertexColorMaterial); node->setFlag(QSGNode::OwnsMaterial);
    return node;
}
}
void VolumeBarLayer::onRootRebuilt() {
    node_ = edges_ = nullptr;
    capacity_ = edgeCapacity_ = 0;
    dirty_ = true;
}
QSGNode* VolumeBarLayer::createContainer() {
    node_ = makeBatch();
    edges_ = makeBatch();
    node_->appendChildNode(edges_);
    return node_;
}
bool VolumeBarLayer::render(const ChartFrame& frame, PaneValueAxis* axis) {
    if (!node_) return false;
    state_->sync();
    const auto& data = state_->current();
    const auto& f = frame.context;
    const auto& m = f.mapping;
    auto style = state_->style;
    if (axis) style.bandPercent = 100;
    const double rightEdge = axis && f.rightGutterPx > 0 ? f.itemBounds.right() : std::numeric_limits<double>::infinity();
    const Key next{state_->revision(), axis ? axis->revision() : 0, style, f.surfaceBounds, m.drawRect, f.surfaceDpr,
                   m.dataStartMs, m.srcRect.x(), m.srcRect.width(), rightEdge, candle_pixels::axisSnap(f.raster).x, drawable(f, data), m.weekdays};
    if (!dirty_ && key_ == next) return false;
    key_ = next;
    dirty_ = false;
    rebuildGeometry(frame, axis);
    return true;
}
void VolumeBarLayer::rebuildGeometry(const ChartFrame& frame, PaneValueAxis* axis) {
    const auto& f = frame.context;
    const auto& data = state_->current();
    const auto& style = key_.style;
    const auto rightEdge = key_.clipRight;
    const int count = key_.drawable ? int(data.bars.size()) : 0;
    auto* geometry = node_->geometry();
    candle_pixels::setGeometryCount(*geometry, capacity_, count * 6);
    auto* out = geometry->vertexDataAsColoredPoint2D();
    auto* edgeGeometry = edges_->geometry();
    // A timeframe switch can project several old bars onto one wider column.
    // Preserve their fills without stacking dark edges over the whole column.
    const bool wide = count && double(data.window.seriesMs) >= data.window.columnMs && f.mapping.cellW * f.surfaceDpr >= 4;
    candle_pixels::setGeometryCount(*edgeGeometry, edgeCapacity_, wide ? count * 24 : 0);
    auto* const first = wide ? edgeGeometry->vertexDataAsColoredPoint2D() : nullptr;
    auto* edge = first;
    Border border{wide ? 1. / f.surfaceDpr : 0., style.opacity, key_.snap, {}};
    // A separate volume pane shares its first pixel with the divider. Overlay
    // volume still uses the whole price plot and the same bottom baseline.
    const double height = std::max(0., f.surfaceBounds.height() - (axis ? 1 : 0));
    const double bottom = f.surfaceBounds.bottom();
    const double ceiling = volumeCeiling(axis, key_.drawable ? data.maximum : 0, height, bottom);
    for (int i = 0; i < count; ++i) {
        const auto& bar = data.bars[size_t(i)];
        const auto x = column(bar, f, style, key_.snap);
        const double h = std::min(1., bar.volume / ceiling) * height * style.bandPercent / 100.0;
        // QRectF reconstructs the right edge from left + width. Subtract in
        // double so a partly offscreen bar still meets its neighbour exactly.
        const double lo = std::min(x.lo, float(rightEdge)), hi = std::min(x.hi, float(rightEdge));
        const QRectF rect(lo, bottom - h, hi - lo, h);
        quad(out, rect, bar.up ? style.up : style.down, style.opacity);
        if (wide) border.draw(edge, rect, x.hi > rightEdge, bar.volume > ceiling);
    }
    if (wide) edgeGeometry->setVertexCount(int(edge - first));
    edges_->markDirty(QSGNode::DirtyGeometry);
    node_->markDirty(QSGNode::DirtyGeometry);
}
} // namespace chart
