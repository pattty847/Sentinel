// Payloads reach consumers with typed header venue and exact instrument metadata.
// Snapshot search selects the venue's actual book snapshot, across hours/runs.
#include "JournalReader.hpp"
#include "SentinelLogging.hpp"
#include "metrics/MetricsRegistry.hpp"
#include <algorithm>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <tuple>
#include <unordered_map>

namespace sentinel::roller {
using nlohmann::json;
void to_json(json& j, const JournalPos& p) { j = {{"product",p.product},{"run_id",p.run},{"block",p.block},{"record",p.record}}; }
void from_json(const json& j, JournalPos& p) {
    j.at("product").get_to(p.product); j.at("run_id").get_to(p.run);
    j.at("block").get_to(p.block); j.at("record").get_to(p.record);
}
namespace {
struct CorruptionState {
    metrics::Counter count;
    std::mutex mutex;
    std::set<std::tuple<std::string, uint64_t, uint64_t>> blocks;
};
std::shared_ptr<CorruptionState> corruptionState(const std::string& product) {
    static std::mutex mutex;
    static std::map<std::string, std::shared_ptr<CorruptionState>> products;
    std::lock_guard lock(mutex);
    auto& state = products[product];
    if (!state) state = std::make_shared<CorruptionState>();
    return state;
}
void reportCorruption(const std::string& product, const JournalFile& file,
                      const capture::BlockIndex& block, const char* reason) {
    const auto state = corruptionState(product);
    // Rare error path only. Remember run/segment/offset across anchor searches,
    // daily replay and independent batch comparisons in this process.
    std::lock_guard lock(state->mutex);
    if (state->blocks.emplace(file.run, file.segment, block.offset).second) {
        state->count.inc();
        sLog_Error("Roller journal corrupt block product=" << product.c_str()
                   << " file=" << file.path.string().c_str() << " offset=" << block.offset
                   << " reason=" << reason << " action=skip_until_snapshot");
    }
}
auto order(const JournalFile& f) {
    return std::tie(f.runStartedNs, f.run, f.segment);
}
// One shared value per distinct serialization: identical text parses to an
// identical value, so every reader sees exactly what its own header held.
class Interned {
public:
    std::shared_ptr<const json> operator()(const json& value) {
        auto& shared = values_[value.dump()];
        if (!shared) shared = std::make_shared<const json>(value);
        return shared;
    }
private:
    std::unordered_map<std::string, std::shared_ptr<const json>> values_;
};
// readHeader has validated these fields (types, ranges, venue, product).
JournalFile catalogEntry(std::filesystem::path path, const json& h, Interned& interned) {
    JournalFile f;
    f.path = std::move(path);
    f.run = h.at("run_id").get<std::string>();
    f.segment = h.at("segment").get<uint64_t>();
    f.firstBlock = h.at("first_block_ordinal").get<uint64_t>();
    f.runStartedNs = h.at("run_started_system_ns").get<int64_t>();
    f.openedNs = h.at("opened_system_ns").get<int64_t>();
    f.formatVersion = h.at("format_version").get<int>();
    f.venue = venueFromHeader(h);
    f.metadata = interned(h.at("product_metadata"));
    f.instrument = interned(h.value("instrument", json()));
    return f;
}
}
void registerJournalMetrics(metrics::MetricsRegistry& registry, const std::string& product) {
    // Serialize our check/register pair; registry identity is its own series
    // storage, so destruction/reconstruction at the same address is safe.
    static std::mutex registrationMutex;
    std::lock_guard lock(registrationMutex);
    if (registry.hasSeries("sentinel_roller_journal_corrupt_blocks_total", {{"product", product}})) return;
    const auto state = corruptionState(product);
    registry.counterFn("sentinel_roller_journal_corrupt_blocks_total",
        "Distinct corrupt journal blocks or framing regions skipped by this process.", {{"product", product}},
        [state] { return static_cast<double>(state->count.value()); });
}
JournalReader::JournalReader(std::filesystem::path root, std::string product,
                             std::optional<JournalPos> start, std::stop_token stop,
                             std::function<void()> afterHeaderForTest)
    : product_(std::move(product)), start_(std::move(start)) {
    // Validate the safe union before using a directory name; readHeader then
    // enforces the actual venue rules for every file.
    capture::validateSymbol(product_, Venue::Kalshi);
    if (std::filesystem::is_directory(root / product_)) root /= product_;
    std::vector<JournalFile> files;
    Interned interned;
    for (const auto& e : std::filesystem::recursive_directory_iterator(root)) {
        if (stop.stop_requested()) throw std::runtime_error("journal catalog cancelled");
        if (!e.is_regular_file() || e.path().extension() != ".rawl2") continue;
        const auto h = capture::readHeader(QString::fromStdString(e.path().string()));
        if (afterHeaderForTest) afterHeaderForTest();
        if (stop.stop_requested()) throw std::runtime_error("journal catalog cancelled");
        if (h.at("product_metadata").at("product_id") == product_) files.push_back(catalogEntry(e.path(), h, interned));
    }
    if (stop.stop_requested()) throw std::runtime_error("journal catalog cancelled");
    std::sort(files.begin(), files.end(), [](const auto& a, const auto& b) { return order(a) < order(b); });
    if (files.empty()) throw NoJournalFiles(product_);
    for (size_t i = 0; i < files.size(); ++i) {
        if (i && order(files[i-1]) == order(files[i])) throw std::runtime_error("duplicate journal segment");
        files[i].superseded = i + 1 < files.size();
    }
    files.shrink_to_fit();
    files_ = std::make_shared<const std::vector<JournalFile>>(std::move(files));
    selectStart();
}
JournalReader::JournalReader(const JournalReader& catalog, std::optional<JournalPos> start)
    : product_(catalog.product_), files_(catalog.files_), start_(std::move(start)) {
    selectStart();
}
void JournalReader::selectStart() {
    if (start_) {
        if (start_->product != product_) throw std::runtime_error("journal position product mismatch");
        bool found = false;
        for (size_t i = 0; i < files_->size(); ++i) {
            const auto& f = (*files_)[i];
            if (f.run == start_->run && f.firstBlock <= start_->block) {
                file_ = i; found = true;
            }
        }
        if (!found) throw std::runtime_error("journal position unavailable");
    }
}
void JournalReader::skipApplied(const JournalPos& applied) {
    JournalRecord first;
    if (!next(first)) throw std::runtime_error("resume cursor unavailable in journal");
    if (first.pos == applied) return;
    const auto runIndex = [&](const std::string& run) {
        return std::find_if(files_->begin(), files_->end(), [&](const auto& f) {
            return f.run == run;
        }) - files_->begin();
    };
    const auto a = runIndex(applied.run), b = runIndex(first.pos.run);
    const bool successor = first.pos.run == applied.run
        ? std::pair(first.pos.block, first.pos.record) > std::pair(applied.block, applied.record)
        : a < b && b < static_cast<decltype(b)>(files_->size());
    // gapBefore also marks the start of a reader. Require observed damage,
    // not just that initial marker, before admitting a different position.
    if (!first.gapBefore || !damaged_ || first.pos.product != applied.product || !successor)
        throw std::runtime_error("resume cursor unavailable in journal");
    sLog_Warning("Roller resume cursor gap product=" << product_
                 << " cursor=" << json(applied).dump()
                 << " successor=" << json(first.pos).dump());
    putBack(std::move(first));
}
void JournalReader::putBack(JournalRecord record) {
    buffered_.push_front(std::move(record));
}
HeldRecord JournalReader::hold(JournalRecord r) const {
    HeldRecord h{std::move(r.record), std::move(r.pos), r.gapBefore, r.version, r.venue, {}, {}};
    // The entry this position was read from: the same rule selectStart uses
    // (a run's files are contiguous in catalog order, by first block).
    const auto& files = *files_;
    const auto covers = [&](const JournalFile* f) {
        if (f->run != h.pos.run || f->firstBlock > h.pos.block) return false;
        const auto* next = f + 1;
        return next == files.data() + files.size() || next->run != h.pos.run || next->firstBlock > h.pos.block;
    };
    const JournalFile* origin = holdFile_ && covers(holdFile_) ? holdFile_ : nullptr;
    if (!origin) for (const auto& f : files) if (covers(&f)) { origin = &f; break; }
    if (origin && origin != holdFile_) {
        holdFile_ = origin;
        holdMetadata_ = origin->metadata->dump();
        holdInstrument_ = origin->instrument->dump();
    }
    if (!origin || r.metadata.dump() != holdMetadata_ || r.instrument.dump() != holdInstrument_)
        throw std::runtime_error("anchor overlap metadata origin mismatch run=" + h.pos.run +
                                 " block=" + std::to_string(h.pos.block));
    h.metadata = origin->metadata;
    h.instrument = origin->instrument;
    return h;
}
void JournalReader::putBackHeld(std::deque<HeldRecord> records) {
    // Take the container itself: moving element by element would keep a
    // second set of record slots alive until the source is destroyed.
    if (!held_.empty()) throw std::logic_error("held records already pending");
    held_.swap(records);
}
bool JournalReader::next(JournalRecord& out) {
    if (!buffered_.empty()) { out = std::move(buffered_.front()); buffered_.pop_front(); return true; }
    if (!held_.empty()) {
        auto& h = held_.front();
        out = {std::move(h.record), std::move(h.pos), *h.metadata, h.gapBefore, h.version, h.venue, *h.instrument};
        held_.pop_front();
        return true;
    }
    const auto& catalog = *files_;
    while (file_ < catalog.size()) {
        const auto& f = catalog[file_];
        if (!reader_) reader_ = std::make_unique<capture::RecordReader>(
            QString::fromStdString(f.path.string()), !f.superseded,
            start_ ? std::optional<uint64_t>(start_->block) : std::nullopt,
            [this, &f](const capture::BlockIndex& block, const char* reason) {
                reportCorruption(product_, f, block, reason);
                ++damaged_;
                gap_ = true;
                // A saved cursor in a now-damaged block cannot be delivered;
                // return its first readable successor with a gap.
                if (start_ && f.run == start_->run && start_->block == block.ordinal)
                    start_.reset();
            });
        capture::Record record;
        if (reader_->next(record)) {
            const auto& scan = reader_->result();
            JournalPos pos{product_, f.run, scan.recordOrdinal, scan.recordIndex};
            if (start_) {
                if (pos.run == start_->run && std::pair(pos.block, pos.record) < std::pair(start_->block, start_->record)) continue;
                if (pos != *start_) throw std::runtime_error("journal position missing record");
                start_.reset();
            }
            out = {std::move(record), std::move(pos), *f.metadata,
                   std::exchange(gap_, false), f.formatVersion,
                   f.venue, *f.instrument};
            return true;
        }
        const auto& result = reader_->result();
        pending_ = !f.superseded && !result.indexed;
        gap_ = gap_ || result.tornTail || (f.superseded && !result.indexed);
        // Once per file: without its index a superseded file cannot prove its suffix.
        if (f.superseded && (result.tornTail || !result.indexed)) ++damaged_;
        nextBlock_ = f.firstBlock + result.index.size();
        ++file_;
        if (file_ < catalog.size()) {
            const auto& next = catalog[file_];
            const bool sameRun = next.run == f.run;
            const bool discontinuous = next.firstBlock != nextBlock_ || next.segment != f.segment + 1;
            gap_ = gap_ || !sameRun || discontinuous;
            // A different run entered inside the scan must start at its segment 0.
            if (sameRun ? discontinuous : next.segment != 0) ++damaged_;
        }
        decoded_ += result.decodedRecords;
        reader_.reset();
    }
    if (start_) throw std::runtime_error("journal position beyond durable prefix");
    return false;
}
namespace {
using Continuity = marketdata::SequenceContinuity;
// The sequence field of a frame that cannot be an own snapshot. The canonical
// Coinbase head carries sequence_num before events; anything else is parsed.
// Empty: not a JSON object, which replay does not judge either.
std::optional<Continuity::Field> sequenceField(const std::string& payload) {
    const auto key = payload.find("\"sequence_num\":");
    const auto events = payload.find("\"events\"");
    if (!payload.empty() && payload.front() == '{' && payload.back() == '}' && key != std::string::npos &&
        (events == std::string::npos || key < events)) {
        uint64_t value = 0; size_t i = key + 15, digits = 0;
        while (i < payload.size() && payload[i] >= '0' && payload[i] <= '9' && digits < 17) {
            value = value * 10 + uint64_t(payload[i] - '0'); ++i; ++digits;
        }
        if (digits && digits < 17 && i < payload.size() && (payload[i] == ',' || payload[i] == '}') &&
            (digits == 1 || payload[key + 15] != '0'))
            return Continuity::Field::integer(value);
    }
    const auto j = json::parse(payload, nullptr, false);
    if (!j.is_object()) return {};
    return Continuity::Field::of(j);
}
}
std::optional<JournalReader::Entry> JournalReader::entry(int64_t receiveMs, std::stop_token stop,
                                                         std::function<void()> afterRecordForTest) const {
    // File opening times can regress. Walk journal order backwards, never binary
    // search wall time; then choose the last qualifying snapshot in that segment.
    for (auto f = files_->rbegin(); f != files_->rend(); ++f) {
        if (stop.stop_requested()) throw std::runtime_error("journal anchor cancelled");
        if (f->openedNs / 1'000'000 > receiveMs) continue;
        std::optional<Entry> found;
        if (f->venue == Venue::Kalshi) {
            capture::RecordReader reader(QString::fromStdString(f->path.string()), !f->superseded, {},
                [&](const capture::BlockIndex& block, const char* reason) { reportCorruption(product_, *f, block, reason); });
            capture::Record r;
            while (reader.next(r)) {
                if (afterRecordForTest) afterRecordForTest();
                if (stop.stop_requested()) throw std::runtime_error("journal anchor cancelled");
                if (r.time.systemNs / 1'000'000 > receiveMs || r.kind != capture::Kind::Frame ||
                    r.payload.find("orderbook_snapshot") == std::string::npos) continue;
                const auto j = json::parse(r.payload, nullptr, false);
                if (j.is_object() && j.contains("type") && j["type"] == "orderbook_snapshot" &&
                    j.contains("msg") && j["msg"].is_object() && j["msg"].contains("market_ticker") &&
                    j["msg"]["market_ticker"] == product_)
                    found = Entry{JournalPos{product_, f->run, reader.result().recordOrdinal, reader.result().recordIndex}, {}};
            }
            anchorDecoded_ += reader.result().decodedRecords;
            if (found) return found;
            continue;
        }
        // Replay's own sequence decisions over this file, as JournalFeed makes
        // them: a snapshot it would reject is never a starting point.
        Continuity v;
        const auto stream = f->formatVersion == 2 ? Continuity::Stream::Routed : Continuity::Stream::Direct;
        std::optional<uint64_t> connection;
        bool gap = false;
        const auto scan = [&](const JournalFile& file, bool select) {
            capture::RecordReader reader(QString::fromStdString(file.path.string()), !file.superseded, {},
                [&](const capture::BlockIndex& block, const char* reason) {
                    gap = true; reportCorruption(product_, file, block, reason);
                });
            capture::Record r;
            while (reader.next(r)) {
                if (afterRecordForTest) afterRecordForTest();
                if (stop.stop_requested()) throw std::runtime_error("journal anchor cancelled");
                if (gap || !connection || *connection != r.connection) {
                    if (gap || !connection || r.kind != capture::Kind::TransportUp) v.boundary();
                    gap = false; connection = r.connection;
                }
                if (r.kind == capture::Kind::TransportUp) v.connectionStart();
                else if (r.kind == capture::Kind::FrameReference)
                    v.receipt(Continuity::Receipt::of(json::parse(r.payload, nullptr, false)));
                else if (r.kind == capture::Kind::Frame && r.payload.find("snapshot") != std::string::npos) {
                    const auto j = json::parse(r.payload, nullptr, false);
                    if (!j.is_object()) continue;
                    const auto before = v.state();
                    const auto kind = Continuity::kindOf(j, product_);
                    const auto decision = v.frame(Continuity::Field::of(j), kind, stream);
                    if (select && kind == Continuity::FrameKind::Snapshot && !decision.rejected() &&
                        r.time.systemNs / 1'000'000 <= receiveMs)
                        found = Entry{JournalPos{product_, file.run, reader.result().recordOrdinal, reader.result().recordIndex}, before};
                } else if (r.kind == capture::Kind::Frame) {
                    if (const auto field = sequenceField(r.payload))
                        v.frame(*field, Continuity::FrameKind::Other, stream);
                }
            }
            anchorDecoded_ += reader.result().decodedRecords;
            return file.firstBlock + reader.result().index.size();
        };
        const auto previous = std::next(f);
        if (previous != files_->rend() && previous->run == f->run && previous->segment + 1 == f->segment &&
            previous->venue == f->venue) {
            if (scan(*previous, false) != f->firstBlock) gap = true;
        }
        scan(*f, true);
        if (found) return found;
    }
    return {};
}
std::optional<JournalPos> JournalReader::anchor(int64_t receiveMs, std::stop_token stop,
                                                std::function<void()> afterRecordForTest) const {
    const auto e = entry(receiveMs, stop, std::move(afterRecordForTest));
    if (!e) return {};
    return e->pos;
}
} // namespace sentinel::roller
