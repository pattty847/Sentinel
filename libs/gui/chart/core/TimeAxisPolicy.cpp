#include "chart/core/TimeAxisPolicy.hpp"
#include "chart/core/ChartViewController.hpp"
#include "chart/core/PublishedFrame.hpp"
#include "models/ChartInstrument.hpp"
#include "SentinelLogging.hpp"
#include <algorithm>
#include <limits>
#include <tuple>
#include <utility>

namespace chart {
void TimeAxisPolicy::setSkipWeekends(bool on) {
    if (skipWeekends_ == on) return;
    skipWeekends_ = on;
    refresh();
}

bool TimeAxisPolicy::dailyStock() const {
    const auto& session = controller_.session();
    return session.timeframeMs == int64_t(WeekdayAxis::kDayMs) && instrument::calendarBars(session.symbol);
}

// Another selection has no way back to this one's view, also when the axis stays.
void TimeAxisPolicy::leave() {
    origin_.reset();
    use(nullptr, Keep::Columns);
}
void TimeAxisPolicy::enter() {
    origin_.reset();
    use(wanted(), Keep::Columns);
}
void TimeAxisPolicy::refresh() { use(wanted(), Keep::Dates); }

void TimeAxisPolicy::candlesDirty(const QString& symbol, int64_t timeframeMs) {
    const auto& session = controller_.session();
    if (timeframeMs == session.timeframeMs && symbol == session.symbol) refresh();
}

// A stock page replaces the whole series, so the whole series is read again: once per page, never
// per frame. A series that has not arrived yet has no candle that speaks against the axis.
const WeekdayAxis* TimeAxisPolicy::wanted() const {
    if (!skipWeekends_ || !dailyStock()) return nullptr;
    const auto* axis = WeekdayAxis::newYork();
    const auto* candles = controller_.priceFitter().candleSource();
    if (!axis || !candles || !candles->available()) return axis;
    constexpr int64_t kAll = std::numeric_limits<int64_t>::max() / 4;
    const auto& session = controller_.session();
    std::vector<CandleBar> bars;
    candles->visibleBars(session.symbol, session.timeframeMs, -kAll, kAll, bars);
    const bool held = std::all_of(bars.begin(), bars.end(), [axis](const CandleBar& bar) {
        return axis->holdsDay(bar.timeStartMs, bar.timeEndMs);
    });
    return held ? axis : nullptr;
}

void TimeAxisPolicy::use(const WeekdayAxis* next, Keep keep) {
    auto& session = controller_.session();
    if (session.weekdays == next) return;
    controller_.zoomGlide().land();
    controller_.commands().endPanAt(); // a drag commits what it shows, on the axis it was made on
    auto* view = controller_.viewPtr();
    const auto stored = [view] { return Window{view->getVisibleTimeStart(), view->getVisibleTimeEnd()}; };
    const auto left = stored();
    const auto dates = controller_.realWindow(left);
    const int leftColPx = controller_.camera().restCameraNow(false).colPx;
    const auto origin = std::exchange(origin_, std::nullopt);
    session.weekdays = next;
    sLog_Render("time axis=" << (next ? "weekdays" : "elapsed") << " symbol=" << session.symbol
                << " tfMs=" << session.timeframeMs);
    if (view->isTimeWindowValid()) {
        auto [start, end] = axisWindow(next, dates.first, dates.second);
        // Weekends widen the same dates. Following, a view at its widest loses its oldest, not the live edge.
        const double most = view->maxTimeSpanMs();
        if (keep == Keep::Columns) start = end - (left.second - left.first);
        else if (view->isAutoScrollEnabled() && most > 0 && double(end - start) > most) start = end - qint64(most);
        if (keep == Keep::Dates) {
            const bool back = origin && origin->became == left;
            if (back) std::tie(start, end) = origin->view;
            // Before the view moves: the price fit inside that change reads the columns too.
            auto step = published_.step();
            step.colPx = back ? origin->colPx : 0;
            published_.setStep(step);
        }
        controller_.setGpuViewportSelf(start, end, view->getMinPrice(), view->getMaxPrice(), true);
        if (keep == Keep::Dates) origin_ = Origin{left, stored(), leftColPx};
        controller_.syncGpuView();
    }
    emit controller_.timeAxisChanged();
}
} // namespace chart
