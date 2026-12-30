#pragma once

#include "marketdata/ExecutionVolumeGroups.hpp"
#include <QObject>
#include <functional>
#include <memory>
#include <string>

class IGridDataSource;

// GUI-thread consumer of ONE existing BTC-USD lease. Never subscribes. The caller
// owns the source, the lease and a strictly increasing selection generation.
//
// One selection is either a fixed id grid (10, 100 or 1000 ticks, published on
// changed) or whole-fill 1 BTC groups (published on volumeChanged). The two
// never share a publication: a volume selection has no tick count, duration or
// id divisor, and a tick consumer never sees a volume update.
class LiveExecutionFeed final : public QObject {
    Q_OBJECT
public:
    using IdRange = sentinel::marketdata::ExecutionRunStore::IdRange; // inclusive
    using Slot = sentinel::marketdata::TickSlot;
    struct Window {
        int64_t from, to; // UTC ms, [from,to)
        bool operator==(const Window&) const = default;
    };

    enum class Stream { Stopped, Syncing, Live, Disconnected, Revoked, Unavailable };
    enum class Problem { None, SourceLost, Pressure, UnsafePosition, Discontinuity, NoOverlap, ConflictingOverlap };
    enum class History { Idle, Loading, Busy, Building, Ready, Partial, Exhausted, Refused, Failed, TimedOut, Invalid };
    struct Status {
        Stream stream = Stream::Stopped;
        Problem problem = Problem::None;
        History history = History::Idle;
        std::string pageStatus, reason; // last TRD1 status and refusal/transport detail
        std::optional<Window> coverage; // last validated interval only, never proof of id density
        bool uncertain = false; // malformed rows, partial or missing coverage
        size_t retained = 0; // includes conflicts
        uint64_t rejected = 0;
        unsigned requests = 0;
        std::optional<IdRange> extent, detached; // sparse retained endpoints, optional pinned viewport
        std::optional<uint64_t> loadingBefore, loadingAfter; // strict bounds, absent at exhaustion
        std::optional<uint64_t> unknownBefore; // earlier eviction detail has expired
        bool operator==(const Status&) const = default;
    };

    // Apply atomically: clear on reset, remove evicted id ranges, then upsert
    // by key in order. An absent key within extent has no observations; beyond
    // it the edge is unfetched unless loading or evicted. Never synthesize a bar.
    // A reset includes recent evictions, even after a width change. Only
    // Complete slots enter calculations. Live identifies a verified stream.
    struct Change {
        quint64 generation = 0, revision = 0;
        uint32_t ticks = 0;
        bool reset = false;
        Status status;
        std::vector<IdRange> evicted;
        std::vector<Slot> changed;
    };
    using Publication = std::shared_ptr<const Change>;

    enum class Mode : uint8_t { Ticks, Volume };
    static constexpr int64_t OneBtc = sentinel::marketdata::ExecutionVolumeGroups::Threshold; // satoshis
    struct Selection {
        Mode mode = Mode::Ticks;
        uint32_t ticks = 0;   // Ticks only: 10, 100 or 1000
        int64_t satoshis = 0; // Volume only: OneBtc
        static constexpr Selection everyTicks(uint32_t n) { return {Mode::Ticks, n, 0}; }
        static constexpr Selection oneBtc() { return {Mode::Volume, 0, OneBtc}; }
        bool operator==(const Selection&) const = default;
    };

