#include "chart/layers/DrawingLayer.hpp"
#include "chart/core/ChartFrame.hpp"
#include <QSGFlatColorMaterial>
#include <QSGGeometryNode>
#include <algorithm>
#include <cmath>

namespace chart {
namespace {
using Vertex = QSGGeometry::Point2D;

// Clip in doubles before the float conversion. A timeframe switch can put
// the original endpoints many screens beyond either edge of the price pane.
bool clip(QPointF& a, QPointF& b, const QRectF& area) {
    const auto delta = b-a;
    double first = 0, last = 1;
    const auto axis = [&](double start, double d, double low, double high) {
        if (d == 0) return start >= low && start <= high;
        double u = (low-start)/d, v = (high-start)/d;
        if (u>v) std::swap(u,v);
        first = std::max(first,u);
        last = std::min(last,v);
        return first < last;
    };
    if (!axis(a.x(),delta.x(),area.left(),area.right()) ||
        !axis(a.y(),delta.y(),area.top(),area.bottom())) return false;
    b = a+last*delta;
    a += first*delta;
    return true;
}

void segment(Vertex*& v, QPointF a, QPointF b, const QRectF& area) {
    const auto d = b-a;
    const double length = std::hypot(d.x(),d.y());
    if (!std::isfinite(length) || length < .001) return;
    if (!clip(a,b,area)) return;
    const QPointF normal(-d.y()/length,d.x()/length);
    for (auto p : {a-normal,a+normal,b-normal,b-normal,a+normal,b+normal}) {
        v->set(float(std::clamp(p.x(),area.left(),area.right())),
               float(std::clamp(p.y(),area.top(),area.bottom())));
        ++v;
    }
}

int draw(Vertex* start, const DrawingMailbox& box, const QRectF& area) {
    auto* v = start;
    const auto project = [&](QPointF p) {
        return QPointF(box.camera.timeToScreenX(p.x()),box.camera.priceToScreenY(p.y()));
    };
    if (area.isEmpty()) return 0;
    if (box.active && box.camera.valid) {
        for (const auto& drawing : *box.active) {
            const auto& points = drawing.segments;
            for (size_t i=1; i<points.size(); i+=2)
                segment(v,project(points[i-1]),project(points[i]),area);
        }
    }
    if (box.camera.valid && !box.preview.empty()) {
        auto prev = box.fromPress(box.preview.front().pos);
        if (box.preview.size()==1) {
            segment(v,prev-QPointF(6,0),prev+QPointF(6,0),area);
            segment(v,prev-QPointF(0,6),prev+QPointF(0,6),area);
        }
        for (const auto& sample : box.preview) {
            const auto next = box.fromPress(sample.pos);
            segment(v,prev,next,area);
            prev = next;
        }
    }
    return int(v-start);
}
}

QSGNode* DrawingLayer::createContainer() {
    if (mailbox.preview.empty() && (!mailbox.active || mailbox.active->empty())) return nullptr;
    mesh_ = new QSGGeometryNode;
    auto* material = new QSGFlatColorMaterial;
    material->setColor(QColor(255,196,106));
    mesh_->setMaterial(material);
    mesh_->setFlag(QSGNode::OwnsMaterial);
    auto* geom = new QSGGeometry(QSGGeometry::defaultAttributes_Point2D(), 0);
    geom->setDrawingMode(QSGGeometry::DrawTriangles);
    geom->setVertexDataPattern(QSGGeometry::DynamicPattern);
    mesh_->setGeometry(geom);
    mesh_->setFlag(QSGNode::OwnsGeometry);
    return mesh_;
}

static bool sameProjection(const TimeAxisMapping& old, const TimeAxisMapping& m) {
    return old.valid == m.valid && old.srcRect == m.srcRect && old.drawRect == m.drawRect &&
        old.dataStartMs == m.dataStartMs && old.dataMaxPrice == m.dataMaxPrice &&
        old.appendMs == m.appendMs && old.tickSize == m.tickSize;
}

void DrawingLayer::updateNodes(const ChartFrame& frame, LayerNodeContext&) {
    const auto& m = frame.context.mapping;
    const bool unchanged = sameProjection(mailbox.camera,m);
    mailbox.camera = m;
    if (!mesh_ || (capacity_ && unchanged && revision_ == mailbox.revision && visible_ == frame.context.itemBounds)) return;
    visible_ = frame.context.itemBounds;
    revision_ = mailbox.revision;
    size_t segments = std::max<size_t>(2,mailbox.preview.size());
    if (mailbox.active)
        for (const auto& d : *mailbox.active) segments += d.segments.size()/2;
    auto* geom = mesh_->geometry();
    if (segments*6 > size_t(capacity_)) {
        capacity_ = std::max(capacity_*2,int(segments*6));
        geom->allocate(capacity_);
    }
    auto* vertices = geom->vertexDataAsPoint2D();
    const auto used = draw(vertices,mailbox,visible_);
#if QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)
    geom->setVertexCount(std::max(used,6));
    const int total = geom->vertexCount();
#else
    const int total = capacity_;
#endif
    for (int i=used; i<total; ++i) vertices[i].set(0,0);
    geom->markVertexDataDirty();
    mesh_->markDirty(QSGNode::DirtyGeometry);
}
}
