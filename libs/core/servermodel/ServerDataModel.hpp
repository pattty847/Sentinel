// Candle subscription snapshots are read-only model-thread barriers; aggregation
// state is copied under the aggregator's shared mutex.
#pragma once
#include "RecordingLive.hpp"
#include "FlowStore.hpp"
#include "FlowChunkStore.hpp"
#include "protocol/TradeHistoryWire.hpp"
#include "flow/FlowBarBuilder.hpp"
#include "flow/FlowScales.hpp"
#include "roller/Grid.hpp"
#include "OverlayTradeSelection.hpp"
#include <map>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <deque>
#include <chrono>
#include <shared_mutex>
#include <mutex>
#include <string>
#include <memory>
#include <atomic>
#include <filesystem>
#include <optional>
#include <tuple>
#include <nlohmann/json.hpp>
#include <QObject>
#include <QByteArray>
#include <QTimer>
#include "SymbolHotData.hpp"
#include "TimeframeAggregator.hpp"
#include "BookRecorder.hpp"
#include "RecorderStallMonitor.hpp"
#include "../marketdata/model/TradeData.h"
#include "../config/ConfigTypes.hpp"
#include "../roller/CandleRestore.hpp"

namespace trade_overlay { struct Request; struct LiveSnapshot; }

namespace sentinel::metrics { class MetricsRegistry; }

// Model-thread publication metadata accompanies the unchanged wire payload.
struct FlowLiveUpdate {
    int64_t bucketStartMs;
    uint32_t revision;
    bool complete;
    std::string payload;
};

// Immutable after registration except active (any thread) and initial (model thread).
struct FlowSubscription {
    std::atomic<bool> active{true};
    uint64_t sub = 0;
    std::string symbol;
    int64_t timeframeMs = 0;
    std::function<void(FlowLiveUpdate)> publish;
    std::function<void(std::string)> publishError;
    bool initial = true;
    std::shared_ptr<const std::set<int64_t>> sealedHours; // atomic_load/store free functions
    // Model thread delivers replay one frame at a time; the session controls
    // write admission on its executor and asks for the next frame on release.
    std::function<void(int64_t, uint64_t)> startReplay;
    std::function<void(std::string, bool)> replayFrame;
    std::vector<int64_t> replayBuckets; // model thread only
    size_t replayCursor = 0;
};

class ServerDataModel : public QObject {
    Q_OBJECT
    friend struct TradeOverlayModelTest;
    friend struct ServerFeedAdmissionTest;
    friend struct ShadowServerTestAccess;
    friend struct FlowLiveTestAccess;
public:
    struct RetainedTradeSample {
        int64_t timestampMs = 0;
        double price = 0.0;
        double size = 0.0;
        AggressorSide side = AggressorSide::Unknown;
        std::string id;
    };

    explicit ServerDataModel(const ServerConfig& config, QObject* parent = nullptr);
    ~ServerDataModel();

