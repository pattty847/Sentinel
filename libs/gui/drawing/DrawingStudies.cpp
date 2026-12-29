#include "drawing/DrawingStudies.hpp"
#include <algorithm>
#include <cmath>
#include <limits>

namespace chart {
namespace {
using Series=FlowSeriesBuffer::Series;
using Record=FlowSeriesBuffer::Record;
using Status=SentinelStreamClient::FlowStatus;
using Bar=sentinel::flow::FlowBar;

bool covered(const Series& series,int64_t t,int64_t tf) {
    auto it=series.coverage.upper_bound(t);
    if (it==series.coverage.begin()) return false;
    const auto& r=std::prev(it)->second;
    if (r.fromMs>t || r.toMs<t+tf || r.status!=Status::Complete) return false;
    return it==series.coverage.end() || it->first>=t+tf;
}

struct ProfileRows {
    double tick=0;
    int64_t priceScale=0;
    std::vector<std::pair<int64_t,double>> levels;
    QString add(const Bar& b,StudyBudget& budget) {
        if (b.rows.empty()) return "Footprint rows needed";
        if (b.rows.size()>budget.rows) return "Too many profile rows";
        budget.rows-=b.rows.size();
        if (!std::isfinite(b.nativeTick) || b.nativeTick<=0 || b.lowRow<0 ||
            b.lowRow>INT64_MAX-65536 || (tick && (tick!=b.nativeTick || priceScale!=b.priceScale)))
            return "Incompatible price grids";
        tick=b.nativeTick;
        priceScale=b.priceScale;
        int64_t bid=0,ask=0;
        int last=-1;
        for (const auto& row:b.rows) {
            if (row.offset<=last || row.bidVol<0 || row.askVol<0 ||
                row.bidVol>b.baseVolume-bid || row.askVol>b.baseVolume-ask) return "Invalid rows";
            last=row.offset;
            bid+=row.bidVol;
            ask+=row.askVol;
            levels.emplace_back(b.lowRow+row.offset,(double(row.bidVol)+row.askVol)/b.baseScale);
        }
        if (bid!=b.sellVol || ask!=b.buyVol || bid!=b.baseVolume-ask) return "Incomplete row totals";
        return {};
    }

