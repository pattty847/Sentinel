// Source fingerprints must be checked before wire-cache hits as well as during
// reconciliation: a roller may crash after a durable append and before .shr
// invalidation. Header results are reusable only within a reconciliation pass.
// A cached minute-directory listing holds names only: sizes and times are
// stat'ed on every use, and the names are reused only while the directory's
// modification time is unchanged and was settled when listed (minuteNames).
// Running GUIs treat sealed 1m/1h/1d chunks as immutable. Tools rewriting closed-day
// HMC2 minutes must invalidate that day's .shr rollups so serving rebuilds them.
#include "RollupStore.hpp"
#include "../heatmap/TimeComposer.hpp"
#include "../util/ErrorText.hpp"
#include "SentinelLogging.hpp"
#include <algorithm>
#include <cstdio>
#include <stdexcept>
#if defined(__APPLE__)
#include <fcntl.h>
#include <pthread.h>
#include <sys/qos.h>
#include <unistd.h>
#elif defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <io.h>
#include <process.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/resource.h>
#include <unistd.h>
#endif

// Compose 1h/1d rollups from minutes using heatmap::compose. Chunk plans must
// depend on advertised levels, never on special cases for a source identifier.
namespace recording {
namespace {
using heatmap::kDayMs;
using heatmap::kHourMs;
using heatmap::kMinuteMs;
constexpr uint16_t kRollupFileVersion = 1;
constexpr uint64_t kMaxRollupFrameBytes = 64u * 1024u * 1024u;
// Coarser than any directory mtime granularity in use (FAT's 2 s; APFS and
// ext4 are nanosecond): a listing taken this long after the directory's
// modification time sees a later entry change as a different time.
constexpr auto kListingSettle = std::chrono::seconds(3);
// Minute directories with a cached listing (symbols x layers, plus requests
// for unknown symbols whose directory exists).
constexpr size_t kMaxListings = 64;
constexpr auto kFallbackLogInterval = std::chrono::minutes(10);
constexpr size_t kMaxFallbackLogs = 4096;

uint64_t fnv(uint64_t h, uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        h ^= (v >> (8 * i)) & 0xff;
        h *= 1099511628211ull;
    }
    return h;
}
uint64_t fnv(uint64_t h, std::string_view s) {
    for (const unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ull;
    }
    return fnv(h, uint64_t(s.size()));
}
constexpr uint64_t kFnvSeed = 14695981039346656037ull;
int64_t dayFloor(int64_t ms) { return floorDiv(ms, kDayMs) * kDayMs; }

// Proleptic Gregorian calendar conversions (H. Hinnant's civil algorithms).
// daysFromCivil(1970, 1, 1) == 0.
inline int64_t daysFromCivil(int64_t y, int m, int d) {
    y -= m <= 2 ? 1 : 0;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const int64_t yoe = y - era * 400;
    const int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

inline void civilFromDays(int64_t z, int64_t& y, int& m, int& d) {
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const int64_t doe = z - era * 146097;
    const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const int64_t mp = (5 * doy + 2) / 153;
    d = static_cast<int>(doy - (153 * mp + 2) / 5 + 1);
    m = static_cast<int>(mp < 10 ? mp + 3 : mp - 9);
    y = yoe + era * 400 + (m <= 2 ? 1 : 0);
}

std::string dayString(int64_t dayMs) {
    int64_t y = 0;
    int m = 0, d = 0;
    civilFromDays(floorDiv(dayMs, kDayMs), y, m, d);
    char out[64];
    std::snprintf(out, sizeof out, "%04lld-%02d-%02d", static_cast<long long>(y), m, d);
    return out;
}
std::optional<int64_t> parseDay(std::string_view name) {
    if (name.size() < 10 || name[4] != '-' || name[7] != '-') return std::nullopt;
    auto number = [&](size_t at, size_t n) -> int {
        int v = 0;
        for (size_t i = at; i < at + n; ++i) {
            if (name[i] < '0' || name[i] > '9') return -1;
            v = v * 10 + (name[i] - '0');
        }
        return v;
    };
    const int y = number(0, 4), m = number(5, 2), d = number(8, 2);
    if (y < 2000 || m < 1 || m > 12 || d < 1 || d > 31) return std::nullopt;
    return daysFromCivil(y, m, d) * kDayMs;
}
// Size and modification time of a file; 0 when it does not exist.
uint64_t fileIdentity(const std::filesystem::path& path) {
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec) return 0;
    const auto time = std::filesystem::last_write_time(path, ec);
    if (ec) return 0;
    return fnv(fnv(kFnvSeed, uint64_t(size)), uint64_t(time.time_since_epoch().count())) | 1;
}
std::vector<uint8_t> readFile(const std::filesystem::path& path, uint64_t maxBytes) {
    std::FILE* f = std::fopen(path.string().c_str(), "rb");
    if (!f) return {};
    std::vector<uint8_t> out;
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (!ec && size <= maxBytes) {
        out.resize(size_t(size));
        if (std::fread(out.data(), 1, out.size(), f) != out.size()) out.clear();
    }
    std::fclose(f);
    return out;
}
std::optional<RollupFileHeader> parseHeader(std::span<const uint8_t> bytes, uint64_t fileBytes) {
    if (bytes.size() < kRollupHeaderBytes) return std::nullopt;
    auto get = [&](size_t at, size_t n) {
        uint64_t v = 0;
        for (size_t i = 0; i < n; ++i) v |= uint64_t(bytes[at + i]) << (8 * i);
        return v;
    };
    if (bytes[0] != 'S' || bytes[1] != 'H' || bytes[2] != 'R' || bytes[3] != '1' ||
        get(4, 2) != kRollupFileVersion || get(6, 2) != 0) return std::nullopt;
    RollupFileHeader h{get(8, 8), get(16, 8)};
    if (!h.frameBytes || h.frameBytes > kMaxRollupFrameBytes || fileBytes != kRollupHeaderBytes + h.frameBytes)
        return std::nullopt;
    return h;
}
// Makes a rename durable (POSIX); best effort elsewhere.
void syncDirectory(const std::filesystem::path& dir) {
#if !defined(_WIN32)
    const int fd = ::open(dir.string().c_str(), O_RDONLY);
    if (fd < 0) throw std::runtime_error("cannot open directory " + dir.string());
    const bool ok = ::fsync(fd) == 0;
    ::close(fd);
    if (!ok) throw std::runtime_error("cannot sync directory " + dir.string());
#else
    (void)dir;
#endif
}
// The store's own temp files: "<YYYY-MM-DD>.shr.tmp-<pid>-<n>".
bool isOwnedTemp(const std::string& name) {
    constexpr std::string_view mid = ".shr.tmp-";
    if (name.size() < 10 + mid.size() + 3 || !parseDay(name) || name.compare(10, mid.size(), mid) != 0) return false;
    const auto rest = name.substr(10 + mid.size());
    const auto dash = rest.find('-');
    if (dash == std::string::npos || dash == 0 || dash + 1 == rest.size()) return false;
    return std::all_of(rest.begin(), rest.end(), [](char c) { return (c >= '0' && c <= '9') || c == '-'; }) &&
           rest.find('-', dash + 1) == std::string::npos;
}
// a is b or inside b (both absolute, normalized).
bool within(const std::filesystem::path& a, const std::filesystem::path& b) {
    const auto rel = a.lexically_relative(b);
    return !rel.empty() && *rel.begin() != "..";
}
std::optional<std::filesystem::path> resolved(const std::filesystem::path& p) {
    if (p.empty()) return std::nullopt;
    std::error_code ec;
    const auto absolute = std::filesystem::absolute(p, ec);
    if (ec) return std::nullopt;
    auto canonical = std::filesystem::weakly_canonical(absolute, ec);
    if (ec) return std::nullopt;
    canonical = canonical.lexically_normal();
    if (!canonical.has_filename() && canonical.has_parent_path() && canonical != canonical.root_path())
        canonical = canonical.parent_path(); // "x/hmc2/" -> "x/hmc2"
    return canonical;
}
uint64_t processId() {
#if defined(_WIN32)
    return uint64_t(_getpid());
#else
    return uint64_t(getpid());
#endif
}
std::string sourceFor(const std::string& layer) {
    const auto* source = heatmap::chunkSourceForHmc2Layer(layer);
    if (!source) throw std::invalid_argument("unknown rollup layer");
    return std::string(source->id);
}
} // namespace