    SymbolHotData& ensureSymbol(const std::string& symbol);
    struct FlowHistorySnapshot {
        recording::FlowStore::Reply data;
        std::map<int64_t, uint32_t> liveRevisions; // cached coarse buckets, model thread snapshot
        recording::FlowStore* store = nullptr; // app owns it; server workers stop before destruction
        int64_t observedThroughMs = 0;
        int64_t retainedFromMs = 0; // first RAM bucket of the requested source timeframe
    };
    // Model-thread only. Attachment occurs before the stream server starts.
    void attachFlowStore(recording::FlowStore* store);
    void onFlowChunkIndexChange(const std::string& instrument, std::optional<int64_t> day, uint64_t serial);
    void onFlowChunkDayPublished(const std::string& instrument, int64_t day, uint64_t serial,
                                 std::vector<sentinel::flow::FlowBar> bars, std::vector<int64_t> hours);
    void nextFlowReplayFrame(const std::shared_ptr<FlowSubscription>& subscription);
    void onFlowAvailabilityChanged(const std::string& symbol);
    struct TradeHistorySnapshot {
        std::vector<protocol::tradewire::Row> rows;
        int64_t retainedFromMs = 0;
        size_t invalidRows = 0;
        bool exceededLimit = false;
        recording::FlowStore* store = nullptr;
    };
    TradeHistorySnapshot tradeHistorySnapshot(const std::string& symbol, int64_t fromMs,
                                             int64_t toMs, size_t limit) const;
    void onFlowHourThrough(const std::string& symbol, int64_t hourThroughMs);
    void wakeFlowStoreOnRecorderHour(const std::string& symbol);
    FlowHistorySnapshot flowHistorySnapshot(const std::string& symbol, int64_t timeframeMs,
                                          int64_t fromMs, int64_t toMs) const;
    void subscribeFlow(std::shared_ptr<FlowSubscription> subscription);
    // Recorder-derived daily grid, delivered before that day's live trades.
    void onFlowGrid(const std::string& symbol, int64_t dayStartMs,
                    const sentinel::roller::Grid& grid, const nlohmann::json& metadata);
    static constexpr int64_t kFlowCloseDelayMs = 1000;
    static constexpr int64_t kFlowSecondRetentionMs = 1'800'000;
    static constexpr int64_t kFlowRolloverGraceMs = 60'000;

    
    // History Accessor
    std::vector<OHLCVBar> getHistory(const std::string& symbol, int64_t timeframeMs, size_t limit = 1000) const;
    std::vector<OHLCVBar> getHistory(const std::string& symbol, int64_t timeframeMs, int64_t endMs,
                                     size_t limit) const;
    // Model thread only, outside candle signal callbacks; no caller-held lock.
    // Aggregator takes its shared mutex. Invoke through the model's event queue
    // and post the result behind preceding live callbacks on the session executor
    // to seed a selection without racing its next live event.
    std::optional<OHLCVBar> formingCandle(const std::string& symbol, int64_t timeframeMs) const;
    // Newest is for TPO history only: retainedFromMs becomes the complete-tape
    // cutoff for candle fallback; budgetExceeded reports a truncated selection.
    bool collectOverlayTrades(const std::string& symbol, int64_t startMs, int64_t endMs,
                              size_t limit, std::vector<RetainedTradeSample>& out,
                              int64_t* retainedFromMs = nullptr,
                              OverlayTradeBudget budget = OverlayTradeBudget::Reject,
                              bool* budgetExceeded = nullptr,
                              size_t* heapOperations = nullptr) const;
    // Worker-only O(rows) snapshot: scan under the tape lock, encode after release.
    trade_overlay::LiveSnapshot collectLiveOverlay(const trade_overlay::Request& request) const;
    virtual int64_t exchangeNowMs() const;
    recording::LiveService* recordingLive() const { return m_recordingLive.get(); }
    // The journal roller is attached.
    bool recordingAvailable() const { return m_rollerAttached.load(); }
    const std::optional<std::filesystem::path>& recordingDir() const { return m_recordingDir; }
    // Per-level recorder cutoffs; zero when the series is not recorded in this process.
    recording::BookRecorder::Watermarks recordingWatermarks(const std::string& symbol,
                                                            const std::string& layer) const {
        if (m_rollerAttached.load()) return m_rollerWatermarks(symbol, layer);
        return {};
    }
    // recording.source: roller. True when the served root and LiveService are
    // ready for the roller (recording.enabled, roller_shadow.enabled, mounted).
    bool servesRoller() const { return m_servesRoller; }
    // Hand-off for the roller workers: publish into this model's LiveService.
    std::function<void(recording::RecordPtr)> rollerPublisher();
    // Roller workers: withdraw a product's provisional live minutes.
    std::function<void(const std::string&)> rollerRetract();
    std::function<bool(const std::string&, const std::string&, recording::RecordPtr)> rollerEnsureFinal();
    // Main thread, once, before the stream server starts: the roller's
    // thread-safe watermark and running queries.
    using RollerWatermarks = std::function<recording::BookRecorder::Watermarks(const std::string&, const std::string&)>;
    void attachRoller(RollerWatermarks watermarks, std::function<bool(const std::string&)> running);

