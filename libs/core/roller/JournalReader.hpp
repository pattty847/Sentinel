#pragma once
#include "marketdata/SequenceContinuity.hpp"
// Header identity travels in typed record fields, never in opaque product metadata.
// These in-memory fields are not part of journal positions or checkpoint formats.
// A catalog lives as long as its roller worker or FlowStore symbol and spans every
// file of a product: it keeps only the header fields below, never parsed headers,
// and cursor copies share it.
#include "capture/RawCapture.hpp"
#include "InstrumentSpec.hpp"
#include <filesystem>
#include <deque>
#include <functional>
#include <memory>
#include <stop_token>
#include <stdexcept>

namespace sentinel::metrics { class MetricsRegistry; }

namespace sentinel::roller {
// An absent product history is distinct from an unreadable or corrupt journal.
class NoJournalFiles : public std::runtime_error {
public:
    explicit NoJournalFiles(const std::string& product)
        : std::runtime_error("no journal files for " + product) {}
};
// Register before starting product workers. Counts distinct damaged regions seen
// by this process, including anchor scans; replay does not count them again.
void registerJournalMetrics(metrics::MetricsRegistry&, const std::string& product);
struct JournalPos {
    std::string product, run;
    uint64_t block = 0;
    uint32_t record = 0;
    bool operator==(const JournalPos&) const = default;
};
void to_json(nlohmann::json& j, const JournalPos& p);
void from_json(const nlohmann::json& j, JournalPos& p);
// The header fields readers use. Metadata and instrument are immutable and shared
// by every file of the catalog whose value is byte-identical (normally a run).
struct JournalFile {
    std::filesystem::path path;
    std::string run;           // run_id
    uint64_t segment = 0;
    uint64_t firstBlock = 0;   // first_block_ordinal
    int64_t runStartedNs = 0;  // run_started_system_ns
    int64_t openedNs = 0;      // opened_system_ns
    int formatVersion = 1;
    Venue venue = Venue::Coinbase;
    std::shared_ptr<const nlohmann::json> metadata;   // product_metadata
    std::shared_ptr<const nlohmann::json> instrument; // header instrument, null when absent
    bool superseded = false;
};
struct JournalRecord {
    capture::Record record;
    JournalPos pos;
    nlohmann::json metadata;
    bool gapBefore = false;
    int version = 1;
    Venue venue = Venue::Coinbase; // Also the default for fanout/synthetic records.
    nlohmann::json instrument; // Exact header block, null when absent.
};
// A record validated once and held for replay: payload and header fields, with
// metadata and instrument shared with the reader's catalog entry the record came
// from, never copied. JournalReader::next() rebuilds the full record.
struct HeldRecord {
    capture::Record record;
    JournalPos pos;
    bool gapBefore = false;
    int version = 1;
    Venue venue = Venue::Coinbase;
    std::shared_ptr<const nlohmann::json> metadata, instrument;
    // deque map and partly filled end blocks, charged once per held container
    static constexpr uint64_t ContainerBytes = 16 * 1024;
    // A conservative ceiling on the heap this record retains: its deque slot plus
    // 16 bytes (std::deque block slack and map share measured under 3 bytes per
    // record), and each heap-backed string's allocation rounded up to a size class.
    uint64_t bytes() const {
        return sizeof(HeldRecord) + 16 + stringHeap(record.payload) + stringHeap(pos.product) +
               stringHeap(pos.run);
    }
    // Allocator size classes are at most 25% apart above 128 bytes (16-byte steps
    // below), and allocations from 32 KiB use whole 16 KiB pages.
    static uint64_t allocation(uint64_t n) {
        uint64_t step = 16;
        if (n > 128) {
            uint64_t power = 128;
            while (power * 2 < n) power *= 2;
            step = power / 4;
        }
        if (n >= 32 * 1024 && step < 16 * 1024) step = 16 * 1024;
        return (n + step - 1) / step * step;
    }
    static uint64_t stringHeap(const std::string& s) {
        const auto* data = reinterpret_cast<const char*>(s.data());
        const auto* self = reinterpret_cast<const char*>(&s);
        return data >= self && data < self + sizeof(s) ? 0 : allocation(s.capacity() + 1);
    }
};
// One product, header order (run start, run id, segment), one decoded block at
// a time. Reopen at a saved position to poll an open file; EOF is not a tick.
class JournalReader {
public:
    // The test hook runs after each header read, before the next stop check.
    JournalReader(std::filesystem::path root, std::string product,
                  std::optional<JournalPos> start = {}, std::stop_token stop = {},
                  std::function<void()> afterHeaderForTest = {});
    // A cursor over a previously validated file catalog; does not walk directories.
    JournalReader(const JournalReader& catalog, std::optional<JournalPos> start);
    bool next(JournalRecord& out);
    // Consume the inclusive applied cursor, or retain a proven gap successor
    // for normal feed invalidation. Any unreported mismatch remains fatal.
    void skipApplied(const JournalPos& applied);
    // Return validated records in reverse order to replay without decoding twice.
    void putBack(JournalRecord record);
    // Compact form of a record this reader returned, sharing metadata and
    // instrument with the catalog entry at the record's position. Throws when
    // there is no such entry or it does not serialize identically (1 is not
    // 1.0): such a record is not held, and anchor restore rejects the anchor.
    HeldRecord hold(JournalRecord record) const;
    // Replay held records in order, after any putBack records and before reading
    // on. Takes the container itself; at most one held batch is pending.
    void putBackHeld(std::deque<HeldRecord> records);
    const std::vector<JournalFile>& files() const { return *files_; }
    bool pending() const { return pending_; }
    uint64_t decodedRecords() const { return anchorDecoded_ + decoded_ + (reader_ ? reader_->result().decodedRecords : 0); }
    // Observed damage in the scanned interval: corrupt regions, a superseded file
    // with a torn tail or no closing index, a same-run ordinal/segment gap, or a
    // run entered after the start file whose first file is not segment 0.
    // Observational only; recovery does not read it. Anchor scans do not count.
    uint64_t damaged() const { return damaged_; }
    // Latest snapshot <= receive time, including earlier hours/runs for warmup.
    // Coinbase: only a snapshot that continuous replay would accept is chosen.
    // The sequence context comes from the snapshot's file and, when contiguous,
    // the run's previous file; `before` is the validator state just before it
    // (for JournalFeed::enterAt). Kalshi entries carry no sequence state.
    struct Entry {
        JournalPos pos;
        std::optional<marketdata::SequenceContinuity::State> before;
    };
    std::optional<Entry> entry(int64_t receiveMs, std::stop_token stop = {},
                               std::function<void()> afterRecordForTest = {}) const;
    std::optional<JournalPos> anchor(int64_t receiveMs, std::stop_token stop = {},
                                     std::function<void()> afterRecordForTest = {}) const;
private:
    void selectStart();
    std::string product_;
    std::shared_ptr<const std::vector<JournalFile>> files_;
    size_t file_ = 0;
    std::unique_ptr<capture::RecordReader> reader_;
    std::optional<JournalPos> start_;
    std::deque<JournalRecord> buffered_;
    std::deque<HeldRecord> held_;
    mutable const JournalFile* holdFile_ = nullptr; // catalog entry of the last held record
    mutable std::string holdMetadata_, holdInstrument_; // its serialized metadata/instrument
    bool gap_ = true, pending_ = false;
    uint64_t nextBlock_ = 0, decoded_ = 0, damaged_ = 0;
    mutable uint64_t anchorDecoded_ = 0;
};
} // namespace sentinel::roller