// True when the calling thread now runs at background priority.
bool lowerThreadPriority() {
#if defined(__APPLE__)
    return pthread_set_qos_class_self_np(QOS_CLASS_BACKGROUND, 0) == 0; // CPU and I/O throttled
#elif defined(_WIN32)
    return SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN) != 0;
#else
    return setpriority(PRIO_PROCESS, 0, 19) == 0; // the calling thread on Linux
#endif
}
DayRollup composeDay(Hmc2Reader& reader, const std::string& symbol, const std::string& layer, int64_t dayMs,
                     ReadControl& control) {
    if (dayMs % kDayMs) throw std::invalid_argument("rollup day must be a UTC day start");
    const auto source = sourceFor(layer);
    std::vector<heatmap::SparseColumns> minutes;
    minutes.reserve(24);
    // The day is closed: every minute chunk of it is committed.
    const BookRecorder::Watermarks closed{dayMs + kDayMs, 0, 0};
    for (int64_t hour = dayMs; hour < dayMs + kDayMs; hour += kHourMs)
        minutes.push_back(buildChunk(reader, {symbol, source, kMinuteMs, hour}, closed, control));
    std::vector<const heatmap::SparseColumns*> levels;
    levels.reserve(minutes.size());
    for (const auto& m : minutes) levels.push_back(&m);
    // The production compose, exactly as a view composes minute chunks
    // (tiles::composeChunks): clip to the day, inputs validated by buildChunk.
    heatmap::ComposeOptions options;
    options.startMs = dayMs;
    options.endMs = dayMs + kDayMs;
    options.trustedInputs = true;
    const std::span<const heatmap::SparseColumns* const> span(levels);
    return {heatmap::compose(span, kHourMs, options), heatmap::compose(span, kDayMs, options)};
}

std::vector<uint8_t> encodeHourFrame(const std::string& symbol, const DayRollup& rollup, int64_t dayMs) {
    heatmap::ChunkFrame frame;
    frame.key = {symbol, sourceFor(rollup.hour.layer), kHourMs, dayMs};
    frame.state = {true, dayMs + kDayMs, 0};
    frame.columns = rollup.hour;
    return heatmap::encodeChunk(frame);
}
std::vector<uint8_t> encodeDayPiece(const std::string& symbol, const DayRollup& rollup, int64_t dayMs) {
    const int64_t span = heatmap::chunkSpanMs(kDayMs);
    const int64_t chunk = heatmap::chunkStartOf(kDayMs, dayMs);
    heatmap::ChunkFrame frame;
    frame.key = {symbol, sourceFor(rollup.day.layer), kDayMs, chunk};
    frame.state = {false, dayMs + kDayMs, 1};
    frame.columns = rollup.day;
    frame.columns.startMs = chunk;
    frame.columns.endMs = chunk + span;
    return heatmap::encodeChunk(frame);
}

