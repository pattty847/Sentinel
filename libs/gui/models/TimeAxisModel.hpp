#pragma once
#include "AxisModel.hpp"
#include "DisplayTime.hpp"
#include "chart/core/ExecutionAxis.hpp"
#include <QPointer>
#include <optional>

namespace chart { class ChartViewController; }

/**
 * TimeAxisModel - Calculates nice time tick marks
 * 
 * Specializes AxisModel for time data. Calculates "nice" time steps
 * like 1s, 5s, 15s, 30s, 1min, 5min, etc. and formats labels with
 * appropriate precision.
 *
 * Labels and the grid's boundaries follow the chart's display time zone
 * (DisplayTime): a 1h tick lands on an hour in the chosen zone and a 1d tick on a
 * local midnight. A zone change re-labels at once.
 *
 * Above one day the steps are calendar periods (2 days, 1 and 2 weeks, 1 and 3
 * months, 1 to 100 years) on local midnights of the display zone, chosen as the
 * smallest that keeps ticks at least the label gap apart, held in a band around
 * each switch point. Ticks never exceed the model's label capacity: a step that
 * would make more takes the next larger step (years continue 200, 500, 1000 ...),
 * so the axis is never cut to its leftmost ticks; a step with no tick on screen
 * (or one, for a calendar step) takes a smaller one. A calendar axis names its
 * year at least once, on the first label when no other label has it.
 * 
 * A 1D stock chart that skips weekends is labelled with New York dates in any display zone, by the
 * same calendar steps from one day up. A weekend has no tick; a month or year that begins on one is
 * labelled at its first weekday.
 *
 * When the chart's axis counts executions (tick candles), labels sit at candle starts
 * and name the exchange time of the candle's first execution. Nothing is labelled where
 * no candle exists, so the space after the newest candle never reads as a future time.
 *
 * Uses TradingView-style adaptive formatting:
 * - Minimal labels (just numbers when context is clear)
 * - Context labels at boundaries (day/month/year changes)
 */
class TimeAxisModel : public AxisModel {
    Q_OBJECT
    // Logical px at the plot's right end where the axis draws no label (the corner buttons).
    Q_PROPERTY(double coveredRightPx READ coveredRightPx WRITE setCoveredRightPx NOTIFY coveredRightPxChanged)

public:
    explicit TimeAxisModel(QObject* parent = nullptr);

    // AxisModel interface
    void recalculateTicks() override;
    double coveredRightPx() const { return m_coveredRightPx; }
    void setCoveredRightPx(double px);

signals:
    void coveredRightPxChanged();

protected:
    void calculateTicks() override;
    QString formatLabel(double value) const override;
    double getViewportStart() const override;
    double getViewportEnd() const override;
    double valueToScreenPosition(double value) const override;
    
private:
    struct TimeStep {
        qint64 milliseconds;
        QString description;
        
        TimeStep(qint64 ms, const QString& desc) : milliseconds(ms), description(desc) {}
    };
    
    // A calendar step (above one day): its nominal length selects and identifies it.
    struct CalendarStep {
        qint64 nominalMs;
        DisplayTime::Calendar unit;
        int count;
    };
    static std::optional<CalendarStep> calendarStep(qint64 stepMs);
    static qint64 largerStep(qint64 stepMs);
    static qint64 smallerStep(qint64 stepMs);
    static qint64 nextTick(qint64 afterMs, qint64 stepMs);
    int countTicks(qint64 stepMs, qint64 timeStart, qint64 timeEnd) const;
    qint64 fitStep(qint64 step, qint64 timeStart, qint64 timeEnd, int targetTicks) const;
    qint64 calculateNiceTimeStep(qint64 rangeMs, int targetTicks) const;
    QString formatTimeLabel(qint64 timestampMs, qint64 stepMs) const;
    // `previous` is the label's left neighbour (null: none).
    static QString formatCalendarLabel(QDate date, QDate previous, const CalendarStep& step,
                                       bool withYear, bool* hasYear);
    bool updateEffectiveViewport();
    void bindChart();
    int targetTicks() const;
    const chart::WeekdayAxis* weekdays() const; // null: elapsed time
    bool labelDrawn(double x, const QString& label) const;
    void addExecutionTicks();
    void addWeekdayTicks(const chart::WeekdayAxis& axis);
    // Calls draw(date, x) for the step's ticks on screen, left to right.
    template <class Draw> void forEachWeekdayTick(const CalendarStep& step, Draw&& draw) const;
    CalendarStep weekdayStep(double dayPx, int targetTicks);
    
    // Predefined nice time steps
    static const std::vector<TimeStep> TIME_STEPS;
    static const std::vector<CalendarStep> CALENDAR_STEPS;

    double m_effectiveStart = 0.0;
    double m_effectiveEnd = 0.0;
    double m_effectiveOffsetPx = 0.0;
    double m_effectiveSpanPx = 0.0;
    bool m_effectiveViewportValid = false;
    qint64 m_lastNiceStepMs = 0;
    double m_coveredRightPx = 0.0;
    QPointer<chart::ChartViewController> m_chart; // null without a chart (tests, detached)
    chart::ExecutionClock m_executions;
};
