#pragma once
// Live BTC uses numeric id positions, never replay ranks. The caller owns one
// product/sequence, canonical uint64 id parsing, checked price and base scales,
// and evidence of continuity. Use a new session after a reset or unverifiable
// overlap. An out-of-order id alone says nothing about continuity.
#include "flow/FlowBar.hpp"
#include <compare>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <vector>

namespace sentinel::marketdata {

struct ExecutionFill {
    uint64_t id = 0;
    int64_t exchangeMs = 0;
    int64_t price = 0, size = 0;
    flow::Side side = flow::Side::Unknown;
    uint32_t count = 1;
    bool operator==(const ExecutionFill&) const = default;
};

enum class TickCoverage : uint8_t { Unavailable, Loading, Incomplete, Forming, Conflict, Complete };

struct TickSlot {
    struct Prices {
        uint64_t firstId, lastId; // observed endpoints, in id order
        int64_t firstMs; // exchange time of firstId, not necessarily the minimum
        int64_t open, high, low, close;
        bool operator==(const Prices&) const = default;
    };
    uint64_t key = 0; // floor(id / expected)
    uint32_t expected = 0, observed = 0, conflicts = 0;
    bool firstPresent = false, lastPresent = false; // actual grid endpoints
    std::optional<Prices> prices;
    int64_t volume = 0; // sum of agreeing, observed fills only
    TickCoverage coverage = TickCoverage::Unavailable;
    bool complete() const { return coverage == TickCoverage::Complete; }
    bool operator==(const TickSlot&) const = default;
};

struct TickBounds {
    // Missing ids strictly below/above these bounds are pending fetches.
    // Clear each bound when loading ends, even on refusal or exhausted retries.
    std::optional<uint64_t> loadingBefore, loadingAfter;
    bool live = false; // the highest seen id is the live edge, excludes loadingAfter
};

class ExecutionRunStore {
public:
    struct Session {
        uint64_t epoch, generation;
        auto operator<=>(const Session&) const = default;
    };
    struct IdRange {
        uint64_t first, last; // inclusive, including at UINT64_MAX
        bool operator==(const IdRange&) const = default;
    };
    enum class Result : uint8_t {
        Inserted, Duplicate, Conflict, Quarantined, Invalid, Overflow, Stale, OutsideWindow
    };
    struct Update {
        Result result;
        std::optional<IdRange> evicted = {};
        bool changed() const { return result == Result::Inserted || result == Result::Conflict; }
    };

    // reset accepts a strictly newer (epoch, generation), in that order.
    // invalidate clears all data and rejects even the current token until reset.
    bool reset(Session);
    bool invalidate(Session);

    // Keep the newest nonempty blocks plus the optional detached view. Pin
    // before loading older pages. Ranges round outward to 1000-id blocks and
    // must leave at least one block for live advance. Unpin with nullopt.
    static constexpr size_t MaxRecords = 250'000;
    bool pin(Session, std::optional<IdRange>);
    size_t retained() const { return retained_; } // includes quarantined ids
    std::optional<uint64_t> latestId(Session) const;

    // Apply rows independently, in any order. Buy/Sell only. A disagreement
    // withdraws the fill until eviction or reset. A refused row has no effect.
    // Every 1000T sum must fit int64 so all three widths are always available.
    // Refresh id/N on change, the old live slot on advance and any evicted range.
    Update insert(Session, const ExecutionFill&);

    // No allocation across holes. Read just the requested slot (10, 100 or
    // 1000). Invalid requests and stale sessions return nullopt. Only complete()
    // slots are suitable for calculations.
    std::optional<TickSlot> slot(Session, uint32_t ticks, uint64_t key, TickBounds = {}) const;

    // Retrieve agreeing fills, e.g. the exchange times bracketing a gap.
    // Missing, quarantined, evicted or stale data returns nullopt.
    std::optional<ExecutionFill> find(Session, uint64_t id) const;

    // Scan only the requested range for absent ids, including any evicted data.
    // Conflicts are known identities and cannot be repaired by another copy.
    std::optional<std::vector<IdRange>> gaps(Session, IdRange) const;

private:
    static constexpr uint64_t Width = 1000;
    static constexpr size_t MaxBlocks = MaxRecords / Width;
    struct Entry {
        ExecutionFill fill;
        bool conflict = false;
    };
    struct Block {
        std::vector<Entry> rows; // ordered by id, no entries for missing ids
        int64_t volume = 0;
    };
    bool current(Session s) const { return active_ && session_ == s; }
    bool pinned(uint64_t block) const;
    void clear();

    std::optional<Session> session_;
    bool active_ = false;
    std::optional<IdRange> pinnedBlocks_;
    std::map<uint64_t, Block> blocks_;
    size_t retained_ = 0;
};

} // namespace sentinel::marketdata
