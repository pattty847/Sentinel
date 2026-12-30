#pragma once
#include <cstdint>
#include <QString>

namespace chart {
class ChartViewController;
class WeekdayAxis;

// Which time axis the stored view counts in: New York weekdays on a 1D stock chart whose candles all
// lie on one, elapsed time everywhere else. One odd candle (a weekend date, a start off midnight, a
// year outside the axis) puts the whole series back on elapsed time, where it is drawn as it is.
//
// The axis and the view change together, after a zoom glide has landed and a drag has committed, so
// no camera ms of one axis is ever read on the other. A symbol or interval is left on elapsed time.
class TimeAxisPolicy {
public:
    explicit TimeAxisPolicy(ChartViewController& controller) : controller_(controller) {}
    // The saved chart setting (skipStockWeekends).
    void setSkipWeekends(bool on);
    // A daily stock chart: the only one the setting affects.
    bool dailyStock() const;
    // Before the symbol or interval changes, and once the new one is selected. Both keep the
    // columns' width and the view's end.
    void leave();
    void enter();
    // The series or its source changed. The view keeps its dates.
    void candlesDirty(const QString& symbol, int64_t timeframeMs);
    void refresh();
private:
    enum class Keep { Dates, Columns };
    const WeekdayAxis* wanted() const;
    void use(const WeekdayAxis* next, Keep keep);
    ChartViewController& controller_;
    bool skipWeekends_ = true;
};
} // namespace chart
