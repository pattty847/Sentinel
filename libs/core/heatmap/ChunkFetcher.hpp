#pragma once
#include "ChunkStore.hpp"
#include "ChunkTransport.hpp"
#include "LiveEdge.hpp"
#include <QTimer>
#include <map>
#include <unordered_set>

namespace heatmap {
// One instance and one ChunkStore per process. All methods, except the store's
// revision callback, belong to its event-loop thread. Move it and its transport
// to the heatmap-data QThread before use; charts queue calls onto that thread.
// The store and transport must outlive it. It owns the store's revision listener.
//
// Backpressure. The server runs at most 4 chunk jobs per session, shared with
// the flow fetcher (which keeps at most 2 in flight), and refuses the rest at
// once with "busy". Measured 2026-12-03 before these rules: three fast pans
// sent 7,455 requests, 4,830 refused (peak second 778 sent, 717 refused),
// because every refusal freed a slot that the next pending key took within 1 ms.
// - Busy hold: a server busy (or client_overloaded) reply stops all new
//   admissions until another reply of this fetcher arrives or the hold expires
//   (kBusyHoldMs, doubling per refused round up to kBusyHoldMaxMs). A stored
//   reply ends the hold and resets its length.
// - Backoff memory: a key released while backing off keeps its retry time and
//   count for kBackoffMemoryMs after it is due (at most kMaxRememberedBackoffs
//   keys), so panning away and back does not resend it early.
// - Visible first: keys ranked above prefetch (priority >= foreground, see
//   HeatmapSpanPlanner) are admitted first; while one of them waits out a
//   backoff, lower ranks hold at most kMaxBackgroundWhileForegroundWaits slots.
class ChunkFetcher final : public QObject {
    Q_OBJECT
public:
    using ChartId = quint64;
    static constexpr size_t kMaxInFlightChunks = 4;
    static constexpr unsigned kMaxStoreAttempts = 5;
    static constexpr size_t kMaxInFlightBytes = 16ull << 20;
    static constexpr int64_t kBusyHoldMs = 100, kBusyHoldMaxMs = 1000;
    static constexpr int64_t kBackoffMemoryMs = 5000;
    static constexpr size_t kMaxRememberedBackoffs = 1024;
    static constexpr size_t kMaxBackgroundWhileForegroundWaits = 1;
    struct Options {
        // Cold estimate is 4 MiB; warm estimates use decoded bytes. Estimates
        // saturate at 16 MiB so a large single chunk can still make progress.
        std::function<size_t(const ChunkKey &)> estimateBytes;
        std::function<int64_t()> nowMs; // monotonic; injectable for retry tests
        int retryBaseMs = 100, retryMaxMs = 5000;
        int requestTimeoutMs = 30'000; // deadline from request admission, not last reply
        // Test-only: the rules before the busy hold (no hold, no backoff memory,
        // no background cap), so a replay test can measure its own baseline.
        bool legacyBackpressure = false;
    };
    ChunkFetcher(ChunkStore &store, ChunkTransport &transport, QObject *parent = nullptr);
    ChunkFetcher(ChunkStore &store, ChunkTransport &transport, Options options, QObject *parent = nullptr);
    ~ChunkFetcher() override;
    // Add/update interests; greater priority wins, then first-wanted order.
    // A current cache hit emits nothing. Eviction is not signalled: controllers
    // peek the store when consuming a key and want() again after a cache miss.
    // A key some chart wants is marked wanted in the store, which never evicts
    // it, so a delivered body stays retained until every chart releases it.
    void want(ChartId chart, const std::vector<ChunkKey> &keys, int priority = 0);
    void release(ChartId chart, const std::vector<ChunkKey> &keys);
    void release(ChartId chart);
    // ChartId 0 is reserved for the fetcher's live-tail chunk wants. A chart
    // wants one symbol; all its sources share one process-wide subscription.
    void wantLive(ChartId chart, const std::string &symbol);
    void releaseLive(ChartId chart);
    std::vector<std::shared_ptr<const LiveEdgeSnapshot>> live(const std::string &symbol) const;
    void hostChanged(); // discard cache + old replies; wait for fresh availability
    void wireVersionMismatch();
    // Pump is normally scheduled automatically. Tests can advance nowMs then
    // call it to fire due retries without sleeping or altering retry policy.
    void pump();
    std::optional<ChunkAvailability> availability(const std::string &symbol) const;
    struct Stats {
        uint64_t requests = 0, requestedChunks = 0, bodies = 0, notModified = 0, retries = 0, busy = 0;
        size_t inFlightChunks = 0, inFlightBytes = 0;
        int64_t holdUntilMs = 0; // 0 = no busy hold
    };
    Stats stats() const { return stats_; }
    size_t rememberedBackoffs() const { return backoffs_.size(); }
signals:
    void chunkStored(heatmap::ChunkKey key, quint64 generation);
    void chunkRevised(heatmap::ChunkKey key, quint64 generation);
    void chunkFailed(heatmap::ChunkKey key, QString code, QString message);
    void availabilityChanged(heatmap::ChunkAvailability value);
    void storeCleared();
    void liveChanged(QString symbol);
    // Accepted publication only (not trim/rebuild); wall-clock receipt on this thread.
    void liveAccepted(QString symbol, qint64 receivedAtMs);
private:
    struct Demand {
        std::map<ChartId, int> charts;
        bool pending = false, refresh = false, failed = false;
        quint64 request = 0;
        uint64_t order = 0;
        int64_t dueMs = 0;
        unsigned busyCount = 0, storeAttempts = 0;
        size_t estimate = 0;
        // Keep have_hash's body alive until NotModified (LRU may evict it).
        std::shared_ptr<const StoredChunk> held;
    };
    struct RevisionRelay;
    ChunkStore &store_;
    ChunkTransport &transport_;
    Options options_;
    QTimer *retry_;
    std::shared_ptr<RevisionRelay> relay_;
    std::unordered_map<ChunkKey, Demand, ChunkKeyHash> demands_;
    struct Request { std::vector<ChunkKey> keys; int64_t deadlineMs = 0; uint64_t round = 0; };
    std::unordered_map<quint64, Request> requests_;
    std::unordered_set<ChunkKey, ChunkKeyHash> current_;
    // Keys whose last reply was already behind the availability known when it
    // arrived. Kept apart from Demand: the demand (and its pending follow-up)
    // goes away when the last chart releases the key, the cached body does not.
    std::unordered_set<ChunkKey, ChunkKeyHash> stale_;
    std::map<std::string, ChunkAvailability> availability_;
    struct LiveInterest {
        std::unordered_set<ChartId> charts;
        quint64 subscription = 0;
        bool attempted = false; // includes a transport that reports unsupported (0)
        bool retryPending = false;
        int64_t dueMs = 0;
        unsigned failures = 0;
        std::vector<std::string> sources;
        std::map<std::string, LiveEdge> edges;
        std::unordered_set<ChunkKey, ChunkKeyHash> wanted;
    };
    std::map<std::string, LiveInterest> live_;
    void subscribeLive(const std::string &symbol, LiveInterest &interest);
    void onLive(quint64 subscription, ChunkFramePtr frame);
    void trimLive(const ChunkKey &key);
    void revalidate(const ChunkKey &key);
    struct Backoff { int64_t dueMs = 0, forgetMs = 0; unsigned busyCount = 0; };
    std::unordered_map<ChunkKey, Backoff, ChunkKeyHash> backoffs_;
    unsigned holdLevel_ = 0;
    uint64_t holdRound_ = 0;
    Stats stats_;
    uint64_t order_ = 0;
    bool connected_ = false, compatible_ = true, scheduled_ = false;
    void schedule();
    void disconnected();
    void clear();
    void onAvailability(ChunkAvailability value);
    void onReceived(quint64 request, ChunkFramePtr frame);
    void onFailed(quint64 request, OptionalChunkKey key, const QString &code, const QString &message);
    // serverReply: the transport delivered this outcome (not a local deadline or store rejection).
    void retire(quint64 request, OptionalChunkKey key, const QString &code, const QString &message, bool serverReply);
    void busyHold(uint64_t round);
    int rank(const Demand &d) const;
    void finish(const ChunkKey &key, Demand &demand);
    void prune(const ChunkKey &key);
    void remember(const ChunkKey &key, const Demand &d);
    bool ready(const ChunkKey &key) const;
    const protocol::chunkwire::LevelInfo *advertised(const ChunkKey &key) const;
    int64_t advertisedThrough(const ChunkKey &key) const; // availability only
    int64_t committedThrough(const ChunkKey &key) const;
    size_t estimate(const ChunkKey &key) const;
};
} // namespace heatmap
