#include "Market.hpp"
#include "render/ChartRaster.hpp"
#include <algorithm>
#include <QLineF>
#include <cmath>

namespace sketch {
QString linkTitle(Link link) {
    static const QStringList names{"Freeze at current price","Candle high","Candle low","Session high",
                                   "Session low","Session POC","Value area high","Value area low"};
    return names.at(int(link));
}

namespace market {
TimeAxisMapping Window::map(QSize size,double dpr,int interval) const {
    chart_raster::RasterInputs in;
    in.timeStart = qRound64(start);
    in.timeEnd = qRound64(end);
    in.minPrice = low;
    in.maxPrice = high;
    in.tfMs = interval*minute;
    in.tick = 10;
    in.itemWidthLogical = size.width();
    in.itemHeightLogical = size.height();
    in.dpr = dpr;
    return chart_raster::toMapping(chart_raster::continuousRaster(in));
}

TimeAxisMapping defaultView(int width,int height,double pan) {
    Window w;
    const double shift = pan*(w.end-w.start)/std::max(1,width);
    w.start -= shift;
    w.end -= shift;
    return w.map({width,height},1,5);
}

namespace {
double noise(int i) {
    unsigned n = unsigned(i)*2654435761u;
    n = (n^(n>>16))*2246822519u;
    return (n^(n>>13))/4294967296.;
}
double closeAt(int i) {
    const double x = i/5.;
    return std::round(46350 - 390*std::sin(x*.111) + 215*std::sin(x*.225)
        - 104*std::cos(x*.53) + 130*(noise(i)-.5) + 550*std::exp(-std::pow((x-17)/4,2))
        - 475*std::exp(-std::pow((x-53)/5,2)) + 100*std::sin(x*.97));
}
int bucket(int i,int interval) { return int(std::floor(double(i)/interval))*interval; }
}

Bar bar(int start,int minutes,Rows* rows) {
    Bar b;
    b.start = std::max(start,oldest);
    const int end = std::min(start+minutes,latest);
    if (end<=b.start) return b;
    b.count = end-b.start;
    b.open = b.low = b.high = closeAt(b.start-1);
    for (int i=b.start; i<end; ++i) {
        const auto o = i==b.start ? b.open : b.close;
        b.close = closeAt(i);
        const int low = int((std::min(o,b.close)-noise(i+90)*55)/10);
        const int high = int((std::max(o,b.close)+noise(i+130)*55)/10);
        b.low = std::min(b.low,low*10.);
        b.high = std::max(b.high,high*10.+9);
        for (int k=low; k<=high; ++k) {
            const double v = .5+8*std::pow(noise(i*7919+k),3);
            b.volume += v;
            b.value += v*(k*10.+5);
            if (rows) {
                auto& row = (*rows)[k];
                const double buy = v*(.15+.55*noise(i*997+k)+(b.close>o ? .15 : 0));
                row.buy += buy;
                row.sell += v-buy;
            }
        }
    }
    return b;
}

// The tape is immutable. Cache minute totals used repeatedly by anchored VWAP.
const Bar& minuteBar(int i) {
    static const auto tape=[] {
        std::vector<Bar> result;
        result.reserve(latest-oldest);
        for (int k=oldest; k<latest; ++k) result.push_back(bar(k,1));
        return result;
    }();
    return tape.at(i-oldest);
}

Profile levels(const Rows& rows) {
    if (rows.empty()) return {};
    auto peak = rows.begin();
    double total = 0;
    for (auto it=rows.begin(); it!=rows.end(); ++it) {
        total += it->second.volume();
        if (it->second.volume()>peak->second.volume()) peak = it;
    }
    auto lo=peak, hi=peak;
    double sum=peak->second.volume();
    while (sum<total*.70 && (lo!=rows.begin() || std::next(hi)!=rows.end())) {
        if (std::next(hi)==rows.end() || (lo!=rows.begin() &&
            std::prev(lo)->second.volume()>=std::next(hi)->second.volume())) sum += (--lo)->second.volume();
        else sum += (++hi)->second.volume();
    }
    return {peak->first*10.+5,hi->first*10.+10,lo->first*10.};
}

void initialize(Mark& m) {
    const auto& s = *m.source;
    auto pair = s.line;
    if (m.form==Form::Box || m.form==Form::Ellipse || m.form==Form::Range || m.form==Form::Profile)
        pair = s.box;
    if ((m.form==Form::Long || m.form==Form::Short) && s.options.front()!=m.form) {
        pair=s.box;
        if (m.form==Form::Long) std::swap(pair.a.ry(),pair.z.ry());
    }
    if (m.form==Form::Retracement || m.form==Form::Extension) pair = s.fib;
    if (m.form==Form::TrendFib && s.options.front()!=Form::TrendFib) pair = s.fib;
    m.a = pair.a;
    m.z = pair.z;
    m.c = m.z;
    if (m.form==Form::Long || m.form==Form::Short) {
        const double move = std::max(20.,std::abs(m.z.y()-m.a.y()))*(m.form==Form::Long ? 1 : -1);
        m.z.setY(m.a.y()+move);
        m.c = {m.z.x(),m.a.y()-move*.5};
    }
    if (m.form==Form::Channel) m.c = m.a+QPointF(0,150);
}

void shift(Mark& m,QPointF delta) {
    m.a += delta;
    m.z += delta;
    m.c += delta;
}

QPointF snap(const TimeAxisMapping& map,QPointF point,Magnet strength) {
    if (strength==Magnet::Off) return point;
    const auto step = qRound(map.appendMs/minute);
    const auto b = bar(bucket(index(point.x()),step),step);
    if (!b.count) return point;
    double best = strength==Magnet::Weak ? 10 : 1e10;
    auto result = point;
    for (double price : {b.high,b.low,b.open,b.close}) {
        const QPointF target(time(b.start)+step*minute/2,price);
        const double d = QLineF(project(map,point),project(map,target)).length();
        if (d<best) { best=d; result=target; }
    }
    return result;
}

Pair anchors(const Mark& m) {
    auto a=m.a, z=m.z;
    if (m.snapped && m.form!=Form::Ink && m.link==Link::Fixed) {
        auto grid = [&](QPointF p) {
            return QPointF(std::round(p.x()/(minute*m.interval))*minute*m.interval,std::round(p.y()/10)*10);
        };
        a=grid(a); z=grid(z);
        if (a.x()==z.x() && m.a.x()!=m.z.x())
            z.rx() += std::copysign(minute*m.interval,m.z.x()-m.a.x());
        if (a.y()==z.y() && m.a.y()!=m.z.y()) z.ry() += std::copysign(10.,m.z.y()-m.a.y());
    }
    if (m.form==Form::Horizontal || m.form==Form::HorizontalRay) z.setY(a.y());
    if (m.form==Form::Vertical) z.setX(a.x());
    return {a,z};
}

Stats measure(const Mark& mark) {
    const auto [a,z]=anchors(mark);
    const bool range = mark.form==Form::Box || mark.form==Form::Ellipse || mark.form==Form::Range;
    double from=a.y(), to=z.y();
    if (range && from>to) std::swap(from,to);
    const auto first=std::min(a.x(),z.x()), last=std::max(a.x(),z.x());
    Stats result{from>0 ? 100*(to-from)/from : 0,qRound((last-first)/minute),0,0,range};
    for (int i=std::max(oldest,bucket(index(first),mark.interval)); i<latest && time(i)<=last; i+=mark.interval) {
        const auto center = time(i)+mark.interval*minute/2;
        if (center<first || center>last) continue;
        const auto b=bar(i,mark.interval);
        if (b.close>b.open) ++result.up;
        else ++result.down;
    }
    return result;
}

bool attach(Mark& m,Link link,bool translate) {
    if (m.locked) return false;
    if (link==Link::Fixed) { m.link=link; return true; }
    const int i=index(m.a.x());
    if (i<oldest || i>=latest) return false;
    const int duration = link<=Link::CandleLow ? m.interval : 240;
    Rows rows;
    const auto b=bar(bucket(i,duration),duration,&rows);
    const auto profile=levels(rows);
    double price=b.high;
    if (link==Link::SessionLow || link==Link::CandleLow) price=b.low;
    if (link==Link::Poc) price=profile.poc;
    if (link==Link::Vah) price=profile.vah;
    if (link==Link::Val) price=profile.val;
    m.link=link;
    m.snapped=false;
    if (translate) shift(m,{0,price-m.a.y()});
    else m.a.setY(price);
    return true;
}
} // namespace market
} // namespace sketch
