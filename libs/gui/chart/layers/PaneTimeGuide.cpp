#include "chart/layers/PaneTimeGuide.hpp"
#include "chart/layers/CrosshairBadge.hpp"
#include "render/ChartRaster.hpp"
#include "themes/ThemePalette.hpp"
#include <QSGGeometryNode>
#include <QSGOpacityNode>
#include <algorithm>
#include <cstring>

namespace chart {
namespace {
constexpr int kQuadVertices = 6;
constexpr double kGuideAlpha = 0.6; // of the dim text role: subtle over the heatmap
}

GuideInk GuideInk::standard() {
    const QColor c = theme::text3();
    return {{uchar(c.red() * kGuideAlpha), uchar(c.green() * kGuideAlpha), uchar(c.blue() * kGuideAlpha), uchar(255 * kGuideAlpha)}};
}

QSGGeometry::ColoredPoint2D* appendGuideQuad(QSGGeometry::ColoredPoint2D* v, float x0, float x1, float y0, float y1,
                                             const GuideInk& ink) {
    const float xs[kQuadVertices] = {x0, x1, x0, x0, x1, x1}, ys[kQuadVertices] = {y0, y0, y1, y1, y0, y1};
    for (int i = 0; i < kQuadVertices; ++i) v[i].set(xs[i], ys[i], ink.rgba[0], ink.rgba[1], ink.rgba[2], ink.rgba[3]);
    return v + kQuadVertices;
}

QSGGeometry::ColoredPoint2D* appendGuideColumn(QSGGeometry::ColoredPoint2D* v, int xDev, int heightDev, double dpr,
                                               QPointF origin, const GuideInk& ink) {
    const auto d = crosshair::dashes(dpr);
    const float ratio = float(dpr), left = float(origin.x()), top = float(origin.y());
    for (int at = 0; at < heightDev; at += d.stepDev())
        v = appendGuideQuad(v, left + float(xDev) / ratio, left + float(xDev + 1) / ratio, top + float(at) / ratio,
                            top + float(std::min(at + d.dashDev, heightDev)) / ratio, ink);
    return v;
}

QSGNode* PaneTimeGuide::createRoot() {
    gate_ = new QSGOpacityNode;
    gate_->setOpacity(0);
    mesh_ = CrosshairBadge::colouredMesh(kQuadVertices);
    gate_->appendChildNode(mesh_);
    capacity_ = 1;
    key_ = {};
    return gate_;
}

void PaneTimeGuide::sync(const crosshair::TimeReadout& cursor, const QRectF& plot, double dpr) {
    if (!gate_) return;
    Key next;
    next.shown = cursor.shown && dpr > 0 && !plot.isEmpty() && cursor.xDev >= 0 &&
        cursor.xDev < chart_raster::devicePixels(plot.width(), dpr);
    if (next.shown) next = {true, cursor.xDev, chart_raster::devicePixels(plot.height(), dpr), dpr, plot.topLeft()};
    if (next == key_) return;
    if (next.shown != key_.shown) gate_->setOpacity(next.shown ? 1 : 0);
    key_ = next;
    if (!next.shown) return;
    auto* geometry = mesh_->geometry();
    const int dashes = std::max(1, crosshair::dashes(dpr).count(next.heightDev));
    if (dashes > capacity_) {
        geometry->allocate(dashes * kQuadVertices);
        capacity_ = dashes;
    }
    auto* begin = geometry->vertexDataAsColoredPoint2D();
    auto* end = appendGuideColumn(begin, next.xDev, next.heightDev, dpr, next.origin, GuideInk::standard());
    std::memset(end, 0, size_t(geometry->vertexCount() - (end - begin)) * sizeof(*begin));
    geometry->markVertexDataDirty();
    mesh_->markDirty(QSGNode::DirtyGeometry);
}
} // namespace chart
