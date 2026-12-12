#include "ExecutionEvent.hpp"
#include <charconv>
#include <cmath>
#include <optional>
#include <stdexcept>

namespace sentinel::flow::events {
namespace {
std::optional<uint64_t> numericId(const std::string& id) {
    uint64_t value = 0;
    const auto result = std::from_chars(id.data(), id.data() + id.size(), value);
    if (result.ec != std::errc{} || result.ptr != id.data() + id.size()) return {};
    return value;
}
}
bool less(const ExecutionEvent& a, const ExecutionEvent& b) {
    if (a.exchangeMs != b.exchangeMs) return a.exchangeMs < b.exchangeMs;
    const auto ai = numericId(a.id), bi = numericId(b.id);
    if (ai.has_value() != bi.has_value()) return ai.has_value();
    if (ai && *ai != *bi) return *ai < *bi;
    return a.id < b.id;
}
void validateHourKey(int64_t startMs) {
    // Full Unix ns must fit int64, including the final ns of the hour.
    if (startMs < 0 || startMs % HourMs || startMs > INT64_MAX / 1'000'000 - HourMs)
        throw std::invalid_argument("execution event hour");
}
void validateCoverage(const Coverage& coverage) {
    for (auto status : coverage)
        if (status != chunks::Status::Complete && status != chunks::Status::Partial &&
            status != chunks::Status::Unrecorded)
            throw std::invalid_argument("execution event coverage");
}
void validateEvent(const ExecutionEvent& e, int64_t startMs, const Coverage& coverage) {
    if (e.exchangeMs < startMs || e.exchangeMs >= startMs + HourMs ||
        e.exchangeNs < 0 || e.exchangeNs / 1'000'000 != e.exchangeMs ||
        !std::isfinite(e.price) || e.price <= 0 || !std::isfinite(e.size) || e.size <= 0 ||
        uint8_t(e.side) > uint8_t(Side::Sell))
        throw std::invalid_argument("execution event fields");
    if (coverage[size_t((e.exchangeMs - startMs) / MinuteMs)] == chunks::Status::Unrecorded)
        throw std::invalid_argument("execution event in unrecorded minute");
}
} // namespace sentinel::flow::events
