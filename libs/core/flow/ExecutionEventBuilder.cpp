#include "ExecutionEventBuilder.hpp"
#include <algorithm>
#include <stdexcept>

namespace sentinel::flow::events {
Builder::Builder(int64_t startMs, uint32_t sealWindowMs)
    : hour_{startMs, {}, {}}, sealWindowMs_(sealWindowMs) {
    validateHourKey(startMs);
    if (sealWindowMs > HourMs) throw std::invalid_argument("execution event seal window");
}
void Builder::receive(int64_t receiveMs) { watermark_ = std::max(watermark_, receiveMs); }
bool Builder::accepted(const ExecutionEvent& e) {
    if (watermark_ == INT64_MIN) throw std::logic_error("execution event receive before delivery");
    if (e.exchangeMs < hour_.startMs || e.exchangeMs >= hour_.startMs + HourMs) return false;
    if (!e.id.empty() && ids_.contains(e.id)) return false;
    if (watermark_ >= e.exchangeMs / MinuteMs * MinuteMs + MinuteMs + sealWindowMs_) return false;
    validateEvent(e, hour_.startMs, hour_.coverage);
    hour_.events.push_back(e);
    if (!e.id.empty()) ids_.insert(e.id);
    return true;
}
Hour Builder::finish(Coverage coverage) && {
    if (watermark_ < hour_.startMs + HourMs + sealWindowMs_)
        throw std::runtime_error("execution event hour not sealed");
    validateCoverage(coverage);
    hour_.coverage = coverage;
    for (const auto& e : hour_.events) validateEvent(e, hour_.startMs, hour_.coverage);
    std::stable_sort(hour_.events.begin(), hour_.events.end(), less);
    return std::move(hour_);
}
Hour buildHour(int64_t startMs, Coverage coverage, const std::function<void(Builder&)>& scan,
               uint32_t sealWindowMs) {
    Builder builder(startMs, sealWindowMs);
    scan(builder);
    return std::move(builder).finish(coverage);
}
} // namespace sentinel::flow::events
