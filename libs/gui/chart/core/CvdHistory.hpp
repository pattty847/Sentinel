#pragma once
#include "CvdSeries.hpp"
#include "../../models/SessionCalendar.hpp"
#include <vector>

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
    // Reset boundaries strictly inside (t0, t1), in order.
    std::vector<int64_t> inside(int64_t t0, int64_t t1) {
        std::vector<int64_t> out;
        if (reset_ == CvdReset::Visible || at(t0) == kNoReset) return out;
        for (auto range = range_; range.isValid() && range.endMs < t1;
             range = calendar_.containing(range.endMs, unit()))
            out.push_back(range.endMs);
        return out;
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
    const auto start = CvdResetBoundary(reset, session, zone, std::move(cities)).at(visibleStart / tf * tf);
    return start == CvdResetBoundary::kNoReset ? -1 : std::max<int64_t>(0, start);
}
// Bars up to this long split at a reset inside them; longer bars hold several sessions and
// keep bar-level resets.
inline constexpr int64_t kCvdSplitMaxTimeframeMs = 4 * 3'600'000;
inline constexpr size_t kCvdMaxSplits = 256; // below the flow planner's kMaxFlowSplits
// Reset boundaries that fall inside chart bars: the anchor when it is off the bar grid, then
// those in [from - one screen, to + one screen), or only those in [from, to) when the padded
// set is over kCvdMaxSplits. The flow composer reports each split bar's delta before the
// boundary, so the CVD period starts at the boundary minute (CvdFeed::build).
inline std::vector<int64_t> cvdHistorySplits(int64_t from, int64_t to, int64_t timeframe, int stripPx,
                                             CvdReset reset, SessionCalendar::Unit session, const QTimeZone& zone,
                                             int64_t anchor = -1) {
    const auto tf = std::max<int64_t>(1000, timeframe);
    if (stripPx <= 0 || reset == CvdReset::Visible || from < 0 || to <= from || tf > kCvdSplitMaxTimeframeMs) return {};
    const auto collect = [&](int64_t lo, int64_t hi) {
        std::vector<int64_t> out;
        if (anchor >= 0 && anchor % tf && anchor < lo) out.push_back(anchor);
        for (const auto t : CvdResetBoundary(reset, session, zone).inside(lo - 1, hi))
            if (t >= lo && t % tf) out.push_back(t);
        return out;
    };
    const auto pad = to - from + tf;
    auto out = collect(std::max<int64_t>(0, from - pad), to + pad);
    if (out.size() > kCvdMaxSplits) {
        out = collect(from, to);
        out.resize(std::min(out.size(), kCvdMaxSplits));
    }
    return out;
}
} // namespace chart
