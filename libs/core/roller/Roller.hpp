#pragma once
#include "Grid.hpp"
#include "JournalFeed.hpp"

namespace sentinel::roller {
struct RollOptions {
    std::filesystem::path journalRoot, outputRoot;
    std::string product;
    int64_t fromMs = 0, toMs = 0; // [from,to), complete UTC minutes
    nlohmann::json overrides = nlohmann::json::object();
    bool dryRun = false;
    // Optional process counters retained across daily recorders and retries.
    sentinel::metrics::Counter* minuteColumnsCounter = nullptr;
    sentinel::metrics::Counter* writeErrorsCounter = nullptr;
    // Crash/lifecycle seam: invoked after a processed record, before a possible
    // checkpoint fence. Throw to interrupt; the next run must recover identically.
    std::function<void(uint64_t)> afterRecordForTest;
    // Shadow-only source: returns durable journal records, including warmup.
    // A false return is cancellation/EOF, never a synthetic tick.
    std::function<bool(JournalReader&, JournalRecord&)> nextRecord;
    std::function<void(int64_t)> onCommitted;
    // Once per UTC day, after grid validation and before the model tap's trades.
    std::function<void(int64_t, const Grid&, const nlohmann::json&)> onGrid;
    std::function<bool()> cancelled;
    bool productWriterLease = false;
    std::function<void(const std::string&)> onInvalid;
    std::function<void(const JournalRecord&)> onApplied;
    // History publication: committed minutes only (Publication::Finals). Not
    // part of the checkpoint policy hash.
    std::function<void(std::shared_ptr<const recording::Hmc2Record>)> publisher;
    // Live-lead seam, on the calling thread: the day's recorder and journal feed
    // once both exist, then (nullptr, nullptr, 0) before either is destroyed.
    std::function<void(recording::BookRecorder*, const JournalFeed*, int64_t dayEndMs)> onRecorder;
    // Model-tap seam (Journal live feed), on the calling thread: the
    // day's feed after roll() installed its callbacks, before the first record.
    // The tap may chain them (observing levels before the recorder takes them).
    // The feed lives until onRecorder(nullptr, nullptr, 0). Not policy.
    std::function<void(JournalFeed&)> onFeed;
    bool useAnchors = true, writeAnchors = true;
    bool allowGrowingEnd = false; // hourly oracle keeps day policy and anchors at each completed end
    std::filesystem::path anchorRoot; // empty means outputRoot; rebuild uses scratch HMC2
    // LiveSource validates against its handshake ceiling before any installation.
    std::function<bool(const JournalPos&)> anchorAllowed;
    std::function<void(const JournalPos&, const JournalBook&, bool, bool cursorApplied, int64_t receiveMs)> onAnchorRestore;
    // Reuse the model tap's durable book; batch replay maintains its own otherwise.
    std::function<std::pair<JournalBook,bool>()> anchorBook;
    std::function<void(int64_t)> afterAnchorForTest;
    bool anchorFailuresFatal = false; // rebuild-anchors: sidecars are the requested product
    // Boundary/error-path injection only; never used on the journal record hot path.
    std::function<std::vector<uint8_t>(recording::BookRecorder&)> anchorExportForTest;
    std::function<std::unique_ptr<JournalReader>(const JournalPos&)> anchorReaderForTest;
    std::function<bool(JournalReader&, JournalRecord&)> anchorOverlapReadForTest;
    // Observe recorder drains at checkpoint fences (cadence tests only).
    std::function<void()> afterFenceForTest;
    // Derived 1h/1d store to invalidate after durable HMC2 writes. Empty uses
    // rollupRootFor's sibling default. Not recorder/checkpoint policy.
    std::filesystem::path rollupRoot;
    // Serving ShadowRoller keeps checkpointing when derived-file deletion fails.
    // Offline backfill leaves this false and fails before checkpointing.
    bool rollupInvalidationBestEffort = false;
    sentinel::metrics::Counter* rollupInvalidationFailuresCounter = nullptr;
};
void registerAnchorMetrics(metrics::MetricsRegistry&, const std::string& product);
// Atomically replace and fsync a checkpoint in an already durable parent.
void writeCheckpoint(const std::filesystem::path&, const nlohmann::json&);
void validateOutputProduct(const std::filesystem::path& root, const std::string& product);
// The product's checkpoint (roller.json) as roll() accepts it, nullopt when there
// is none. Throws on unreadable JSON or a rollerVersion/product mismatch. The
// serving roller publishes a cutoff only from a checkpoint this accepts.
std::optional<nlohmann::json> loadCheckpoint(const std::filesystem::path& root, const std::string& product);
// The cutoff a loaded checkpoint may publish for serving: the end of its
// contiguous committed prefix, from the per-day states. roll() writes the latest
// processed day's cutoff into the flat committedThroughMs, so a later day rolled
// after an unfinished one would otherwise claim the unfinished day's tail. The
// prefix stops at the first unfinished day's own cutoff, or at the end of the
// last day before a day that starts later than that end (a day never rolled).
int64_t committedPrefixMs(const nlohmann::json& checkpoint);
nlohmann::json roll(const RollOptions& options);
nlohmann::json diff(const std::filesystem::path& a, const std::filesystem::path& b,
                    const std::string& product, const std::string& layer, int64_t from, int64_t to,
                    int64_t tfMs = 60'000, bool strictJournal = false);
int64_t parseTime(const std::string& text);
int rollMain(int argc, char** argv);
int diffMain(int argc, char** argv);
} // namespace sentinel::roller
