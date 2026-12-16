#include "Board.hpp"
#include "Market.hpp"
#include <QPainter>
#include <QPainterPath>
#include <algorithm>
#include <cmath>
#include <tuple>

namespace sketch {
namespace {
struct Outline {
    QPainterPath path, histogram, buy, sell;
    QRectF target,stop;
    QList<QPointF> handles;
    QList<QPair<QPointF,QString>> labels;
    QRectF fill;
    QLineF guide;
    bool closed = false;
};

void levels(Outline& out, QPointF a, QPointF z, bool extension) {
    out.fill = QRectF(a,z).normalized();
    out.guide = {a,z};
    out.handles = {a,z};
    const double left = out.fill.left(), right = out.fill.right();
    for (double ratio : {0.,.236,.382,.5,.618,.786,1.,1.272,1.618}) {
        if (!extension && ratio>1) break;
        const double y = extension ? std::lerp(a.y(),z.y(),ratio) : std::lerp(z.y(),a.y(),ratio);
        out.path.moveTo(left,y);
        out.path.lineTo(right,y);
        if (ratio==0 || ratio==1 || out.fill.height()>=138)
            out.labels.append({QPointF(left>56 ? left-52 : left+4,y),QString::number(ratio)});
    }
}

Outline outline(const Mark& m,QRect area,const TimeAxisMapping& view) {
    Outline out;
    const auto anchors=market::anchors(m);
    auto map=[&](QPointF point){return market::project(view,point);};
    const auto a=map(anchors.a), z=map(anchors.z), c=map(m.c);
    auto line=[&](QPointF x,QPointF y){ out.path.moveTo(x); out.path.lineTo(y); };
    auto label=[&](QPointF at,QString text){out.labels.append({at,text});};
    out.handles={a,z};
    switch (m.form) {
    case Form::Ink: {
        const auto d=m.a-m.source->line.a;
        out.path.moveTo(a);
        for (auto pt : m.source->ink) out.path.lineTo(map(pt+d));
        out.handles.clear();
        break;
    }
    case Form::Ellipse:
    case Form::Box:
    case Form::Range: {
        const auto rect=QRectF(a,z).normalized();
        if (m.form==Form::Ellipse) out.path.addEllipse(rect);
        else out.path.addRect(rect);
        out.closed=true;
        out.handles << QPointF(z.x(),a.y()) << QPointF(a.x(),z.y());
        if (m.form==Form::Range) {
            const auto stats=market::measure(m);
            label(rect.topLeft()-QPointF(0,14),QString("%1%   %2 min   $%3").arg(stats.percent,0,'f',2)
                .arg(stats.minutes).arg(std::abs(m.a.y()-m.z.y()),0,'f',1));
        }
        break;
    }
    case Form::Retracement:
    case Form::Extension:
        levels(out,a,z,m.form==Form::Extension);
        break;
    case Form::TrendFib:
        line(a,z); line(z,c);
        out.handles << c;
        for (double r : {0.,.382,.5,.618,1.,1.272,1.618,2.618}) {
            const double y=c.y()+r*(z.y()-a.y());
            line({c.x(),y},{double(area.width()),y});
            label({c.x()+4,y},QString::number(r));
        }
        break;
    case Form::Channel: {
        const auto end=z+c-a;
        out.path.addPolygon(QPolygonF{a,z,end,c,a});
        out.handles << c;
        out.closed=true;
        out.guide=QLineF((a+c)/2,(z+end)/2);
        break;
    }
    case Form::Horizontal:
    case Form::HorizontalRay:
        line(m.form==Form::Horizontal ? QPointF(0,a.y()) : a,{double(area.width()),a.y()});
        out.handles={a};
        break;
    case Form::Vertical:
        line({a.x(),0},{a.x(),double(area.height())});
        out.handles={a};
        break;
    case Form::Long:
    case Form::Short: {
        out.handles << c;
        out.target=QRectF(a,z).normalized();
        out.stop=QRectF(a,c).normalized();
        out.path.addRect(out.target);
        out.path.addRect(out.stop);
        const double risk=std::abs(m.c.y()-m.a.y());
        label(a,title(m.form)+QString("   %1 R").arg(std::abs(m.z.y()-m.a.y())/std::max(1.,risk),0,'f',2));
        label(z,QString("Target %1").arg(m.z.y(),0,'f',1));
        label(c,QString("Stop %1").arg(m.c.y(),0,'f',1));
        break;
    }
    case Form::Pattern:
    case Form::Profile:
    case Form::Vwap: {
        using namespace market;
        const int start=std::max(oldest,index(m.form==Form::Vwap ? m.a.x() : std::min(m.a.x(),m.z.x())));
        const int end=m.form==Form::Vwap ? latest : std::min(latest,int(std::ceil((std::max(m.a.x(),m.z.x())-origin)/minute)));
        if (m.form==Form::Vwap) out.handles={a};
        if (m.form==Form::Pattern) out.handles << c;
        if (start>=end) { line(a,z); label(a,"Outside simulation"); break; }
        if (m.form==Form::Profile) {
            Rows rows;
            const auto b=bar(start,end-start,&rows);
            const auto l=levels(rows);
            const double x=std::min(a.x(),z.x()), width=std::abs(z.x()-a.x());
            const auto max=std::max_element(rows.begin(),rows.end(),[](const auto& r,const auto& s){
                return r.second.volume()<s.second.volume(); })->second.volume();
            for (const auto& [k,v] : rows) {
                const double y=view.priceToScreenY(k*10.+10);
                out.histogram.addRect(QRectF(x,y,width*v.volume()/max,view.cellH));
            }
            out.path.addRect(QRectF(x,view.priceToScreenY(b.high),width,view.priceToScreenY(b.low)-view.priceToScreenY(b.high)));
            for (auto price : {l.poc,l.val,l.vah}) {
                auto y=view.priceToScreenY(price);
                line({x,y},{x+width,y});
                label({x+width,y},QString(price==l.poc ? "POC " : price==l.val ? "VAL " : "VAH ")+QString::number(price,'f',0));
            }
        } else if (m.form==Form::Pattern) {
            out.guide={a,z};
            const auto first=bar(start,1).open;
            for (int i=start;i<end;i+=m.interval) {
                auto b=bar(i,std::min(m.interval,end-i));
                auto pt=[&](double price){return map(m.c+QPointF((i-start)*minute,price-first));};
                line(pt(b.high),pt(b.low));
                const auto width=std::max(1.,view.cellW*m.interval/view.appendMs*minute*.7);
                auto body=QRectF(pt(b.open)-QPointF(width*.5,0),pt(b.close)+QPointF(width*.5,0)).normalized();
                out.path.addRect(body);
                (b.open<b.close ? out.buy : out.sell).addRect(body);
            }
        } else {
            double value=0, volume=0;
            for (int i=start;i<end;++i) {
                const auto& b=minuteBar(i);
                value+=b.value; volume+=b.volume;
                const auto pt=map({time(i+1),value/volume});
                if (i==start) { out.guide=QLineF(a,pt); out.path.moveTo(pt); }
                else out.path.lineTo(pt);
            }
            label(out.path.currentPosition(),QString("VWAP %1").arg(value/volume,0,'f',1));
        }
        break;
    }
    case Form::Note:
        line(a,z); label(z,m.text); break;
    default: {
        QLineF direction(a,z);
        if (direction.length()<.001) break;
        direction.setLength(8.*area.width()+8.*area.height()+QLineF(a,area.center()).length());
        line(m.form==Form::Extended ? a-(direction.p2()-a) : a,m.form==Form::Line ? z : direction.p2());
    }
    }
    if (m.link!=Link::Fixed) label(a-QPointF(0,14),linkTitle(m.link)+"  "+QString::number(m.a.y(),'f',1));
    return out;
}

QFont labelFont() {
    QFont font("Menlo");
    font.setPixelSize(12);
    return font;
}

QRectF labelBox(QPointF at,const QString& text,const QFontMetrics& metrics,double right) {
    const double width=metrics.horizontalAdvance(text)+10;
    const auto x=at.x()<=right && at.x()+width>right ? at.x()-width : at.x();
    return {x,at.y()-9,width,18};
}

void drawMark(QPainter& p,const Outline& g,const Mark& mark,bool preview) {
    const auto color = boardColor(mark.color);
    p.save();
    QColor wash = color;
    wash.setAlpha(preview ? 35 : 22);
    if (!g.fill.isEmpty()) {
        p.fillRect(g.fill,wash);
    }
    if (!g.guide.isNull()) {
        auto muted = color;
        muted.setAlpha(130);
        p.setPen(QPen(muted,1,Qt::DashLine));
        p.drawLine(g.guide);
    }
    p.fillRect(g.target,QColor(25,199,150,65));
    p.fillRect(g.stop,QColor(236,73,79,65));
    p.fillPath(g.histogram,QColor(94,169,242,124));
    p.fillPath(g.buy,QColor("#34be9b"));
    p.fillPath(g.sell,QColor("#de696e"));
    if (g.closed) p.fillPath(g.path,wash);
    const double width = (preview ? 2.1 : 1.7) + (mark.heavy ? 1.6 : 0.);
    p.setPen(QPen(color,width,mark.dashed ? Qt::DashLine : Qt::SolidLine,Qt::RoundCap,Qt::RoundJoin));
    p.drawPath(g.path);
    if (!g.labels.empty()) {
        p.setFont(labelFont());
        for (const auto& [at,text] : g.labels) {
            const auto label=labelBox(at,text,p.fontMetrics(),p.clipBoundingRect().right());
            p.fillRect(label,QColor(16,20,25,220));
            p.drawText(label,Qt::AlignCenter,text);
        }
    }
    if (preview) {
        p.setPen(QPen(color,1.7));
        p.setBrush(QColor("#101419"));
        for (const auto& pt : g.handles) p.drawEllipse(pt,4.,4.);
    }
    p.restore();
}
} // namespace

namespace {
// Discard only finite shapes that cannot intersect this time window. Rays and
// studies can extend well beyond the input gesture.
bool outside(const Mark& m,const TimeAxisMapping& view) {
    switch (m.form) {
    case Form::Box: case Form::Ellipse: case Form::Range: case Form::Line:
    case Form::Retracement: case Form::Extension: case Form::Profile:
    case Form::Long: case Form::Short: case Form::Vertical: break;
    default: return false;
    }
    const auto [a,z]=market::anchors(m);
    const double pad=140*view.appendMs/view.cellW;
    return std::max(a.x(),z.x())+pad<view.viewStartMs || std::min(a.x(),z.x())-pad>view.viewEndMs;
}
}

void Board::clearPickerOverlap(const Mark& mark) {
    if (placement!=Placement::Compact) return;
    const auto g=outline(mark,plot(),mapping());
    const auto area=plot().adjusted(6,6,-6,-6);
    const auto preferred=picker_->geometry();
    if (!area.contains(preferred)) return;

    QRectF bounds=g.fill;
    if (!g.path.isEmpty()) bounds |= g.path.boundingRect().adjusted(-3,-3,3,3);
    for (const auto& path : {g.histogram,g.buy,g.sell})
        if (!path.isEmpty()) bounds |= path.boundingRect();
    QList<QRect> handles,labels;
    for (auto pt : g.handles) {
        handles.append(QRect(pt.toPoint()-QPoint(9,9),QSize(19,19)));
        bounds |= handles.last();
    }
    const QFontMetrics metrics(labelFont(),this);
    for (const auto& [at,text] : g.labels) {
        labels.append(labelBox(at,text,metrics,plot().x()+plot().width()).toAlignedRect());
        bounds |= labels.last();
    }
    const auto avoid=bounds.intersected(QRectF(plot())).toAlignedRect().adjusted(-6,-6,6,6);
    if (!preferred.intersects(avoid)) return;

    // Try the closest clear side. On a crowded plot protect grab targets first.
    QPainterPathStroker pen;
    pen.setWidth(6);
    const auto stroke=pen.createStroke(g.path);
    auto score=[&](QRect r) {
        auto hits=[&](const QList<QRect>& boxes) {
            return std::count_if(boxes.begin(),boxes.end(),[&](QRect box){ return r.intersects(box); });
        };
        const bool touches=stroke.intersects(r) || (g.closed && g.path.intersects(r)) ||
            g.fill.intersects(r) || g.target.intersects(r) || g.stop.intersects(r) ||
            g.histogram.intersects(r) || g.buy.intersects(r) || g.sell.intersects(r);
        const auto overlap=touches ? r.intersected(avoid) : QRect();
        return std::tuple{hits(handles),hits(labels),overlap.width()*overlap.height(),
                          (r.topLeft()-preferred.topLeft()).manhattanLength()};
    };
    auto best=preferred;
    const int w=best.width(), h=best.height();
    for (int x : {preferred.x(),avoid.left()-w,avoid.right()+1}) {
        for (int y : {preferred.y(),avoid.top()-h,avoid.bottom()+1}) {
            QRect candidate(std::clamp(x,area.left(),area.right()-w+1),
                            std::clamp(y,area.top(),area.bottom()-h+1),w,h);
            if (score(candidate)<score(best)) best=candidate;
        }
    }
    picker_->move(best.topLeft());
}

void Board::paintUnderlay(QPainter& p) {
    if (hidden) return;
    const auto view=mapping();
    // A context menu can enter and leave editing without changing history.
    // Key the image by the state that actually produced it, including that edit.
    if (sheet_.revision()!=cachedRevision_ || sheet_.editing()!=cachedEdit_) drawings_={};
    if (drawings_.isNull() && !sheet_.marks().empty()) {
        cachedRevision_=sheet_.revision();
        cachedEdit_=sheet_.editing();
        drawings_=QPixmap(size()*devicePixelRatioF());
        drawings_.setDevicePixelRatio(devicePixelRatioF());
        drawings_.fill(Qt::transparent);
        QPainter paint(&drawings_);
        paint.setRenderHint(QPainter::Antialiasing);
        paint.setClipRect(plot());
        for (int i=0;i<int(sheet_.marks().size());++i) {
            const auto& mark=sheet_.marks()[i];
            if (mark.hidden || i==sheet_.editing() || outside(mark,view)) continue;
            drawMark(paint,outline(mark,plot(),view),mark,false);
        }
    }
    if (!drawings_.isNull()) p.drawPixmap(0,0,drawings_);
    if (const auto* mark=sheet_.preview()) drawMark(p,outline(*mark,plot(),view),*mark,true);
}

int Board::handleAt(QPoint at) const {
    const auto* m=sheet_.preview();
    if (!m || hidden || m->locked) return -1;
    const auto g=outline(*m,plot(),mapping());
    for (int i=0;i<g.handles.size();++i) {
        if (QLineF(at,g.handles[i]).length()>9) continue;
        return g.handles.size()==4 && i>=2 ? i+1 : i;
    }
    return -1;
}

int Board::hitAt(QPoint at) const {
    if (hidden) return -1;
    QPainterPathStroker hit;
    hit.setWidth(12);
    const auto view=mapping();
    for (int i=int(sheet_.marks().size())-1;i>=0;--i) {
        const auto& mark=i==sheet_.editing() ? *sheet_.preview() : sheet_.marks()[i];
        if (mark.hidden || outside(mark,view)) continue;
        const auto g=outline(mark,plot(),view);
        for (auto pt : g.handles) if (QLineF(pt,at).length()<=7) return i;
        if (hit.createStroke(g.path).contains(at) || g.histogram.contains(at)) return i;
    }
    return -1;
}
} // namespace sketch
