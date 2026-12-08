#pragma once
// One process-wide scheduler on its own event-loop thread. All methods are
// data-thread-only; callers queue wants/releases. Transport is queued both ways.
// The cache is independently thread-safe. No GUI or live ownership logic here.
// Backpressure: the server runs at most 4 chunk jobs per session, shared with
// the heatmap fetcher (up to 4 in flight). Flow keeps at most 2 so heatmap keeps
// at least 2 jobs: measured 2026-12-03 with 8, flow bursts of 466-1062 keys held
// most jobs and drove hundreds of heatmap refusals per burst. A busy reply holds
// all new admissions until another reply arrives or the hold expires
// (kBusyHoldMs doubling per refused round to kBusyHoldMaxMs); a stored reply
// ends the hold and resets its length.
// Background-only demand (best tier >= 3) stores cold and its cache hits do not
// touch the LRU, so background history never pushes out recently viewed chunks.
#include "FlowChunkCache.hpp"
#include "FlowChunkPlan.hpp"
#include "protocol/ChunkClientTransport.hpp"
#include <QTimer>
namespace sentinel::flow {
class FlowChunkFetcher final : public QObject {
    Q_OBJECT
public:
    using Key = protocol::chunks::Key;
    using ChartId = quint64;
    static constexpr size_t MaxChunks = 2, MaxBytes = 8ull << 20, PaddingBytes = 32ull << 20;
    struct Options {
        std::function<int64_t()> nowMs;
        std::function<size_t(const Key&)> estimateBytes;
        int retryBaseMs = 100, retryMaxMs = 5000, timeoutMs = 30000;
        // Test-only: the rules before the busy hold (8 in flight, no hold, no
        // backoff memory), so a replay test can measure its own baseline.
        bool legacyBackpressure = false;
    };
    static constexpr int64_t kBusyHoldMs = 100, kBusyHoldMaxMs = 1000;
    // A key that leaves the plan while backing off keeps its retry time and count
    // until kBackoffMemoryMs after it is due (at most kMaxRememberedBackoffs keys).
    static constexpr int64_t kBackoffMemoryMs = 5000;
    static constexpr size_t kMaxRememberedBackoffs = 1024;
    FlowChunkFetcher(FlowChunkCache&, protocol::chunks::Transport&, QObject* parent = nullptr);
    FlowChunkFetcher(FlowChunkCache&, protocol::chunks::Transport&, Options, QObject* parent = nullptr);
    ~FlowChunkFetcher() override;
    // Full replacement of this chart's previous interest. Returns false without
    // changing it for invalid input or a ninth distinct instrument.
    // Background consumers preserve terminal failures, including other charts'.
    // Identical non-retrying wants are no-ops. Foreground explicit retry is unchanged.
    bool want(ChartId, FlowChunkWant, bool retryFailures = true);
    bool blocked(const Key&) const; // unavailable or a terminal request failure
    void release(ChartId);
    void hostChanged();
    void pump();
    std::optional<protocol::chunks::Availability> availability(const std::string&) const;
    struct Stats {
        uint64_t requested = 0, cacheHits = 0, bodies = 0, notModified = 0, retries = 0, rejected = 0, busy = 0;
        size_t wanted = 0, inFlightChunks = 0, inFlightBytes = 0;
        int64_t holdUntilMs = 0; // 0 = no busy hold
    };
    Stats stats() const { return stats_; }
    size_t rememberedBackoffs() const { return backoffs_.size(); }
signals:
    void chunkStored(protocol::chunks::Key key);
    void chunkRevised(protocol::chunks::Key key);
    void chunkHidden(protocol::chunks::Key key);
    void chunkFailed(protocol::chunks::Key key, QString code, QString message);
    void availabilityChanged(protocol::chunks::Availability value);
    void storeCleared();
private:
    struct Demand {
        int tier = 0; uint64_t order = 0;
        bool wanted = false, failed = false;
        quint64 request = 0;
        int64_t due = 0;
        unsigned attempts = 0;
        size_t bytes = 0;
        std::optional<FlowChunkCache::Entry> held;
    };
    struct Request { std::vector<Key> keys; int64_t start = 0, deadline = 0; uint64_t round = 0; };
    FlowChunkCache& cache_;
    protocol::chunks::Transport& transport_;
    Options options_;
    QTimer* timer_;
    std::map<ChartId, FlowChunkWant> charts_;
    std::map<std::string, protocol::chunks::Availability> availability_;
    std::map<Key, Demand> demands_;
    std::map<quint64, Request> requests_;
    std::set<Key> unavailable_;
    struct Backoff { int64_t due = 0, forget = 0; unsigned attempts = 0; };
    std::map<Key, Backoff> backoffs_;
    size_t maxChunks() const { return options_.legacyBackpressure ? 8 : MaxChunks; }
    void dropUnwanted();
    Stats stats_;
    unsigned holdLevel_ = 0;
    uint64_t holdRound_ = 0;
    bool online_ = false, scheduled_ = false;
    std::optional<std::vector<std::string>> subscribed_;
    struct Burst { uint64_t requested = 0, hits = 0, bytes = 0, busy = 0, retries = 0; int64_t chunkReplyRttSum = 0, lastLog = -1000; } burst_;
    size_t estimate(const Key&) const;
    void schedule();
    void replan(bool countCacheHits = true);
    void subscribe(bool force = false);
    void down();
    void onAvailability(protocol::chunks::Availability);
    void received(quint64, protocol::chunks::ReplyPtr);
    void failed(protocol::chunks::Failure); // transport replies
    // serverReply: the transport delivered it (not a local deadline or a local recheck).
    void retire(protocol::chunks::Failure, bool serverReply);
    void busyHold(uint64_t round);
    void finish(const Key&);
    bool current(const Key&) const;
    void probe();
};
}
