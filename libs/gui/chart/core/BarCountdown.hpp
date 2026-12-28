#pragma once
// Time left in the forming bar, QtCore only. The bar's own end is the boundary, never a local
// guess. Two facts must agree before it shows (as heatmap MarketTime): an exchange-timed trade
// inside this bar, not older than kStaleMs, and the local clock, moved forward when a trade
// proves it slow. Otherwise, and at intervals below a minute, nothing shows.
// Off it does no work: no timer, and every notification returns at once.
#include "chart/core/CandleLabelPolicy.hpp"
#include <QString>
#include <cstdint>
#include <functional>
#include <memory>

namespace chart {
class ChartViewController;
namespace bar_countdown {
// One width per timeframe: "MM:SS" to 1h, "HH:MM:SS" to 1d, "Dd HH:MM" beyond.
QString format(int64_t seconds, int64_t timeframeMs);
} // namespace bar_countdown

class ICountdownTimer {
public:
    virtual ~ICountdownTimer() = default;
    virtual bool isActive() const = 0;
    virtual void start(int ms) = 0;
    virtual void stop() = 0;
};

class BarCountdown {
public:
    BarCountdown();
    ~BarCountdown();
    // `changed` runs when text() changed. The controller must outlive this object's use.
    void bind(ChartViewController& view, std::function<void()> changed);
    void setEnabled(bool on);
    bool enabled() const { return enabled_; }
    void refresh();      // a candle, trade, timeframe or symbol change; or the timer
    const QString& text() const { return text_; } // empty: hidden
    // Tests.
    void setClock(std::function<int64_t()> clock) { clock_ = std::move(clock); }
    void setTimer(std::unique_ptr<ICountdownTimer> timer) { timer_ = std::move(timer); }
    uint64_t evaluations() const { return evaluations_; }
    uint64_t changes() const { return changes_; }
private:
    int64_t marketNow();
    void clear();
    void publish(QString text);
    ChartViewController* view_ = nullptr;
    std::function<void()> changed_;
    std::function<int64_t()> clock_;
    std::unique_ptr<ICountdownTimer> timer_;
    bool enabled_ = false;
    QString text_, symbol_;
    int64_t seenMs_ = 0, slowMs_ = 0;
    int64_t shownSeconds_ = 0, shownInterval_ = 0;
    uint64_t evaluations_ = 0, changes_ = 0;
};
} // namespace chart
