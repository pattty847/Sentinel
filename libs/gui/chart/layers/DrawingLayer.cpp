#include "chart/layers/DrawingLayer.hpp"
#include "chart/core/ChartFrame.hpp"
#include "chart/core/FootprintLod.hpp"
#include <QSGVertexColorMaterial>
#include <QSGGeometryNode>
#include <algorithm>
#include <cmath>
#include <numbers>
#include <QLineF>

namespace chart {
namespace {
using Vertex = QSGGeometry::ColoredPoint2D;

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

struct Mesh {
    Vertex* vertices;
    int capacity;
    QRectF area;
    int used = 0;
    unsigned color = drawingColors[0];
    double radius = 1;
    void vertex(QPointF p,unsigned alpha=255) {
        if (used<capacity)
            vertices[used].set(float(std::clamp(p.x(),area.left(),area.right())),
                               float(std::clamp(p.y(),area.top(),area.bottom())),
                               (color>>16)*alpha/255,((color>>8)&255)*alpha/255,(color&255)*alpha/255,alpha);
        ++used;
    }
    void quad(QPointF a,QPointF b,QPointF normal) {
        for (auto p : {a-normal,a+normal,b-normal,b-normal,a+normal,b+normal}) vertex(p);
    }
    double line(QPointF a,QPointF b,bool dashed=false,double phase=0) {
        const auto d=b-a;
        const double length=std::hypot(d.x(),d.y());
        if (!std::isfinite(length) || length<.001) return phase;
        const auto unit=d/length;
        const QPointF normal(-unit.y()*radius,unit.x()*radius);
        const auto start=a;
        const double next=std::fmod(phase+length,12.);
        if (!clip(a,b,area)) return next;
        if (!dashed) { quad(a,b,normal); return next; }
        const double offset=std::fmod(phase+QLineF(start,a).length(),12.);
        const double span=QLineF(a,b).length();
        for (double t=-offset;t<span;t+=12) {
            if (t+7>0) quad(a+unit*std::max(0.,t),a+unit*std::min(span,t+7),normal);
        }
        return next;
    }
    void disc(QPointF center,double r) {
        static constexpr double k=.7071067811865476;
        constexpr QPointF ring[]={{1,0},{k,k},{0,1},{-k,k},{-1,0},{-k,-k},{0,-1},{k,-k},{1,0}};
        for (int i=0;i<8;++i) {
            vertex(center); vertex(center+r*ring[i]); vertex(center+r*ring[i+1]);
        }
    }
    void band(QPointF center,double inner,double outer,unsigned rgb,unsigned alpha) {
        constexpr int kSteps=24;
        const auto at=[&](int step,double r) {
            const double angle=2*std::numbers::pi*step/kSteps;
            return center+QPointF(r*std::cos(angle),r*std::sin(angle));
        };
        color=rgb;
        for (int i=0;i<kSteps;++i)
            for (auto p : {at(i,inner),at(i,outer),at(i+1,inner),at(i+1,inner),at(i,outer),at(i+1,outer)}) vertex(p,alpha);
    }
    // The candle price a point takes. Open in the middle: the wick and the price show through.
    void target(QPointF center) {
        if (!std::isfinite(center.x()) || !std::isfinite(center.y()) || !area.contains(center)) return;
        band(center,3.25,7,0x101419,190);
        band(center,4.25,6,0xf0f6fc,255);
    }
    void fill(QPointF a,QPointF b,unsigned rgb,unsigned alpha=65) {
        const auto rect=QRectF(a,b).normalized().intersected(area);
        if (rect.isEmpty()) return;
        color=rgb;
        for (auto p : {rect.topLeft(),rect.topRight(),rect.bottomLeft(),
                       rect.bottomLeft(),rect.topRight(),rect.bottomRight()}) vertex(p,alpha);
    }
    void study(const Drawing& d,const DrawingMailbox& box) {
        const auto& m=box.camera;
        const auto* data=box.study(d);
        const unsigned ink=drawingColors[d.color];
        if (data) {
            for (size_t i=0;i<data->bins.size();++i) {
                const auto& r=data->bins[i];
                const bool peak=int(i)==data->poc;
                fill(projectDrawing(m,r.topLeft()),projectDrawing(m,r.bottomRight()),
                     peak ? 0xf5faff : ink,peak ? 235 : 145);
            }
            color=ink;
            if (data->pointCount()==1) {
                const auto p=projectDrawing(m,data->curve.front());
                if (area.contains(p)) disc(p,3);
            }
            // Keep the segment straddling the left edge. Dashed paths still
            // need their full length from the anchor to preserve the phase.
            const auto& curve=data->curve;
            const auto first=d.dashed ? curve.begin() : std::lower_bound(curve.begin(),curve.end(),
                m.screenXToTime(area.left()),[](QPointF p,double t){ return p.x()<t; });
            double phase=0;
            for (size_t i=std::max<size_t>(1,size_t(first-curve.begin()));i<data->pointCount();++i)
                phase=line(projectDrawing(m,data->point(i-1)),projectDrawing(m,data->point(i)),d.dashed,phase);
        }
        color=ink;
        auto guide=[&](double t) {
            const auto x=m.timeToScreenX(t);
            line({x,area.top()},{x,area.bottom()},true);
        };
        guide(d.a.x());
        if (d.tool==DrawingTool::Profile) guide(d.z.x());
    }
    void strokeSegments(const Drawing& d,const TimeAxisMapping& camera) {
        const auto& points=d.segments;
        double phase=0;
        for (size_t i=1;i<points.size();i+=2) {
            if (i>1 && points[i-1]!=points[i-2]) phase=0;
            phase=line(projectDrawing(camera,points[i-1]),projectDrawing(camera,points[i]),d.dashed,phase);
        }
    }
    void mark(const Drawing& d,const DrawingMailbox& box,bool selected) {
        const auto& camera=box.camera;
        if (isPosition(d.tool)) {
            const auto entry=projectDrawing(camera,d.a);
            fill(entry,projectDrawing(camera,d.z),0x14c89a);
            fill(entry,projectDrawing(camera,d.stop()),0xec494f);
        }
        color=drawingColors[d.color];
        radius=d.heavy ? 2. : 1.;
        if (d.tool==DrawingTool::Level) {
            const double y=camera.priceToScreenY(d.a.y());
            if (selected && !d.locked) radius+=.5;
            line({area.left(),y},{area.right(),y},d.dashed);
        }
        if (d.tool==DrawingTool::Range) {
            range(projectDrawing(camera,d.a),projectDrawing(camera,d.z),rangeColor(d.a.y(),d.z.y()),selected);
            radius=d.heavy ? 1.5 : .5;
        }
        if (isStudy(d.tool)) study(d,box);
        strokeSegments(d,camera);
        if (!selected) return;
        const auto handles=drawingHandles(d,camera);
        for (int i=0;i<handles.count;++i) {
            const auto p=handles.points[i];
            if (!area.contains(p)) continue;
            color=drawingColors[d.color]; disc(p,5);
            color=0x101419; disc(p,3);
        }
    }
    // The shaded body in the gain or loss color. A range on one candle has no body to fill:
    // the color set here is then its lines' own.
    void range(QPointF a,QPointF z,unsigned rgb,bool strong) {
        fill(a,z,rgb,strong ? 58 : 40);
        color=rgb;
    }
    void measure(const DrawingMailbox& box) {
        const auto a=projectDrawing(box.camera,box.ruler->startWorld), b=box.ruler->endOnScreen(box.camera);
        if (!std::isfinite(a.x()) || !std::isfinite(a.y()) || !std::isfinite(b.x()) || !std::isfinite(b.y())) return;
        range(a,b,b.y()<=a.y() ? kRangeGain : kRangeLoss,true);
        radius=.75;
        const QPointF c(b.x(),a.y()), d(a.x(),b.y());
        line(a,c,true); line(c,b,true); line(b,d,true); line(d,a,true);
        if (area.contains(a)) disc(a,3);
    }
    int draw(const DrawingMailbox& box) {
        if (!box.camera.valid || area.isEmpty()) return 0;
        if (box.ruler) measure(box);
        if (!box.hidden) marks(box);
        if (box.strokeStart && !box.preview.empty()) target(projectDrawing(box.camera,*box.strokeStart));
        if (box.snap) target(projectDrawing(box.camera,*box.snap));
        return used;
    }
    void marks(const DrawingMailbox& box) {
        if (box.active) for (const auto& d : *box.active)
            if (!box.draft || d.id!=box.draft->id) mark(d,box,false);
        if (box.draft) mark(*box.draft,box,true);
        if (box.preview.empty()) return;
        color=drawingColors[0]; radius=1;
        // What a release would leave, in place of the ink: it must not jump onto the rings then.
        if (const auto snapped=box.snappedLine()) {
            line(projectDrawing(box.camera,snapped->first),projectDrawing(box.camera,snapped->second));
            return;
        }
        auto prev=box.fromPress(box.preview.front().pos);
        // The hold cue. A ring at the start says it already, on the price.
        if (box.preview.size()==1 && !box.strokeStart) {
            line(prev-QPointF(6,0),prev+QPointF(6,0));
            line(prev-QPointF(0,6),prev+QPointF(0,6));
        }
        for (const auto& sample : box.preview) {
            const auto next=box.fromPress(sample.pos);
            line(prev,next);
            prev=next;
        }
    }
};
}

QSGNode* DrawingLayer::createContainer() {
    if (!mailbox.ruler && !mailbox.snap && !mailbox.draft && mailbox.preview.empty() && (!mailbox.active || mailbox.active->empty())) return nullptr;
    mesh_ = new QSGGeometryNode;
    auto* material = new QSGVertexColorMaterial;
    mesh_->setMaterial(material);
    mesh_->setFlag(QSGNode::OwnsMaterial);
    auto* geom = new QSGGeometry(QSGGeometry::defaultAttributes_ColoredPoint2D(), 0);
    geom->setDrawingMode(QSGGeometry::DrawTriangles);
    geom->setVertexDataPattern(QSGGeometry::DynamicPattern);
    mesh_->setGeometry(geom);
    mesh_->setFlag(QSGNode::OwnsGeometry);
    return mesh_;
}

static bool sameProjection(const TimeAxisMapping& old, const TimeAxisMapping& m) {
    return old.valid == m.valid && old.srcRect == m.srcRect && old.drawRect == m.drawRect &&
        old.dataStartMs == m.dataStartMs && old.dataMaxPrice == m.dataMaxPrice &&
        old.appendMs == m.appendMs && old.tickSize == m.tickSize && old.weekdays == m.weekdays;
}

// Another camera, or candles moved beside footprint cells, under a still pointer: the magnet
// chooses again on the GUI thread.
void DrawingLayer::syncView(const ChartFrame& frame, bool cameraMoved) {
    const auto* spines = footprint && footprint->spine(frame.context.raster) ? &footprint->coverage : nullptr;
    const uint64_t revision = spines ? spines->revision : 0;
    const bool same = !cameraMoved && spines == mailbox.spines && revision == mailbox.spineRevision;
    mailbox.spines = spines;
    mailbox.spineRevision = revision;
    if (!same && mailbox.magnet && mailbox.viewMoved) mailbox.viewMoved();
}

void DrawingLayer::updateNodes(const ChartFrame& frame, LayerNodeContext&) {
    const auto& m = frame.context.mapping;
    const bool unchanged = sameProjection(mailbox.camera,m);
    mailbox.camera = m;
    mailbox.now = frame.context.presentationTimeMs;
    syncView(frame, !unchanged);
    if (!mesh_ || (capacity_ && unchanged && revision_ == mailbox.revision && visible_ == frame.context.itemBounds)) return;
    visible_ = frame.context.itemBounds;
    revision_ = mailbox.revision;
    auto* geom=mesh_->geometry();
    auto* vertices=geom->vertexDataAsColoredPoint2D();
    const int used=Mesh{vertices,capacity_,visible_}.draw(mailbox);
    if (std::max(6,used)>capacity_) {
        capacity_=std::max({capacity_*2,used,192});
        geom->allocate(capacity_);
        vertices=geom->vertexDataAsColoredPoint2D();
        Mesh{vertices,capacity_,visible_}.draw(mailbox);
    }
#if QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)
    geom->setVertexCount(std::max(used,6));
    const int total = geom->vertexCount();
#else
    const int total = capacity_;
#endif
    for (int i=used; i<total; ++i) vertices[i].set(0,0,0,0,0,0);
    geom->markVertexDataDirty();
    mesh_->markDirty(QSGNode::DirtyGeometry);
}
}
