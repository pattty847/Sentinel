#pragma once
#include "flow/FlowCodec.hpp"
#include "flow/FlowScales.hpp"
#include "protocol/TradeHistoryWire.hpp"
#include <chrono>
#include <array>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <mutex>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <stop_token>
#include <thread>

namespace sentinel::roller { class JournalReader; struct JournalPos; }
namespace sentinel::flow::fill { struct Gap; }
namespace sentinel::flow::admission { struct State; struct Tape; }
namespace recording {
struct FlowStoreGridValues {
    sentinel::flow::FlowScales scales;
    double sizeFloor = 0;
    uint64_t configHash = 0;
    bool hasHmc2 = false;
    bool operator==(const FlowStoreGridValues &) const = default;
};
// Resolve symlinks and reject overlap in either direction with source, rollup,
// and protected recording roots.
std::filesystem::path flowRootFor(const std::string &configured, const std::filesystem::path &hmc2Root,
                                  const std::filesystem::path &journalRoot,
                                  const std::filesystem::path &rollupRoot = {},
                                  const std::vector<std::filesystem::path> &protectedRoots = {});

// Derived 1m trade bars. Persistent builds run on a dedicated background thread;
// bounded one-shot second windows use the caller's history worker.
// The owner must stop the store before destroying its watermark provider.
class FlowStore {
  public:
    struct Options {
        std::filesystem::path hmc2Root, journalRoot, root;
        std::vector<std::string> symbols;
        // Maximum committed hourThroughMs across the product's recorder layers.
        std::function<int64_t(const std::string &)> hourThrough;
        std::chrono::milliseconds rescan{60'000};
        std::filesystem::path rollupRoot;
        std::vector<std::filesystem::path> protectedRoots;
        // Tests keep the worker schedulable when timing stop/join.
        bool lowerPriority = true;
        // Cancellation-aware synchronization seam, called on the builder after a record.
        std::function<void(std::stop_token)> afterRecordForTest;
        std::function<void()> afterAnchorRecordForTest;
        // Physical records decoded by cold probing, priming and grid replay. Zero on reuse.
        std::function<void(uint64_t)> gridDecodedForTest;
        std::function<void(const std::filesystem::path &)> beforeCommitForTest;
        std::function<void()> afterCatalogConstructForTest;
        std::function<void()> afterWakeForTest;
        std::function<void(std::stop_token)> afterInventoryFileForTest;
        std::function<void()> afterBuilderStartForTest;
        std::function<void()> beforeSeedForTest;
        std::function<std::chrono::steady_clock::time_point()> seedNow = [] {
            return std::chrono::steady_clock::now();
        };
        std::function<int64_t()> nowMs = [] {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
        };
        // Empty disables trade fills. A fixture catalog is opt-in for offline
        // tools/tests only. Neither option ever initiates a network request.
        std::filesystem::path tradeFillRoot;
        bool fixtureTradeFillsForTest = false;
        // Optional server-owned background queue. Store constructors and
        // standalone readers never create a network transport.
        std::function<void(std::span<const sentinel::flow::fill::Gap>)> submitTradeGaps;
    };
    struct PassResult {
        uint64_t built = 0, failed = 0;
        bool stopped = false;
    };
    struct Range {
        int64_t fromMs = 0, toMs = 0; // half-open, including known empty buckets
        std::string status; // complete, partial, building, unrecorded
        sentinel::flow::FlowScales scales;
        uint32_t revision = 0; // FLD1 day generation, including empty store ranges
    };
    struct Reply {
        std::vector<sentinel::flow::FlowBar> bars;
        std::vector<uint32_t> revisions; // parallel to bars, from the FLD1 index
        std::vector<Range> ranges;
        int64_t sealedThroughMs = 0;
        // True if any intersecting hour is still awaiting store coverage.
        bool building = false;
        uint64_t secondRevision = 0;
    };
    explicit FlowStore(Options options);
    ~FlowStore();
    FlowStore(const FlowStore &) = delete;
    FlowStore &operator=(const FlowStore &) = delete;
    void start();
    void stop(); // idempotent, cancels replay and joins
    void wake();
    PassResult runPass(std::stop_token stop = {}); // synchronous test/offline entry; serialized
    // Thread-safe disk read, intended for the history worker pool. No journal replay.
    // Minute bucket starts in [fromMs, toMs); requests must be UTC minute aligned.
    Reply window(const std::string &symbol, int64_t fromMs, int64_t toMs);
    static constexpr int64_t kMaxReplayWindowMs = 3'600'000;
    // One-shot 1s replay; worker-local cursor over the cached catalog, no persistent writes.
    Reply buildWindow(const std::string &symbol, int64_t fromMs, int64_t toMs,
                      std::stop_token stop = {});
    struct TradeWindow {
        std::vector<protocol::tradewire::Row> rows;
        bool partial = false;
        int64_t coveredFromMs = 0, coveredToMs = 0;
    };
    // Worker-only bounded read through the same JournalReader catalog as buildWindow.
    TradeWindow readTrades(const std::string &symbol, int64_t fromMs, int64_t toMs,
                           size_t limit, std::stop_token stop = {});
    // Contiguous built-through closed-hour watermark; safe on a history worker.
    int64_t sealedThroughMs(const std::string &symbol) const;
    // Model-thread journal clock floor; the builder uses it only under the index lock.
    void setLiveRetentionFloor(const std::string &symbol, int64_t hourMs);
    std::optional<int64_t> liveRetentionFloor(const std::string &symbol) const;
    std::filesystem::path filePath(const std::string &symbol, int64_t dayMs) const;
    const std::filesystem::path &root() const { return options_.root; }

