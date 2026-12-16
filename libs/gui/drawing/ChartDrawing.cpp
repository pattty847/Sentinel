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

void Drawing::rebuild() {
    segments.clear();
    auto add=[&](QPointF from,QPointF to){segments.push_back(from); segments.push_back(to);};
    if (tool==Tool::Line) add(a,z);
    else if (tool==Tool::Box) {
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
        const auto delta=a-source->first;
        const auto& ink=source->ink;
        for (size_t i=1;i<ink.size();++i) add(ink[i-1]+delta,ink[i]+delta);
    } else {
        for (double ratio : {0.,.236,.382,.5,.618,.786,1.,1.272,1.618}) {
            if (tool==Tool::Retracement && ratio>1) break;
            const double y=tool==Tool::Extension ? std::lerp(a.y(),z.y(),ratio) : std::lerp(z.y(),a.y(),ratio);
            add({a.x(),y},{z.x(),y});
        }
    }
}

static std::pair<QPointF,QPointF> basis(const GestureSource& source,Tool tool) {
    if (tool==Tool::Line || tool==Tool::Ink) return {source.first,source.last};
    if (tool==Tool::Retracement || tool==Tool::Extension) return {source.fibStart,source.fibEnd};
    return {source.upper,source.lower};
}

void Drawing::choose(Tool next,bool keepBounds) {
    if (locked || std::find(source->options.begin(),source->options.end(),next)==source->options.end()) return;
    const auto offset=a-basis(*source,tool).first;
    if (!keepBounds || next==Tool::Ink || tool==Tool::Ink) {
        const auto [start,end]=basis(*source,next);
        a=start+offset;
        z=end+offset;
    }
    tool=next;
    rebuild();
}

Drawing recognizeDrawing(const sketch::Stroke& stroke,const TimeAxisMapping& camera) {
    const auto fit=sketch::analyze(stroke);
    if (!camera.valid || fit.diagonal<8) return {};
    auto source=std::make_shared<GestureSource>();
    auto world=[&](sketch::Point p){return drawingWorld(camera,{p.x,p.y});};
    for (const auto& sample : stroke) source->ink.push_back(world(sample.pos));
    source->first=source->ink.front();
    source->last=source->ink.back();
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
    Drawing result;
    result.source=source;
    result.a=source->first;
    result.choose(source->options.front(),false);
    return result;
}

DrawingHandles drawingHandles(const Drawing& d,const TimeAxisMapping& m) {
    DrawingHandles h;
    if (d.locked || d.tool==Tool::Ink || !m.valid) return h;
    auto a=projectDrawing(m,d.a), z=projectDrawing(m,d.z);
    h.points={a,z,QPointF(z.x(),a.y()),QPointF(a.x(),z.y())};
    h.count=d.tool==Tool::Line ? 2 : 4;
    return h;
}

bool drawingHit(const Drawing& d,const TimeAxisMapping& m,QPointF at) {
    if (!m.valid) return false;
    for (size_t i=1;i<d.segments.size();i+=2) {
        const auto a=projectDrawing(m,d.segments[i-1]), b=projectDrawing(m,d.segments[i]);
        const auto v=b-a;
        const double t=std::clamp(QPointF::dotProduct(at-a,v)/std::max(.0001,QPointF::dotProduct(v,v)),0.,1.);
        const auto diff=at-(a+t*v);
        if (QPointF::dotProduct(diff,diff)<=36) return true;
    }
    return false;
}
}
