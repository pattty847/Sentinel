// Prefilter future anchor filenames before decoding. Validate all sidecar state
// before attaching consumers; restoring it emits neither snapshots nor resync flags.
// Offline backfill and ShadowRoller share the durable recorder fence. Derived
// .shr invalidation belongs there, before the checkpoint can skip those writes
// on restart; it must never delete minutes or follow links below its root.
#include "Roller.hpp"
#include "AnchorStore.hpp"
#include "metrics/MetricsRegistry.hpp"
#include <map>
#include <mutex>
#include "SentinelLogging.hpp"
#include "servermodel/PersistenceIo.hpp"
#include "servermodel/RollupStore.hpp"
#include <QDateTime>
#include <QTimeZone>
#include <QSaveFile>
#include <fstream>
#include <numeric>
#include <chrono>
#include <cmath>
#include <string_view>

namespace sentinel::roller {
using nlohmann::json;
namespace fs = std::filesystem;
namespace {
constexpr int64_t Minute = 60'000, Quarter = 900'000, Day = 86'400'000;
constexpr int Version = 1;
std::shared_ptr<metrics::Counter> anchorFailures(const std::string& product) {
    static std::mutex mutex;
    static std::map<std::string,std::shared_ptr<metrics::Counter>> counters;
    std::lock_guard lock(mutex);
    auto& counter = counters[product];
    if (!counter) counter = std::make_shared<metrics::Counter>();
    return counter;
}
}
void registerAnchorMetrics(metrics::MetricsRegistry& registry, const std::string& product) {
    static std::mutex mutex;
    std::lock_guard lock(mutex);
    const auto name = "sentinel_roller_anchor_failures_total";
    if (registry.hasSeries(name,{{"product",product}})) return;
    const auto counter = anchorFailures(product);
    registry.counterFn(name,"Failed anchor writes, degraded skips, reads or pruning attempts.",{{"product",product}},
        [counter] { return static_cast<double>(counter->value()); });
}
void writeCheckpoint(const fs::path& path, const json& j) {
    // Hmc2Store has already durably created this product's parent and files.
    QSaveFile out(QString::fromStdString(path.string()));
    out.setDirectWriteFallback(false);
    const auto bytes = j.dump(2) + "\n";
    if (!out.open(QIODevice::WriteOnly) || out.write(bytes.data(), qint64(bytes.size())) != qint64(bytes.size()) || !out.flush())
        throw std::runtime_error("checkpoint temporary write failed");
#ifndef _WIN32
    int error = 0;
    if (!persistence::syncFileDescriptor(out.handle(), error)) throw std::runtime_error("checkpoint fsync failed");
#endif
    if (!out.commit()) throw std::runtime_error("checkpoint rename failed");
    int error2 = 0;
    if (!persistence::syncFilePath(path, error2) || !persistence::syncDirectory(path.parent_path(), error2))
        throw std::runtime_error("checkpoint durable rename failed");
}
namespace {
uint64_t configHash(const recording::RecorderConfig& c) {
    // Roller checkpoint identity is frozen: this literal belongs to existing
    // checkpoints and anchors, not a live setting. The one-sided policy lives
    // in replay-state policy; a change there falls back to journal replay.
    json j = {{"version",Version},{"scale",c.priceScale},{"floor",c.sizeScale.floor},
              {"codes",c.sizeScale.codesPerOctave},{"lateness",c.latenessMs},{"grace",5000}};
    for (const auto& l : c.layers) {
        json layer = {l.name,l.rowTickUnits,l.lowFrac,l.highMult,l.hourlyRollup};
        if (l.absoluteRows) layer.push_back({l.absoluteRows->low,l.absoluteRows->high});
        j["layers"].push_back(std::move(layer));
    }
    if (c.priceBounds) j["priceBounds"] = {c.priceBounds->lower,c.priceBounds->upper};
    uint64_t h = 14695981039346656037ull;
    for (unsigned char ch : j.dump()) { h ^= ch; h *= 1099511628211ull; }
    return h;
}
// KalshiDecoder emits exactly p / 10000 for 0 <= p <= 10000. Binary64
// multiplication error here is far below half an integer unit, so llround
// recovers that original integer (also checked by the inverse conversion).
// Admission uses integer divisibility; it never rounds onto the recorder grid.
void checkKalshiPrices(const std::vector<recording::Level>& levels) {
    for (const auto& level : levels) {
        const auto units = std::llround(level.price * 10000);
        if (units < 0 || units > 10000 || double(units) / 10000 != level.price)
            throw std::runtime_error("Kalshi grid: price is outside the decoder integer domain");
        if (units % 10) {
            const auto fraction = std::to_string(units % 10000);
            const auto price = std::to_string(units / 10000) + "." +
                std::string(4 - fraction.size(), '0') + fraction;
            throw std::runtime_error("Kalshi grid: price " + price + " is finer than 0.001");
        }
    }
}
// Anchor restore reads the committed overlap twice: pass 1 validates it before
// anything is installed, pass 2 replays it. This in-process fingerprint of the
// replayed records lets pass 2 prove it applied what pass 1 validated. Product
// metadata and instrument come from the shared file catalog, not the records.
struct OverlapPrint {
    uint64_t records = 0, hash = 0;
    void add(const JournalRecord& r) {
        const auto mix = [&](uint64_t v) {
            hash = (((hash << 7) | (hash >> 57)) ^ v) * 0x9e3779b97f4a7c15ull;
        };
        mix(std::hash<std::string_view>{}(r.pos.run)); mix(r.pos.block); mix(r.pos.record);
        mix(r.gapBefore); mix(uint64_t(r.record.kind)); mix(uint64_t(r.record.time.systemNs));
        mix(uint64_t(r.record.time.steadyNs)); mix(r.record.connection);
        mix(std::hash<std::string_view>{}(r.record.payload)); mix(uint64_t(r.version)); mix(uint64_t(r.venue));
        ++records;
    }
    bool operator==(const OverlapPrint&) const = default;
};
// Pass 2 must reproduce pass 1 exactly: same run, no gap after the first record,
// strictly increasing positions, and an end exactly at the validated checkpoint
// with the same records. Records are checked before they are applied.
struct OverlapCheck {
    JournalPos end;
    OverlapPrint expected, seen;
    std::optional<JournalPos> last;
    bool firstMayGap = false; // a midnight resume cursor carries its saved gap
};
uint64_t outputBytes(const fs::path& root, const std::string& product) {
    uint64_t n = 0;
    if (fs::exists(root/product)) for (auto it = fs::recursive_directory_iterator(root/product); it != fs::recursive_directory_iterator{}; ++it) {
        if (it->path() == root/product/"anchors") { it.disable_recursion_pending(); continue; }
        if (it->is_regular_file() && it->path().extension() == ".hmc2") n += it->file_size();
    }
    return n;
}
// Shared by offline backfill and ShadowRoller. Called only after a recorder
// drain proved durable writes, before advancing the restart checkpoint. Never
// traverse links below the resolved rollup root or remove anything but this
// day's two derived levels; minute files and neighbouring days stay untouched.
void invalidateRollups(const fs::path& root, const std::string& product, int64_t day) {
    const auto name = QDateTime::fromMSecsSinceEpoch(day, QTimeZone::UTC).toString("yyyy-MM-dd").toStdString() + ".shr";
    unsigned removed = 0, failed = 0;
    std::string errors;
    // Every (layer, level) is attempted; the failures are reported together.
    for (const auto* layer : {"near", "deep"}) for (const auto* level : {"3600000", "86400000"}) try {
        const auto dir = root / product / layer / level;
        bool missing = false;
        for (const auto& at : {root, root / product, root / product / layer, dir}) {
            std::error_code ec;
            const auto status = fs::symlink_status(at, ec);
            if (ec == std::errc::no_such_file_or_directory || (!ec && !fs::exists(status))) {
                missing = true;
                break;
            }
            if (ec) throw std::system_error(ec, "rollup invalidation directory: " + at.string());
            if (!fs::is_directory(status))
                throw std::runtime_error("rollup invalidation requires a plain directory: " + at.string());
        }
        if (missing) continue;
        const auto path = dir / name;
        std::error_code ec;
        const auto status = fs::symlink_status(path, ec);
        if (ec == std::errc::no_such_file_or_directory || (!ec && !fs::exists(status))) continue;
        if (ec) throw std::system_error(ec, "rollup invalidation file: " + path.string());
        if (!fs::is_regular_file(status) && !fs::is_symlink(status))
            throw std::runtime_error("rollup invalidation refuses non-file: " + path.string());
        if (fs::remove(path)) ++removed; // a final symlink itself, never its target
        int error = 0;
        if (!persistence::syncDirectory(dir, error))
            throw std::system_error(error, std::generic_category(), "rollup invalidation directory sync");
    } catch (const std::exception& e) {
        errors += (failed++ ? "; " : "") + std::string(layer) + "/" + level + ": " + e.what();
    }
    if (removed) sLog_Data("Roller invalidated rollups product=" << product << " dayMs=" << day << " files=" << removed);
    if (failed)
        throw std::runtime_error(std::to_string(failed) + " of 4 rollup levels failed: " + errors);
}
}
int64_t parseTime(const std::string& text) {
    if (text.size() == 10) return parseTime(text + "T00:00:00Z");
    auto dt = QDateTime::fromString(QString::fromStdString(text), Qt::ISODateWithMs);
    if (!dt.isValid() || (!text.ends_with('Z') && text.find('+',10) == std::string::npos))
        throw std::runtime_error("expected UTC date or ISO timestamp: " + text);
    const auto ms = dt.toMSecsSinceEpoch();
    if (ms < recording::kHmc2MinMs || ms >= recording::kHmc2EndMs) throw std::runtime_error("time out of range");
    return ms;
}
void validateOutputProduct(const fs::path& root, const std::string& product) {
    capture::validateSymbol(product, Venue::Kalshi);
    const auto dir = root/product;
    if (fs::exists(dir) && !fs::is_regular_file(dir/"roller.json"))
        for (auto it = fs::recursive_directory_iterator(dir); it != fs::recursive_directory_iterator{}; ++it) {
            if (it->path() == dir/"anchors") { it.disable_recursion_pending(); continue; }
            if (it->is_regular_file() && it->path().extension() == ".hmc2")
                throw std::runtime_error("refusing HMC2 product without roller.json: " + dir.string());
        }
}
json roll(const RollOptions& o) {
    validateOutputProduct(o.outputRoot, o.product);
    if (o.fromMs < recording::kHmc2MinMs || o.toMs <= o.fromMs || o.toMs >= recording::kHmc2EndMs ||
        o.fromMs % Minute || o.toMs % Minute) throw std::runtime_error("roll range must contain complete UTC minutes");
    capture::validateSymbol(o.product, Venue::Kalshi);
    std::optional<fs::path> rollupRoot;
    struct InvalidationLog {
        int64_t day = -1;
        std::chrono::steady_clock::time_point last{};
        uint64_t suppressed = 0;
    } invalidationLog;
    const auto started = std::chrono::steady_clock::now();
    JournalReader inventory(o.journalRoot, o.product);
    const auto cpPath = o.outputRoot/o.product/"roller.json";
    json cp = {{"rollerVersion",Version},{"product",o.product},{"days",json::object()}};
    if (fs::exists(cpPath)) {
        std::ifstream in(cpPath); in >> cp;
        if (cp.at("rollerVersion") != Version || cp.at("product") != o.product) throw std::runtime_error("checkpoint version/product mismatch");
    }
    uint64_t records = 0, bytes = 0, columns = 0, decoded = 0, tradeSeedDecoded = 0;
    const auto anchorRoot = o.anchorRoot.empty() ? o.outputRoot : o.anchorRoot;
    json days = json::array();
    bool pending = false, warnedDegraded = false;
    const auto anchorFailureCounter = anchorFailures(o.product);
    for (auto day = o.fromMs / Day * Day; day < o.toMs; day += Day) {
        const auto from = std::max(day,o.fromMs), end = std::min(day+Day,o.toMs);
        const auto key = std::to_string(day);
        std::optional<JournalPos> checkpoint;
        int64_t targetBoundary = day;
        const bool completedCheckpoint = cp["days"].contains(key) &&
            cp["days"][key].at("committedThroughMs").get<int64_t>() >= end;
        if (cp["days"].contains(key)) {
            const auto& saved = cp["days"][key];
            checkpoint = saved.at("pos").get<JournalPos>();
            if (saved.contains("receiveThroughMs")) targetBoundary = saved.at("receiveThroughMs");
            else {
                // Old checkpoints have no receive high-water. A bounded cursor
                // read supplies the target time without scanning for a snapshot.
                JournalReader check(o.journalRoot,o.product,checkpoint);
                JournalRecord cursor;
                if (!check.next(cursor)) throw std::runtime_error("checkpoint journal position unavailable");
                targetBoundary = cursor.record.time.systemNs / 1'000'000;
                decoded += check.decodedRecords();
            }
        }
        // A cache miss takes the original snapshot path. Do not scan for a
        // snapshot until after candidates have been validated (bounded restart).
        std::unique_ptr<JournalReader> reader;
        JournalFeed feed(o.product);
        std::unique_ptr<recording::BookRecorder> recorder;
        // Destroyed first: the live lead forgets this day's recorder and feed.
        struct Detach {
            const RollOptions& o;
            ~Detach() { if (o.onRecorder) o.onRecorder(nullptr, nullptr, 0); }
        } detach{o};
        uint64_t hash = 0, checkpointColumns = 0, importedColumns = 0;
        bool gridReady = false;
        int64_t latenessMs = recording::RecorderConfig{}.latenessMs;
        int64_t savedThrough = from, lastFence = -1, lastTailFence = -1;
        json dayReport = {{"day",QDateTime::fromMSecsSinceEpoch(day,QTimeZone::UTC).toString("yyyy-MM-dd").toStdString()}};
        const auto anchorFailure = [&](const char* operation, int64_t boundary, const std::string& error, bool warn = true) {
            const std::string field = std::string("anchor") + operation + "Failures";
            dayReport[field] = dayReport.value(field,uint64_t{}) + 1;
            anchorFailureCounter->inc();
            if (warn) {
                if (std::string_view(operation) == "Write")
                    sLog_Warning("Roller anchor write failed product=" << o.product << " boundaryMs=" << boundary << " error=" << error);
                else
                    sLog_Warning("Roller anchor " << operation << " failed product=" << o.product << " boundaryMs=" << boundary << " error=" << error);
            }
            if (o.anchorFailuresFatal) throw std::runtime_error("anchor " + std::string(operation) + " failed: " + error);
        };
        JournalRecord input;
        JournalPos applied, gridSnapshot, restoreCursor;
        std::optional<OverlapCheck> overlapCheck; // set while pass 2 replays the committed overlap
        bool restoreCursorApplied = true;
        int64_t restoreLocal = 0;
        std::optional<double> referenceMid;
        json gridMetadata, gridInstrument;
        json lastInstrumentHeader;
        json instrumentHistory = json::array();
        Venue gridVenue = Venue::Coinbase;
        JournalBook book;
        bool bookUp = true;
        int64_t recorderFloor = from, nextBoundary = day, receiveThrough = 0;
        const auto configure = [&](const Grid& grid, int64_t floor) {
            auto cfg = grid.config(o.outputRoot);
            if (o.productWriterLease) cfg.writerProduct = o.product;
            cfg.commitFloorMs = floor;
            cfg.commitCeilingMs = o.allowGrowingEnd ? day + Day : end;
            // History writers publish committed minutes only; their state is
            // portable between offline replay and live serving.
            cfg.publication = recording::RecorderConfig::Publication::Finals;
            if (o.publisher) {
                cfg.publisher = [&, publish=o.publisher](auto record) {
                    if (record->bucketStartMs + record->header.tfMs > savedThrough) publish(std::move(record));
                };
            }
            cfg.minuteColumnsCounter = o.minuteColumnsCounter;
            cfg.writeErrorsCounter = o.writeErrorsCounter;
            return cfg;
        };
        const auto describeGrid = [&](const Grid& grid) {
            dayReport["grid"] = {{"priceScale",grid.priceScale},{"nearTick",grid.nearTick},
                                  {"deepTick",grid.deepTick},{"sizeFloor",grid.sizeFloor}};
            if (gridVenue == Venue::Kalshi) {
                const auto cfg = grid.config(o.outputRoot);
                dayReport["grid"].update({{"venue","kalshi"},{"referenceMid",nullptr},
                    {"priceBounds",{cfg.priceBounds->lower,cfg.priceBounds->upper}},
                    {"nearRows",{cfg.layers[0].absoluteRows->low,cfg.layers[0].absoluteRows->high}},
                    {"deepRows",{cfg.layers[1].absoluteRows->low,cfg.layers[1].absoluteRows->high}}});
            }
            if (o.onGrid) o.onGrid(day, grid, gridMetadata);
        };

        // Create roller.json before the first input can write, so first-write retries
        // remain owned.
        const auto claimProvenance = [&] {
            if (o.productWriterLease && !fs::exists(cpPath)) {
                // Claim provenance before the first asynchronous write, so
                // a first-minute crash can retry this shadow product safely.
                fs::create_directories(cpPath.parent_path());
                int error = 0;
                if (!persistence::syncDirectory(o.outputRoot, error))
                    throw std::runtime_error("shadow product directory sync failed");
                writeCheckpoint(cpPath, cp);
            }
        };
        // Installed before replay starts. A rejected Kalshi batch must fence
        // accepted work without admitting the batch or inventing a tick.
        std::function<void()> kalshiStopFence;
        bool kalshiDayTail = false;
        const auto checkPrices = [&](const std::vector<recording::Level>& levels) {
            try { checkKalshiPrices(levels); }
            catch (...) { kalshiStopFence(); throw; }
        };
        const auto admitKalshiBatch = [&](int64_t exchange, const std::vector<recording::Level>& levels) {
            if (!kalshiDayTail) { checkPrices(levels); return true; }
            // Receive time separates daily metadata; exchange time separates
            // book buckets. Missing exchange timestamps fall back to receive.
            if (exchange >= day + Day) return false;
            try {
                (void)deriveKalshiGrid(input.instrument);
                checkKalshiPrices(levels);
            } catch (const std::runtime_error& e) {
                // An unusable following-day batch must not strand this day.
                // End observation at the last accepted receive point, exactly
                // like a journal gap; only a full snapshot can restore it.
                const auto previousLocal = feed.exportState().at("lastLocal").get<int64_t>();
                feed.onInvalid(previousLocal, e.what());
                dayReport["tailRejectedBatches"] = dayReport.value("tailRejectedBatches",uint64_t{}) + 1;
                sLog_Warning("Roller Kalshi tail batch rejected product=" << o.product
                    << " exchangeMs=" << exchange << " error=" << e.what());
                return false;
            }
            return true;
        };
        feed.onSnapshot = [&](int64_t exchange, int64_t local, std::vector<recording::Level> levels) {
            if (input.venue == Venue::Kalshi && !admitKalshiBatch(exchange,levels)) return;
            if (!o.anchorBook) book.snapshot(exchange,levels);
            if (!gridReady) {
                Grid grid;
                if (input.venue == Venue::Kalshi) {
                    if (!o.overrides.empty()) throw std::runtime_error("Kalshi grid: overrides are not supported; recorder grid is fixed");
                    grid = deriveKalshiGrid(input.instrument);
                } else {
                    double bid = 0, ask = std::numeric_limits<double>::infinity();
                    for (const auto& l : levels) if (l.size > 0) {
                        if (l.isBid) bid = std::max(bid,l.price); else ask = std::min(ask,l.price);
                    }
                    if (!(bid > 0) || !std::isfinite(ask)) return;
                    referenceMid = std::midpoint(bid,ask);
                    grid = deriveGrid(input.metadata,*referenceMid,o.overrides);
                }
                gridSnapshot = input.pos; gridMetadata = input.metadata;
                gridVenue = input.venue; gridInstrument = grid.instrument;
                auto cfg = grid.config(o.outputRoot);
                hash = configHash(cfg);
                if (cp["days"].contains(key)) {
                    const auto& saved = cp["days"][key];
                    if (saved.at("configHash") != hash || saved.at("fromMs") != from)
                        throw std::logic_error("checkpoint policy/range mismatch; use a new output root");
                    savedThrough = saved.at("committedThroughMs");
                    recorderFloor = std::max(from,savedThrough);
                }
                cfg = configure(grid,recorderFloor);
                latenessMs = cfg.latenessMs;
                describeGrid(grid);
                gridReady = true;
                if (o.dryRun) return;
                recorder = std::make_unique<recording::BookRecorder>(std::move(cfg));
                if (o.onRecorder) o.onRecorder(recorder.get(), &feed, end);
                claimProvenance();
            }
            if (recorder) recorder->onSnapshotAt(o.product,exchange,local,std::move(levels));
        };
        feed.onUpdates = [&](int64_t t,int64_t local,std::vector<recording::Level> levels) {
            if (input.venue == Venue::Kalshi && !admitKalshiBatch(t,levels)) return;
            if (!o.anchorBook) book.apply(t,levels);
            if (recorder) recorder->onUpdatesAt(o.product,t,local,std::move(levels));
        };
        feed.onInvalid = [&](int64_t t,const std::string& reason) { if (!o.anchorBook) book.clear(); if (o.onInvalid) o.onInvalid(reason); if (recorder) recorder->onInvalid(o.product,t,reason); };
        feed.onTick = [&](int64_t t) { if (recorder) recorder->onTick(t); };
        feed.onConnection = [&](bool up) { bookUp = up; };
        if (o.onFeed) o.onFeed(feed);
        const auto seedTrades = [&](const JournalPos& cursor, bool inclusive) {
            if (!feed.onTrade) return;
            const auto seeded = feed.seedTradeIds(inventory.files(), cursor, inclusive);
            tradeSeedDecoded += seeded.decodedRecords;
        };
        std::vector<fs::path> candidates;
        if (o.useAnchors && !o.dryRun) {
            try { candidates = AnchorStore::candidates(anchorRoot,o.product,day); }
            catch (const std::exception& e) { anchorFailure("Read",day,e.what()); }
            catch (...) { anchorFailure("Read",day,"unknown exception"); }
        }
        if (o.useAnchors && !o.dryRun) for (const auto& file : candidates) {
            // Canonical names encode UTC boundaries. Filter future candidates
            // before decompressing megabytes of recorder state.
            const auto name = file.stem().string();
            const auto time = QTime::fromString(QString::fromStdString(name),"HHmm");
            if (!time.isValid() || day + time.msecsSinceStartOfDay() > targetBoundary) continue;
            uint64_t candidateDecoded = 0, pass1Decoded = 0;
            std::optional<OverlapCheck> candidateCheck;
            bool rejectedPrefix = false;
            try {
                dayReport["anchorCandidatesDecoded"] = dayReport.value("anchorCandidatesDecoded",0u) + 1;
                auto a = AnchorStore::load(file);
                if (a.boundaryMs != day + time.msecsSinceStartOfDay())
                    throw std::runtime_error("anchor filename/boundary mismatch");
                // With no checkpoint only midnight is a complete independent
                // starting point; intraday anchors require the committed prefix.
                if (!checkpoint && a.boundaryMs != day) continue;
                if (a.identity.venue == Venue::Kalshi && !o.overrides.empty())
                    throw std::runtime_error("Kalshi grid: overrides are not supported; recorder grid is fixed");
                const auto grid = a.identity.venue == Venue::Kalshi ? deriveKalshiGrid(a.instrument) :
                    deriveGrid(a.metadata,*a.referenceMid,o.overrides);
                const auto expectedHash = configHash(grid.config(o.outputRoot));
                const AnchorIdentity expected{o.product,day,from,end,expectedHash,a.identity.venue};
                if (a.identity != expected &&
                    !(o.allowGrowingEnd && a.identity.product == expected.product &&
                      a.identity.dayMs == expected.dayMs && a.identity.fromMs == expected.fromMs &&
                      a.identity.venue == expected.venue &&
                      a.identity.configHash == expected.configHash &&
                      a.identity.toMs >= a.boundaryMs && a.identity.toMs < end))
                    throw std::runtime_error("anchor policy/range mismatch");
                const auto state = json::from_cbor(a.feed.bytes);
                const bool before = !state.at("resumeAt").is_null();
                const auto cursorPos = before ? state.at("resumeAt").get<JournalPos>() : a.pos;
                if (before && (a.boundaryMs != day || cursorPos.product != o.product ||
                    (a.pos.run == cursorPos.run && std::pair(a.pos.block,a.pos.record) >= std::pair(cursorPos.block,cursorPos.record))))
                    throw std::runtime_error("invalid midnight resume cursor");
                if (checkpoint) {
                    const auto& saved = cp["days"][key];
                    if (saved.at("configHash") != expectedHash || saved.at("fromMs") != from)
                        throw std::runtime_error("anchor checkpoint identity mismatch");
                    // Conservative across runs: an older-run candidate falls
                    // back unless a same-run anchor is available.
                    if (cursorPos.run != checkpoint->run || std::pair(cursorPos.block,cursorPos.record) >
                            std::pair(checkpoint->block,checkpoint->record)) continue;
                }
                if (o.anchorAllowed && !o.anchorAllowed(cursorPos)) continue;
                auto candidateReader = o.anchorReaderForTest ? o.anchorReaderForTest(cursorPos) :
                    std::make_unique<JournalReader>(o.journalRoot,o.product,cursorPos);
                JournalRecord cursor;
                const bool present = candidateReader->next(cursor);
                candidateDecoded = candidateReader->decodedRecords();
                if (!present || cursor.pos != cursorPos)
                    throw std::runtime_error("anchor durable position unavailable");
                if (cursor.venue != a.identity.venue ||
                    (cursor.venue == Venue::Kalshi && (state.at("feed").at("version") != 2 || state.at("feed").at("venue") != "kalshi")))
                    throw std::runtime_error("anchor venue mismatch");
                json candidateHistory = json::array();
                if (cursor.venue == Venue::Kalshi) {
                    // The grid is constant; validate representability, not
                    // instrument identity, before installing a candidate.
                    (void)deriveKalshiGrid(cursor.instrument);
                    candidateHistory = state.at("instrumentHistory");
                    if (!candidateHistory.is_array() || candidateHistory.empty())
                        throw std::runtime_error("anchor instrument history missing");
                    for (const auto& entry : candidateHistory) {
                        const auto time = entry.at("fromMs").get<int64_t>();
                        const auto policy = deriveKalshiGrid(entry.at("instrument"));
                        if (time < day || time >= day + Day ||
                            time > std::max(day,state.at("receiveThroughMs").get<int64_t>()) ||
                            entry.at("instrument") != policy.instrument)
                            throw std::runtime_error("anchor instrument history invalid");
                    }
                }
                JournalFeed candidateFeed(o.product); candidateFeed.importState(state.at("feed"));
                auto candidateBook = JournalBook::fromState(state.at("book"));
                const bool candidateUp = state.at("up");
                const auto candidateReceive = state.at("receiveThroughMs").get<int64_t>();
                const auto floor = state.at("recorderFloor").get<int64_t>();
                const auto lastLocal = state.at("feed").at("lastLocal").get<int64_t>();
                if (floor < from || floor > end || (!checkpoint && floor != from) ||
                    candidateReceive < lastLocal || state.at("feed").at("run") != a.pos.run ||
                    (!before && (lastLocal != cursor.record.time.systemNs / 1'000'000 ||
                        candidateReceive < a.boundaryMs || state.at("feed").at("connection") != cursor.record.connection)) ||
                    (before && (lastLocal >= day || candidateReceive >= day)) ||
                    cursor.record.time.systemNs / 1'000'000 < a.boundaryMs)
                    throw std::runtime_error("anchor cursor/state mismatch");
                // Validate the committed overlap before importing. A newly
                // damaged block in this interval would otherwise make duplicate
                // verification fail repeatedly against the old good HMC2 prefix.
                // Pass 1 streams it to the checkpoint and keeps only a
                // fingerprint, so memory does not grow with a product's volume.
                OverlapPrint validated;
                const bool resumeGap = before && state.at("resumeGap").get<bool>();
                if (before) {
                    cursor.gapBefore = resumeGap;
                    validated.add(cursor);
                }
                auto checked = cursor.pos;
                rejectedPrefix = true; // any reader exception makes older candidates redundant
                while (checkpoint && checked != *checkpoint) {
                    JournalRecord r;
                    const bool present = o.anchorOverlapReadForTest ? o.anchorOverlapReadForTest(*candidateReader,r) : candidateReader->next(r);
                    candidateDecoded = candidateReader->decodedRecords();
                    if (!present || r.gapBefore || r.pos.run != checkpoint->run ||
                        std::pair(r.pos.block,r.pos.record) > std::pair(checkpoint->block,checkpoint->record))
                        throw std::runtime_error("anchor committed overlap is unavailable or damaged");
                    checked = r.pos;
                    validated.add(r);
                }
                if (checked != cursor.pos) {
                    // Pass 2: a fresh cursor on the same validated catalog. The
                    // main loop applies the overlap and checks it record by
                    // record against pass 1 (OverlapCheck below).
                    pass1Decoded = candidateReader->decodedRecords();
                    auto replay = std::make_unique<JournalReader>(*candidateReader,cursorPos);
                    candidateReader.reset();
                    JournalRecord again;
                    const bool present = replay->next(again);
                    candidateDecoded = pass1Decoded + replay->decodedRecords();
                    if (!present || again.pos != cursorPos)
                        throw std::runtime_error("anchor durable position unavailable on replay");
                    candidateReader = std::move(replay); cursor = std::move(again);
                    candidateCheck = OverlapCheck{*checkpoint,validated,{},{},before};
                }
                rejectedPrefix = false;
                if (before) {
                    cursor.gapBefore = resumeGap;
                    candidateReader->putBack(std::move(cursor));
                }
                auto candidate = std::make_unique<recording::BookRecorder>(configure(grid,floor));
                candidate->importState(a.recorder.bytes);
                // Everything above is validation on fresh, unpublished objects.
                // Preserve installed callbacks: importing never invokes them.
                feed.importState(state.at("feed"));
                book = std::move(candidateBook); bookUp = candidateUp;
                recorder = std::move(candidate); reader = std::move(candidateReader);
                gridReady = true; hash = expectedHash; recorderFloor = floor;
                referenceMid = a.referenceMid; gridSnapshot = a.gridSnapshot; gridMetadata = a.metadata;
                gridVenue = a.identity.venue; gridInstrument = grid.instrument;
                instrumentHistory = std::move(candidateHistory);
                applied = a.pos; restoreCursor = cursorPos; restoreCursorApplied = !before;
                nextBoundary = a.boundaryMs + Quarter;
                receiveThrough = candidateReceive; restoreLocal = lastLocal;
                if (checkpoint) savedThrough = cp["days"][key].at("committedThroughMs");
                checkpointColumns = recorder->stats().columnsWritten;
                importedColumns = checkpointColumns;
                describeGrid(grid);
                dayReport["anchorBoundaryMs"] = a.boundaryMs;
                dayReport["anchorPos"] = a.pos;
                overlapCheck = std::move(candidateCheck);
                decoded += pass1Decoded; // the installed reader reports pass 2 at day end
            } catch (const std::exception& e) {
                decoded += candidateDecoded;
                dayReport["anchorRejection"] = e.what();
                if (rejectedPrefix) break; // older candidates span the same bad overlap
                continue;
            } catch (...) {
                decoded += candidateDecoded;
                dayReport["anchorRejection"] = "unknown candidate exception";
                if (rejectedPrefix) break;
                continue;
            }
            // Consumer installation errors must propagate, never re-enter fallback
            // with partially attached external consumers.
            seedTrades(restoreCursor, restoreCursorApplied);
            claimProvenance();
            sLog_Data("Roller anchor restored product=" << o.product
                << " boundaryMs=" << dayReport.at("anchorBoundaryMs").get<int64_t>()
                << " cursorRun=" << restoreCursor.run << " cursorBlock=" << restoreCursor.block
                << " cursorRecord=" << restoreCursor.record << " cursorApplied=" << restoreCursorApplied);
            if (o.onAnchorRestore) o.onAnchorRestore(restoreCursor,book,bookUp,restoreCursorApplied,restoreLocal);
            if (o.onRecorder) o.onRecorder(recorder.get(), &feed, end);
            // A restore exactly at the checkpoint can reach the socket tip
            // without processing another record. Reaffirm that durable progress
            // so serving readiness need not wait for a future minute commit.
            if (checkpoint && savedThrough > from && o.onCommitted &&
                recorder->watermarks(o.product,"near").minuteThroughMs >= savedThrough &&
                recorder->watermarks(o.product,"deep").minuteThroughMs >= savedThrough)
                o.onCommitted(savedThrough);
            break;
        }
        if (!reader) {
            if (dayReport.contains("anchorRejection"))
                sLog_Warning("Roller anchor fallback product=" << o.product << " dayMs=" << day
                    << " reason=" << dayReport.at("anchorRejection").get<std::string>());
            if (checkpoint) {
                JournalReader check(o.journalRoot,o.product,checkpoint);
                JournalRecord saved;
                if (!check.next(saved)) throw std::runtime_error("checkpoint journal position unavailable");
                decoded += check.decodedRecords();
            }
            const auto start = inventory.anchor(day);
            reader = std::make_unique<JournalReader>(o.journalRoot,o.product,start);
            if (start) seedTrades(*start, false);
        }
        const auto saveAnchor = [&](int64_t boundary, const JournalRecord* resume = nullptr) {
            // Snapshot fallback may be warming up below an existing output
            // floor. Such a state cannot replace a standalone midnight anchor
            // or an older cache with a different committed prefix.
            if (!o.writeAnchors || !recorder || (gridVenue == Venue::Kalshi && completedCheckpoint) || boundary < savedThrough ||
                (boundary == day && recorderFloor != from)) return;
            bool degraded = false;
            try {
                const auto start = std::chrono::steady_clock::now();
                ReplayAnchor a;
                // Export drains and reports degraded state without serializing it.
                a.recorder.bytes = o.anchorExportForTest ? o.anchorExportForTest(*recorder) : recorder->exportState();
                if (a.recorder.bytes.empty()) {
                    degraded = true;
                    throw std::runtime_error("degraded recorder: diskErrors");
                }
                if (o.anchorBook) {
                    auto state = o.anchorBook(); book = std::move(state.first); bookUp = state.second;
                }
                a.identity = {o.product,day,from,end,hash,gridVenue}; a.boundaryMs = boundary; a.pos = applied;
                a.gridSnapshot = gridSnapshot; a.referenceMid = referenceMid; a.metadata = gridMetadata;
                a.instrument = gridInstrument;
                json feedState = {{"feed",feed.exportState()},{"book",book.exportState()},
                    {"up",bookUp},{"recorderFloor",recorderFloor},{"receiveThroughMs",receiveThrough},
                    {"resumeAt",resume ? json(resume->pos) : json()},{"resumeGap",resume && resume->gapBefore}};
                if (gridVenue == Venue::Kalshi) feedState["instrumentHistory"] = instrumentHistory;
                a.feed.bytes = json::to_cbor(feedState);
                const auto exportMs = std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count();
                const auto written = AnchorStore::write(anchorRoot,a);
                dayReport["anchorBytes"] = written.encodedBytes;
                sLog_Data("Roller anchor written product=" << o.product << " boundaryMs=" << boundary
                    << " exportMs=" << exportMs << " encodeMs=" << written.encodeMs
                    << " encodedBytes=" << written.encodedBytes << " writeMs=" << written.writeMs);
            } catch (const std::exception& e) {
                const bool warn = !degraded || !warnedDegraded;
                warnedDegraded = warnedDegraded || degraded;
                anchorFailure("Write",boundary,e.what(),warn);
                return;
            } catch (...) {
                anchorFailure("Write",boundary,"unknown exception");
                return;
            }
            if (o.afterAnchorForTest) o.afterAnchorForTest(boundary);
        };

        const auto fence = [&] {
            if (!recorder) return;
            recorder->drain();
            if (o.afterFenceForTest) o.afterFenceForTest();
            const auto stats = recorder->stats();
            if (stats.diskErrors) throw std::runtime_error("roller recorder failed; checkpoint not advanced");
            // Only closed UTC days need derived-file invalidation. A replay
            // that re-offers stored columns may repeat it: columnsWritten
            // counts offers, and removing the same files again is safe.
            if (stats.columnsWritten != checkpointColumns && day + Day <= QDateTime::currentMSecsSinceEpoch()) {
                try {
                    if (!rollupRoot) {
                        rollupRoot = recording::rollupRootFor(o.rollupRoot.string(), o.outputRoot);
                        // A refused root means there is no usable derived store.
                        if (rollupRoot->empty())
                            sLog_Warning("Roller skips rollup invalidation: refused rollup root product=" << o.product
                                         << " configured=" << o.rollupRoot.string()
                                         << " output=" << o.outputRoot.string());
                    }
                    if (!rollupRoot->empty()) invalidateRollups(*rollupRoot, o.product, day);
                } catch (const std::exception& e) {
                    if (!o.rollupInvalidationBestEffort) throw;
                    if (o.rollupInvalidationFailuresCounter) o.rollupInvalidationFailuresCounter->inc();
                    // Closed-day catch-up fences every minute: one line per day
                    // and minute of wall time, with the count in between.
                    const auto now = std::chrono::steady_clock::now();
                    if (invalidationLog.day != day || now - invalidationLog.last >= std::chrono::minutes(1)) {
                        sLog_Error("Roller rollup invalidation failed product=" << o.product << " dayMs=" << day
                                   << " reason=" << e.what() << " suppressedSinceLastLine=" << invalidationLog.suppressed);
                        invalidationLog = InvalidationLog{day, now, 0};
                    } else {
                        ++invalidationLog.suppressed;
                    }
                }
            }
            const bool metadataChanged = gridVenue == Venue::Kalshi && !completedCheckpoint && cp["days"].contains(key) &&
                cp["days"].value(key,json::object()).value("instrumentHistory",json::array()) != instrumentHistory;
            if (!o.productWriterLease && !metadataChanged && stats.columnsWritten == checkpointColumns) return;
            auto through = end;
            for (const auto* layer : {"near","deep"})
                through = std::min(through,recorder->watermarks(o.product,layer).minuteThroughMs);
            if (through < savedThrough ||
                (through == savedThrough && !metadataChanged && stats.columnsWritten == checkpointColumns)) return;
            cp["days"][key] = {{"pos",applied},{"committedThroughMs",through},{"configHash",hash},{"fromMs",from},{"receiveThroughMs",receiveThrough}};
            if (gridVenue == Venue::Kalshi) {
                cp["days"][key]["venue"] = "kalshi";
                cp["days"][key]["instrumentHistory"] = instrumentHistory;
            }
            // Also expose the newest checkpoint in the plan's flat schema.
            cp["pos"] = applied; cp["committedThroughMs"] = through; cp["configHash"] = hash;
            writeCheckpoint(cpPath,cp);
            savedThrough = through; checkpointColumns = stats.columnsWritten;
            if (o.onCommitted) o.onCommitted(through);
        };
        kalshiStopFence = [&] {
            // Preserve the original grid refusal if committing its prefix also
            // fails. Normal fences still propagate their own failures.
            try { fence(); }
            catch (const std::exception& e) {
                sLog_Warning("Roller Kalshi refusal checkpoint fence failed product=" << o.product << " error=" << e.what());
            } catch (...) {
                sLog_Warning("Roller Kalshi refusal checkpoint fence failed product=" << o.product << " error=unknown exception");
            }
        };
        const auto fenceAt = [&](int64_t local) {
            const auto minute = local / Minute;
            const auto second = local / 1000;
            // The lateness tail normally closes seconds after the range. Waiting
            // for the next minute fence adds an unnecessary minute to restart.
            const bool tailFence = second >= end / 1000 && second != lastTailFence;
            if (minute != lastFence || tailFence) {
                fence(); lastFence = minute;
                if (tailFence) lastTailFence = second;
            }
        };
        // Pass 2 of an anchor restore runs here, after consumers attached, so a
        // difference from pass 1 cannot re-enter fallback. It fails this attempt
        // before the differing record is applied and before the checkpoint can
        // advance; the retry's pass 1 sees lasting damage and falls back.
        const auto overlapMismatch = [&](const char* reason) {
            sLog_Warning("Roller anchor overlap replay rejected product=" << o.product
                << " boundaryMs=" << dayReport.value("anchorBoundaryMs",int64_t{}) << " reason=" << reason);
            throw std::runtime_error(std::string("anchor committed overlap changed on replay: ") + reason);
        };
        const auto nextInput = [&] {
            const bool present = o.nextRecord ? o.nextRecord(*reader, input) : reader->next(input);
            if (!overlapCheck) return present;
            auto& c = *overlapCheck;
            if (!present) {
                if (!o.cancelled || !o.cancelled()) overlapMismatch("ended before the checkpoint");
                return false;
            }
            const auto at = std::pair(input.pos.block,input.pos.record);
            if (input.pos.run != c.end.run) overlapMismatch("different run");
            if (input.gapBefore && !(c.firstMayGap && c.seen.records == 0)) overlapMismatch("gap");
            if (c.last && at <= std::pair(c.last->block,c.last->record)) overlapMismatch("out of order");
            if (at > std::pair(c.end.block,c.end.record)) overlapMismatch("passed the checkpoint");
            c.seen.add(input); c.last = input.pos;
            if (input.pos == c.end) {
                if (c.seen != c.expected) overlapMismatch("records differ");
                overlapCheck.reset();
            }
            return true;
        };
        while ((!recorder || o.nextRecord || savedThrough < end) && (!o.cancelled || !o.cancelled()) &&
               nextInput()) {
            // No synthetic EOF tick: only actual journal records prove elapsed time.
            // Warmup is read in journal order; receipt clock need not be monotonic.
            const auto local = input.record.time.systemNs / 1'000'000;
            kalshiDayTail = input.venue == Venue::Kalshi && local >= day + Day;
            if (kalshiDayTail) {
                // Keep lifecycle/gap invalidation and actual receive ticks for
                // the lateness tail. Callbacks admit usable pre-midnight levels
                // without importing following-day instrument history. No anchor
                // may cache this deliberately filtered book state.
                feed.apply(input); applied = input.pos; ++records;
                receiveThrough = std::max(receiveThrough,local);
                if (o.onApplied) o.onApplied(input);
                if (input.record.kind == capture::Kind::Frame) bytes += input.record.payload.size();
                if (o.afterRecordForTest) o.afterRecordForTest(records);
                fenceAt(local);
                if (!gridReady || savedThrough >= end || (o.dryRun && local >= end + latenessMs)) break;
                continue;
            }
            if (recorder && nextBoundary == day && input.record.time.systemNs / 1'000'000 >= day) {
                // Midnight is the state before today's first record. Its exact
                // inclusive position may be in yesterday, but resumeAt lives in
                // today's file and is replayed once. This also handles a long
                // silent interval across midnight without losing its minutes.
                saveAnchor(day,&input); nextBoundary += Quarter;
            }
            std::optional<Grid> changedPolicy;
            if (input.venue == Venue::Kalshi && lastInstrumentHeader != input.instrument) {
                // Validate lifecycle headers too; history changes only after
                // admission, so a refused price cannot enter the saved prefix.
                try { changedPolicy = deriveKalshiGrid(input.instrument); }
                catch (...) { kalshiStopFence(); throw; }
            }
            feed.apply(input); applied = input.pos; ++records;
            if (changedPolicy) {
                lastInstrumentHeader = input.instrument;
                gridInstrument = changedPolicy->instrument;
                if (local < day) instrumentHistory = json::array({{{"fromMs",day},{"instrument",gridInstrument}}});
                else if (instrumentHistory.empty() || instrumentHistory.back().at("instrument") != gridInstrument)
                    instrumentHistory.push_back({{"fromMs",local},{"instrument",gridInstrument}});
            }
            receiveThrough = std::max(receiveThrough,input.record.time.systemNs / 1'000'000);
            if (o.onApplied) o.onApplied(input);
            if (input.record.kind == capture::Kind::Frame) bytes += input.record.payload.size();
            if (recorder && input.record.time.systemNs / 1'000'000 >= nextBoundary) {
                // First durable record at/after the UTC fence. No host-clock tick
                // is invented, and the position identifies precisely this state.
                while (nextBoundary < end && input.record.time.systemNs / 1'000'000 >= nextBoundary) {
                    saveAnchor(nextBoundary); nextBoundary += Quarter;
                }
            }
            if (o.afterRecordForTest) o.afterRecordForTest(records);
            fenceAt(local);
            // Receive time can lead the recorder's envelope-based integration
            // clock. Only a drained, committed watermark proves range completion.
            if (recorder && savedThrough >= end) break;
            // Dry runs retain their receive-time scan bound, without claiming commits.
            if (o.dryRun && input.record.time.systemNs / 1'000'000 >= end + latenessMs) break;
        }
        fence();
        if (o.allowGrowingEnd && savedThrough >= end && end < day + Day)
            saveAnchor(end);
        if (recorder) columns += recorder->stats().columnsWritten - importedColumns;
        dayReport["committedThroughMs"] = savedThrough;
        if (gridVenue == Venue::Kalshi) {
            dayReport["venue"] = "kalshi";
            dayReport["instrumentHistory"] = completedCheckpoint ? cp["days"][key].at("instrumentHistory") : instrumentHistory;
        }
        decoded += reader->decodedRecords();
        if (o.writeAnchors && !o.dryRun) {
            try {
                const auto error = AnchorStore::prune(anchorRoot,o.product,receiveThrough);
                if (error) throw std::system_error(error,"anchor prune");
            } catch (const std::exception& e) { anchorFailure("Prune",receiveThrough,e.what()); }
            catch (...) { anchorFailure("Prune",receiveThrough,"unknown exception"); }
        }
        days.push_back(std::move(dayReport)); pending = pending || reader->pending();

    }
    decoded += inventory.decodedRecords();
    const auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now()-started).count();
    return {{"product",o.product},{"dryRun",o.dryRun},{"records",records},{"jsonBytes",bytes},{"decodedRecords",decoded + tradeSeedDecoded},{"tradeSeedDecodedRecords",tradeSeedDecoded},
            {"wallSeconds",seconds},{"recordsPerSecond",records/seconds},{"jsonMBPerSecond",bytes/seconds/1e6},
            {"columnsWritten",columns},{"outputBytes",o.dryRun ? 0 : outputBytes(o.outputRoot,o.product)},
            {"pendingTail",pending},{"days",days}};
}
} // namespace sentinel::roller
