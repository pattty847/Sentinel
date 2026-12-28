#pragma once
// Vertex-colour pieces every indicator pane builds its curve and marks from. No allocation.
#include <QColor>
#include <QPointF>
#include <QRectF>
#include <QSGGeometryNode>
#include <cstring>
#include <algorithm>

namespace chart::pane_mesh {
using Vertex = QSGGeometry::ColoredPoint2D;
inline constexpr int kQuad = 6;
inline void triangle(Vertex*& out, QPointF a, QPointF b, QPointF c, QColor color) {
    const auto alpha = color.alpha();
    for (const auto p : {a, b, c}) {
        (out++)->set(float(p.x()), float(p.y()), uchar(color.red() * alpha / 255),
                    uchar(color.green() * alpha / 255), uchar(color.blue() * alpha / 255), uchar(alpha));
    }
}
inline void quad(Vertex*& out, const QRectF& rect, QColor color) {
    triangle(out, rect.topLeft(), rect.bottomLeft(), rect.topRight(), color);
    triangle(out, rect.topRight(), rect.bottomLeft(), rect.bottomRight(), color);
}
// Keep one degenerate quad when a curve disappears. A zero-sized mesh may
// drop out of the batch permanently on older Qt renderers.
inline void submit(QSGGeometryNode& node, int used, [[maybe_unused]] int previous) {
    auto& geometry = *node.geometry();
    auto* out = geometry.vertexDataAsColoredPoint2D();
#if QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)
    geometry.setVertexCount(std::max(used, kQuad));
    if (!used) std::memset(out, 0, kQuad * sizeof(Vertex));
#else
    if (used < previous) std::memset(out + used, 0, size_t(previous - used) * sizeof(Vertex));
#endif
    geometry.markVertexDataDirty();
    node.markDirty(QSGNode::DirtyGeometry);
}
// A logical-pixel ribbon stays deterministic on every QSG backend.
inline void ribbon(Vertex*& out, QPointF a, QPointF b, double stroke, QColor color) {
    triangle(out, a, a + QPointF(0, stroke), b, color);
    triangle(out, b, a + QPointF(0, stroke), b + QPointF(0, stroke), color);
}
// Cuts a left-to-right segment to `band`, never flattening it onto an edge. False: nothing is inside.
inline bool cutTo(const QRectF& band, QPointF& a, QPointF& b) {
    if (b.x() <= a.x() || b.x() <= band.left() || a.x() >= band.right()) return false;
    const QPointF from = a, d = b - a;
    double t0 = std::max(0.0, (band.left() - from.x()) / d.x()), t1 = std::min(1.0, (band.right() - from.x()) / d.x());
    if (d.y() != 0) {
        const double top = (band.top() - from.y()) / d.y(), bottom = (band.bottom() - from.y()) / d.y();
        t0 = std::max(t0, std::min(top, bottom));
        t1 = std::min(t1, std::max(top, bottom));
    } else if (from.y() < band.top() || from.y() > band.bottom()) return false;
    if (!(t0 < t1)) return false;
    a = from + d * t0;
    b = from + d * t1;
    return true;
}
} // namespace chart::pane_mesh
