#pragma once
// Candles that close on activity (N executions, or a base-volume threshold)
// instead of on a clock. Pure and streaming: no I/O, clock, Qt, or allocation
// beyond the closed bars it returns.
//
// The caller owns identity and coverage. It must pass, per product and epoch:
// - admitted executions only, ascending by stable numeric venue id, already
//   deduplicated. When pages or history and live overlap, compare the fields of
//   repeated ids and trim them first. Only the last applied execution is kept
//   here, so an older repeat is refused but cannot be checked for a conflict;
// - each execution's verified admitted rank. A rank is never derived from id
//   arithmetic, a page edge or the first retained row;
// - an origin that pins one id to its rank, and for volume also proves that a bar
//   starts there. Volume phase depends on every earlier fill;
// - idGapProvenEmpty on an execution only if every id skipped since the previous
//   one is proven not to exist. An unresolved, conflicting or unrecorded id is
//   not. Stop the input before it; the bar in progress then stays open;
// - one input revision. A correction shifts ranks, so rebuild the suffix from a
//   saved copy that ends before the first changed id (rebased()), or from an origin.
//
// A copy of the reducer is a checkpoint. It is in-memory state, not a format.
#include "flow/FlowBar.hpp"
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace sentinel::marketdata {

struct EventExecution {
    uint64_t id = 0;
    uint64_t ordinal = 0; // zero-based verified rank among admitted executions
    int64_t exchangeMs = 0;
    int64_t price = 0, size = 0; // the caller's scaled integer quote and base units
    flow::Side side = flow::Side::Unknown;
    bool idGapProvenEmpty = false; // evidence about the ids before this one, not identity
};

struct EventCandleRule {
    enum class Kind : uint8_t { Ticks, Volume };
    static constexpr int64_t MinTicks = 10;
    Kind kind = Kind::Ticks;
    int64_t threshold = 100; // executions, or scaled base units
};

// Exact sum of price * size. Portable, since MSVC has no 128-bit integer.
struct EventNotional {
    uint64_t high = 0, low = 0;
    void add(uint64_t price, uint64_t size);
    double value() const;
    bool operator==(const EventNotional&) const = default;
};

struct EventCandle {
    uint64_t firstId = 0, lastId = 0;
    uint64_t firstOrdinal = 0; // stable key: the same whatever the paging
    uint64_t count = 0;
    int64_t firstMs = 0, lastMs = 0; // in id order; lastMs can precede firstMs
    int64_t minMs = 0, maxMs = 0;
    int64_t open = 0, high = 0, low = 0, close = 0;
    int64_t volume = 0, buy = 0, sell = 0, unknown = 0;
    EventNotional notional;
    int64_t maxFill = 0;
    uint64_t maxFillId = 0; // the earliest, on a tie
    bool closed = false;
    bool leftClipped = false; // the input started inside this bar

    bool complete() const { return closed && !leftClipped; }
    int64_t delta() const { return buy - sell; }
    double vwap() const { return notional.value() / double(volume); } // price units
    uint64_t durationMs() const { return uint64_t(maxMs) - uint64_t(minMs); }
    // Undefined when every execution shares one timestamp.
    std::optional<double> executionsPerSecond() const;
    bool operator==(const EventCandle&) const = default;
};

class EventCandleReducer {
public:
    struct Origin {
        uint64_t firstId = 0; // the first execution must have exactly this id
        uint64_t ordinal = 0; // and this verified rank
        bool volumeBarStart = false; // proven bar boundary; required for Volume
    };
    enum class Error : uint8_t {
        None,
        WrongRevision,
        Invalid,         // nonpositive price or size, negative time, unknown side value
        Duplicate,       // the last applied execution again
        Conflict,        // its id with other fields
        OutOfOrder,      // an id below the last applied one: an older repeat, or unsorted
        MissingPrefix,   // starts after the pinned id
        UnresolvedGap,   // skipped ids without proof
        OrdinalMismatch, // rank is not the next one
        Overflow
    };
    struct Result {
        Error error = Error::None;
        size_t index = 0; // offending execution when error is set
        std::vector<EventCandle> closed; // check complete(): the first may be left-clipped
    };

    // Empty for an invalid rule, or a volume origin without a proven bar start.
    // A tick origin inside a bar is allowed; that first bar is left-clipped.
    static std::optional<EventCandleReducer> create(EventCandleRule, uint64_t revision, Origin);

    // All or nothing: a refused batch leaves the state untouched and returns no bars.
    Result append(uint64_t revision, std::span<const EventExecution>);

    // The unfinished bar at the end of the input. Never complete.
    const std::optional<EventCandle>& forming() const { return state_.forming; }
    uint64_t revision() const { return revision_; }
    uint64_t nextOrdinal() const { return state_.nextOrdinal; }
    std::optional<uint64_t> lastId() const;

    // This prefix under a newer input revision. The caller has verified that nothing
    // below firstChangedId was added, removed or altered. Empty if that id is not
    // beyond everything this state depends on, or the revision is not newer.
    std::optional<EventCandleReducer> rebased(uint64_t revision, uint64_t firstChangedId) const;

private:
    struct State {
        uint64_t nextOrdinal = 0;
        std::optional<EventExecution> last;
        std::optional<EventCandle> forming;
    };
    EventCandleReducer(EventCandleRule, uint64_t revision, Origin);
    Error check(const State&, const EventExecution&) const;
    EventCandleRule rule_;
    uint64_t revision_ = 0, firstId_ = 0;
    State state_;
};

} // namespace sentinel::marketdata
