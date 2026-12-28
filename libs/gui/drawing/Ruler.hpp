#pragma once
#include <cmath>
#include <cstdio>
#include <optional>

namespace chart {
struct Measurement {
    double price;
    std::optional<double> percent;
    double elapsedMs;
};

inline std::optional<Measurement> measureMove(double firstMs,double firstPrice,double lastMs,double lastPrice) {
    const double delta=lastPrice-firstPrice;
    const double time=lastMs-firstMs;
    if (!std::isfinite(delta) || !std::isfinite(time)) return {};
    Measurement value{delta,{},time};
    if (firstPrice!=0.) {
        const double percent=100.*(delta/firstPrice);
        if (std::isfinite(percent)) value.percent=percent;
    }
    return value;
}

// Signed. Whole days appear once the span reaches two of them.
inline void formatElapsed(double elapsedMs,char (&duration)[40]) {
    const double ms=std::abs(elapsedMs);
    const char* sign=elapsedMs<0 ? "-" : "";
    if (!std::isfinite(ms)) std::snprintf(duration,sizeof duration,"n/a");
    else if (ms<1000) std::snprintf(duration,sizeof duration,"%s%.0f ms",sign,ms);
    else if (ms<59500) std::snprintf(duration,sizeof duration,"%s%.3g s",sign,ms/1000.);
    else {
        const double seconds=std::round(ms/1000.);
        const double minutes=std::floor(seconds/60.), hours=std::floor(minutes/60.);
        if (minutes<60) std::snprintf(duration,sizeof duration,"%s%.0fm %02.0fs",sign,minutes,std::fmod(seconds,60.));
        else if (hours<48) std::snprintf(duration,sizeof duration,"%s%.0fh %02.0fm %02.0fs",sign,hours,
                                         std::fmod(minutes,60.),std::fmod(seconds,60.));
        else std::snprintf(duration,sizeof duration,"%s%.0fd %02.0fh",sign,std::floor(hours/24.),std::fmod(hours,24.));
    }
}
} // namespace chart