    void finish(StudyResult& out,int64_t from,int64_t end) const {
        const auto [lo,hi]=std::minmax_element(levels.begin(),levels.end());
        const int64_t first=lo->first, step=(hi->first-first)/128+1;
        // Kahan summation bounds accumulation error independently of how a
        // band's volume was split across bars. Conversion from each native
        // scale can still round, e.g. 3/10 versus 1/10 + 2/10.
        std::array<double,128> volumes{}, correction{};
        for (auto [row,volume]:levels) {
            const auto i=(row-first)/step;
            const double increment=volume-correction[i];
            const double total=volumes[i]+increment;
            correction[i]=(total-volumes[i])-increment;
            volumes[i]=total;
        }
        const double maximum=*std::max_element(volumes.begin(),volumes.end());
        // Compare every candidate to the same maximum, from low to high.
        const double tolerance=8*std::numeric_limits<double>::epsilon()*maximum;
        const auto peak=std::find_if(volumes.begin(),volumes.end(),
                                     [&](double v){return maximum-v<=tolerance;});
        for (size_t i=0;i<volumes.size();++i) {
            if (!volumes[i]) continue;
            const double low=(double(first)+i*double(step))*tick;
            const double high=std::min(double(hi->first)+1,double(first)+(i+1)*double(step))*tick;
            if (!(high>low) || !std::isfinite(high)) {
                out.bins.clear(); out.poc=-1; out.message="Invalid price grid"; return;
            }
            if (peak==volumes.begin()+i) out.poc=int(out.bins.size());
            out.bins.emplace_back(from,low,(end-from)*volumes[i]/maximum,high-low);
        }
        out.message="POC "+QString::number(out.bins[out.poc].center().y(),'g',10);
    }
};

bool validBucket(const Bar& b,int64_t t,int64_t tf) {
    return b.startMs==t && b.timeframeMs==tf && b.priceScale>0 && b.baseScale>0 && b.quoteScale>0;
}

bool quiet(const Series& s,int64_t t,int64_t tf,const Record* r) {
    // Both summary composition and second history publish an exact range
    // for an observed empty bucket. A missing record in a broad run is not proof.
    if (r && (!r->complete || r->forming || r->historyOnly || !validBucket(r->bar,t,tf) ||
              r->bar.count || r->bar.baseVolume || r->bar.quoteVolume)) return false;
    const auto it=s.coverage.find(t);
    return it!=s.coverage.end() && it->second.fromMs==t && it->second.toMs==t+tf;
}

bool validTotals(const Bar& b,int64_t t,int64_t tf) {
    return validBucket(b,t,tf) && b.baseVolume>0 && b.quoteVolume>=0 && b.count;
}

struct VwapTotals {
    double base=0,quote=0;
    void add(const Bar& b) {
        base+=double(b.baseVolume)/b.baseScale;
        quote+=double(b.quoteVolume)/b.quoteScale;
    }
    QPointF point(int64_t t,int64_t tf) const { return {t+tf*.5,quote/base}; }
};

// Bracketing history is optional. It cannot invalidate the visible range.
// A forming bar is a cumulative replacement, never a delta or a quiet bar.
void extendVwap(StudyResult& out,const Series& s,VwapWindow window,VwapTotals totals) {
    const auto t=window.through, tf=out.timeframe;
    if (!covered(s,t,tf)) return;
    const auto it=s.bars.find(t);
    const auto* r=it==s.bars.end() ? nullptr : &it->second;
    if (!r || !r->bar.count) {
        if (window.preview || !quiet(s,t,tf,r)) return;
    } else {
        if (!r->complete || !validTotals(r->bar,t,tf) || r->forming!=window.preview) return;
        if (window.preview && (r->historyOnly || r->source!=SentinelStreamClient::FlowSource::Live)) return;
        totals.add(r->bar);
    }
    if (window.preview) {
        out.provisional=true;
        out.curve.push_back(totals.point(t,tf));
    } else if (!out.curve.empty()) out.bracket=totals.point(t,tf);
}
}

VwapWindow vwapWindow(double right,int64_t now,int64_t tf) {
    if (tf<1000 || tf>86400000 || now<=0 || now>INT64_MAX-2*tf ||
        !std::isfinite(right) || right<=0) return {};
    const auto closed=now/tf*tf;
    auto through=int64_t(std::min(right,double(now)))/tf*tf;
    // Midpoints are in a half-open viewport. Keep one closed neighbor for
    // interpolation when the camera ends between successive centers.
    if (through<closed && through+tf*.5<right) through+=tf;
    const bool preview=right>closed;
    return {through,through+((through<closed || preview) ? tf : 0),preview};
}

StudyResult calculateStudy(const Drawing& d,const Series* s,int64_t tf,double right,int64_t now,StudyBudget& budget) {
    StudyResult out;
    out.timeframe=tf;
    auto fail=[&](QString reason) {
        out.message=reason;
        out.curve.clear();
        return std::move(out);
    };
    const bool profile=d.tool==DrawingTool::Profile;
    const double a=d.a.x(), z=profile ? d.z.x() : a;
    if (tf<1000 || tf>86400000 || now<=0 || now>INT64_MAX-2*tf || !std::isfinite(right) || right<=0)
        return fail("Invalid or future anchor");
    const auto closed=now/tf*tf;
    // A click on the center of the current candle can be ahead of the
    // frame clock. A later bucket can never be an eligible live anchor.
    const auto cutoff=profile ? now : closed+tf;
    if (!(a>=0 && z>=0 && a<cutoff && z<cutoff)) return fail("Invalid or future anchor");
    auto from=int64_t(std::min(a,z))/tf*tf;
    if (profile && std::max(a,z)>=closed) return fail("Range includes open bucket");
    const auto window=vwapWindow(right,now,tf);
    const auto end=profile ? int64_t(std::max(a,z))/tf*tf+tf : window.through;
    out.through=end;
    if (end<from || (end==from && !window.preview)) return fail("No visible buckets");
    VwapTotals totals;
    if (!profile && tf>=60000 && s && s->vwapPrefixes.contains(from)) {
        using State=sentinel::flow::VwapPrefix::State;
        const auto& prefix=s->vwapPrefixes.at(from);
        if (prefix.state==State::Limited) return fail("Range exceeds study limit");
        if (prefix.state!=State::Complete || prefix.throughMs<=from || prefix.throughMs>end ||
            prefix.throughMs%tf || !std::isfinite(prefix.base) || !std::isfinite(prefix.quote) ||
            prefix.base<0 || prefix.quote<0 || (!prefix.base && prefix.quote))
            return fail("Incomplete flow coverage beyond detail limit");
        totals={prefix.base,prefix.quote};
        from=prefix.throughMs;
    }
    const auto count=size_t((end-from)/tf);
    if (!profile && tf>=60000 && !s) return fail("Flow unavailable");
    if (count>FlowSeriesBuffer::kMaxBuckets) return fail("Range exceeds study limit");
    if (!budget.buckets || count>budget.buckets) return fail("Chart study budget reached");
    if (!s || s->coverage.empty()) return fail(profile ? "Footprint rows needed" : "Flow unavailable");
    budget.buckets-=count;
    const bool extend=!profile && window.to>end && count<FlowSeriesBuffer::kMaxBuckets && budget.buckets;
    if (!profile) out.curve.reserve(count+size_t(extend && window.preview));
    bool waitingForClose=false;
    ProfileRows rows;
    for (auto t=from;t<end;t+=tf) {
        if (!covered(*s,t,tf)) return fail("Incomplete flow coverage");
        const auto it=s->bars.find(t);
        const auto* r=it==s->bars.end() ? nullptr : &it->second;
        if (!r || (!profile && !r->bar.count)) {
            if (!profile && !quiet(*s,t,tf,r)) return fail("Incomplete flow coverage");
        } else {
            if (!r->complete || !validTotals(r->bar,t,tf)) return fail("Invalid or partial bar");
            if (r->forming) {
                // The receive watermark trails the frame clock. Several seconds
                // can await a close together. Every later point depends on them.
                if (profile || r->source!=SentinelStreamClient::FlowSource::Live)
                    return fail("Invalid or partial bar");
                waitingForClose=true;
            }
            if (profile) {
                const auto error=rows.add(r->bar,budget);
                if (!error.isEmpty()) return fail(error);
            } else totals.add(r->bar);
        }
        if (totals.base>0) out.curve.push_back(totals.point(t,tf));
    }
    out.provisional=waitingForClose;
    if (extend) {
        --budget.buckets;
        extendVwap(out,*s,window,totals);
    }
    if (profile && !rows.levels.empty()) rows.finish(out,from,end);
    else if (!out.curve.empty()) {
        out.message="VWAP "+QString::number(out.curve.back().y(),'g',10);
        if (waitingForClose) out.message+=" (live, waiting for close)";
        else if (out.provisional) out.message+=" (live)";
    } else if (!profile && window.preview && !count) return fail("Waiting for complete live flow");
    else return fail("No traded volume");
    return out;
}
}
