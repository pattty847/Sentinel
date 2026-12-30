#pragma once
// Whole-fill 1 BTC groups for live BTC, one independent origin per UTC
// exchange hour. A projection of ExecutionRunStore: the store owns every fill,
// its quarantine and its eviction. This class keeps only hour extents, time
// coverage and the groups themselves, and reads fills back through find().
//
// Order is the numeric id. The exchange millisecond only selects the hour
// [H, H + 3600000). An id is never treated as an execution rank.
//
// An hour is priced only from a proved origin: its lowest agreeing id, the
// agreeing fill at exactly that id minus one stamped in an earlier hour, and
// attested time coverage of every millisecond from the earlier stamp through
// the first fill's own millisecond. From there only consecutive agreeing ids
// count. A missing or quarantined id, or a sum that does not fit, ends the
// prefix: closed groups before it stay, everything after it is unpriced.
// A fill in a later hour with a lower id than a fill in an earlier hour
// withdraws every group of both hours. A quarantined id is unknown here, like
// a hole: its time cannot implicate an hour.
//
// The caller attests, once per update and for the current session only:
//   inserted   every fill for which store.insert returned Inserted
//   withdrawn  every id for which it returned Conflict
//   evicted    every Update::evicted range
//   covered    exchange-time ranges inside the interval a validated history
//              reply attests, whose delivered observations all reached the
//              store. It vouches for what that reply delivered, never for
//              exchange-wide completeness. A status label, an empty reply, a
//              live pair, the newest page or a clock is no proof
//   uncovered  ranges that are no longer attested, applied before covered
//   liveEdge   the newest id, only while the live stream is joined, that fill
//              is agreeing and its UTC hour is still the current one.
//              Otherwise nothing. It replaces the previous value. There is no
//              clock here: when the hour passes with no new fill, the caller
//              must send an update that only withdraws the edge. Time alone
//              never certifies a close, so the open remainder is then withheld
// The store must already hold exactly these changes since the previous update.
// Report all of a page or batch in one update. The spans are read during the
// call only.
#include "ExecutionRunStore.hpp"
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <vector>

namespace sentinel::marketdata {

enum class VolumeGroupState : uint8_t {
    Threshold, // reached 1 BTC, closed at the full sum
    Short,     // the witnessed remainder of a finished hour
    Forming,   // the open remainder at the connected live edge
};

struct VolumeGroup {
    int64_t hourMs = 0;  // start of the UTC exchange hour
    uint32_t index = 0;  // within the hour. A repair can change what it holds
    uint32_t fills = 0;  // lastId - firstId + 1, every id a member
    uint64_t firstId = 0, lastId = 0;
    int64_t firstMs = 0, lastMs = 0; // exchange time of firstId and of lastId
    int64_t open = 0, high = 0, low = 0, close = 0; // cents, in id order
    int64_t satoshis = 0; // whole fills, including the crossing one
    VolumeGroupState state = VolumeGroupState::Threshold;
    bool operator==(const VolumeGroup&) const = default;
};

enum class VolumeHourState : uint8_t {
    Unproved,  // fills seen, no admissible origin. No group
    Withdrawn, // cross-hour inversion. No group
    Broken,    // proved origin, then an unresolved remainder of unknown size
    Live,      // verified through the connected live edge
    Complete,  // verified through a witnessed end
};

// Unproved, Withdrawn and the remainder of Broken are unpriced intervals.
// Adjacent ones coalesce. None has a known number of groups.
struct VolumeHour {
    int64_t hourMs = 0;
    VolumeHourState state = VolumeHourState::Unproved;
    uint32_t groups = 0;
    uint64_t firstId = 0, lastId = 0; // agreeing fills stamped in this hour
    int64_t firstMs = 0;              // exchange time of firstId
    std::optional<int64_t> guardMs;   // agreeing fill at firstId - 1, if any
    std::optional<uint64_t> verifiedThrough; // end of the consecutive prefix
    bool operator==(const VolumeHour&) const = default;
};

class ExecutionVolumeGroups {
public:
    using Store = ExecutionRunStore;
    using Session = Store::Session;
    using IdRange = Store::IdRange;
    static constexpr int64_t Threshold = 100'000'000; // satoshis
    static constexpr int64_t HourMs = 3'600'000;
    static constexpr size_t MaxCoverageSpans = 1024;
    static constexpr size_t MaxEvidence = Store::MaxRecords; // per span, per update