std::vector<uint8_t> encodeRollupFile(uint64_t sourceFingerprint, std::span<const uint8_t> frame) {
    if (frame.empty() || frame.size() > kMaxRollupFrameBytes) throw std::invalid_argument("invalid rollup frame");
    std::vector<uint8_t> out{'S', 'H', 'R', '1'};
    auto put = [&](uint64_t v, size_t n) { for (size_t i = 0; i < n; ++i) out.push_back(uint8_t(v >> (8 * i))); };
    put(kRollupFileVersion, 2);
    put(0, 2);
    put(sourceFingerprint, 8);
    put(frame.size(), 8);
    out.insert(out.end(), frame.begin(), frame.end());
    return out;
}
std::optional<RollupFileHeader> readRollupHeader(const std::filesystem::path& path) {
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec || size < kRollupHeaderBytes) return std::nullopt;
    std::FILE* f = std::fopen(path.string().c_str(), "rb");
    if (!f) return std::nullopt;
    uint8_t bytes[kRollupHeaderBytes];
    const bool ok = std::fread(bytes, 1, sizeof bytes, f) == sizeof bytes;
    std::fclose(f);
    return ok ? parseHeader(bytes, size) : std::nullopt;
}
std::optional<std::vector<uint8_t>> readRollupFrame(const std::filesystem::path& path, const ChunkKey& expected) {
    auto bytes = readFile(path, kRollupHeaderBytes + kMaxRollupFrameBytes);
    if (!parseHeader(bytes, bytes.size())) return std::nullopt;
    std::vector<uint8_t> frame(bytes.begin() + kRollupHeaderBytes, bytes.end());
    try {
        const auto decoded = heatmap::decodeChunk(frame);
        if (decoded.kind != heatmap::ChunkKind::Chunk || !(decoded.key == expected)) return std::nullopt;
    } catch (const std::invalid_argument&) {
        return std::nullopt;
    }
    return frame;
}

namespace {
// Day of a minute file name "<YYYY-MM-DD>.<...>hmc2" ("<day>.hmc2", "<day>.g<n>.hmc2").
std::optional<int64_t> minuteFileDay(const std::string& name) {
    if (name.size() < 15 || name.compare(name.size() - 5, 5, ".hmc2") != 0 || name[10] != '.') return std::nullopt;
    return parseDay(name);
}
// Hash of the day's files that still exist, in name order; 0 when none does.
uint64_t fingerprintFiles(const std::filesystem::path& dir, const std::vector<std::string>& names,
                          std::atomic<uint64_t>& stats) {
    uint64_t h = kFnvSeed;
    bool any = false;
    for (const auto& name : names) {
        std::error_code ec;
        const auto path = dir / name;
        stats.fetch_add(1, std::memory_order_relaxed);
        const auto size = std::filesystem::file_size(path, ec);
        const auto time = std::filesystem::last_write_time(path, ec);
        if (ec) continue;
        h = fnv(fnv(fnv(h, name), uint64_t(size)), uint64_t(time.time_since_epoch().count()));
        any = true;
    }
    return any ? h | 1 : 0; // nonzero: 0 means "no minute files"
}
uint64_t fingerprintFor(const std::map<int64_t, MinuteDay>& days, int64_t day) {
    const auto it = days.find(day);
    return it == days.end() ? 0 : it->second.fingerprint;
}
bool currentHeader(const std::filesystem::path& path, uint64_t fingerprint) {
    const auto header = readRollupHeader(path);
    return fingerprint && header && header->sourceFingerprint == fingerprint;
}
} // namespace

std::filesystem::path rollupRootFor(const std::string& configured, const std::filesystem::path& hmc2Root) {
    // Fail closed: both paths resolve (symlinks included) and are disjoint in
    // both directions, so deleting or cleaning the store never touches the tree.
    const auto tree = resolved(hmc2Root);
    if (!tree || !tree->has_filename()) return {};
    const auto root = configured.empty() ? resolved(tree->string() + "-rollups") : resolved(configured);
    if (!root || !root->has_filename() || within(*root, *tree) || within(*tree, *root)) return {};
    return *root;
}

RollupStore::RollupStore(Options options) : options_(std::move(options)) {
    if (!options_.minuteThrough) throw std::invalid_argument("rollup store needs a minute watermark");
    if (options_.root.empty() || options_.hmc2Root.empty()) throw std::invalid_argument("rollup store needs roots");
    const auto root = rollupRootFor(options_.root.string(), options_.hmc2Root);
    if (root.empty()) throw std::invalid_argument("rollup store root must be disjoint from the HMC2 tree");
    options_.root = root;
}

RollupStore::~RollupStore() { stop(); }

std::filesystem::path RollupStore::filePath(const std::string& symbol, const std::string& layer, int64_t levelMs,
                                            int64_t dayMs) const {
    return options_.root / symbol / layer / std::to_string(levelMs) / (dayString(dayMs) + ".shr");
}