    // Recorder and upstream-connection series for GET /metrics. Call once on the
    // main thread; the samplers read main-thread state, so render on that thread.
    void registerMetrics(sentinel::metrics::MetricsRegistry& registry);
    void onProductMetadata(const std::string& symbol,
                           const nlohmann::json& metadata);
    // Main thread: the journal header's product
    // JSON for a live feed (no REST), and the roller's re-seed request hook.
    void onFeedMetadata(const std::string& symbol, const nlohmann::json& metadata);
    // Journal time (capture receive ms) of the newest record delivered for a
    // product: closes its candles up to journalMs - kJournalCandleLagMs.
    static constexpr int64_t kJournalCandleLagMs = 1000;
    void onFeedWatermark(const std::string& symbol, int64_t journalMs);
    // Roller worker: fixed-key atomics only; the trade callback carries its own
    // exact M so model-thread delivery cannot race a later receive record.
    void flowTradePosted(const std::string& symbol) noexcept;
    void flowRecordApplied(const std::string& symbol, int64_t receiveMax) noexcept;
    // Main thread, in the already queued trade callback.
    void onFlowTrade(const Trade& trade, int64_t receiveMax);
    void setReseedHandler(std::function<void(const std::string&)> handler);
    // The aggregator's candle timeframes (fixed at construction).
    std::vector<int64_t> candleTimeframes() const;
    // Startup candle rebuild. Main thread, once, before any stream session:
    // these products page their 100 ms / 1 s history only after their
    // rebuild ends. A product never listed is ready (a bare model never warms).
    void setCandleHistoryWarming(const std::vector<std::string>& products);
    // Main thread: installs the rebuilt window and open bars into empty series
    // (else refused, live bars kept) and marks the product ready, whatever the
    // outcome (nullopt: failed or refused, the window stays empty).
    void onCandleHistoryRestored(const std::string& symbol,
                                 std::optional<sentinel::roller::CandleRestore> restore);
    // Any thread.
    bool candleHistoryReady(const std::string& symbol) const;

public slots:
    void onTrade(const Trade& trade);
    void onLiveOrderBookLevelUpdates(const QString& productId,
                                     const std::vector<BookLevelUpdate>& updates,
                                     qint64 exchangeMs);
    void onLiveOrderBookInitialized(const QString& productId, const std::vector<OrderBookLevel>& bids, const std::vector<OrderBookLevel>& asks, qint64 envelopeMs = 0);
    // Empty productId = every symbol. The book stays invalid until its next snapshot.
    void onLiveOrderBookInvalidated(const QString& productId, const QString& reason);
    // One captured product's live journal feed up/down.
    void onMarketDataConnectionChanged(const std::string& symbol, bool connected);

signals:
    // Rebroadcast signals for streaming clients
    void tradeBroadcast(const Trade& trade);
    void bookUpdateBroadcast(const QString& productId, const std::vector<BookDelta>& deltas,
                             double minPrice, double tickSize, uint64_t bookVersion);
    void bookSnapshotBroadcast(const QString& productId, const std::vector<OrderBookLevel>& bids,
                               const std::vector<OrderBookLevel>& asks, double tickSize,
                               const QString& status, uint64_t bookVersion);
    
