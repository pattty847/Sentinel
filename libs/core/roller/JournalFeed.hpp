#pragma once
#include "JournalReader.hpp"
#include "marketdata/model/TradeData.h"
#include "servermodel/BookRecorder.hpp"
#include "TradeRecordWindow.hpp"
#include "KalshiDecoder.hpp"
#include "marketdata/SequenceContinuity.hpp"

namespace sentinel::roller {
// Native-price durable book, also used by the journal model tap. Boundary
// serialization preserves doubles exactly; it does not synthesize snapshots.
struct JournalBook {
    bool valid = false;
    int64_t envelopeMs = 0;
    std::map<double,double> bids, asks;
    void clear() { valid = false; bids.clear(); asks.clear(); }
    void apply(int64_t envelope, const std::vector<recording::Level>& levels);
    void snapshot(int64_t envelope, const std::vector<recording::Level>& levels) {
        bids.clear(); asks.clear(); apply(envelope, levels); valid = true;
    }
    nlohmann::json exportState() const;
    static JournalBook fromState(const nlohmann::json&);
};
// Single producer. Parsing and callbacks use receive time, never a host clock.
// Coinbase sequence continuity is decided by SequenceContinuity. Replay's own
// recovery: a Reject invalidates the book (observation time stops) and nothing
// is delivered from it until the validator accepts a repairing snapshot.
class JournalFeed {
public:
    explicit JournalFeed(std::string product) : product_(std::move(product)) {}
    std::function<void(int64_t, int64_t, std::vector<recording::Level>)> onSnapshot, onUpdates;
    std::function<void(int64_t, const std::string&)> onInvalid;
    // Aggressor side (Coinbase's maker side flipped once, here).
    std::function<void(const Trade&)> onTrade;
    std::function<void(bool)> onConnection;
    std::function<void(int64_t)> onTick;
    // A capture connection change: a journal boundary (new run or connection
    // id, or a gap), TransportUp, TransportDown or CaptureStopped. Not state:
    // never exported, imported or replayed by itself.
    std::function<void()> onConnectionChange;
    void apply(const JournalRecord& input);
    // Boundary-only, validated before installation; never emits an event.
    nlohmann::json exportState() const;
    void importState(const nlohmann::json&);
    // Last 16K trade occurrences, including duplicates; not serialized.
    static constexpr size_t TradeIdWindowCapacity = TradeRecordWindow::Capacity;
    size_t retainedTradeIds() const { return tradeWindow_.uniqueIds(); }
    // Cold boundary snapshot for candle restore; no hot-path set copy.
    std::unordered_set<std::string> tradeIds() const { return tradeWindow_.ids(); }
    struct TradeSeedStats {
        size_t records = 0, ids = 0, segments = 0;
        uint64_t decodedRecords = 0;
        bool degraded = false;
        double ms = 0;
    };
    // Rebuild only dedupe state; preserves feed state and emits no callbacks.
    // inclusive is true for an already-applied anchor cursor, false for a
    // snapshot fallback or a midnight anchor's not-yet-applied resume cursor.
    TradeSeedStats seedTradeIds(const std::vector<JournalFile>& files,
                               const JournalPos& cursor, bool inclusive);
    // Coinbase decisions so far, per reason; not serialized.
    const marketdata::SequenceContinuity& continuity() const { return continuity_; }
    // Applies a record with every callback, the trade-id window and logging
    // muted: cold entry replay before the entry point, whose output is discarded.
    void prime(const JournalRecord& input);
    // Cold entry for a Coinbase day roll without a usable anchor. `at` is the
    // latest own snapshot with receive time <= receiveMs in a file opened by
    // then (the snapshot fallback's choice). Replaying from `from` with this
    // feed (prime() up to `at`) gives the exact sequence state continuous replay
    // has at `at`: `from` is the latest point at or before `at` after which
    // nothing earlier can affect that state, found by replaying files backwards
    // with JournalFeed itself:
    //  - a journal boundary (new run, gap, connection change without
    //    transport-up, the journal's first record), or
    //  - the transport-up of a direct connection whose first sequence decision
    //    is a start at 0 (only a start decision reads the carried start history).
    // A connection that starts above 0 (or a routed stream, whose starts never
    // reset it) steps back one connection at a time, to the run start at worst.
    struct ColdEntry {
        JournalPos from, at;
        int64_t fromMs = 0, atMs = 0;  // receive times
        size_t files = 0;              // journal files from `from` to `at`, inclusive
        size_t probedFiles = 0;        // files replayed to find `from`
    };
    // Nullopt when there is no such snapshot, or when cancelled (the caller stops).
    static std::optional<ColdEntry> coldEntry(const JournalReader& catalog, int64_t receiveMs,
                                              const std::function<bool()>& cancelled = {});
private:
    Venue venue_ = Venue::Coinbase;
    KalshiDecoder kalshi_;
    void applyCoinbase(const JournalRecord&, int64_t local);
    void applyKalshi(const std::string& payload, int64_t local);
    void applyReceipt(const std::string& payload, int64_t local);
    std::string product_, run_;
    uint64_t connection_ = 0;
    int64_t lastLocal_ = 0;
    marketdata::SequenceContinuity continuity_;
    // What the last apply() decided, for coldEntry()'s probe feeds only.
    struct Probe {
        bool boundary = false, frame = false;
        marketdata::SequenceContinuity::FrameKind kind{};
        marketdata::SequenceContinuity::Result decision;
    };
    Probe* probe_ = nullptr;
    bool muted_ = false;
    bool anchored_ = false; // the book holds an accepted snapshot
    // Retained across run/connection boundaries; reconnect snapshots resend trades.
    TradeRecordWindow tradeWindow_;
    struct PendingTrade {
        Trade trade;
        std::optional<uint64_t> numericId;
        size_t order;
        bool fresh = false;
    };
    std::vector<PendingTrade> frameTrades_; // Reuse storage across frames.
    bool rememberTradeId(const std::string& id);
    void collectTrades(const nlohmann::json&, int64_t local);
    void invalid(int64_t local, const std::string& reason);
};
} // namespace sentinel::roller
