#include "EventCandleReducer.hpp"
#include <algorithm>
#include <limits>
#include <utility>

namespace sentinel::marketdata {
namespace {
bool sameFields(const EventExecution& a, const EventExecution& b) {
    return a.ordinal == b.ordinal && a.exchangeMs == b.exchangeMs && a.price == b.price &&
           a.size == b.size && a.side == b.side;
}
EventCandle start(const EventExecution& e, const EventCandleRule& rule) {
    EventCandle bar;
    bar.firstId = e.id;
    bar.firstOrdinal = e.ordinal;
    bar.firstMs = bar.minMs = bar.maxMs = e.exchangeMs;
    bar.open = bar.high = bar.low = e.price;
    bar.leftClipped = rule.kind == EventCandleRule::Kind::Ticks && e.ordinal % uint64_t(rule.threshold) != 0;
    return bar;
}
void fold(EventCandle& bar, const EventExecution& e) {
    bar.lastId = e.id;
    bar.lastMs = e.exchangeMs;
    bar.minMs = std::min(bar.minMs, e.exchangeMs);
    bar.maxMs = std::max(bar.maxMs, e.exchangeMs);
    bar.high = std::max(bar.high, e.price);
    bar.low = std::min(bar.low, e.price);
    bar.close = e.price;
    ++bar.count;
    bar.volume += e.size;
    (e.side == flow::Side::Buy ? bar.buy : e.side == flow::Side::Sell ? bar.sell : bar.unknown) += e.size;
    bar.notional.add(uint64_t(e.price), uint64_t(e.size));
    if (e.size > bar.maxFill) { bar.maxFill = e.size; bar.maxFillId = e.id; }
}
} // namespace

void EventNotional::add(uint64_t price, uint64_t size) {
    constexpr uint64_t mask = 0xffffffff;
    const uint64_t a = price >> 32, b = price & mask, c = size >> 32, d = size & mask;
    const uint64_t bottom = b * d;
    const uint64_t middle = a * d + (bottom >> 32); // at most (2^32-1)^2 + 2^32-1: no wrap
    const uint64_t cross = b * c + (middle & mask);
    const uint64_t product = (cross << 32) | (bottom & mask);
    low += product;
    high += a * c + (middle >> 32) + (cross >> 32) + (low < product);
}
double EventNotional::value() const { return double(high) * 0x1p64 + double(low); }

std::optional<double> EventCandle::executionsPerSecond() const {
    const auto ms = durationMs();
    if (!ms) return {};
    return double(count) * 1000.0 / double(ms);
}

EventCandleReducer::EventCandleReducer(EventCandleRule rule, uint64_t revision, Origin origin)
    : rule_(rule), revision_(revision), firstId_(origin.firstId) { state_.nextOrdinal = origin.ordinal; }

std::optional<EventCandleReducer> EventCandleReducer::create(EventCandleRule rule, uint64_t revision, Origin origin) {
    switch (rule.kind) {
    case EventCandleRule::Kind::Ticks:
        if (rule.threshold < EventCandleRule::MinTicks) return {};
        break;
    case EventCandleRule::Kind::Volume:
        if (rule.threshold <= 0 || !origin.volumeBarStart) return {};
        break;
    default: return {};
    }
    return EventCandleReducer(rule, revision, origin);
}

EventCandleReducer::Error EventCandleReducer::check(const State& state, const EventExecution& e) const {
    if (e.price <= 0 || e.size <= 0 || e.exchangeMs < 0 || uint8_t(e.side) > uint8_t(flow::Side::Sell))
        return Error::Invalid;
    if (const auto& last = state.last) {
        if (e.id == last->id) return sameFields(e, *last) ? Error::Duplicate : Error::Conflict;
        if (e.id < last->id) return Error::OutOfOrder;
        if (e.id - last->id > 1 && !e.idGapProvenEmpty) return Error::UnresolvedGap;
    } else if (e.id != firstId_) {
        return e.id < firstId_ ? Error::OutOfOrder : Error::MissingPrefix;
    }
    if (e.ordinal != state.nextOrdinal) return Error::OrdinalMismatch;
    if (e.ordinal == std::numeric_limits<uint64_t>::max()) return Error::Overflow;
    // Every side total is bounded by volume. The notional sum is then below 2^126.
    if (state.forming && e.size > std::numeric_limits<int64_t>::max() - state.forming->volume)
        return Error::Overflow;
    return Error::None;
}

EventCandleReducer::Result EventCandleReducer::append(uint64_t revision, std::span<const EventExecution> input) {
    Result result;
    if (revision != revision_) { result.error = Error::WrongRevision; return result; }
    auto next = state_;
    for (size_t i = 0; i < input.size(); ++i) {
        const auto& e = input[i];
        if (const auto error = check(next, e); error != Error::None) return {error, i, {}};
        if (!next.forming) next.forming = start(e, rule_);
        fold(*next.forming, e);
        next.last = e;
        ++next.nextOrdinal;
        // Tick bars end on the global rank grid, so a clipped first bar ends there too.
        const bool closes = rule_.kind == EventCandleRule::Kind::Ticks
            ? next.nextOrdinal % uint64_t(rule_.threshold) == 0
            : next.forming->volume >= rule_.threshold; // the whole crossing fill, no carry
        if (!closes) continue;
        next.forming->closed = true;
        result.closed.push_back(*next.forming);
        next.forming.reset();
    }
    state_ = next;
    return result;
}

std::optional<uint64_t> EventCandleReducer::lastId() const {
    if (!state_.last) return {};
    return state_.last->id;
}

std::optional<EventCandleReducer> EventCandleReducer::rebased(uint64_t revision, uint64_t firstChangedId) const {
    if (revision <= revision_ || firstChangedId <= lastId().value_or(firstId_)) return {};
    auto copy = *this;
    copy.revision_ = revision;
    return copy;
}

} // namespace sentinel::marketdata
