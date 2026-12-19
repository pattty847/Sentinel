#include "drawing/CandleMagnet.hpp"
#include "chart/core/CandleInterval.hpp"
#include "models/ChartInstrument.hpp"
#include <cmath>
#include <limits>

namespace chart {
// US calendar periods can span the autumn clock change. A month has up to 31 days.
static int64_t longestBar(int64_t tf) {
    constexpr int64_t hour = 3600000, day = 24 * hour;
    if (tf == 30 * day) return 31 * day + hour;
    if (tf == day || tf == 7 * day) return tf + hour;
    return tf;
}

static bool eligible(const TimeAxisMapping& m) {
    return m.valid && m.appendMs>=1 && m.appendMs<=2592000000LL &&
           std::trunc(m.appendMs)==m.appendMs &&
           m.tickSize>0 && m.srcRect.isValid() && m.drawRect.isValid() &&
           m.cellW>0 && m.dpr>0 && std::isfinite(m.cellW*m.dpr) && m.cellW*m.dpr>=1;
}

static bool visible(QPointF p,const TimeAxisMapping& m) {
    return p.x()>=0 && p.x()<double(std::numeric_limits<int64_t>::max())-m.appendMs &&
           std::isfinite(p.y()) && m.drawRect.contains(projectDrawing(m,p));
}

std::optional<QPointF> candleTarget(QPointF p,const TimeAxisMapping& m,const CandleBar& bar) {
    if (!eligible(m) || !visible(p,m) || bar.timeStartMs<0 ||
        p.x()<bar.timeStartMs || p.x()>=bar.timeEndMs ||
        bar.timeEndMs-bar.timeStartMs>longestBar(int64_t(m.appendMs)) ||
        !std::isfinite(bar.volume) || bar.volume<0 || !drawsCandle(int64_t(m.appendMs),bar.volume) ||
        !(bar.low>0 && bar.high>=bar.low && std::isfinite(bar.high) &&
          bar.open>=bar.low && bar.open<=bar.high && bar.close>=bar.low && bar.close<=bar.high)) return {};
    const auto origin=projectDrawing(m,p);
    double best=10*10;
    std::optional<QPointF> target;
    for (double price : {bar.high,bar.low,bar.open,bar.close}) {
        const QPointF point(bar.timeStartMs+(bar.timeEndMs-bar.timeStartMs)*.5,price);
        const auto screen=projectDrawing(m,point);
        const auto diff=screen-origin;
        const double distance=QPointF::dotProduct(diff,diff);
        if (m.drawRect.contains(screen) && (distance<best || (!target && distance==best))) {
            best=distance;
            target=point;
        }
    }
    return target;
}

SnapResult snapDrawing(Drawing& d,std::optional<int> handle,const TimeAxisMapping& m,
                       const QString& symbol,const ICandleSource* source) {
    if (!d.magnet || d.locked || d.tool==DrawingTool::Ink || isPosition(d.tool) || isStudy(d.tool) || !eligible(m) ||
        symbol.isEmpty() || !source || !source->available()) return SnapResult::Unavailable;
    const auto tf=int64_t(m.appendMs);
    const bool equity = instrument::candlesOnly(symbol);
    std::vector<CandleBar> bars;
    int matches=0;
    auto snap=[&](QPointF p) {
        if (!visible(p,m)) return p;
        const auto time = int64_t(p.x());
        const auto start = equity ? std::max<int64_t>(0, time - longestBar(tf)) : m.bucketStartMsForTime(p.x());
        bars.clear();
        // The source filters by start, inclusive. Query through the pointer, then test
        // membership against the returned ends so gaps cannot borrow a neighbour.
        source->visibleBars(symbol, tf, start, equity ? time + 1 : start + tf - 1, bars);
        for (const auto& bar : bars) {
            if (!equity && bar.timeStartMs != start) continue;
            if (auto target=candleTarget(p,m,bar)) {
                ++matches;
                return *target;
            }
        }
        return p;
    };
    auto a=d.a,z=d.z;
    if (!handle || *handle==0) a=snap(a);
    if (!handle || *handle==1) z=snap(z);
    if (handle==2) {
        const auto p=snap({z.x(),a.y()});
        z.setX(p.x()); a.setY(p.y());
    }
    if (handle==3) {
        const auto p=snap({a.x(),z.y()});
        a.setX(p.x()); z.setY(p.y());
    }
    if (!matches) return SnapResult::Miss;
    if (d.tool==DrawingTool::Line ? a==z : a.x()==z.x() || a.y()==z.y()) return SnapResult::Collapse;
    d.a=a;
    d.z=z;
    d.resizedBounds=std::pair{a-d.translation,z-d.translation};
    d.rebuild();
    return matches==2 ? SnapResult::Both : SnapResult::One;
}
}
