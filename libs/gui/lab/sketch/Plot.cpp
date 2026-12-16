#include "Canvas.hpp"
#include "Market.hpp"
#include <QPainter>
#include <QTime>
#include <cmath>
#include <algorithm>

namespace sketch {
namespace {
const QColor gold("#ffc46a"), cool("#93c8ff"), paper("#e6ecf3");
QPointF toScreenPoint(Point v) { return {v.x,v.y}; }
QPen pen(QColor color, double width = 1) {
    QPen p(color, width, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
    p.setCosmetic(false);
    return p;
}
void labelFont(QPainter& p, int size) {
    QFont font("Menlo");
    font.setStyleHint(QFont::Monospace);
    font.setPixelSize(size);
    p.setFont(font);
}
double noise(int index) {
    auto n = unsigned(index) * 2654435761u;
    n = (n ^ (n >> 16)) * 2246822519u;
    return (n ^ (n >> 13)) / 4294967296.;
}
double price(int i) {
    return .475 + .124*std::sin(i*.111) - .071*std::sin(i*.225) + .032*std::cos(i*.53)
         + .070*(noise(i)-.5) - .18*std::exp(-std::pow((i-17.)/4,2))
         + .165*std::exp(-std::pow((i-53.)/5,2));
}
QString quote(double y) { return QString::number(market::quote(y), 'f', 1); }

void fibonacci(QPainter& p, const Path& path, bool extension) {
    const auto a = path[0], z = path[2];
    const double left = std::min(a.x,z.x), width = std::abs(a.x-z.x);
    if (width < 2 || std::abs(a.y-z.y)<2) return;
    p.fillRect(QRectF(toScreenPoint(a),toScreenPoint(z)).normalized(), QColor(255,185,74,12));
    p.setPen(QPen(QColor(255,199,100,165), 1., Qt::DashLine));
    p.drawLine(toScreenPoint(a),toScreenPoint(z));
    labelFont(p, 12);
    for (double ratio : {0., .236, .382, .5, .618, .786, 1., 1.272, 1.618}) {
        if (!extension && ratio > 1) break;
        const double y = extension ? a.y + ratio*(z.y-a.y) : z.y + ratio*(a.y-z.y);
        const bool edge = ratio == 0 || ratio == 1;
        p.setPen(pen(edge ? gold : QColor(255,194,100,160), edge ? 1.8 : 1));
        p.drawLine(QPointF(left,y), QPointF(left+width,y));
        if (!edge && std::abs(a.y-z.y) < 108) continue;
        const double tx = left > 62 ? left - 60 : left + 4;
        p.fillRect(QRectF(tx,y-9,55,18), QColor(17,21,27,225));
        p.setPen(gold);
        p.drawText(QRectF(tx,y-10,55,20), Qt::AlignCenter, QString::number(ratio));
    }
    p.setBrush(gold);
    p.drawEllipse(toScreenPoint(a),3.5,3.5);
    p.drawEllipse(toScreenPoint(z),3.5,3.5);
}
} // namespace

void Canvas::paintMarket(QPainter& p) {
    p.fillRect(rect(), QColor("#101419"));
    const auto area = plot();
    const double w = area.width(), h = area.height(), step = w/market::bars;
    labelFont(p, 12);
    for (int n = 1; n < 10; ++n) {
        const int y = qRound(n*h/10.);
        p.setPen(QColor("#20262d"));
        p.drawLine(0,y,int(w),y);
        p.setPen(QColor("#8995a5"));
        p.drawText(QRect(int(w),y-11,78,22),Qt::AlignCenter,quote(n/10.));
    }
    const int start = int(std::floor(-pan_/step));
    for (int i = start; i <= start+market::bars+1; ++i) {
        const double x = i*step + pan_;
        if (i%12 || x < 0 || x > w) continue;
        p.setPen(QColor("#20262d"));
        p.drawLine(QPointF(x,0),QPointF(x,h));
        if (x < 25 || x > w-25) continue;
        p.setPen(QColor("#8995a5"));
        p.drawText(QRectF(x-29,h+3,58,26), Qt::AlignCenter,QTime(8,0).addSecs(i*market::minutesPerBar*60).toString("HH:mm"));
    }
    p.save();
    p.setClipRect(area);
    for (int i = start; i <= std::min(market::lastBar,start+market::bars+1); ++i) {
        const double x = std::round(i*step+pan_) + .5, y = price(i)*h, prev = price(i-1)*h;
        const double body = std::max(2.,std::floor(step*.69));
        QColor ink(y < prev ? "#54bda9" : "#d47d72");
        ink.setAlpha(hasStroke() ? 165 : 224);
        p.setPen(ink);
        p.drawLine(QPointF(x,std::min(y,prev)-h*(.01+.033*noise(i+40))),
                   QPointF(x,std::max(y,prev)+h*(.008+.042*noise(i+200))));
        p.fillRect(QRectF(x-body/2,std::min(y,prev),body,std::max(1.5,std::abs(y-prev))),ink);
        ink.setAlpha(60);
        const double vol = h*(.022 + .097*noise(i+300)) + std::abs(y-prev)*.66;
        p.fillRect(QRectF(x-body/2,h-vol,body,vol),ink);
    }
    p.restore();
    p.setPen(QColor("#28303a"));
    p.drawLine(int(w),0,int(w),int(h));
    p.drawLine(0,int(h),int(w),int(h));
    if (pan_ + market::lastBar*step >= 0 && pan_ + market::lastBar*step <= w) {
        const double y = h*price(market::lastBar);
        p.setPen(QPen(QColor("#479e91"),1,Qt::DotLine));
        p.drawLine(QPointF(market::lastBar*step+pan_,y),QPointF(w,y));
        p.fillRect(QRectF(w,y-11,78,22),QColor("#20504c"));
        p.setPen(QColor("#95ecdb"));
        p.drawText(QRectF(w,y-12,78,24),Qt::AlignCenter,quote(price(market::lastBar)));
    }
}

void Canvas::paintInk(QPainter& p, const Stroke& stroke, int untilMs) const {
    QPolygonF poly;
    for (const auto& sample : stroke) {
        if (sample.ms > untilMs) break;
        poly << toScreenPoint(sample.pos);
    }
    p.drawPolyline(poly);
    if (!poly.isEmpty()) {
        p.setBrush(p.pen().color());
        p.drawEllipse(poly.back(), 3., 3.);
        p.setBrush(Qt::NoBrush);
    }
}

void Canvas::paintAnalysis(QPainter& p) {
    const auto& stroke = record_.stroke;
    p.translate(pan_,0);
    p.scale(double(plot().width())/record_.width, double(plot().height())/record_.height);
    p.translate(-record_.pan,0);
    p.setPen(pen(cool,1.6));
    if (replay_) {
        paintInk(p,stroke,int(clock_.elapsed()));
        return;
    }
    if (view != Fit || selected_ == Tool::Ink) paintInk(p,stroke,300000);
    if (view == Raw || view == Even) {
        p.setBrush(cool);
        p.setPen(Qt::NoPen);
        if (view == Even) {
            for (auto v : result_.even) p.drawEllipse(toScreenPoint(v),2.8,2.8);
        } else {
            for (auto v : stroke) p.drawEllipse(toScreenPoint(v.pos),2.,2.);
        }
        p.setBrush(paper);
        p.drawEllipse(toScreenPoint(stroke.front().pos),5.,5.);
        return;
    }
    const Shape shape = shapeForTool(selected_);
    if (shape == Shape::Ink) return;
    const auto& path = result_.fit(shape).path;
    if (shape == Shape::Bracket) {
        fibonacci(p,path,selected_ == Tool::Extension);
        if (view == Fit) return;
    }
    QPolygonF poly;
    for (auto v : path) poly << toScreenPoint(v);
    p.setPen(shape == Shape::Bracket ? QPen(gold,1.3,Qt::DashLine) : pen(gold,2.1));
    if (shape == Shape::Box || shape == Shape::Ellipse) {
        p.setBrush(QColor(255,193,93,20));
        p.drawPolygon(poly);
    } else p.drawPolyline(poly);
    p.setBrush(QColor("#11151a"));
    p.setPen(pen(gold,2));
    for (int i = 0; i < poly.size(); ++i)
        if (shape != Shape::Ellipse || i%24 == 0) p.drawEllipse(poly.at(i),4.,4.);
}

void Canvas::paintEvent(QPaintEvent*) {
    QPainter p(this);
    paintMarket(p);
    p.setClipRect(plot());
    p.setRenderHint(QPainter::Antialiasing);
    p.save();
    paintUnderlay(p);
    p.restore();
    if (intent_.state() == Intent::Draw) {
        p.setPen(pen(cool,2));
        paintInk(p,pending_.stroke,300000);
        p.setPen(pen(cool,1.3));
        p.drawEllipse(cursor_,6.,6.);
        return;
    }
    if (hasStroke()) {
        p.save();
        paintAnalysis(p);
        p.restore();
    }
    if (intent_.state() == Intent::Pending) {
        p.setPen(pen(gold,2.5));
        p.drawArc(QRectF(start_-QPointF(12,12),QSizeF(24,24)),90*16,
                  -int(5760*clock_.elapsed()/std::max(1,pending_.holdMs)));
    } else if (!busy() && plot().contains(cursor_.toPoint())) {
        p.setPen(QPen(QColor(177,195,215,90),1,Qt::DashLine));
        p.drawLine(QPointF(cursor_.x(),0),QPointF(cursor_.x(),plot().height()));
        p.drawLine(QPointF(0,cursor_.y()),QPointF(plot().width(),cursor_.y()));
    }
}
} // namespace sketch
