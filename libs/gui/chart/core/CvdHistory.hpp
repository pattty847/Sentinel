#pragma once
#include "CvdSeries.hpp"
#include "../../../core/servermodel/SessionManager.hpp"
#include "../../models/SessionCalendar.hpp"

namespace chart {
inline bool cvdFollowsChartZone(CvdReset reset, int sessionType) {
    return reset == CvdReset::TpoSession && std::clamp(sessionType, 0, 6) >= 4;
}
// One cursor per fold: resolve a calendar range once per session, not once per
// bar. Named sessions retain the server's fixed UTC opens; utcDay is explicit UTC.
class CvdResetBoundary {
public:
    CvdResetBoundary(CvdReset reset, int sessionType, const QTimeZone& zone)
        : reset_(reset), sessionType_(std::clamp(sessionType, 0, 6)), calendar_(zone) {}
    int64_t at(int64_t time) {
        if (reset_ != CvdReset::TpoSession) return CvdSeries::resetStart(time, reset_, 0);
        if (sessionType_ < 4)
            return SessionManager::sessionContaining(time, static_cast<SessionManager::SessionType>(sessionType_)).startMs;
        if (!range_.contains(time)) {
            const auto unit = sessionType_ == 5 ? SessionCalendar::Unit::Week :
                sessionType_ == 6 ? SessionCalendar::Unit::Month : SessionCalendar::Unit::Day;
            range_ = calendar_.containing(time, unit);
        }
        return range_.isValid() ? range_.startMs : time;
    }
private:
    CvdReset reset_;
    int sessionType_;
    SessionCalendar calendar_;
    SessionCalendar::Range range_;
};
// An optional earlier summary-prefix anchor. The source folds anchor-to-view
// into a scalar; only the composed viewport is retained. Off/visible has no prefix.
inline int64_t cvdHistoryAnchor(int64_t visibleStart, int64_t timeframe, int stripPx,
                               CvdReset reset, int sessionType, const QTimeZone& zone) {
    if (stripPx <= 0 || reset == CvdReset::Visible || visibleStart < 0 || timeframe <= 0) return -1;
    const auto tf = std::max<int64_t>(1000, timeframe);
    return std::max<int64_t>(0, CvdResetBoundary(reset, sessionType, zone).at(visibleStart / tf * tf));
}
} // namespace chart
