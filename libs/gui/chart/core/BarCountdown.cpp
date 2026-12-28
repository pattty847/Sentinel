#include "chart/core/BarCountdown.hpp"
#include "chart/core/ChartViewController.hpp"
#include "models/ChartInstrument.hpp"
#include <QDateTime>
#include <QTimer>
#include <algorithm>

namespace chart {
namespace bar_countdown {
QString format(int64_t s, int64_t tf) {
    const auto two = [](int64_t v) { return QString::number(v).rightJustified(2, u'0'); };
    if (tf <= 3'600'000) return two(s / 60) + u':' + two(s % 60);
    if (tf <= 86'400'000) return two(s / 3600) + u':' + two(s / 60 % 60) + u':' + two(s % 60);
    return QString::number(s / 86400).rightJustified(tf >= 864'000'000 ? 2 : 1, u' ') + QStringLiteral("d ") +
           two(s / 3600 % 24) + u':' + two(s / 60 % 60);
}
} // namespace bar_countdown

namespace {
class SecondTimer final : public ICountdownTimer {
public:
    explicit SecondTimer(std::function<void()> timeout) {
        timer_.setSingleShot(true);
        timer_.setTimerType(Qt::PreciseTimer); // a coarse one may fire early and wake twice a second
        QObject::connect(&timer_, &QTimer::timeout, &timer_, std::move(timeout));
    }
    bool isActive() const override { return timer_.isActive(); }
    void start(int ms) override { timer_.start(ms); }
    void stop() override { timer_.stop(); }
private:
    QTimer timer_;
};
} // namespace

BarCountdown::BarCountdown()
    : clock_([] { return QDateTime::currentMSecsSinceEpoch(); }) {}
BarCountdown::~BarCountdown() = default;

void BarCountdown::bind(ChartViewController& view, std::function<void()> changed) {
    view_ = &view;
    changed_ = std::move(changed);
}

void BarCountdown::setEnabled(bool on) {
    if (enabled_ == on) return;
    enabled_ = on;
    seenMs_ = slowMs_ = 0;
    if (on) return refresh();
    clear();
}

void BarCountdown::clear() {
    if (timer_ && timer_->isActive()) timer_->stop();
    shownSeconds_ = 0;
    publish({});
}

// The local clock, moved forward by the largest lead a trade of this symbol showed over it.
int64_t BarCountdown::marketNow() {
    const auto& session = view_->session();
    const int64_t local = clock_();
    if (symbol_ != session.symbol) {
        symbol_ = session.symbol;
        seenMs_ = slowMs_ = 0;
    }
    if (session.lastTradeMs != seenMs_) {
        seenMs_ = session.lastTradeMs;
        slowMs_ = std::max(slowMs_, seenMs_ - local);
    }
    return local + slowMs_;
}

void BarCountdown::refresh() {
    if (!enabled_ || !view_) return;
    ++evaluations_;
    const auto& session = view_->session();
    if (session.timeframeMs < bar_countdown::kFinestMs || instrument::candlesOnly(session.symbol)) return clear();
    const auto* candles = view_->priceFitter().candleSource();
    bar_countdown::Inputs in;
    in.nowMs = marketNow();
    in.seenMs = seenMs_;
    in.timeframeMs = session.timeframeMs;
    in.clockAxis = true;
    CandleBar newest;
    in.live = candles && candles->available() && candles->live(session.symbol, session.timeframeMs) &&
              candles->newestBar(session.symbol, session.timeframeMs, newest);
    in.bar = CandleWindow::from(newest);
    const int64_t left = bar_countdown::secondsLeft(in);
    if (left <= 0) return clear();
    if (!timer_) timer_ = std::make_unique<SecondTimer>([this] { refresh(); });
    // Wake when the shown second ends; also what notices a dropped stream or a late trade.
    if (!timer_->isActive()) timer_->start(int(std::max<int64_t>(1, in.bar.timeEndMs - in.nowMs - (left - 1) * 1000)));
    if (left == shownSeconds_ && in.timeframeMs == shownInterval_) return;
    shownSeconds_ = left;
    shownInterval_ = in.timeframeMs;
    publish(bar_countdown::format(left, in.timeframeMs));
}

void BarCountdown::publish(QString text) {
    if (text == text_) return;
    text_ = std::move(text);
    ++changes_;
    if (changed_) changed_();
}
} // namespace chart