void RollupStore::start() {
    if (thread_.joinable()) return;
    stopSource_ = std::stop_source{};
    thread_ = std::thread([this, stop = stopSource_.get_token()] { builderLoop(stop); });
}
void RollupStore::stop() {
    if (!thread_.joinable()) return;
    stopSource_.request_stop();
    {
        std::lock_guard lock(wakeMutex_);
        woken_ = true;
    }
    wakeCv_.notify_all();
    thread_.join();
}
void RollupStore::wake() {
    {
        std::lock_guard lock(wakeMutex_);
        woken_ = true;
    }
    wakeCv_.notify_all();
}

uint64_t RollupStore::removeStaleTemps() const {
    // Only the store's own temp files, only in its own level directories, never
    // following a link: a build killed between write and rename leaves one.
    uint64_t removed = 0;
    std::vector<std::string> symbols;
    {
        std::lock_guard pass(passMutex_);
        symbols = options_.symbols;
    }
    for (const auto& symbol : symbols)
        for (const auto* layer : {"near", "deep"})
            for (const int64_t level : {kHourMs, kDayMs}) {
                const auto dir = options_.root / symbol / layer / std::to_string(level);
                std::error_code ec;
                if (!ownedDirectory(dir)) continue;
                for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
                    std::error_code entryError;
                    const auto status = it->symlink_status(entryError);
                    if (entryError || !std::filesystem::is_regular_file(status) ||
                        !isOwnedTemp(it->path().filename().string())) continue;
                    if (std::filesystem::remove(it->path(), entryError)) ++removed;
                }
            }
    return removed;
}

bool RollupStore::ownedDirectory(const std::filesystem::path& dir) const {
    // Every existing component below the root is a real directory (no links).
    std::filesystem::path at = options_.root;
    std::error_code ec;
    const auto rootStatus = std::filesystem::symlink_status(at, ec);
    if (!ec && std::filesystem::is_symlink(rootStatus)) return false;
    for (const auto& part : dir.lexically_relative(options_.root)) {
        if (part == ".." ) return false;
        if (part == ".") continue;
        at /= part;
        const auto status = std::filesystem::symlink_status(at, ec);
        if (ec || status.type() == std::filesystem::file_type::not_found) return true; // created later
        if (!std::filesystem::is_directory(status)) return false;
    }
    return true;
}

void RollupStore::builderLoop(std::stop_token stop) {
    // Nothing may leave a std::thread entry function (std::terminate would take
    // down the recorder-hosting process).
    try {
        sentinel::logging::setCurrentThreadName("rollup-builder");
        if (!lowerThreadPriority()) sLog_Warning("Rollup builder could not lower its thread priority");
        uint64_t removed = 0;
        try {
            removed = removeStaleTemps();
        } catch (const std::exception& e) {
            sLog_Warning("Rollup temp cleanup failed error=" << e.what());
        }
        sLog_Data("Rollup builder started root=" << options_.root.string() << " symbols=" << options_.symbols.size()
                  << " staleTempsRemoved=" << removed);
    } catch (...) {
    }
    while (!stop.stop_requested()) {
        try {
            const auto result = runPass(stop);
            if (result.built || result.failed)
                sLog_Data("Rollup pass built=" << result.built << " failed=" << result.failed
                          << " pending=" << result.pending << " stopped=" << result.stopped);
        } catch (const std::exception& e) {
            sLog_Error("Rollup pass failed error=" << e.what());
        } catch (...) {
            sLog_Error("Rollup pass failed with an unknown exception");
        }
        std::unique_lock lock(wakeMutex_);
        wakeCv_.wait_for(lock, options_.rescan, [&] { return woken_ || stop.stop_requested(); });
        woken_ = false;
    }
}

void RollupStore::setSymbols(std::vector<std::string> symbols) {
    std::lock_guard pass(passMutex_);
    options_.symbols = std::move(symbols);
}

RollupStore::PassResult RollupStore::runPass(std::stop_token stop) {
    std::lock_guard pass(passMutex_);
    PassResult result;
    Hmc2Reader reader(options_.hmc2Root);
    counters_.pendingDays.store(0, std::memory_order_relaxed);
    for (const auto& symbol : options_.symbols)
        for (const auto* layer : {"near", "deep"}) {
            if (stop.stop_requested()) { result.stopped = true; break; }
            try {
                passSeries(reader, symbol, layer, stop, result);
            } catch (const std::exception& e) {
                ++result.failed;
                counters_.buildFailures.fetch_add(1, std::memory_order_relaxed);
                sLog_Warning("Rollup series failed symbol=" << symbol << " layer=" << layer << " error=" << e.what());
            }
        }
    counters_.pendingDays.store(int64_t(result.pending), std::memory_order_relaxed);
    return result;
}

