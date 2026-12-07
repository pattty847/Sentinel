#pragma once
#include "CvdSeries.hpp"
#include "../../../core/servermodel/SessionManager.hpp"
#include "../../models/SessionCalendar.hpp"

namespace chart {
inline bool cvdFollowsChartZone(CvdReset reset, int sessionType) {
    return reset == CvdReset::Day || reset == CvdReset::Week ||
        (reset == CvdReset::Session && std::clamp(sessionType, 0, 6) >= 4);
}
// One cursor per fold: resolve a calendar range once per session, not once per
// bar. Named sessions retain the server's fixed UTC opens.
class CvdResetBoundary {
public:
    CvdResetBoundary(CvdReset reset, int sessionType, const QTimeZone& zone)
        : reset_(reset), sessionType_(std::clamp(sessionType, 0, 6)), calendar_(zone) {}
    int64_t at(int64_t time) {
        if (reset_ == CvdReset::Visible) return time;
        if (reset_ == CvdReset::Session && sessionType_ < 4)
            return SessionManager::sessionContaining(time, static_cast<SessionManager::SessionType>(sessionType_)).startMs;
        if (!range_.contains(time)) {
            range_ = calendar_.containing(time, unit());
            // A backend failure must not turn a period reset into a reset on
            // every bar. Retain the former UTC calendar semantics as fallback.
            if (!range_.isValid()) range_ = SessionCalendar(QTimeZone::utc()).containing(time, unit());
        }
        return range_.startMs; // even an unrepresentable UTC date has a stable zero anchor
    }
private:
    SessionCalendar::Unit unit() const {
        if (reset_ == CvdReset::Day) return SessionCalendar::Unit::Day;
        if (reset_ == CvdReset::Week || sessionType_ == 5) return SessionCalendar::Unit::Week;
        return sessionType_ == 6 ? SessionCalendar::Unit::Month : SessionCalendar::Unit::Day;
    }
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
