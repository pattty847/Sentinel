#pragma once
#include <cstdint>
#include <optional>
#include <utility>
#include <QString>

namespace chart {
class ChartViewController;
class PublishedFrame;
class WeekdayAxis;

// Which time axis the stored view counts in: New York weekdays on a 1D stock chart whose candles all
// lie on one, elapsed time everywhere else. One odd candle (a weekend date, a start off midnight, a
// year outside the axis) puts the whole series back on elapsed time, where it is drawn as it is.
//
// The axis and the view change together, after a zoom glide has landed and a drag has committed, so
// no camera ms of one axis is ever read on the other. A symbol or interval is left on elapsed time.
class TimeAxisPolicy {
public:
    TimeAxisPolicy(ChartViewController& controller, PublishedFrame& published)
        : controller_(controller), published_(published) {}
    // The saved chart setting (skipStockWeekends).
    void setSkipWeekends(bool on);
    // A daily stock chart: the only one the setting affects.
    bool dailyStock() const;
    // Before the symbol or interval changes, and once the new one is selected. Both keep the
    // columns' width and the view's end.
    void leave();
    void enter();
    // The series or its source changed. The view keeps its dates. Going back to the axis it came
    // from, a view that was not moved in between is exactly the one it was: its window and columns.
    void candlesDirty(const QString& symbol, int64_t timeframeMs);
    void refresh();
private:
    enum class Keep { Dates, Columns };
    using Window = std::pair<qint64, qint64>; // camera ms
    // The view on the axis just left, and what became of it here: only while that still stands does
    // it describe the way back. Whole-pixel columns depend on the ones drawn before them
    // (chart_raster::stepPixels), and one axis' columns say nothing about the other's.
    struct Origin { Window view, became; int colPx; };
    const WeekdayAxis* wanted() const;
    void use(const WeekdayAxis* next, Keep keep);
    ChartViewController& controller_;
    PublishedFrame& published_;
    std::optional<Origin> origin_;
    bool skipWeekends_ = true;
};
} // namespace chart