void RollupStore::passSeries(Hmc2Reader& reader, const std::string& symbol, const std::string& layer,
                             std::stop_token stop, PassResult& result) {
    ReadControl control;
    control.stop = stop;
    const auto available = reader.availability(symbol, layer, kMinuteMs, control);
    if (control.status != ReadStatus::Complete) {
        if (stop.stop_requested()) { result.stopped = true; return; }
        throw std::runtime_error("minute availability scan incomplete");
    }
    if (!available.oldestMs) { publish(symbol, layer, {}); return; }
    Series s{*available.oldestMs, 0, 0};
    const int64_t firstDay = dayFloor(*available.oldestMs);
    const int64_t closedEnd = dayFloor(options_.minuteThrough(symbol, layer));
    // A suspect day stays marked until its replacement is written.
    std::set<int64_t> suspects;
    {
        std::lock_guard lock(indexMutex_);
        for (const auto& [suspectSymbol, suspectLayer, day] : suspect_)
            if (suspectSymbol == symbol && suspectLayer == layer) suspects.insert(day);
    }
    const auto fingerprints = minuteDays(symbol, layer, INT64_MIN, INT64_MAX);
    auto minuteDay = [&](const std::map<int64_t, MinuteDay>& days, int64_t day) {
        const auto it = days.find(day);
        return it == days.end() ? MinuteDay{} : it->second;
    };
    auto current = [&](int64_t day, uint64_t fp) {
        for (const int64_t level : {kHourMs, kDayMs}) {
            if (!currentHeader(filePath(symbol, layer, level, day), fp)) return false;
        }
        return true;
    };
    std::set<int64_t> pendingDays;
    for (int64_t day = closedEnd - kDayMs; day >= firstDay; day -= kDayMs) {
        const auto fp = minuteDay(fingerprints, day).fingerprint;
        if (fp && (suspects.contains(day) || !current(day, fp))) pendingDays.insert(day);
    }
    result.pending += pendingDays.size();
    counters_.pendingDays.fetch_add(int64_t(pendingDays.size()), std::memory_order_relaxed);
    // Mid-pass, publish only growth of the advertised run (a backfill becomes
    // visible day by day); the pass's final run, which may be shorter, is
    // published when the pass completes. Re-checking current days never
    // briefly shrinks what clients see.
    const auto published = series(symbol, layer);
    auto publishGrowth = [&] {
        if (!published.runEnd || (s.runStart <= published.runStart && s.runEnd >= published.runEnd))
            publish(symbol, layer, s);
    };
    uint64_t failures = 0;
    std::string firstError;
    bool contiguous = true;
    for (int64_t day = closedEnd - kDayMs; day >= firstDay; day -= kDayMs) {
        if (stop.stop_requested()) { result.stopped = true; break; }
        const auto minutes = minuteDay(fingerprints, day);
        const auto fp = minutes.fingerprint;
        // A day without minute files is a recorder gap: it needs no files (a
        // request composes it, all gaps, from the absent minutes at no cost).
        // The initial pending set already checked both headers. Reuse that
        // result for this pass; a later deletion is safe on serve and will be
        // found by the next pass, without opening every current header twice.
        bool built = !pendingDays.contains(day);
        if (!built && options_.buildMissing) {
            const auto started = std::chrono::steady_clock::now();
            try {
                ReadControl read;
                read.stop = stop;
                const auto rollup = composeDay(reader, symbol, layer, day, read);
                // A minute file that changed while it was read is retried next pass.
                if (minuteDay(minuteDays(symbol, layer, day, day + kDayMs), day).fingerprint != fp)
                    throw std::runtime_error("minute files changed during the build");
                const auto hour = encodeHourFrame(symbol, rollup, day);
                const auto piece = encodeDayPiece(symbol, rollup, day);
                writeAtomically(filePath(symbol, layer, kHourMs, day), encodeRollupFile(fp, hour));
                writeAtomically(filePath(symbol, layer, kDayMs, day), encodeRollupFile(fp, piece));
                {
                    std::lock_guard lock(indexMutex_);
                    suspect_.erase({symbol, layer, day});
                }
                const auto micros = std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - started).count();
                counters_.daysBuilt.fetch_add(1, std::memory_order_relaxed);
                counters_.buildMicros.fetch_add(uint64_t(micros), std::memory_order_relaxed);
                ++result.built;
                built = true;
                sLog_Probe("rollup.build", "symbol=" << symbol << " layer=" << layer << " day=" << dayString(day)
                           << " ms=" << micros / 1000 << " hourBytes=" << hour.size() << " dayBytes=" << piece.size());
            } catch (const std::exception& e) {
                if (stop.stop_requested()) { result.stopped = true; break; }
                ++result.failed;
                counters_.buildFailures.fetch_add(1, std::memory_order_relaxed);
                if (!failures++) firstError = dayString(day) + ": " + e.what();
            }
        }
        if (built && pendingDays.erase(day)) {
            --result.pending;
            counters_.pendingDays.fetch_sub(1, std::memory_order_relaxed);
        }
        if (built) {
            const bool joins = !s.runEnd || (contiguous && day + kDayMs == s.runStart);
            if (!s.runEnd) s = {s.firstMinuteMs, day, day + kDayMs};
            else if (joins) s.runStart = day;
            publishGrowth();
        } else {
            if (s.runEnd) contiguous = false;
        }
    }
    if (failures) // one line per series and pass; retried next pass
        sLog_Warning("Rollup day build failed symbol=" << symbol << " layer=" << layer << " days=" << failures
                     << " first=" << firstError);
    if (!result.stopped) publish(symbol, layer, s);
}

