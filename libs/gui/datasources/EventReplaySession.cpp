#include "EventReplaySession.hpp"
#include "chart/core/ExecutionAxis.hpp"
#include "SentinelLogging.hpp"
#include <QDateTime>
#include <QTimeZone>
#include <algorithm>

namespace md = sentinel::marketdata;
namespace {
constexpr uint64_t kRevision = 1; // one verified file is one input revision
constexpr size_t kBatch = 4096;
}
static_assert(ExecutionTape::kMaxRows / uint64_t(chart::ExecutionAxis::kCandleSizes[0]) + 2 <
              CandleSeriesBuffer::maxObservedBars);

EventReplaySession::EventReplaySession(std::shared_ptr<const ExecutionTape> tape) : tape_(std::move(tape)) {
    batch_.reserve(kBatch);
}

CandleSeriesBuffer::CandleBar EventReplaySession::bar(const md::EventCandle& candle) const {
    CandleSeriesBuffer::CandleBar out;
    out.timeStartMs = chart::ExecutionAxis::slotStart(candle.firstOrdinal, candleSize_);
    out.timeEndMs = out.timeStartMs + chart::ExecutionAxis::interval(candleSize_);
    out.open = tape_->price(candle.open);
    out.high = tape_->price(candle.high);
    out.low = tape_->price(candle.low);
    out.close = tape_->price(candle.close);
    out.volume = tape_->quantity(candle.volume);
    out.isClosed = candle.closed;
    out.exchangeMs = candle.firstMs;
    return out;
}

void EventReplaySession::feed(size_t from, size_t to, Bars& out) {
    while (from < to && !failed_) {
        const size_t end = std::min(to, from + kBatch);
        batch_.clear();
        for (size_t i = from; i < end; ++i) batch_.push_back(tape_->at(i));
        const auto result = reducer_->append(kRevision, batch_);
        if (result.error != md::EventCandleReducer::Error::None) {
            sLog_Error("event replay: reducer refused verified input error=" << int(result.error)
                       << " id=" << batch_[result.index].id);
            failed_ = true;
            out.clear();
            return;
        }
        for (const auto& candle : result.closed) {
            if (observe) observe(candle);
            if (!candle.complete()) continue; // cut by the start of the input: never drawn
            ++complete_;
            out.push_back(bar(candle));
        }
        from = end;
    }
}

void EventReplaySession::appendForming(Bars& out) const {
    if (!failed_ && reducer_ && reducer_->forming() && !reducer_->forming()->leftClipped)
        out.push_back(bar(*reducer_->forming()));
}

EventReplaySession::Bars EventReplaySession::select(int64_t candleSize) {
    Bars out;
    candleSize_ = candleSize;
    complete_ = 0;
    failed_ = false;
    reducer_ = md::EventCandleReducer::create({md::EventCandleRule::Kind::Ticks, candleSize}, kRevision, tape_->origin());
    if (!reducer_) {
        failed_ = true;
        return out;
    }
    out.reserve(arrived_ / size_t(candleSize) + 2);
    feed(0, arrived_, out);
    appendForming(out);
    return out;
}

EventReplaySession::Bars EventReplaySession::advanceTo(int64_t clockMs) {
    Bars out;
    size_t next = arrived_;
    while (next < tape_->size() && tape_->exchangeMs(next) <= clockMs) ++next;
    if (next == arrived_) return out;
    const size_t from = std::exchange(arrived_, next);
    if (!reducer_ || failed_) return out;
    feed(from, next, out);
    appendForming(out);
    return out;
}

EventReplayStatus EventReplaySession::status() const {
    EventReplayStatus out;
    out.candleSize = candleSize_;
    out.completeCandles = complete_;
    if (reducer_ && reducer_->forming()) {
        out.formingCount = reducer_->forming()->count;
        out.formingClipped = reducer_->forming()->leftClipped;
    }
    if (arrived_ > 0) out.lastExchangeMs = tape_->exchangeMs(arrived_ - 1);
    out.ended = arrived_ == tape_->size();
    if (out.ended) out.gap = tape_->gap();
    using Trust = EventReplayStatus::Trust;
    out.trust = failed_ ? Trust::Failed : out.gap ? Trust::Gap : complete_ ? Trust::Verified : Trust::Provisional;
    return out;
}

QString EventReplayStatus::text() const {
    if (trust == Trust::Failed) return QStringLiteral("Offline replay refused: the input is inconsistent");
    QStringList parts{QStringLiteral("Offline replay")};
    if (lastExchangeMs > 0)
        parts << QDateTime::fromMSecsSinceEpoch(lastExchangeMs, QTimeZone::UTC).toString("yyyy-MM-dd HH:mm:ss 'UTC'");
    if (trust == Trust::Gap)
        parts << QStringLiteral("GAP: executions %1 to %2 are missing. Replay stopped, the last candle is incomplete")
                     .arg(gap->afterId + 1).arg(gap->nextId - 1);
    else if (trust == Trust::Provisional)
        parts << QStringLiteral("PROVISIONAL: no complete candle yet");
    else
        parts << QStringLiteral("Closed candles verified");
    parts << QStringLiteral("experimental rank origin");
    if (formingCount > 0 && !formingClipped)
        parts << QStringLiteral("forming %1/%2").arg(formingCount).arg(candleSize);
    if (ended && !gap) parts << QStringLiteral("end of input");
    return parts.join(QStringLiteral(" · "));
}