    // Whole-fill groups, one independent origin per UTC exchange hour. Every
    // price, quantity, id and time is a real observation. hour.groups counts
    // the groups the worker holds for that hour:
    //   Unproved   fills seen, origin not proved. Withheld, no group
    //   Withdrawn  cross-hour inversion. No group in either hour
    //   Broken     proved origin, then an unpriced remainder of unknown size.
    //              verifiedThrough == lastId means only the tail is waiting for
    //              a witness (for example after a quiet change of hour);
    //              otherwise an id is missing or disputed
    //   Live       verified through the confirmed live edge. A last Forming
    //              group is the open remainder
    //   Complete   verified through a witnessed end. A last Short group is the
    //              remainder of a finished hour
    // An hour with no retained fill has no entry: it is missing, not empty.
    // Unpriced parts have no price and no known number of groups.
    using VolumeGroup = sentinel::marketdata::VolumeGroup;
    using VolumeHour = sentinel::marketdata::VolumeHour;
    struct VolumeHourChange {
        VolumeHour hour;
        bool removed = false;    // no fill of this hour is retained any more
        uint32_t firstIndex = 0; // drop delivered groups below this index
        uint32_t fromIndex = 0;  // keep delivered groups below this index, then append
        std::vector<VolumeGroup> groups; // indexes fromIndex, fromIndex + 1, ...
        // Afterwards the consumer holds [firstIndex, fromIndex + groups.size()).
        // Indexes of the hour outside that range are retained by the worker
        // and outside the delivered window.
        bool operator==(const VolumeHourChange&) const = default;
    };
    struct VolumeStatus {
        int64_t hourMs = 0; // the UTC hour the worker took as current. Never moves back in one lease
        std::optional<uint64_t> liveEdge; // newest id while joined, agreeing and stamped in hourMs
        // Exchange-time ranges attested by validated history replies of THIS
        // generation: ascending, disjoint, never abutting. Not id density, not
        // exchange-wide completeness. An empty reply attests only its interval.
        std::vector<Window> coverage;
        bool coverageTrimmed = false; // the oldest proof passed the bound and was dropped
        bool inconsistent = false;    // the projection disagreed with the store and was dropped
        bool cropped = false;         // some retained groups are outside the delivered window
        size_t hours = 0, groups = 0, delivered = 0;
        bool operator==(const VolumeStatus&) const = default;
    };
    // Deterministic cost of the worker batch behind one update.
    struct VolumeWork {
        uint64_t lookups = 0, folds = 0, hours = 0; // ExecutionVolumeGroups::Work
        uint64_t seeded = 0;  // retained ids read once to start a selection
        uint64_t copied = 0;  // groups copied into this update
        uint64_t tickKeys = 0; // id / ticks computations. Always zero here
        bool operator==(const VolumeWork&) const = default;
    };
    // Apply atomically: clear on reset, then each hour in order. A removed
    // hour disappears. Otherwise replace the hour's metadata, drop groups
    // outside [firstIndex, fromIndex) and append. Status::loadingBefore and
    // loadingAfter are tick fields and stay empty.
    struct VolumeChange {
        quint64 generation = 0, revision = 0;
        int64_t satoshis = 0;
        bool reset = false;
        Status status;
        VolumeStatus volume;
        std::vector<VolumeHourChange> hours; // ascending
        VolumeWork work;
        bool operator==(const VolumeChange&) const = default;
    };
    using VolumePublication = std::shared_ptr<const VolumeChange>;

    struct Clock {
        std::function<int64_t()> utcMs, monotonicMs;
    };
    explicit LiveExecutionFeed(IGridDataSource* source, QObject* parent = nullptr, Clock clock = {});
    ~LiveExecutionFeed() override;

    // Call only after the manager confirms OUR held lease, including after
    // reconnect. A raw acknowledgement or a socket-up event is insufficient.
    bool confirmBtcLease(quint64 generation, uint32_t ticks);
    bool retune(quint64 generation, uint32_t ticks); // same held lease, atomic reprojection
    // The same lease, tap, wire slot and fences for either mode.
    bool confirmBtcLease(quint64 generation, Selection);
    bool retune(quint64 generation, Selection);
    bool setViewport(quint64 generation, std::optional<IdRange> detached); // null = follow
    void stop();
    void revokeLease();
    void sequenceDiscontinuity();

    static constexpr size_t MaxBatch = 8192;
    static constexpr unsigned MaxRequests = 32;
    static constexpr unsigned MaxPinnedBlocks = 200;
    static constexpr int TimeoutMs = 15'000;
    static constexpr size_t MaxVolumeGroups = 32'768; // delivered window, below the 48k display limit

signals:
    void changed(LiveExecutionFeed::Publication change);
    void volumeChanged(LiveExecutionFeed::VolumePublication change);

private:
    friend struct LiveExecutionFeedTest;
    struct Probe {
        bool busy = false, idle = true; // a batch in flight; nothing in flight or waiting
        std::optional<int> requestWakeMs, hourWakeMs; // armed timers
    };
    Probe probe() const;
    void onClock();
    void onHour(); // UTC only. Withdraws a forming remainder, never closes one
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

Q_DECLARE_METATYPE(LiveExecutionFeed::Publication)
Q_DECLARE_METATYPE(LiveExecutionFeed::VolumePublication)