    // Aggregation signals (forwarded from aggregator)
    void barClosed(const QString& symbol, int64_t timeframeMs, const OHLCVBar& bar);
    void barUpdated(const QString& symbol, int64_t timeframeMs, const OHLCVBar& bar);
    void liveRollupsUpdated(const QString& symbol, const std::vector<TimeframeBar>& bars);


private:
    void updateExchangeOffsetMs(int64_t exchangeMs);
    struct FlowSlot {
        int64_t start = -1;
        bool dirty = false, closed = false, final = false, compared = false;
    };
    struct FlowSeries {
        sentinel::flow::FlowBarBuilder builder;
        std::vector<FlowSlot> bucketSlots;
        FlowSeries(int64_t tf, const sentinel::flow::FlowScales& scales);
        uint64_t capacityDrops = 0;
    };
    struct FlowComposite {
        sentinel::flow::FlowBar bar;
        bool complete = false, closed = false, dirty = true;
        uint32_t revision = 0;
        size_t sourcePartCount = 0;
        int64_t firstPartStart = -1;
    };
    struct FlowDay {
        sentinel::roller::Grid grid;
        sentinel::flow::FlowScales scales;
        bool hasBuckets = false;
        std::map<int64_t, FlowSeries> series; // exactly 1 s and 1 m builders
        std::map<int64_t, FlowComposite> hours; // closed hours; at most 24 per product
        std::optional<std::pair<int64_t, FlowComposite>> formingHour;
        std::map<std::pair<int64_t, int64_t>, FlowComposite> coarse;
        std::map<int64_t, uint32_t> retiredRevisionByMinute; // transferred from pruned RAM minutes
    };
    struct FlowProduct {
        int64_t clock = 0;
        int64_t receiveMax = INT64_MIN;
        int64_t lastLagWarningClock = INT64_MIN;
        int64_t firstLiveMs = -1;
        struct HeldTrade {
            Trade trade;
            int64_t exchangeMs;
            bool lateMinute;
            size_t bytes;
            std::chrono::steady_clock::time_point expires;
        };
        // Only the rollover/restart gap allocates here. Charge container overhead
        // as well as both strings; a count ceiling also bounds deque bookkeeping.
        std::deque<HeldTrade> heldTrades;
        size_t heldBytes = 0;
        std::optional<std::chrono::steady_clock::time_point> lastGridWarning;
        std::set<int64_t> lossyMinutes; // accepted series cannot prove these minutes
        std::set<int64_t> newLossyMinutes;
        std::map<int64_t, FlowDay> days;
        sentinel::flow::Trade scratch;
    };
    recording::FlowStore* m_flowStore = nullptr;
    struct FlowReceiveState {
        std::atomic<int64_t> maximum{INT64_MIN};
        std::atomic<uint32_t> pendingTrades{0};
    };
    std::map<std::string, FlowReceiveState> m_flowReceiveStates; // fixed at construction
    std::map<std::string, int64_t> m_flowWakeThrough;
    std::map<std::string, int64_t> m_flowRetentionFloor;
    std::map<std::string, FlowProduct> m_flowProducts;
    std::vector<std::shared_ptr<FlowSubscription>> m_flowSubscriptions;
    QTimer m_flowTimer;
    uint64_t m_flowDroppedTrades = 0, m_flowDroppedBuckets = 0, m_flowMissingGridTrades = 0;
    uint64_t m_flowHourShrinkRefusals = 0;
    std::map<std::string, uint64_t> m_flowLateTrades;
    std::map<std::string, uint64_t> m_flowSealMismatches;
    struct SealedFlowDay {
        uint64_t serial = 0;
        std::set<int64_t> hours;
        std::map<int64_t, sentinel::flow::FlowBar> bars;
    };
    std::map<std::string, std::map<int64_t, SealedFlowDay>> m_flowSealed;
    std::map<std::string, int64_t> m_flowLatestSealedDay;
    std::map<std::string, uint64_t> m_flowLatestIndexSerial, m_flowEpochFenceSerial;
    mutable std::set<std::tuple<std::string, int64_t, int64_t>> m_flowComposeWarned;
    bool flowHourSealed(const std::string& symbol, int64_t hour) const;
    std::optional<sentinel::flow::FlowBar> flowSealedMinute(const std::string& symbol, int64_t minute) const;
    bool flowOwnsBucket(const FlowSubscription& sub, int64_t start) const;
    struct LiveFlowBar {
        sentinel::flow::FlowBar bar;
        uint32_t revision = 0;
        bool complete = false, building = false;
    };
    std::optional<LiveFlowBar> composeLiveFlowBar(const FlowSubscription& sub, int64_t start) const;
    int64_t flowMinuteRetainedFrom(const std::string& symbol, int64_t clock) const;
    void updateFlowRetentionFloor(const std::string& symbol, int64_t clock);
    void pruneFlowSeries(const std::string& symbol, int64_t clock, int64_t tf, FlowSeries& series);
    static constexpr size_t kFlowGridHoldBytes = 4 * 1024 * 1024, kFlowGridHoldTrades = 8192;
    static constexpr auto kFlowGridHoldTime = std::chrono::seconds(120);
    void addFlowTrade(const Trade& trade, int64_t exchangeMs, std::optional<bool> heldLate = {});
    void markFlowLoss(FlowProduct& product, int64_t exchangeMs);
    void dropGridTrade(const std::string& symbol, FlowProduct& product, int64_t exchangeMs);
    void expireGridTrades(const std::string& symbol, FlowProduct& product);
    void publishFlow();
    void publishFlowSeries(const std::string& symbol, FlowProduct& product,
                           int64_t tf, FlowSeries& series);
    void updateHour(FlowDay& day, const FlowProduct& product, int64_t hourStart);
    void updateCoarse(FlowDay& day, const FlowProduct& product, int64_t tf, int64_t bucketStart);
    void publishCoarse(const std::string& symbol, FlowProduct& product, FlowDay& day);
    void publishFlowBar(const std::string& symbol, int64_t tf, const sentinel::flow::FlowBar& bar,
                        uint32_t revision, bool closed, bool complete, bool initialOnly);


