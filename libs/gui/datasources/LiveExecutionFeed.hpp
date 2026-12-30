#pragma once

#include "marketdata/ExecutionRunStore.hpp"
#include <QObject>
#include <functional>
#include <memory>
#include <string>

class IGridDataSource;

// GUI-thread consumer of ONE existing BTC-USD lease. Never subscribes. The caller
// owns the source, the lease and a strictly increasing selection generation.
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

    struct Clock {
        std::function<int64_t()> utcMs, monotonicMs;
    };
    explicit LiveExecutionFeed(IGridDataSource* source, QObject* parent = nullptr, Clock clock = {});
    ~LiveExecutionFeed() override;

    // Call only after the manager confirms OUR held lease, including after
    // reconnect. A raw acknowledgement or a socket-up event is insufficient.
    bool confirmBtcLease(quint64 generation, uint32_t ticks);
    bool retune(quint64 generation, uint32_t ticks); // same held lease, atomic reprojection
    bool setViewport(quint64 generation, std::optional<IdRange> detached); // null = follow
    void stop();
    void revokeLease();
    void sequenceDiscontinuity();

    static constexpr size_t MaxBatch = 8192;
    static constexpr unsigned MaxRequests = 32;
    static constexpr unsigned MaxPinnedBlocks = 200;
    static constexpr int TimeoutMs = 15'000;

signals:
    void changed(LiveExecutionFeed::Publication change);

private:
    friend struct LiveExecutionFeedTest;
    void onClock();
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

Q_DECLARE_METATYPE(LiveExecutionFeed::Publication)