void RollupStore::writeAtomically(const std::filesystem::path& path, const std::vector<uint8_t>& bytes) const {
    static std::atomic<uint64_t> counter{0};
    // Never write through a link below the root (it could point into the tree).
    const auto dir = path.parent_path();
    if (!ownedDirectory(dir)) throw std::runtime_error("rollup directory is not a plain directory: " + dir.string());
    // Create missing ancestors top down and sync each new entry's parent, so a
    // renamed file is reachable after a power loss.
    std::vector<std::filesystem::path> missing;
    for (auto at = dir; !at.empty() && !std::filesystem::exists(at); at = at.parent_path()) {
        missing.push_back(at);
        if (at == at.parent_path()) break;
    }
    for (auto it = missing.rbegin(); it != missing.rend(); ++it) {
        std::filesystem::create_directory(*it);
        syncDirectory(it->parent_path());
    }
    if (!ownedDirectory(dir)) throw std::runtime_error("rollup directory is not a plain directory: " + dir.string());
    auto temp = path;
    temp += ".tmp-" + std::to_string(processId()) + "-" + std::to_string(counter.fetch_add(1));
    std::FILE* f = std::fopen(temp.string().c_str(), "wbx"); // exclusive: never opens an existing file or link
    if (!f) throw std::runtime_error("cannot create " + temp.string());
    bool ok = std::fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size() && std::fflush(f) == 0;
#if defined(_WIN32)
    ok = ok && _commit(_fileno(f)) == 0;
#else
    ok = ok && fsync(fileno(f)) == 0;
#endif
    ok = std::fclose(f) == 0 && ok;
    std::error_code ec;
    try {
        if (!ok) throw std::runtime_error("cannot write " + temp.string());
        if (options_.beforeRename) options_.beforeRename(temp, path);
        std::filesystem::rename(temp, path); // replaces a link itself, never its target
    } catch (...) {
        std::filesystem::remove(temp, ec);
        throw;
    }
    syncDirectory(dir);
}

void RollupStore::publish(const std::string& symbol, const std::string& layer, const Series& s) {
    std::lock_guard lock(indexMutex_);
    auto& current = index_[{symbol, layer}];
    if (current.firstMinuteMs == s.firstMinuteMs && current.runStart == s.runStart && current.runEnd == s.runEnd)
        return;
    current = s;
    generation_.fetch_add(1, std::memory_order_acq_rel);
}
RollupStore::Series RollupStore::series(const std::string& symbol, const std::string& layer) const {
    std::lock_guard lock(indexMutex_);
    const auto it = index_.find({symbol, layer});
    return it == index_.end() ? Series{} : it->second;
}
void RollupStore::markSuspect(const std::string& symbol, const std::string& layer, int64_t dayMs) {
    {
        std::lock_guard lock(indexMutex_);
        suspect_.insert({symbol, layer, dayMs});
    }
    wake();
}

std::vector<RollupStore::LevelRange> RollupStore::levels(const std::string& symbol, const std::string& layer) const {
    const auto s = series(symbol, layer);
    if (!s.runEnd || !s.firstMinuteMs) return {};
    // Complete: the built run reaches the first recorded day, whose earlier
    // time has no minutes (a 1d chunk scans it as gaps). Otherwise a backfill
    // is in progress: 1d chunks start on a chunk boundary inside the run, so a
    // cached 1d chunk never lacks days that the run later gains.
    const bool complete = s.runStart <= dayFloor(s.firstMinuteMs);
    std::vector<LevelRange> out;
    out.push_back({kHourMs, complete ? floorDiv(s.firstMinuteMs, kHourMs) * kHourMs : s.runStart, s.runEnd});
    const int64_t span = heatmap::chunkSpanMs(kDayMs);
    const int64_t dayOldest = complete ? dayFloor(s.firstMinuteMs) : heatmap::chunkStartOf(kDayMs, s.runStart + span - 1);
    if (dayOldest < s.runEnd) out.push_back({kDayMs, dayOldest, s.runEnd});
    return out;
}

RollupStore::Reply RollupStore::serve(const ChunkKey& key, Hmc2Reader& reader) {
    try {
        (void)chunkEndMs(key);
        const auto layer = hmc2Layer(key);
        if (key.levelMs == kHourMs) return serveHour(key, layer, reader);
        if (key.levelMs == kDayMs) return serveDay(key, layer, reader);
        return {nullptr, heatmap::ChunkError::InvalidRequest, "not a rollup level"};
    } catch (const std::invalid_argument& e) {
        return {nullptr, heatmap::ChunkError::InvalidRequest, e.what()};
    } catch (const std::exception& e) {
        sLog_Error("Rollup serve failed symbol=" << key.symbol << " source=" << key.source << " level=" << key.levelMs
                   << " start=" << key.startMs << " error=" << e.what());
        return {nullptr, heatmap::ChunkError::BuildFailed, sentinel::util::wireErrorText(e)};
    }
}

RollupStore::Reply RollupStore::serveHour(const ChunkKey& key, const std::string& layer, Hmc2Reader& reader) {
    const int64_t day = key.startMs;
    if (day + kDayMs > dayFloor(options_.minuteThrough(key.symbol, layer)))
        return {nullptr, heatmap::ChunkError::Unavailable, "rollup day is not closed"};
    const auto path = filePath(key.symbol, layer, kHourMs, day);
    // Check the source before even a warm wire-cache hit. A roller can die
    // after its durable minute append but before it removes the old .shr.
    const auto fingerprints = minuteDays(key.symbol, layer, day, day + kDayMs);
    const auto sourceFingerprint = fingerprintFor(fingerprints, day);
    if (const auto fileId = fileIdentity(path); fileId && currentHeader(path, sourceFingerprint)) {
        const auto identity = fnv(fileId, sourceFingerprint);
        if (auto hit = cached(key, identity)) return {std::move(hit)};
        if (auto frame = readRollupFrame(path, key)) {
            auto wire = std::make_shared<const std::vector<uint8_t>>(std::move(*frame));
            remember(key, identity, wire);
            return {std::move(wire)};
        }
    }
    // Missing, corrupt or stale: the day's minutes give the current picture.
    const auto minutes = expectFile(key, layer, day);
    ReadControl control;
    const auto rollup = composeDay(reader, key.symbol, layer, day, control);
    return {std::make_shared<const std::vector<uint8_t>>(encodeHourFrame(key.symbol, rollup, day)),
            heatmap::ChunkError::BuildFailed, {}, minutes.fingerprint != 0};
}