    // Slots are invoked on the main thread; subsystems assume single-threaded access.
    mutable std::shared_mutex m_mutex;
    ServerConfig m_serverConfig;
    std::unordered_map<std::string, std::unique_ptr<SymbolHotData>> m_symbols;
    std::unique_ptr<TimeframeAggregator> m_aggregator;
    std::atomic<int64_t> m_exchangeOffsetMs{0};
    // Metrics mirrors. Written on the main thread, except live publish drops
    // (roller workers, joined by the app before model destruction).
    std::atomic<uint64_t> m_livePublishDrops{0};
    struct FeedState {
        bool connected = false;
        uint64_t ups = 0, downs = 0;
        nlohmann::json metadata;
    };
    void publishAggregatedBook(const QString& productId, SymbolHotData& data,
                               const FeedState& feed, qint64 envelopeMs);
    std::map<std::string, FeedState> m_feeds; // main thread, captured products only
    mutable std::mutex m_tradeMutex;
    std::unordered_map<std::string, std::deque<RetainedTradeSample>> m_recentTrades;
    std::unordered_map<std::string, int64_t> m_tradeHistoryFloorMs;
    std::unordered_set<std::string> m_tradeHistoryAwaitingResume;
    int64_t m_tradeRetentionMs = 300'000;
    // Recording v2 (null when recording.enabled is false or no usable dir).
    std::shared_ptr<recording::LiveService> m_recordingLive;
    std::optional<std::filesystem::path> m_recordingDir;
    QTimer m_recorderTimer;
    // Main thread: every pinned symbol x recorded layer must keep committing columns.
    std::optional<recording::RecorderStallMonitor> m_stallMonitor;
    std::vector<recording::RecorderStallMonitor::Series> m_stallSeries;
    bool m_servesRoller = false;
    std::atomic<bool> m_rollerAttached{false};
    RollerWatermarks m_rollerWatermarks;
    std::function<bool(const std::string&)> m_rollerRunning;
    std::function<void(const std::string&)> m_reseed;
    std::map<std::string, int64_t> m_nextReseedMs;
    // Keys fixed by setCandleHistoryWarming before sessions; values flip once.
    std::map<std::string, std::atomic<bool>> m_candleHistoryReady;
    // Throttled requests are coalesced, never dropped: delivered at the deadline.
    std::set<std::string> m_pendingReseeds;
    QTimer m_reseedTimer;
    void deliverReseeds();
    void requestReseed(const std::string& symbol, const char* why);
    void startRollerServing();
    void checkRecorderProgress(int64_t nowMs);
};
