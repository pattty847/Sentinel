#include "drawing/ChartDrawing.hpp"
#include <algorithm>
#include <cmath>
#include <numbers>

namespace chart {
using Tool = DrawingTool;

QPointF projectDrawing(const TimeAxisMapping& m,QPointF p) {
    return {m.timeToScreenX(p.x()),m.priceToScreenY(p.y())};
}
QPointF drawingWorld(const TimeAxisMapping& m,QPointF p) {
    return {m.screenXToTime(p.x()),m.screenYToPrice(p.y())};
}
QPointF DrawingMailbox::toPress(QPointF at) const {
    return projectDrawing(pressCamera,drawingWorld(camera,at));
}
QPointF DrawingMailbox::fromPress(sketch::Point p) const {
    return projectDrawing(camera,drawingWorld(pressCamera,{p.x,p.y}));
}

QPointF Drawing::stop() const {
    return {z.x(),a.y()+(tool==Tool::Long ? -position->risk : position->risk)};
}

bool Drawing::setPosition(QPointF entry,QPointF target,double stopPrice) {
    const int side=tool==Tool::Long ? 1 : -1;
    const auto reward=side*(target.y()-entry.y()), risk=side*(entry.y()-stopPrice);
    if (!(target.x()>entry.x() && reward>0 && risk>0) ||
        !std::isfinite(target.x()-entry.x()) || !std::isfinite(reward) ||
        !std::isfinite(risk) || !std::isfinite(reward/risk)) return false;
    position=Position{entry-translation,target.x()-translation.x(),reward,risk};
    a=entry;
    z=target;
    return true;
}

void Drawing::rebuild() {
    segments.clear();
    auto add=[&](QPointF from,QPointF to){segments.push_back(from); segments.push_back(to);};
    if (tool==Tool::Level || isStudy(tool)) return; // Derived from live flow, never stored in undo history.
    if (tool==Tool::Line) add(a,z);
    else if (isPosition(tool)) {
        const auto c=stop();
        const QPointF top(a.x(),z.y()), bottom(a.x(),c.y());
        add(top,z); add(z,c); add(c,bottom); add(bottom,top);
        add(a,{z.x(),a.y()});
    } else if (tool==Tool::Box || tool==Tool::Range) {
        QPointF b(z.x(),a.y()), d(a.x(),z.y());
        add(a,b); add(b,z); add(z,d); add(d,a);
    } else if (tool==Tool::Ellipse) {
        const auto center=(a+z)*.5, radius=(z-a)*.5;
        auto at=[&](int i) {
            const double t=2*std::numbers::pi*i/96;
            return center+QPointF(radius.x()*std::cos(t),radius.y()*std::sin(t));
        };
        for (int i=1;i<=96;++i) add(at(i-1),at(i));
    } else if (tool==Tool::Ink) {
        const auto& ink=source->ink;
        for (size_t i=1;i<ink.size();++i) add(ink[i-1]+translation,ink[i]+translation);
    } else {
        for (double ratio : {0.,.236,.382,.5,.618,.786,1.,1.272,1.618}) {
            if (tool==Tool::Retracement && ratio>1) break;
            const double y=tool==Tool::Extension ? std::lerp(a.y(),z.y(),ratio) : std::lerp(z.y(),a.y(),ratio);
            add({a.x(),y},{z.x(),y});
        }
    }
}

static std::pair<QPointF,QPointF> basis(const GestureSource& source,Tool tool) {
    if (tool==Tool::Line) return {source.snappedFirst.value_or(source.first),source.snappedLast.value_or(source.last)};
    if (tool==Tool::Ink) return {source.first,source.last};
    if (tool==Tool::Retracement || tool==Tool::Extension) return {source.fibStart,source.fibEnd};
    return {source.upper,source.lower};
}

void Drawing::choose(Tool next) {
    if (locked || tool==Tool::Level || tool==Tool::Range || std::find(source->options.begin(),source->options.end(),next)==source->options.end()) return;
    if (isStudy(next)) {
        a=source->first+translation;
        z=source->last+translation;
        if (studyTimes) {
            a.setX(studyTimes->first+translation.x());
            z.setX(studyTimes->second+translation.x());
        } else if (next==Tool::Profile && a.x()==z.x()) {
            a.setX(source->upper.x()+translation.x());
            z.setX(source->lower.x()+translation.x());
        }
    } else if (isPosition(next)) {
        const double side=next==Tool::Long ? 1. : -1.;
        if (!position) {
            const auto [p,q]=resizedBounds.value_or(std::pair{source->upper,source->lower});
            const double left=std::min(p.x(),q.x()), right=std::max(p.x(),q.x());
            const double low=std::min(p.y(),q.y()), high=std::max(p.y(),q.y());
            const double reward=high>low ? high-low : source->fallbackSpan.y();
            position=Position{{left,side>0 ? low : high},right>left ? right : left+source->fallbackSpan.x(),
                              reward,reward*.5};
        }
        a=position->entry+translation;
        z={position->endTime+translation.x(),a.y()+side*position->reward};
    } else {
        const auto [start,end]=next!=Tool::Ink && resizedBounds ? *resizedBounds : basis(*source,next);
        a=start+translation;
        z=end+translation;
    }
    tool=next;
    rebuild();
}

Drawing recognizeDrawing(const sketch::Stroke& stroke,const TimeAxisMapping& camera,std::optional<QPointF> first,
                         std::optional<QPointF> last) {
    const auto fit=sketch::analyze(stroke);
    if (!camera.valid || fit.diagonal<8) return {};
    auto source=std::make_shared<GestureSource>();
    auto world=[&](sketch::Point p){return drawingWorld(camera,{p.x,p.y});};
    for (const auto& sample : stroke) source->ink.push_back(world(sample.pos));
    source->fallbackSpan=world({72,0})-world({0,48});
    source->first=source->ink.front();
    source->last=source->ink.back();
    if (first.value_or(source->first)!=last.value_or(source->last)) {
        source->snappedFirst=first;
        source->snappedLast=last;
    }
    const auto& box=fit.fit(sketch::Shape::Box).path;
    source->upper=world(box[0]); source->lower=world(box[2]);
    const auto& fib=fit.fit(sketch::Shape::Bracket).path;
    source->fibStart=world(fib[0]); source->fibEnd=world(fib[2]);
    auto add=[&](Tool tool){
        auto& choices=source->options;
        if (std::find(choices.begin(),choices.end(),tool)==choices.end()) choices.push_back(tool);
    };
    auto offer=[&](sketch::Shape shape){
        switch (shape) {
        case sketch::Shape::Bracket:
            add(fib[0].y<fib[2].y ? Tool::Retracement : Tool::Extension);
            add(Tool::Retracement); add(Tool::Extension); break;
        case sketch::Shape::Ellipse: add(Tool::Ellipse); break;
        case sketch::Shape::Box: add(Tool::Box); break;
        case sketch::Shape::Line: add(Tool::Line); break;
        case sketch::Shape::Ink: add(Tool::Ink); break;
        }
    };
    offer(fit.choice(60));
    for (const auto& candidate : fit.ranked)
        if (candidate.eligible) offer(candidate.shape);
    add(Tool::Ink);
    add(Tool::Long);
    add(Tool::Short);
    add(Tool::Vwap);
    add(Tool::Profile);
    Drawing result;
    result.source=source;
    result.choose(source->options.front());
    return result;
}

DrawingHandles drawingHandles(const Drawing& d,const TimeAxisMapping& m) {
    DrawingHandles h;
    if (d.locked || d.tool==Tool::Level || d.tool==Tool::Ink || !m.valid) return h;
    auto a=projectDrawing(m,d.a), z=projectDrawing(m,d.z);
    h.points={a,z,QPointF(z.x(),a.y()),QPointF(a.x(),z.y())};
    h.count=d.tool==Tool::Line ? 2 : 4;
    if (isStudy(d.tool)) {
        h.count=d.tool==Tool::Vwap ? 1 : 2;
        for (int i=0;i<h.count;++i) h.points[i].setY(m.drawRect.center().y());
    }
    if (isPosition(d.tool)) {
        h.points[2]=projectDrawing(m,d.stop());
        h.count=3;
    }
    return h;
}

static bool nearSegment(QPointF a,QPointF b,QPointF at) {
    const auto v=b-a;
    const double t=std::clamp(QPointF::dotProduct(at-a,v)/std::max(.0001,QPointF::dotProduct(v,v)),0.,1.);
    const auto diff=at-(a+t*v);
    return QPointF::dotProduct(diff,diff)<=36;
}

bool studyHit(const StudyResult& result,const TimeAxisMapping& m,QPointF at) {
    for (size_t i=0;i<result.pointCount();++i) {
        const auto prev=projectDrawing(m,result.point(i ? i-1 : 0));
        if (nearSegment(prev,projectDrawing(m,result.point(i)),at)) return true;
    }
    for (const auto& bin:result.bins)
        if (QRectF(projectDrawing(m,bin.topLeft()),projectDrawing(m,bin.bottomRight())).normalized().contains(at))
            return true;
    return false;
}

bool drawingHit(const Drawing& d,const TimeAxisMapping& m,QPointF at) {
    if (!m.valid) return false;
    if (d.tool==Tool::Level) {
        const double y=m.priceToScreenY(d.a.y());
        return m.drawRect.contains(at) && y>=m.drawRect.top() && y<=m.drawRect.bottom() &&
               std::abs(at.y()-y)<=6;
    }
    if (isStudy(d.tool))
        return std::abs(m.timeToScreenX(d.a.x())-at.x())<=6 ||
            (d.tool==Tool::Profile && std::abs(m.timeToScreenX(d.z.x())-at.x())<=6);
    if (d.tool==Tool::Range && QRectF(projectDrawing(m,d.a),projectDrawing(m,d.z)).normalized().contains(at))
        return true;
    if (isPosition(d.tool)) {
        const auto corner=QPointF(d.a.x(),d.z.y());
        if (QRectF(projectDrawing(m,corner),projectDrawing(m,d.stop())).normalized().contains(at)) return true;
    }
    for (size_t i=1;i<d.segments.size();i+=2) {
        const auto a=projectDrawing(m,d.segments[i-1]), b=projectDrawing(m,d.segments[i]);
        if (nearSegment(a,b,at)) return true;
    }
    return false;
}
}