    struct TimeRange {
        int64_t from, to; // [from, to) exchange milliseconds
        bool operator==(const TimeRange&) const = default;
    };
    struct Evidence {
        std::span<const ExecutionFill> inserted;
        std::span<const uint64_t> withdrawn;
        std::span<const IdRange> evicted;
        std::span<const TimeRange> covered, uncovered;
        std::optional<uint64_t> liveEdge;
    };
    enum class Result : uint8_t {
        Applied,
        Stale,        // not the current session. No effect
        Invalid,      // malformed or oversized evidence. No effect
        Inconsistent, // the store disagrees. Everything dropped until reset
    };
    struct HourChange {
        int64_t hourMs;
        uint32_t fromIndex; // the hour's state and groups from here may differ
        bool operator==(const HourChange&) const = default;
    };
    struct Work {
        uint64_t lookups = 0; // calls into the store
        uint64_t folds = 0;   // fills added to a group
        uint64_t hours = 0;   // hour records evaluated
    };
    struct Update {
        Result result = Result::Stale;
        std::vector<HourChange> changed; // ascending. A missing hour was removed
        bool coverageTrimmed = false;    // the oldest spans exceeded the bound
        Work work;
    };

    // Same token rules as the store. Both drop every group, extent and span.
    bool reset(Session);
    bool invalidate(Session);

    // In-order appends to a priced hour cost one group and no rescan. Any
    // other change re-evaluates the origins and reads back only the changed
    // suffix of each affected hour.
    Update update(const Store&, Session, const Evidence&);

    // Copies, in ascending hour order. Nothing for another session.
    std::optional<VolumeHour> hourAtOrAfter(Session, int64_t hourMs) const;
    std::optional<VolumeHour> hourAtOrBefore(Session, int64_t hourMs) const;
    size_t groups(Session, int64_t hourMs, uint32_t fromIndex, std::span<VolumeGroup> out) const;
    std::optional<VolumeGroup> find(Session, uint64_t id) const; // the group holding this execution

    bool covered(Session, TimeRange) const;
    size_t coverageSpans() const { return coverage_.size(); }
    size_t hourCount() const { return hours_.size(); }
    size_t groupCount() const { return published_; }

private:
    struct Bar {
        uint64_t firstId = 0, lastId = 0;
        int64_t firstMs = 0, lastMs = 0;
        int64_t open = 0, high = 0, low = 0, close = 0;
        int64_t satoshis = 0;
        uint32_t fills = 0;
    };
    struct Hour {
        uint64_t min = 0, max = 0;
        int64_t firstMs = 0;
        std::optional<int64_t> guardMs;
        std::optional<uint64_t> verified, dirtyFrom;
        std::optional<uint32_t> changedFrom;
        std::vector<Bar> closed;
        Bar open;
        uint32_t published = 0;
        VolumeHourState state = VolumeHourState::Unproved;
        bool guardDirty = true, minChanged = true, implicated = false, active = false;
    };
    using Hours = std::map<int64_t, Hour>;
    struct Reader;

    bool current(Session s) const { return active_ && session_ == s; }
    void clear();
    bool cover(TimeRange);
    bool uncover(TimeRange);
    bool spans(int64_t from, int64_t to) const;
    void mark(Hours::iterator, size_t index);
    bool admit(const ExecutionFill&);
    void lose(Reader&, const Evidence&);
    void erase(Hours::iterator);
    bool fold(Hours::iterator, const ExecutionFill&);
    void drop(Hours::iterator, size_t keep);
    void rescan(Reader&, Hours::iterator, bool all);
    void resolve(Reader&);
    void settle(Reader&, Hours::iterator);
    VolumeHour describe(Hours::const_iterator) const;
    static VolumeGroup group(Hours::const_iterator, size_t index);

    std::optional<Session> session_;
    bool active_ = false, corrupt_ = false;
    Hours hours_;
    std::map<uint64_t, int64_t> firstIds_; // lowest id of each hour
    std::map<int64_t, int64_t> coverage_;  // disjoint, never abutting
    std::optional<uint64_t> live_;
    std::optional<int64_t> liveHour_;
    std::vector<int64_t> touched_, changed_;
    size_t closed_ = 0, published_ = 0, implicated_ = 0;
    uint64_t folds_ = 0;
};

} // namespace sentinel::marketdata
