#include "drawing/DrawingStudies.hpp"
#include <algorithm>
#include <cmath>
#include <limits>

namespace chart {
namespace {
using Series=FlowSeriesBuffer::Series;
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
    if (tf<1000 || tf>86400000 || now<=0 || !std::isfinite(right) || right<=0 ||
        !(a>=0 && z>=0 && a<now && z<now)) return fail("Invalid or future anchor");
    const auto from=int64_t(std::min(a,z))/tf*tf;
    const auto closed=now/tf*tf;
    if (profile && std::max(a,z)>=closed) return fail("Range includes open bucket");
    const auto end=profile ? int64_t(std::max(a,z))/tf*tf+tf : int64_t(std::min(right,double(now)))/tf*tf;
    out.through=end;
    if (end<=from) return fail("No closed buckets");
    const auto count=size_t((end-from)/tf);
    if (count>FlowSeriesBuffer::kMaxBuckets) return fail("Range exceeds study limit");
    if (count>budget.buckets) return fail("Chart study budget reached");
    if (!s || s->coverage.empty()) return fail(profile ? "Footprint rows needed" : "Flow unavailable");
    budget.buckets-=count;
    double base=0,quote=0;
    ProfileRows rows;
    for (auto t=from;t<end;t+=tf) {
        if (!covered(*s,t,tf)) return fail("Incomplete flow coverage");
        const auto it=s->bars.find(t);
        if (it!=s->bars.end()) {
            const auto& b=it->second.bar;
            if (!it->second.complete || b.startMs!=t || b.timeframeMs!=tf || b.priceScale<=0 ||
                b.baseScale<=0 || b.quoteScale<=0 || b.baseVolume<=0 || b.quoteVolume<0 || !b.count)
                return fail("Invalid or partial bar");
            if (profile) {
                const auto error=rows.add(b,budget);
                if (!error.isEmpty()) return fail(error);
            } else {
                base+=double(b.baseVolume)/b.baseScale;
                quote+=double(b.quoteVolume)/b.quoteScale;
            }
        }
        if (base>0) out.curve.emplace_back(t+tf*.5,quote/base);
    }
    if (profile && !rows.levels.empty()) rows.finish(out,from,end);
    else if (!out.curve.empty()) out.message="VWAP "+QString::number(out.curve.back().y(),'g',10);
    else return fail("No traded volume");
    return out;
}
}