RollupStore::Reply RollupStore::serveDay(const ChunkKey& key, const std::string& layer, Hmc2Reader& reader) {
    const int64_t start = key.startMs, end = chunkEndMs(key);
    const auto s = series(key.symbol, layer);
    const int64_t firstDay = dayFloor(s.firstMinuteMs);
    const bool complete = s.runEnd && s.firstMinuteMs && s.runStart <= firstDay;
    int64_t scanFrom = s.runEnd ? (complete ? start : std::max(start, s.runStart)) : start;
    const int64_t scanTo = s.runEnd ? std::min(end, s.runEnd) : start;
    if (scanTo <= scanFrom) scanFrom = scanTo;
    // Days of the scanned range with data; earlier days of a complete series
    // precede its first minute and are scanned gaps.
    std::vector<std::pair<int64_t, uint64_t>> days;
    uint64_t identity = fnv(fnv(fnv(kFnvSeed, uint64_t(scanFrom)), uint64_t(scanTo)), uint64_t(firstDay));
    bool allPresent = true;
    const auto fingerprints = minuteDays(key.symbol, layer, std::max(scanFrom, firstDay), scanTo);
    for (int64_t day = std::max(scanFrom, firstDay); day < scanTo; day += kDayMs) {
        const auto path = filePath(key.symbol, layer, kDayMs, day);
        const auto id = currentHeader(path, fingerprintFor(fingerprints, day)) ? fileIdentity(path) : 0;
        allPresent = allPresent && id;
        identity = fnv(identity, id);
        identity = fnv(identity, fingerprintFor(fingerprints, day));
        days.emplace_back(day, id);
    }
    if (allPresent)
        if (auto hit = cached(key, identity)) return {std::move(hit)};
    heatmap::ChunkFrame frame;
    frame.key = key;
    frame.columns = {key.symbol, layer, kDayMs, start, end};
    if (scanTo > scanFrom) frame.columns.scannedRanges.push_back({scanFrom, scanTo});
    bool fallback = false;
    for (const auto& [day, id] : days) {
        std::optional<heatmap::SparseColumns> piece;
        if (id)
            if (const auto bytes = readRollupFrame(filePath(key.symbol, layer, kDayMs, day), key))
                piece = heatmap::decodeChunk(*bytes).columns;
        if (!piece) {
            const auto minutes = expectFile(key, layer, day);
            fallback = fallback || minutes.fingerprint;
            ReadControl control;
            piece = std::move(composeDay(reader, key.symbol, layer, day, control).day);
        }
        for (auto& column : piece->columns)
            if (column.bucketStartMs >= day && column.bucketStartMs < day + kDayMs)
                frame.columns.columns.push_back(std::move(column));
    }
    const bool sealed = scanFrom == start && scanTo == end;
    // Sealed: immutable, revision 0 (like 1m). Open: 1 + scanned days, ordered with its cutoff.
    frame.state = {sealed, sealed ? end : s.runEnd, sealed ? 0 : 1 + uint64_t((scanTo - scanFrom) / kDayMs)};
    auto wire = std::make_shared<const std::vector<uint8_t>>(heatmap::encodeChunk(frame));
    if (allPresent && !fallback) remember(key, identity, wire);
    return {std::move(wire), heatmap::ChunkError::BuildFailed, {}, fallback};
}

MinuteDay RollupStore::expectFile(const ChunkKey& key, const std::string& layer, int64_t dayMs) {
    const auto days = minuteDays(key.symbol, layer, dayMs, dayMs + kDayMs);
    const auto it = days.find(dayMs);
    // A recorder-gap day (no minute files) has no rollup files by design.
    if (it == days.end()) return {};
    markSuspect(key.symbol, layer, dayMs);
    counters_.fallbackServes.fetch_add(1, std::memory_order_relaxed);
    uint64_t repeats = 0;
    if (fallbackLogDue(key.symbol, layer, dayMs, repeats))
        sLog_Warning("Rollup file missing, corrupt or stale; composing minutes symbol=" << key.symbol << " layer=" << layer
                     << " level=" << key.levelMs << " day=" << dayString(dayMs) << " repeatsSinceLastLine=" << repeats
                     << " (one line per series day per " << kFallbackLogInterval.count() << " min)");
    return it->second;
}

bool RollupStore::fallbackLogDue(const std::string& symbol, const std::string& layer, int64_t dayMs,
                                 uint64_t& repeats) {
    const auto now = fallbackLogNow_();
    std::lock_guard lock(fallbackLogMutex_);
    const auto key = std::tuple<std::string, std::string, int64_t>(symbol, layer, dayMs);
    auto it = fallbackLogs_.find(key);
    const bool inserted = it == fallbackLogs_.end();
    if (inserted) {
        if (fallbackLogs_.size() >= kMaxFallbackLogs) {
            std::erase_if(fallbackLogs_, [&](const auto& entry) { return now - entry.second.last >= kFallbackLogInterval; });
            // Evict the oldest warning; equal timestamps prefer the entry inserted first.
            if (fallbackLogs_.size() >= kMaxFallbackLogs)
                fallbackLogs_.erase(std::min_element(fallbackLogs_.begin(), fallbackLogs_.end(),
                                                     [](const auto& a, const auto& b) {
                                                         return std::tie(a.second.last, a.second.insertionOrder) <
                                                                std::tie(b.second.last, b.second.insertionOrder);
                                                     }));
        }
        it = fallbackLogs_.try_emplace(key).first;
        it->second.insertionOrder = ++fallbackLogInsertions_;
    }
    auto& log = it->second;
    if (!inserted && now - log.last < kFallbackLogInterval) {
        ++log.repeats;
        return false;
    }
    repeats = std::exchange(log.repeats, 0);
    log.last = now;
    return true;
}

