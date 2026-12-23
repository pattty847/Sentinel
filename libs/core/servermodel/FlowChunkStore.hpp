#pragma once
// Rebuildable FLC1 files only. FlowStore owns the shared RAWL2 catalog/inventory
// and must outlive this store. No network or live-model work belongs here.
#include "FlowStore.hpp"
#include "roller/JournalReader.hpp"
#include "flow/FlowEpoch.hpp"
#include "metrics/MetricsRegistry.hpp"
#include <memory>
#include <tuple>

namespace recording {
void atomicFlowFile(const std::filesystem::path &, const QByteArray &);
class FlowChunkStore {
public:
    struct SourceCheck;
    struct Options {
        std::filesystem::path root;
        sentinel::flow::chunks::RuleValues rules;
        std::map<std::string, uint64_t> bigFloors; // instrument-specific rule identity
        std::chrono::milliseconds rescan{60'000};
        bool lowerPriority = true;
        sentinel::metrics::MetricsRegistry *metrics = nullptr; // outlives store
        // Store-worker notifications. Published bars are decoded before posting
        // to the model; the model never reads an FLC1 file on its thread.
        std::function<void(const std::string&, std::optional<int64_t>, uint64_t)> onIndexChange;
        std::function<void(const std::string&, int64_t, uint64_t,
                           std::vector<sentinel::flow::FlowBar>, std::vector<int64_t>,
                           std::array<uint64_t, 24>)> onDayPublished;
        std::function<void(std::stop_token)> afterRecordForTest;
        std::function<void(int64_t)> afterDayForTest;
        std::function<void(const std::string&)> afterBoundsForTest;
        std::function<void(const std::string&, int64_t)> afterBoundsHourForTest;
        std::function<void(const std::string&, int64_t)> afterDuplicateProbeForTest;
        std::function<void(const std::string&, int64_t)> afterReplayHourForTest;
        std::function<void(const std::string&, int64_t)> afterStatusHourForTest;
        std::function<void(int64_t)> beforeDayLoadForTest;
        std::function<void()> afterAvailabilityReadForTest;
        std::function<void()> afterAvailabilityStatForTest;
        std::function<void()> beforeVerifyForTest;
        std::function<bool()> rejectVerifyForTest;
        std::function<void()> beforeEpochWriteForTest;
        std::function<void()> afterSectionReadForTest;
        std::function<void(int64_t)> afterLocateForTest;
        std::function<void(int64_t, const SourceCheck &)> afterLocatedForTest;
        std::function<void()> beforeReadInvalidationForTest;
        std::function<void()> afterCursorRecordForTest;
        std::function<void(int64_t)> afterCursorProbeForTest;
        std::function<void(int64_t)> afterBoundaryPairForTest;
        std::function<void()> afterArchiveRefreshForTest;
        std::function<std::chrono::steady_clock::time_point()> schedulerNow = [] {
            return std::chrono::steady_clock::now();
        };
        std::chrono::milliseconds damageRetry{60'000}; // test seam; production backoff base
    };
    // Versions fence a reply even if a day is withdrawn and rebuilt under the
    // same epoch before its history job finishes. Zero denotes an absent day.
    struct Stamp {
        uint64_t epoch = 0;
        std::vector<uint64_t> days;
        bool operator==(const Stamp&) const = default;
    };
    struct Payload {
        Stamp stamp;
        uint64_t epoch = 0;
        uint32_t summaryLength = 0;
        uint8_t stepExponent = 0;
        std::vector<uint8_t> bytes;
    };
    struct Range { int64_t fromMs, toMs; bool operator==(const Range &) const = default; };
    struct Availability { uint64_t epoch = 0; std::vector<Range> ranges; };
    struct SourceCheck {
        sentinel::roller::JournalPos cursor, first, last;
        uint64_t stamp = 0, prefix = 0;
        FlowStore::SourceState source = FlowStore::SourceState::Unknown;
        bool boundaryVerified = true; // false only for positions restored from the locator cache
        struct CursorWitness;
        std::shared_ptr<const CursorWitness> witness{}; // from a real first-record read, never a locator
        uint64_t seal = 0; // RAW prefix plus the exact admission dependencies
        // Process-local proof between a restart prepass and the day check. Never serialized.
        struct RestoredBoundaries;
        std::shared_ptr<const RestoredBoundaries> restored{};
    };
    struct HourResult {
        std::optional<SourceCheck> source;
        sentinel::flow::chunks::DaySection section;
        uint32_t late = 0, rejected = 0, regressions = 0;
        // Optional offline evidence; never retained by the store.
        std::vector<sentinel::flow::Trade> accepted, excluded, admitted;
        uint32_t timingDifferences = 0, endpointTimingDifferences = 0;
    };
    FlowChunkStore(FlowStore &sources, Options options);
    ~FlowChunkStore();
    void start();
    void stop();
    void wake();
    FlowStore::PassResult runPass(std::stop_token stop = {});
    // Synchronous startup fences, without building. start/runPass call it too.
    void initialize(std::stop_token stop = {});
    // Offline targeted rebuild, sharing the production scan/composition/writer.
    FlowStore::PassResult rebuildDay(const std::string &instrument, int64_t day, std::stop_token stop = {});
    uint64_t epoch(const std::string &instrument) const;
    Availability sealed(const std::string &instrument, int64_t levelMs);
    std::optional<Payload> read(const std::string &instrument, int64_t levelMs, int64_t startMs);
    using Fingerprint = std::tuple<uint64_t, int64_t, FlowStore::ArchiveProof>;
    struct Snapshot {
        uint64_t epoch = 0, serial = 0;
        int64_t liveFromMs = 0;
        FlowStore::ArchiveProof source;
        std::array<std::vector<Range>, 3> levels;
        Fingerprint fingerprint() const { return {serial, liveFromMs, source}; }
    };
    std::optional<Snapshot> snapshot(const std::string& instrument);
    Fingerprint fingerprint(const std::string& instrument) const;
    std::optional<Stamp> stamp(const std::string& instrument, int64_t level, int64_t start) const;
    // History-worker stat validation for cached frames; never assembles payloads.
    bool verify(const std::string& instrument, int64_t level, int64_t start, const Stamp&);
    // Runs only a short memory operation under the store fence (never I/O).
    bool ifCurrent(const std::string& instrument, int64_t level, int64_t start,
                   const Stamp&, const std::function<void()>& action) const;
    // One serving cache; callback only erases memory, under the store mutex.
    // null day means epoch move (drop every entry of this instrument).
    void onInvalidation(std::function<void(const std::string&, std::optional<int64_t>)> handler);
    std::filesystem::path filePath(const std::string &instrument, int64_t day) const;
    // Canonical independent scan, also used by the read-only offline diff tool.
    HourResult buildHour(const std::string &symbol, int64_t hour,
                         const FlowStoreGridValues &grid, const sentinel::roller::JournalReader &catalog,
                         std::stop_token stop = {}, bool evidence = false);
private:
    struct Admission;
    std::map<std::string, std::shared_ptr<Admission>> admissions_; // passMutex_
    std::filesystem::path gapPath(const std::string&, int64_t) const;
    bool loadBounds(const std::string&, const sentinel::flow::chunks::DayFile&);
    void prepareBounds(const std::string&, const FlowStore::Archive&, std::stop_token);
    void verifyBounds(const std::string&, int64_t, const FlowStore::Archive&, std::stop_token);
    struct Day {
        struct Entry { uint32_t offset = 0, length = 0, summary = 0, crc = 0; uint8_t step = 0; uint64_t identity = 0; };
        uint32_t hours = 0; bool coarse = false; bool invalid = false;
        uint64_t indexRevision = 0;
        bool admissionChanged = false;
        uint32_t held = 0;
        uint32_t visibleHours() const { return invalid ? 0 : hours & ~held; }
        bool visibleCoarse() const { return !invalid && !held && coarse; }
        uint32_t badHours = 0, damageFailures = 0, buildFailures = 0;
        std::chrono::steady_clock::time_point retryAfter{};
        uintmax_t fileSize = 0;
        std::filesystem::file_time_type fileModified{};
        std::array<Entry, 26> entries;
        // Replay validation metadata only; no duplicate journal catalog or bytes.
        std::array<std::optional<SourceCheck>, 24> sources;
    };
    struct Instrument {
        sentinel::flow::chunks::EpochState state;
        std::map<int64_t, Day> days;
        std::set<int64_t> validationPending; // discovered work, including a cold first backfill
        bool initialized = false;
        uint64_t serial = 0;
        int64_t oldestSourceDay = INT64_MAX;
        uint64_t generation = UINT64_MAX;
        uint64_t integrity = UINT64_MAX;
        sentinel::metrics::Counter *late = nullptr, *regressions = nullptr, *failures = nullptr, *hours = nullptr;
        sentinel::metrics::Gauge *pending = nullptr;
    };
    FlowStore &sources_;
    Options options_;
    mutable std::mutex mutex_;
    std::function<void(const std::string&, std::optional<int64_t>)> invalidate_;
    void changed(const std::string&, std::optional<int64_t> day); // mutex held
    void updatePending(Instrument&); // mutex held; never performs I/O
    std::optional<Stamp> stampLocked(const std::string&, int64_t, int64_t) const;
    std::optional<std::pair<uint64_t, std::array<std::vector<Range>, 3>>> scanLevels(const std::string&);
    std::mutex passMutex_, wakeMutex_;
    std::condition_variable wakeCv_;
    bool woken_ = false;
    std::map<std::string, Instrument> instruments_;
    std::stop_source stopSource_;
    std::thread thread_;
    std::filesystem::path checked(const std::filesystem::path &) const;
    FlowStore::Archive sharedArchive(const std::string &, std::stop_token);
    void write(const std::filesystem::path &, const std::vector<uint8_t> &);
    std::optional<sentinel::flow::chunks::DayFile> load(const std::string &, int64_t,
                                                       std::optional<uint64_t> expectedRevision = {});
    void initializeInstrument(const std::string &, const FlowStore::Archive &);
    void transition(const std::string &, int64_t);
    void finishPending(const std::string &, int64_t);
    void buildDay(const std::string &, int64_t, const FlowStore::Archive &, std::stop_token,
                  FlowStore::PassResult &);
    bool unchanged(const std::string &, int64_t, const FlowStore::Archive &, std::stop_token);
    std::optional<SourceCheck> locateHour(const std::string &, int64_t,
                                          const sentinel::roller::JournalReader &, std::stop_token,
                                          bool requireClosed = false);
    void notifyLive(const std::string&, const sentinel::flow::chunks::DayFile&, uint64_t serial);
    void restoreLive(const std::string&, std::optional<int64_t> only = {});
    void publish(const std::string &, const sentinel::flow::chunks::DayFile &,
                 std::optional<uint64_t> expectedRevision = {});
    std::filesystem::path locatorPath(const std::string &, int64_t) const;
    void saveLocators(const std::string &, const sentinel::flow::chunks::DayFile &,
                      const std::array<std::optional<SourceCheck>, 24> &);
    std::array<std::optional<SourceCheck>, 24> loadLocators(const std::string &,
                      const sentinel::flow::chunks::DayFile &);
    void loop(std::stop_token);
};
} // namespace recording
