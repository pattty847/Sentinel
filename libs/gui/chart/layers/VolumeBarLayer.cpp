#include "chart/layers/VolumeBarLayer.hpp"
#include "chart/core/ChartFrame.hpp"
#include "render/CandlePixelGeometry.hpp"
#include <QSGGeometryNode>
#include <QSGVertexColorMaterial>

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
void quad(Vertex*& out, const QRectF& rect, const QColor& color, double opacity) {
    const auto alpha = candle_pixels::bodyAlpha(opacity);
    const uchar r = color.red() * alpha / 255;
    const uchar g = color.green() * alpha / 255;
    const uchar b = color.blue() * alpha / 255;
    for (const auto p : {rect.topLeft(), rect.bottomLeft(), rect.topRight(),
                         rect.topRight(), rect.bottomLeft(), rect.bottomRight()})
        (out++)->set(float(p.x()), float(p.y()), r, g, b, alpha);
}
}
void VolumeBarLayer::onRootRebuilt() { node_ = nullptr; capacity_ = 0; dirty_ = true; }
QSGNode* VolumeBarLayer::createContainer() {
    node_ = new QSGGeometryNode;
    auto* geometry = new QSGGeometry(QSGGeometry::defaultAttributes_ColoredPoint2D(), 0);
    geometry->setDrawingMode(QSGGeometry::DrawTriangles);
    geometry->setVertexDataPattern(QSGGeometry::DynamicPattern);
    node_->setGeometry(geometry); node_->setFlag(QSGNode::OwnsGeometry);
    node_->setMaterial(new QSGVertexColorMaterial); node_->setFlag(QSGNode::OwnsMaterial);
    return node_;
}
bool VolumeBarLayer::render(const ChartFrame& frame, bool fullHeight) {
    if (!node_) return false;
    state_->sync();
    const auto& data = state_->current();
    const auto& f = frame.context;
    const auto& m = f.mapping;
    auto style = state_->style;
    if (fullHeight) style.bandPercent = 100;
    const Key next{state_->revision(), style, f.surfaceBounds, m.drawRect, f.surfaceDpr, m.dataStartMs,
                   m.srcRect.x(), m.srcRect.width(), candle_pixels::axisSnap(f.raster).x, drawable(f, data)};
    if (!dirty_ && key_ == next) return false;
    key_ = next;
    dirty_ = false;
    auto* geometry = node_->geometry();
    candle_pixels::setGeometryCount(*geometry, capacity_, next.drawable ? int(data.bars.size()) * 6 : 0);
    auto* out = geometry->vertexDataAsColoredPoint2D();
    // A separate volume pane shares its first pixel with the divider. Overlay
    // volume still uses the whole price plot and the same bottom baseline.
    const double height = std::max(0., f.surfaceBounds.height() - (fullHeight ? 1 : 0));
    const double bottom = f.surfaceBounds.bottom();
    if (next.drawable) for (const auto& bar : data.bars) {
        const auto left = m.timeToScreenX(bar.start);
        const auto right = m.timeToScreenX(bar.start + m.appendMs);
        const auto x = candle_pixels::body(left, right, 0, 0, f.surfaceDpr,
                                          next.snap, true, style.fraction, style.maxBodyPx).x;
        const double h = bar.volume / data.maximum * height * style.bandPercent / 100.0;
        quad(out, QRectF(x.lo, bottom - h, x.hi - x.lo, h), bar.up ? style.up : style.down, style.opacity);
    }
    node_->markDirty(QSGNode::DirtyGeometry);
    return true;
}
} // namespace chart