    // Shared archive service for derived stores. Refresh serializes with FLD1's
    // pass, retains its invalidations, and never constructs a second catalog.
    struct Archive {
        std::shared_ptr<const sentinel::roller::JournalReader> catalog;
        std::vector<int64_t> days;
        uint64_t generation = 0, integrity = 0;
    };
    Archive archive(const std::string &symbol, std::stop_token stop = {});
    struct ArchiveProof {
        uint64_t revision = 0;
        // Verified negative prefix only; an empty/failed inventory is unknown.
        std::optional<int64_t> unrecordedBeforeMs;
        bool operator==(const ArchiveProof&) const = default;
    };
    ArchiveProof archiveProof(const std::string &symbol) const;
    enum class SourceState { Unknown, Present, ReceiveTailOnly, Absent };
    SourceState sourceState(const std::string &symbol, int64_t from, int64_t to,
                            bool sealedEvidence = false, int64_t tailMs = 60'000) const;
    FlowStoreGridValues gridFor(const std::string &symbol, int64_t day,
                               const sentinel::roller::JournalReader &catalog, std::stop_token stop = {});
    // Read-only conformance/audit entry: the same fallback, without consulting HMC2.
    static FlowStoreGridValues journalGridFor(const std::string &symbol, int64_t day,
                               const sentinel::roller::JournalReader &catalog, std::stop_token stop = {});
    const Options &options() const { return options_; }
    std::shared_ptr<const sentinel::flow::admission::State> admission(const std::string&) const;
    uint64_t secondRevision(const std::string&) const;
    // Called on the I/O strand. Under the lock the action may only insert
    // into the precharged write queue, never touch a socket or a file.
    bool ifSecondCurrent(const std::string&, uint64_t revision, const std::function<void()>&) const;
    // Same source identity primitives as FLD1; the terminal file always uses
    // its complete seal block prefix, independent of later append/close state.
    uint64_t archiveStamp(const std::string &symbol, const sentinel::roller::JournalReader &catalog,
                          const sentinel::roller::JournalPos &first, const sentinel::roller::JournalPos &last,
                          std::stop_token stop = {});
    static uint64_t prefixIdentity(const sentinel::roller::JournalReader &catalog,
                                  const sentinel::roller::JournalPos &first,
                                  const sentinel::roller::JournalPos &last, std::stop_token stop = {});

  private:
    friend class FlowChunkStore;
    void setAdmission(const std::string&, std::shared_ptr<const sentinel::flow::admission::State>);
    void suspendAdmission(const std::string&);
    std::map<std::string, std::shared_ptr<const sentinel::flow::admission::State>> admission_;
    struct FileIdentity {
        uintmax_t size = 0;
        std::filesystem::file_time_type modified{};
        bool present = false;
        bool operator==(const FileIdentity &) const = default;
    };
    using ReplaySources = std::vector<std::pair<std::filesystem::path, FileIdentity>>;
    static ReplaySources replaySources(const sentinel::roller::JournalReader&,
                                      const sentinel::roller::JournalPos&, const sentinel::roller::JournalPos&);
    struct Replay {
        std::shared_ptr<const sentinel::flow::admission::Tape> tape;
        uint64_t identity = 0, used = 0;
        ReplaySources sources;
        FlowStoreGridValues grid;
    };
    std::map<std::pair<std::string, int64_t>, Replay> replayCache_; // indexMutex_, two bounded hours
    uint64_t replayUse_ = 0;
    std::shared_ptr<const sentinel::flow::admission::Tape> replayHour(const std::string&, int64_t,
        const FlowStoreGridValues&, const sentinel::roller::JournalReader&,
        const std::shared_ptr<const sentinel::flow::admission::State>&, std::stop_token);
    Options options_;
    std::mutex passMutex_, wakeMutex_;
    std::timed_mutex archiveMutex_;
    std::condition_variable wakeCv_;
    bool woken_ = false;
    std::chrono::steady_clock::time_point lastWindowWake_{};
    struct FallbackGrid {
        std::array<uint8_t, 32> prefix;
        FlowStoreGridValues grid;
        std::shared_ptr<const sentinel::roller::JournalPos> start;
        bool publishAttempted = false;
    };
    std::mutex gridMutex_;
    std::map<std::pair<std::string, int64_t>, FallbackGrid> fallbackGrids_;
    std::optional<FallbackGrid> readFallbackGrid(const std::string &symbol, int64_t day,
                                                const std::array<uint8_t, 32> &prefix) const;
    void publishFallbackGrid(const std::string &symbol, int64_t day, const FallbackGrid &saved,
                             std::stop_token stop) const;
    FlowStoreGridValues resolveGrid(const std::string &symbol, int64_t day, const std::filesystem::path &hmcPath,
                                    const sentinel::roller::JournalReader &catalog, std::stop_token stop,
                                    bool publish = false);
    struct DayIndex {
        uint32_t hours = 0, revision = 0;
        std::string sources; // sidecar manifest
        std::vector<std::filesystem::path> sourcePaths;
        std::array<uint8_t, 32> fingerprint{};
        FlowStoreGridValues grid;
        std::filesystem::path gridPath; // current HMC2 generation, transient
        bool gridKnown = false;
        FileIdentity file, state;
        bool valid = false;
    };
    mutable std::mutex indexMutex_;
    std::map<std::pair<std::string, int64_t>, DayIndex> index_;
    std::map<std::string, int64_t> builtThrough_;
    std::set<std::pair<std::string, int64_t>> missingJournalLogged_; // indexMutex_
    std::map<std::string, int64_t> liveRetentionFloor_;
    std::map<std::string, std::map<std::filesystem::path, FileIdentity>> journalInventory_;
    std::set<std::string> journalProductDirectories_; // indexMutex_; retain across inventory failures
    mutable std::mutex catalogMutex_;
    std::map<std::string, std::shared_ptr<sentinel::roller::JournalReader>> catalogs_;
    std::map<std::string, std::map<int64_t, std::filesystem::path>> hmcPaths_;
    // Earliest segment open per UTC day. Missing symbol means inventory unknown.
    // RAWL2 rotates on every receive-clock hour change, including regressions.
    std::map<std::string, std::map<int64_t, int64_t>> sourceDays_; // indexMutex_
    std::map<std::string, int64_t> sourceKnownBeforeDay_; // only days closed when inventoried
    std::map<std::string, ArchiveProof> archiveProofs_; // indexMutex_; successful refresh only
    std::shared_ptr<sentinel::roller::JournalReader> catalogFor(const std::string &symbol,
                                                             std::stop_token stop);
    struct ArchiveChanges { std::set<std::filesystem::path> changed, added; bool structural = false; };
    std::map<std::string, ArchiveChanges> archiveChanges_; // archiveMutex_
    std::map<std::string, uint64_t> archiveGenerations_, archiveIntegrity_; // archiveMutex_
    void refreshArchive(const std::string &symbol, std::stop_token stop);
    std::map<std::string, int64_t> firstHour_; // indexMutex_ for map access
    std::map<std::pair<std::string, int64_t>, uint64_t> buildFailures_; // builder thread only
    std::stop_source stopSource_;
    std::thread thread_, seedThread_;
    struct SeedState {
        std::mutex mutex;
        bool done = false;
        unsigned failures = 0;
        std::chrono::steady_clock::time_point retryAt{}, lastWarning{};
        std::string lastError;
    };
    std::map<std::string, SeedState> seedStates_; // fixed after construction
    std::mutex seedWakeMutex_;
    std::condition_variable seedCv_;
    void builderLoop(std::stop_token stop);
    void seedLoop(std::stop_token stop);
    void seedReadySymbols(std::stop_token stop);
    bool seedBuiltThrough(const std::string &symbol, std::stop_token stop);
    void passSymbol(const std::string &symbol, std::stop_token stop, PassResult &result);
    void writeDay(const sentinel::flow::DayFile &day, uint32_t hours, uint32_t revision,
                  const FlowStoreGridValues &grid, const std::string &sources,
                  std::stop_token stop);
    bool ownedPath(const std::filesystem::path &path) const;
    static FileIdentity stamp(const std::filesystem::path &path);
    DayIndex loadIndex(const std::string &symbol, int64_t day) const;
    DayIndex indexFor(const std::string &symbol, int64_t day);
    void publishIndex(const std::string &symbol, int64_t day, const DayIndex &index);
    void refreshBuiltThrough(const std::string &symbol);
    void logMissingJournalDay(const std::string &symbol, int64_t day);
    std::optional<bool> journalSourceCanReachDay(const std::string &symbol, int64_t day) const;
    void noteBuildFailure(const std::string &symbol, int64_t hour, const std::string &reason);
    std::filesystem::path journalDirectory(const std::string &symbol);
    std::map<std::filesystem::path, FileIdentity> inventory(const std::string &symbol, std::stop_token stop);
};
} // namespace recording
