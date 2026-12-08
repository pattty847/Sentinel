#pragma once
#include "CvdSeries.hpp"
#include "../../models/SessionCalendar.hpp"

namespace chart {
// Every period reset is a calendar period in the chart zone; only Visible is not.
inline bool cvdFollowsChartZone(CvdReset reset) { return reset != CvdReset::Visible; }
// One cursor per fold: resolve a calendar range once per period, not once per
// bar. The Session reset uses the profile's session unit (day, week, month or the
// trading sessions).
class CvdResetBoundary {
public:
    CvdResetBoundary(CvdReset reset, SessionCalendar::Unit session, const QTimeZone& zone)
        : reset_(reset), session_(session), calendar_(zone) {}
    int64_t at(int64_t time) {
        if (reset_ == CvdReset::Visible) return time;
        if (!range_.contains(time)) {
            range_ = calendar_.containing(time, unit());
            // A backend failure must not turn a period reset into a reset on every bar.
            // Retain the former UTC calendar semantics as fallback (UTC days when the
            // trading sessions' city zones are missing).
            if (!range_.isValid()) {
                const auto fallback = unit() == SessionCalendar::Unit::Sessions ? SessionCalendar::Unit::Day : unit();
                range_ = SessionCalendar(QTimeZone::utc()).containing(time, fallback);
            }
        }
        return range_.startMs; // even an unrepresentable UTC date has a stable zero anchor
    }
private:
    SessionCalendar::Unit unit() const {
        if (reset_ == CvdReset::Day) return SessionCalendar::Unit::Day;
        if (reset_ == CvdReset::Week) return SessionCalendar::Unit::Week;
        return session_;
    }
    CvdReset reset_;
    SessionCalendar::Unit session_;
    SessionCalendar calendar_;
    SessionCalendar::Range range_;
};
// An optional earlier summary-prefix anchor. The source folds anchor-to-view
// into a scalar; only the composed viewport is retained. Off/visible has no prefix.
inline int64_t cvdHistoryAnchor(int64_t visibleStart, int64_t timeframe, int stripPx,
                               CvdReset reset, SessionCalendar::Unit session, const QTimeZone& zone) {
    if (stripPx <= 0 || reset == CvdReset::Visible || visibleStart < 0 || timeframe <= 0) return -1;
    const auto tf = std::max<int64_t>(1000, timeframe);
    return std::max<int64_t>(0, CvdResetBoundary(reset, session, zone).at(visibleStart / tf * tf));
}
} // namespace chart
