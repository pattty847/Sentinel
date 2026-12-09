#pragma once

#include "ProfileTypes.hpp"
#include "flow/FlowBar.hpp"
#include <span>
#include <stdexcept>
#include <utility>

namespace sentinel::profile {
// Supply every minute explicitly, in order. A null bar is a known empty minute
// in the stated coverage state, never an inferred hole. Unrecorded requires null.
// Partial carries recorded rows from an incompletely recorded, sealed minute.
// Bar pointers are borrowed only during buildSlab; summary-only bars are refused.
struct MinuteInput {
    int64_t startMs = 0;
    MinuteState state = MinuteState::Complete;
    const flow::FlowBar* bar = nullptr;
};

class StraddlingBin : public std::invalid_argument {
public:
    StraddlingBin(int64_t minute, int64_t row, int64_t tick);
    const int64_t minuteStart, sourceRow, sourceTick;
};

struct SlabData {
    SlabKey key;
    std::optional<RowRange> extent;
    std::vector<bool> occupied; // Dense low-to-high fill, including zero-volume rows.
    std::vector<int64_t> buy, sell; // Indexed from extent.lowRow.
    int64_t unlocatedVolume = 0;
    Coverage coverage;
    uint64_t revision = 0;
    // Minute extrema preserve first-hour IB even when periodLen does not divide an hour.
    std::vector<std::optional<RowRange>> minuteExtremes;
    // Each minute's coverage as supplied: tells a quiet recorded minute from a missing one.
    std::vector<MinuteState> minuteStates;
    // Each minute's exact traded low/high (rows lose the price inside a row) and their union.
    std::vector<std::optional<PriceRange>> minutePrices;
    std::optional<PriceRange> priceExtent;
    bool operator==(const SlabData&) const = default;
};

// Value snapshots have no mutation API. A live revision is a new snapshot; sealed
// replacement/retention policy belongs to the caller, not this pure engine.
class Slab {
public:
    const SlabData& data() const { return data_; }
    bool operator==(const Slab&) const = default;
private:
    explicit Slab(SlabData data) : data_(std::move(data)) {}
    SlabData data_;
    friend Slab buildSlab(const SlabKey&, std::span<const MinuteInput>, uint64_t);
};

// Refuses incompatible units, invalid/overflowing input and any source bin that
// crosses a profile boundary. Throws before publishing a slab; never splits bins.
Slab buildSlab(const SlabKey& key, std::span<const MinuteInput> minutes, uint64_t revision);
} // namespace sentinel::profile