std::shared_ptr<const RollupStore::DayNames> RollupStore::minuteNames(const std::string& symbol,
                                                                      const std::string& layer) {
    const auto dir = options_.hmc2Root / symbol / (layer + "-60000");
    std::error_code ec;
    const auto dirTime = std::filesystem::last_write_time(dir, ec);
    const std::pair<std::string, std::string> key{symbol, layer};
    if (!ec) {
        std::lock_guard lock(listingMutex_);
        if (const auto it = listings_.find(key);
            it != listings_.end() && it->second.settled && it->second.dirTime == dirTime) {
            it->second.lastUse = ++listingUses_;
            return it->second.names;
        }
    }
    // Taken after the directory time and before the listing: changes from here
    // on are in the listing or give the directory a later time.
    const auto listedAt = std::filesystem::file_time_type::clock::now();
    auto names = std::make_shared<DayNames>();
    counters_.minuteListings.fetch_add(1, std::memory_order_relaxed);
    std::error_code listError;
    for (std::filesystem::directory_iterator it(dir, listError), end; !listError && it != end; it.increment(listError)) {
        auto name = it->path().filename().string();
        if (const auto day = minuteFileDay(name)) (*names)[*day].push_back(std::move(name));
    }
    for (auto& [day, list] : *names) std::sort(list.begin(), list.end());
    std::shared_ptr<const DayNames> listed = std::move(names);
    if (ec || listError) return listed; // missing or unreadable directory: never cached
    std::lock_guard lock(listingMutex_);
    listings_[key] = {dirTime, dirTime + kListingSettle < listedAt, listed, ++listingUses_};
    while (listings_.size() > kMaxListings)
        listings_.erase(std::min_element(listings_.begin(), listings_.end(), [](const auto& a, const auto& b) {
            return a.second.lastUse < b.second.lastUse;
        }));
    return listed;
}

std::map<int64_t, MinuteDay> RollupStore::minuteDays(const std::string& symbol, const std::string& layer, int64_t from,
                                                     int64_t to) {
    const auto names = minuteNames(symbol, layer);
    const auto dir = options_.hmc2Root / symbol / (layer + "-60000");
    std::map<int64_t, MinuteDay> out;
    for (auto it = names->lower_bound(from); it != names->end() && it->first < to; ++it)
        if (const auto fp = fingerprintFiles(dir, it->second, counters_.minuteFileStats)) out[it->first] = {fp};
    return out;
}

std::shared_ptr<const std::vector<uint8_t>> RollupStore::cached(const ChunkKey& key, uint64_t identity) {
    std::lock_guard lock(cacheMutex_);
    for (auto it = cache_.begin(); it != cache_.end(); ++it) {
        if (!(it->key == key)) continue;
        if (it->identity != identity) {
            ++cacheGeneration_;
            cache_.erase(it);
            return {};
        }
        cache_.splice(cache_.begin(), cache_, it);
        return cache_.front().wire;
    }
    return {};
}
bool RollupStore::canAdmit(size_t charge) const {
    if (charge > options_.cacheBytes) return false;
    if (cacheBytes_.canAdmit(options_.cacheBytes, charge, 0)) return true;
    size_t reclaimable = 0;
    for (const auto& entry : cache_)
        if (entry.wire.use_count() == 1) reclaimable += entry.charge;
    return cacheBytes_.canAdmit(options_.cacheBytes, charge, reclaimable);
}
void RollupStore::remember(const ChunkKey& key, uint64_t identity, std::shared_ptr<const std::vector<uint8_t>>& wire) {
    const auto overhead = sizeof(CacheEntry) + 2 * sizeof(void*) + key.symbol.capacity() + key.source.capacity() + 2;
    auto charge = WireCacheBudget::admissionCharge(wire, overhead);
    std::unique_lock lock(cacheMutex_);
    if (!canAdmit(charge)) return;
    const auto generation = cacheGeneration_;
    lock.unlock();
    WireCacheBudget::compact(wire, beforeCompactForTest_);
    charge = WireCacheBudget::charge(wire, overhead);
    lock.lock();
    if (generation != cacheGeneration_ || !canAdmit(charge)) return;
    ++cacheGeneration_;
    for (auto it = cache_.begin(); it != cache_.end(); ++it)
        if (it->key == key) {
            cache_.erase(it);
            break;
        }
    for (auto it = cache_.end(); it != cache_.begin() && cacheBytes_.bytes() > options_.cacheBytes - charge;) {
        --it;
        if (it->wire.use_count() == 1) it = cache_.erase(it);
    }
    if (cacheBytes_.bytes() > options_.cacheBytes - charge) return;
    wire = cacheBytes_.retain(std::move(wire), overhead);
    cache_.push_front({key, identity, wire, charge});
}
} // namespace recording
