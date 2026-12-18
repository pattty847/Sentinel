#include "Board.hpp"
#include "chart/core/FootprintLod.hpp"
#include <QPainter>
#include <QDateTime>
#include <QTimeZone>
#include <cmath>

namespace sketch {
namespace {
const QColor green("#33bfa2"), red("#ec716e");
void mono(QPainter& p,int px) {
    QFont f("Menlo");
    f.setPixelSize(px);
    p.setFont(f);
}
QString clockText(double t) {
    return QDateTime::fromMSecsSinceEpoch(qRound64(t),QTimeZone::UTC).toString("HH:mm");
}
void profile(QPainter& p,const TimeAxisMapping& m,int start) {
    using namespace market;
    constexpr int period=30;
    std::map<int,QString> letters;
    const int group=std::max(1,int(std::ceil(13/m.cellH)));
    Rows full;
    int longest=1;
    for (int i=0; i<8; ++i) {
        const auto b=bar(start+i*period,period,&full);
        if (!b.count) continue;
        for (int j=int(b.low/10)/group; j<=int(b.high/10)/group; ++j) {
            auto& s=letters[j];
            s+=QChar(65+i);
            longest=std::max(longest,int(s.size()));
        }
    }
    if (full.empty()) return;
    const auto levels=market::levels(full);
    const double left=m.timeToScreenX(time(start)), right=m.timeToScreenX(time(start+240));
    const double dx=std::min(15.,.65*(right-left)/longest);
    mono(p,11);
    for (const auto& [i,s] : letters) {
        const double y=m.priceToScreenY((i+1)*group*10.);
        for (int k=0; k<s.size(); ++k) {
            QRectF cell(left+k*dx,y,std::max(.5,dx-.7),m.cellH*group-1);
            p.fillRect(cell,QColor(75,145,219,90+13*(s[k].unicode()-65)));
            if (dx>=10) { p.setPen(QColor("#cee7ff")); p.drawText(cell,Qt::AlignCenter,s.mid(k,1)); }
        }
    }
    for (auto price : {levels.poc,levels.val,levels.vah}) {
        const double y=m.priceToScreenY(price);
        p.setPen(QPen(price==levels.poc ? QColor("#d4a754") : QColor("#7290ae"),1,Qt::DashLine));
        p.drawLine(QPointF(left,y),QPointF(right,y));
    }
}

void footprint(QPainter& p,const market::Rows& rows,const TimeAxisMapping& m,double left) {
    const auto stage=chart::footprintLod(m.cellW,m.cellH);
    const int n=int(chart::footprintBandRows(m.cellH,stage));
    std::map<int,market::Row> bands;
    for (auto& [i,r] : rows) {
        auto& b=bands[int(chart::footprintBandStart(i,n))];
        b.buy+=r.buy; b.sell+=r.sell;
    }
    const bool strip=stage==chart::FootprintStage::Strip;
    const double dx=strip ? m.cellW : (m.cellW-10)/2;
    mono(p,11);
    for (const auto& [i,r] : bands) {
        const double y=m.priceToScreenY((i+n)*10.);
        const double h=m.cellH*n-.6;
        if (strip) {
            p.fillRect(QRectF(left,y,std::max(.5,dx-1),h),r.buy>r.sell ? QColor("#226255") : QColor("#723b43"));
            continue;
        }
        for (int side=0; side<2; ++side) {
            const auto v=side ? r.buy : r.sell;
            QColor color=side ? green : red;
            color.setAlpha(std::clamp(28+int(160*v/r.volume()),28,188));
            QRectF cell(left+10+side*dx,y,dx-.6,h);
            p.fillRect(cell,color);
            if (stage==chart::FootprintStage::Numbers) {
                p.setPen(QColor("#e4edf6"));
                p.drawText(cell,Qt::AlignCenter,QString::number(v,'f',1));
            }
        }
    }
}
} // namespace

void Board::drawScene(QPainter& p) {
    using namespace market;
    const auto m=mapping();
    const int w=plot().width(), h=plot().height();
    p.fillRect(rect(),QColor("#0e1218"));
    if (!m.valid) return;
    mono(p,12);
    const auto y=[&](double v){return m.priceToScreenY(v);};
    double step=10;
    for (double k : {10.,20.,50.,100.,200.,500.,1000.,2000.,5000.}) {
        step=k; if (m.cellH*step/10>52) break;
    }
    for (double i=std::ceil(window_.low/step)*step; i<window_.high; i+=step) {
        p.setPen(QColor("#202630"));
        p.drawLine(0,qRound(y(i)),w,qRound(y(i)));
        p.setPen(QColor("#94a4b7"));
        p.drawText(QRectF(w,y(i)-10,78,20),Qt::AlignCenter,QString::number(i,'f',1));
    }
    const auto first=index(window_.start), last=index(window_.end);
    int stride=1;
    for (int k : {1,2,5,10,15,30,60,120,240,480,720,1440}) {
        stride=k; if (m.cellW*k/interval_>88) break;
    }
    const int utcOffset=int(std::fmod(origin/minute,1440.));
    const int startTick=int(std::floor(double(first+utcOffset)/stride))*stride-utcOffset;
    for (int i=startTick; i<=last; i+=stride) {
        auto x=m.timeToScreenX(time(i));
        if (x<0 || x>w) continue;
        p.setPen(QColor("#202630"));
        p.drawLine(qRound(x),0,qRound(x),h);
        p.setPen(QColor("#94a4b7"));
        if (x<34 || x>w-34) continue;
        p.drawText(QRectF(x-40,h+4,80,24),Qt::AlignCenter,
            (i+utcOffset)%1440 ? clockText(time(i)) : QDateTime::fromMSecsSinceEpoch(qRound64(time(i)),QTimeZone::UTC).toString("MMM d"));
    }
    p.save();
    p.setClipRect(plot());
    if (layer_==Layer::Tpo)
        for (int i=int(std::floor(first/240.))*240; i<=last; i+=240) profile(p,m,i);
    const auto start=int(std::floor(double(first)/interval_))*interval_;
    const double width=std::max(1.,m.cellW*.69);
    for (int i=start;i<=last && i<latest;i+=interval_) {
        const auto left=m.timeToScreenX(time(i));
        const double x=left+m.cellW*.5;
        Rows rows;
        const auto b=bar(i,interval_,layer_==Layer::Footprint ? &rows : nullptr);
        if (!b.count) continue;
        if (layer_==Layer::Heatmap) {
            // Simulated resting liquidity, separate from executed volume.
            for (int k=-13;k<=13;++k) {
                const double level=std::floor(b.close/50)*50+k*50.;
                const double v=std::pow(.5+.5*std::sin(level*2.17+std::floor(i/22.)*.65),6);
                const auto tone=v>.85 ? QColor(241,164,57,115) : QColor(50,104,198,22+int(v*148));
                p.fillRect(QRectF(left,y(level+50),m.cellW+.2,5*m.cellH),tone);
            }
        }
        const bool flow=layer_==Layer::Footprint;
        if (flow) footprint(p,rows,m,left);
        auto ink=b.close>b.open ? green : red;
        const auto cx=flow && m.cellW>=24 ? left+5 : x;
        const auto body=flow ? std::min(width,5.) : width;
        if (layer_==Layer::Tpo || (flow && m.cellW<24)) ink.setAlpha(95);
        p.setPen(ink);
        p.drawLine(QPointF(cx,y(b.high)),QPointF(cx,y(b.low)));
        p.fillRect(QRectF(cx-body/2,y(std::max(b.close,b.open)),body,std::max(1.,std::abs(y(b.open)-y(b.close)))),ink);
        ink.setAlpha(56);
        const double vol=h*.17*b.volume/(170*interval_);
        p.fillRect(QRectF(x-width/2,h-vol,width,vol),ink);
    }
    p.restore();
    p.setPen(QColor("#333c48"));
    p.drawLine(w,0,w,h);
    p.drawLine(0,h,w,h);
    const auto current=bar(latest-1,1).close;
    const auto lastY=y(current);
    mono(p,12);
    if (lastY>0 && lastY<h) {
        p.setPen(QPen(QColor("#2b9684"),1,Qt::DotLine));
        p.drawLine(0,int(lastY),w,int(lastY));
        p.fillRect(QRectF(w,lastY-11,78,22),QColor("#17685e"));
        p.setPen(Qt::white);
        p.drawText(QRectF(w,lastY-11,78,22),Qt::AlignCenter,QString::number(current,'f',1));
    }
    p.setPen(QColor("#8b9eb4"));
    p.drawText(QRect(w,h,78,34),Qt::AlignCenter,"UTC");
}

void Board::paintMarket(QPainter& p) {
    if (scene_.isNull() || scene_.devicePixelRatio()!=devicePixelRatioF()) {
        scene_=QPixmap(size()*devicePixelRatioF());
        scene_.setDevicePixelRatio(devicePixelRatioF());
        scene_.fill(Qt::transparent);
        QPainter bg(&scene_);
        drawScene(bg);
        drawings_={};
    }
    p.drawPixmap(0,0,scene_);
    auto badge=[&](int y,const QString& text) {
        const int w=p.fontMetrics().horizontalAdvance(text)+28;
        p.fillRect(10,y,w,28,QColor("#202937"));
        p.setPen(QColor("#ffc46a"));
        p.drawText(QRect(10,y,w,28),Qt::AlignCenter,text);
    };
    if (placing_) badge(10,title(sheet_.preview()->form)+"   ·   Place third point");
    else if (tool_) badge(10,title(*tool_));
    if (!status.isEmpty()) badge(placing_ || tool_ ? 44 : 10,status);
}
} // namespace sketch
