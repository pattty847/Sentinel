#pragma once
// Lossless accepted fills, with no storage threshold or sweep/top-N reduction.
// exchangeNs is the full Unix nanosecond timestamp; exchangeMs == exchangeNs /
// 1,000,000. Price and base size retain their IEEE-754 double bits, not rounded
// flow units. Unknown aggressor side is preserved when accepted by flow.
// Ordering is FlowBarBuilder's (ms, numeric uint64 ID before nonnumeric ID,
// numeric value, ID text), deliberately NOT nanosecond order. Equal keys retain
// scan order (notably anonymous fills). Nonempty IDs identify accepted fills;
// conflicting reconnect copies must already have been resolved by the scan.
// Coverage is explicit for all 60 half-open minutes and independent of accepted
// membership, as in flow: an Unrecorded minute can contain accepted fills from
// a later subscribe snapshot. Complete with no events means no accepted fills;
// missing/building/damaged input is never turned into an empty Unrecorded hour.
#include "FlowChunk.hpp"
#include <array>

namespace sentinel::flow::events {
inline constexpr int64_t MinuteMs = 60'000, HourMs = 60 * MinuteMs;
using Coverage = std::array<chunks::Status, 60>;
struct ExecutionEvent {
    std::string id;
    int64_t exchangeMs = 0, exchangeNs = 0;
    double price = 0, size = 0;
    Side side = Side::Unknown;
    bool operator==(const ExecutionEvent&) const = default;
};
struct Hour {
    int64_t startMs = 0;
    Coverage coverage{};
    std::vector<ExecutionEvent> events;
    bool operator==(const Hour&) const = default;
};
bool less(const ExecutionEvent& a, const ExecutionEvent& b);
void validateHourKey(int64_t startMs);
void validateCoverage(const Coverage& coverage);
void validateEvent(const ExecutionEvent& event, int64_t startMs);
} // namespace sentinel::flow::events
