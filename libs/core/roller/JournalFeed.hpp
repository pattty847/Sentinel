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
    // Same accepted Coinbase frame and aggressor convention, before a
    // duplicate would be discarded. Never delivered to ordinary consumers.
    std::function<void(const Trade&)> onDuplicateTrade;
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
    // Trade delivery depends only on the connection and the predecessor: a
    // frame's trades are delivered when its own sequence decision accepts them
    // (and the trade-id window has not seen them); that decision reads only the
    // predecessor and whether a connection start is pending, never the withheld
    // book, the unanchored flag or a receipt (receipts never move the
    // predecessor). So a fresh feed decides every record exactly as continuous
    // replay once it has applied a settling record: a transport-up, a journal
    // boundary after its first record, or a Coinbase frame whose sequence
    // anchors (SequenceContinuity::anchors; accepted or rejected, the
    // predecessor is then its value). Only the records up to and including the
    // first settling one can differ. Trade-only consumers (FlowStore trade
    // replays and sealed hours, the candle restore) start fresh at their
    // warm-up record and use tradeEntry() so that this happens before their
    // window (SequenceContinuityTradeEntry tests).
    //
    // Book consumers (the roller's snapshot fallback, FlowStore's grid
    // fallback) need the whole state at their entry snapshot. No sequence state
    // survives a transport-up or a journal boundary (new run, gap, torn or
    // unindexed tail, connection change without transport-up), so replaying
    // from the latest such record at or before `at` (prime() up to `at`) meets
    // `at` with exactly the state continuous replay has there. The search walks
    // files backwards with quiet cursors and the normal gap rules; it applies
    // nothing and reads no payload except snapshot candidates.
    struct Entry {
        JournalPos from, at;
        int64_t fromMs = 0, atMs = 0;  // receive times
        size_t files = 0;              // journal files from `from` to `at`, inclusive
        size_t probedFiles = 0;
        uint64_t probeDecodedRecords = 0;
        Venue venue = Venue::Coinbase;
    };
    // Includes every opened probe, even lookahead and unsuccessful snapshot searches.
    struct ProbeWork {
        size_t filesThrough = 0;
        uint64_t decoded = 0;
        bool clean = true;
        void observe(const JournalReader& cursor);
    };
    struct EntryCancelled : std::runtime_error {
        EntryCancelled() : std::runtime_error("journal entry cancelled") {}
    };
    // `at` must be a record of the catalog. Throws EntryCancelled.
    static Entry entryAt(const JournalReader& catalog, const JournalPos& at,
                         const std::function<bool()>& cancelled = {});
    // The snapshot fallback: `at` is the latest own snapshot with receive time
    // <= receiveMs in a file opened by then (its file's venue decides what a
    // snapshot is). A Kalshi entry has no sequence state: from == at.
    // Nullopt when there is none. Throws EntryCancelled.
    static std::optional<Entry> coldEntry(const JournalReader& catalog, int64_t receiveMs,
                                          const std::function<bool()>& cancelled = {}, ProbeWork* work = nullptr);
    // A trade consumer starting fresh at `start` (its warm-up record) whose
    // window opens at receive time fenceMs. Nullopt: a settling record lies in
    // [start, the first record received at or after fenceMs), so every record
    // received from fenceMs on is decided exactly as continuous replay (the
    // base start; normally `start` itself, a sequenced frame). Otherwise the
    // records to prime first: from the latest settling record before `start`
    // (or the start of its chain) to at = start, the later of the last
    // anchoring frame and the last transport-up or boundary. Routed (v2) and
    // Kalshi starts keep their base start (nullopt). Throws EntryCancelled.
    static std::optional<Entry> tradeEntry(const JournalReader& catalog, const JournalPos& start, int64_t fenceMs,
                                           const std::function<bool()>& cancelled = {});
    // A trade consumer's entry: `reader` is a fresh cursor at `start` (nothing
    // read yet, or `start` read and handed back to the caller). When tradeEntry
    // asks for it, replaces `reader` by a cursor that primed this feed up to
    // `start`, with `start` put back as its next record. Returns whether it
    // primed; nullopt when cancelled.
    std::optional<bool> enterTrades(JournalReader& reader, const JournalPos& start, int64_t fenceMs,
                                    const std::function<bool()>& cancelled = {});
    // Reads `reader` (positioned at entry.from) through prime() until entry.at,
    // which is put back as the next record. Primed records; nullopt when
    // cancelled before reaching it.
    std::optional<uint64_t> primeTo(JournalReader& reader, const Entry& entry,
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
