#pragma once
// The upper-left chart legend (view.readout): the candle under the pointer, read again when
// the candles, the view, the symbol or the timeframe change under a still pointer. GUI thread.
// It reads the candle the vertical guide stands on: the same pointer on the same camera,
// read again on the same events (CandleHover.hpp).
#include "chart/core/CandleReadout.hpp"
#include "chart/core/Crosshair.hpp"
#include <QObject>

namespace chart {
class ChartViewController;
class CandleReadoutQml : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool active READ active WRITE setActive NOTIFY activeChanged)
    Q_PROPERTY(QString title READ title NOTIFY changed)   // "BTC-USD · 1m"
    Q_PROPERTY(bool hasBar READ hasBar NOTIFY changed)
    Q_PROPERTY(QString prices READ prices NOTIFY changed) // "O 87,420 H 87,485 L 87,391 C 87,462"
    Q_PROPERTY(QString change READ change NOTIFY changed)
    Q_PROPERTY(int direction READ direction NOTIFY changed)
    Q_PROPERTY(QString volume READ volume NOTIFY changed) // "Vol 12.84 BTC"
    Q_PROPERTY(QString note READ note NOTIFY changed)     // why there is no candle under the pointer
    Q_PROPERTY(QString detail READ detail NOTIFY changed) // a 1 BTC group's first and last exchange time
    Q_PROPERTY(QString line READ line NOTIFY changed)     // everything, in the one-row order
public:
    using QObject::QObject;
    void bind(ChartViewController& view);
    void point(const crosshair::Pointer& pointer);
    // The arrow pointer mode: the chart item takes no hover, so the view reports it.
    Q_INVOKABLE void pointAt(double x, double y) { point({true, x, y}); }
    Q_INVOKABLE void leave() { point({}); }
    bool active() const { return active_; }
    void setActive(bool on);
    Q_INVOKABLE void refresh();
    QString title() const { return title_; }
    bool hasBar() const { return state_ == candle_readout::State::Bar; }
    QString prices() const { return prices_; }
    QString change() const { return text_.change; }
    int direction() const { return text_.direction; }
    QString volume() const { return volume_; }
    QString note() const;
    QString detail() const { return candle_readout::volumeTimes(reading_); }
    QString line() const;
    candle_readout::State state() const { return state_; }
    // The chart position under the pointer on the drawn camera. Nothing while it is outside the plot.
    std::optional<double> pointedPosition() const;
    uint64_t reads() const { return reads_; } // tests and cost
signals:
    void activeChanged();
    void changed();
private:
    bool refreshTitle();
    bool shows(const candle_readout::Reading& reading, double tick) const;
    void show(const candle_readout::Reading& reading, double tick);
    bool active_ = false;
    int64_t timeframeMs_ = 0;
    sentinel::PriceDisplayUnit displayUnit_;
    double lastTick_ = 0;
    CandleBar lastBar_;
    candle_readout::Reading reading_; // the group or gap behind the 1 BTC slot
    ChartViewController* view_ = nullptr;
    crosshair::Pointer pointer_;
    candle_readout::State state_ = candle_readout::State::Idle;
    candle_readout::Text text_;
    QString title_, prices_, volume_, symbol_, unit_;
    std::vector<CandleBar> scratch_;
    uint64_t reads_ = 0;
};
} // namespace chart
