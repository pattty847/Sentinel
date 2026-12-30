#pragma once

// An absolute trade ID has the same position at every live width. These
// bounds leave one maximum chart of room beyond a complete 1000-ID block.
#include "../../models/ChartInstrument.hpp"
#include "marketdata/ExecutionRunStore.hpp"
#include <optional>

namespace chart::live_ticks {
using Range = sentinel::marketdata::ExecutionRunStore::IdRange;
inline constexpr uint64_t block = 1000;
inline constexpr uint64_t maxBlocks = 200;
inline constexpr uint64_t unit = instrument::unitsPerTradeId;
inline constexpr uint64_t lastId = ((uint64_t{1} << 53) / (block * unit) - 48'000) * block - 1;

// View is half-open in position units. Demand and anchors are inclusive IDs.
std::optional<Range> visible(double start, double end);
Range pin(Range view, uint64_t anchor);
struct Anchor {
    double position;
    double fraction;
};
Anchor anchor(double start, double end, std::optional<uint64_t> observed);
int64_t endAt(Anchor anchor, int64_t span);
} // namespace chart::live_ticks
