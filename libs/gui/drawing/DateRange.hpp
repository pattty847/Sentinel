#pragma once
// Date and price range policy: what a range reports and where its label sits.
// Standard C++ only. The caller supplies one candle query for the range.
#include "PriceDisplayUnit.hpp"
#include "drawing/Ruler.hpp"
#include <algorithm>
#include <cstdint>
#include <string_view>

namespace chart {
constexpr unsigned kRangeGain=0x66e2ba, kRangeLoss=0xff8578;
constexpr int64_t kRangeMaxBars=20000; // One range never scans more candle slots than this.
inline unsigned rangeColor(double startPrice,double endPrice) {
    return endPrice>=startPrice ? kRangeGain : kRangeLoss;
}

struct RangeStats {
    enum class Bars { Unavailable, Complete, Gap, Partial };
    double price=0, elapsedMs=0;       // End minus start, signed.
    std::optional<double> percent;     // Relative to the start price.
    std::optional<double> ticks;       // |price| in instrument ticks. Empty when the tick is unknown.
    Bars bars=Bars::Unavailable;
    int traded=0, quiet=0, missing=0;  // With trades, present without trades, absent inside loaded history.
    double volume=0;                   // Whole-bar volume of every counted bar.
    int64_t fromMs=0, toMs=0;          // [first counted bar start, last counted bar end)
    bool operator==(const RangeStats&) const = default;
};

struct RangeInput {
    double startMs=0, startPrice=0, endMs=0, endPrice=0;
    double tick=0;            // Instrument price increment, never a heatmap row. 0 means unknown.
    int64_t timeframeMs=0;    // 0 means no candle series for this chart.
    bool sessions=false;      // Calendar bars: closed hours are not gaps.
    int64_t oldestMs=0, newestMs=0; // Loaded series bounds by bar start. 0 means unknown.
};

inline bool rangeQueryAllowed(double firstMs,double lastMs,int64_t timeframeMs,int64_t budget=kRangeMaxBars) {
    const double span=std::abs(lastMs-firstMs);
    return timeframeMs>0 && std::isfinite(span) && span/double(timeframeMs)<double(std::min(budget,kRangeMaxBars));
}

// A bar counts when any part of it lies inside the range, and then it counts whole.
template<class Bars> RangeStats measureRange(const RangeInput& in,const Bars& bars) {
    RangeStats out;
    const auto move=measureMove(in.startMs,in.startPrice,in.endMs,in.endPrice);
    if (!move) return out;
    out.price=move->price;
    out.elapsedMs=move->elapsedMs;
    out.percent=move->percent;
    if (std::isfinite(in.tick) && in.tick>0) {
        const double ticks=std::round(std::abs(out.price)/in.tick);
        if (std::isfinite(ticks)) out.ticks=ticks;
    }
    const double lo=std::min(in.startMs,in.endMs), hi=std::max(in.startMs,in.endMs);
    const auto tf=in.timeframeMs;
    if (tf<=0 || !rangeQueryAllowed(lo,hi,tf)) return out;
    bool open=false;
    int present=0;
    for (const auto& bar:bars) {
        if (double(bar.timeStartMs)>hi || double(bar.timeEndMs)<=lo || bar.timeEndMs<=bar.timeStartMs ||
            !std::isfinite(bar.volume) || bar.volume<0) continue;
        if (!present || bar.timeStartMs<out.fromMs) out.fromMs=bar.timeStartMs;
        if (!present || bar.timeEndMs>out.toMs) out.toMs=bar.timeEndMs;
        ++present;
        open=open || !bar.isClosed;
        if (bar.volume>0) { ++out.traded; out.volume+=bar.volume; }
        else ++out.quiet;
    }
    if (!present && in.oldestMs<=0 && in.newestMs<=0) return out; // Nothing loaded to compare against.
    bool outside=false;
    if (in.sessions) {
        outside=(in.oldestMs>0 && lo<double(in.oldestMs)) || (in.newestMs>0 && hi>=double(in.newestMs+tf));
    } else {
        auto first=int64_t(std::floor(lo/double(tf)))*tf, last=int64_t(std::floor(hi/double(tf)))*tf;
        if (in.oldestMs>0 && first<in.oldestMs) { first=in.oldestMs; outside=true; }
        if (in.newestMs>0 && last>in.newestMs) { last=in.newestMs; outside=true; }
        out.missing=int(std::max<int64_t>(0,(last-first)/tf+1-present));
    }
    out.bars=outside || open ? RangeStats::Bars::Partial
           : out.missing ? RangeStats::Bars::Gap : RangeStats::Bars::Complete;
    return out;
}

struct RangeLabel {
    char line[3][64];
    bool operator==(const RangeLabel& other) const {
        return std::string_view(line[0])==other.line[0] && std::string_view(line[1])==other.line[1] &&
               std::string_view(line[2])==other.line[2];
    }
};

inline void formatCount(double value,char* out,size_t size) {
    char digits[32];
    const int n=std::snprintf(digits,sizeof digits,"%.0f",value);
    size_t used=0;
    for (int i=0;i<n && used+2<size;++i) {
        if (i && (n-i)%3==0) out[used++]=',';
        out[used++]=digits[i];
    }
    out[used]=0;
}

inline void formatVolume(double value,char* out,size_t size) {
    static constexpr struct { double scale; const char* suffix; } units[]{{1e12,"T"},{1e9,"B"},{1e6,"M"},{1e3,"K"}};
    for (const auto& unit:units)
        if (value>=unit.scale) { std::snprintf(out,size,"%.2f%s",value/unit.scale,unit.suffix); return; }
    std::snprintf(out,size,"%.4g",value);
}

// Signed change, percent of the start price and instrument ticks. Then the counted
// bars beside elapsed time. Then volume in the unit the candle series carries.
// Only characters of the chart text atlas: 0xB7 is its middle dot, and a trailing
// plus marks a lower bound.
inline RangeLabel formatRange(const RangeStats& s,sentinel::PriceDisplayUnit unit,double tick,
                              std::string_view volumeUnit) {
    RangeLabel text{};
    char percent[24]="n/a", ticks[40]="ticks n/a", elapsed[40], amount[32];
    const double shown=unit.toDisplay(s.price);
    const double step=unit.toDisplay(tick);
    if (std::isfinite(step) && step>0) {
        const int decimals=std::clamp(int(std::ceil(-std::log10(step)-1e-9)),0,10);
        std::snprintf(amount,sizeof amount,"%+.*f",decimals,std::isfinite(shown) ? shown : s.price);
    } else std::snprintf(amount,sizeof amount,"%+.6g",std::isfinite(shown) ? shown : s.price);
    if (s.percent) std::snprintf(percent,sizeof percent,"%+.2f%%",*s.percent);
    if (s.ticks) {
        char count[32];
        formatCount(*s.ticks,count,sizeof count);
        std::snprintf(ticks,sizeof ticks,"%s ticks",count);
    }
    std::snprintf(text.line[0],sizeof text.line[0],"%s \xB7 %s \xB7 %s",amount,percent,ticks);
    formatElapsed(s.elapsedMs,elapsed);
    const int bars=s.traded+s.quiet;
    using Bars=RangeStats::Bars;
    char note[32]="";
    if (s.bars==Bars::Partial) std::snprintf(note,sizeof note," \xB7 partial");
    else if (s.missing) std::snprintf(note,sizeof note," \xB7 %d missing",s.missing);
    else if (s.quiet) std::snprintf(note,sizeof note," \xB7 %d no trades",s.quiet);
    if (s.bars==Bars::Unavailable) std::snprintf(text.line[1],sizeof text.line[1],"bars n/a \xB7 %s",elapsed);
    else std::snprintf(text.line[1],sizeof text.line[1],"%d%s bar%s%s \xB7 %s",bars,s.bars==Bars::Partial ? "+" : "",
                       bars==1 ? "" : "s",note,elapsed);
    if (s.bars==Bars::Unavailable || !bars) std::snprintf(text.line[2],sizeof text.line[2],"Vol n/a");
    else {
        char volume[24];
        formatVolume(s.volume,volume,sizeof volume);
        std::snprintf(text.line[2],sizeof text.line[2],"Vol %s%s%s%.*s",volume,s.bars==Bars::Complete ? "" : "+",
                      volumeUnit.empty() ? "" : " ",int(std::min<size_t>(volumeUnit.size(),12)),volumeUnit.data());
    }
    return text;
}

struct RangeBox { double left,top,right,bottom; };
struct RangeLabelSpot {
    enum class Where { Above, Below, Inside, Clamped };
    double x,y;
    Where where;
};

// Centered above the range when it fits, then below, then inside. Otherwise
// the label stays at the nearest position inside all four plot edges.
inline RangeLabelSpot placeRangeLabel(RangeBox range,double width,double height,RangeBox plot,double gap=6) {
    constexpr double inset=2;
    const double minX=plot.left+inset, maxX=std::max(minX,plot.right-inset-width);
    const double minY=plot.top+inset, maxY=std::max(minY,plot.bottom-inset-height);
    const double x=std::clamp((range.left+range.right-width)/2,minX,maxX);
    const double above=range.top-gap-height, below=range.bottom+gap;
    if (above>=minY) return {x,std::min(above,maxY),RangeLabelSpot::Where::Above};
    if (below<=maxY) return {x,std::max(below,minY),RangeLabelSpot::Where::Below};
    const double top=std::max(range.top,plot.top), bottom=std::min(range.bottom,plot.bottom);
    const bool fits=bottom-top>=height+2*gap && std::min(range.right,plot.right)-std::max(range.left,plot.left)>=width;
    if (fits) return {x,std::clamp(top+gap,minY,maxY),RangeLabelSpot::Where::Inside};
    return {x,std::clamp(above,minY,maxY),RangeLabelSpot::Where::Clamped};
}
} // namespace chart
