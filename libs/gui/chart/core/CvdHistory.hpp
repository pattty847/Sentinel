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
    // The period id of a fold with no usable calendar: the whole series is one period.
    static constexpr int64_t kNoReset = std::numeric_limits<int64_t>::min() + 1; // never a fold's start state
    CvdResetBoundary(CvdReset reset, SessionCalendar::Unit session, const QTimeZone& zone,
                     SessionCalendar::Cities cities = SessionCalendar::Cities::standard())
        : reset_(reset), session_(session), calendar_(zone, std::move(cities)) {}
    int64_t at(int64_t time) {
        if (reset_ == CvdReset::Visible) return time;
        if (unavailable_) return kNoReset;
        if (!range_.contains(time)) {
            range_ = calendar_.containing(time, unit());
            if (!range_.isValid() && unit() == SessionCalendar::Unit::Sessions) {
                // Missing city zones: the profile reports its calendar unavailable, and CVD does
                // not invent another calendar. No reset at all; the feed labels it.
                unavailable_ = true;
                return kNoReset;
            }
            // A backend failure must not turn a period reset into a reset on
            // every bar. Retain the former UTC calendar semantics as fallback.
            if (!range_.isValid()) range_ = SessionCalendar(QTimeZone::utc()).containing(time, unit());
        }
        return range_.startMs; // even an unrepresentable UTC date has a stable zero anchor
    }
    // The period of the chart bar [start, start + tf). Calendar periods: the one its start is
    // in. Trading sessions: the session holding the bar's last millisecond, begun at the bar
    // that contains its start, so a bar holding a session start counts wholly to that session.
    int64_t bar(int64_t start, int64_t tf) {
        if (!(reset_ == CvdReset::Session && session_ == SessionCalendar::Unit::Sessions)) return at(start);
        const auto period = at(start + tf - 1);
        return period == kNoReset ? period : period / tf * tf;
    }
    // The period of a history prefix that ends at `through`, a bar edge.
    int64_t prefix(int64_t through, int64_t tf) {
        if (!(reset_ == CvdReset::Session && session_ == SessionCalendar::Unit::Sessions)) return at(through - 1);
        return bar(through - tf, tf);
    }
    bool unavailable() const { return unavailable_; }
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
    bool unavailable_ = false;
};
// An optional earlier summary-prefix anchor. The source folds anchor-to-view
// into a scalar; only the composed viewport is retained. Off/visible has no prefix,
// and neither has a session reset whose city zones are missing.
inline int64_t cvdHistoryAnchor(int64_t visibleStart, int64_t timeframe, int stripPx,
                               CvdReset reset, SessionCalendar::Unit session, const QTimeZone& zone,
                               SessionCalendar::Cities cities = SessionCalendar::Cities::standard()) {
    if (stripPx <= 0 || reset == CvdReset::Visible || visibleStart < 0 || timeframe <= 0) return -1;
    const auto tf = std::max<int64_t>(1000, timeframe);
    const auto start = CvdResetBoundary(reset, session, zone, std::move(cities)).bar(visibleStart / tf * tf, tf);
    return start == CvdResetBoundary::kNoReset ? -1 : std::max<int64_t>(0, start);
}
} // namespace chart
