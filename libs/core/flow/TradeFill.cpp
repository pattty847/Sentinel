#include "TradeFillInternal.hpp"
#include "InstrumentSpec.hpp"
#include "LogString.hpp"
#include "SentinelLogging.hpp"
#include "servermodel/PersistenceIo.hpp"
#include <QCryptographicHash>
#include <QScopeGuard>
#include <QTemporaryFile>
#include <algorithm>
#include <cstdio>
#include <fstream>
#if defined(__APPLE__) || defined(__linux__)
#include <sys/stat.h>
#endif

namespace sentinel::flow::fill {
namespace fs = std::filesystem;
namespace detail {
namespace {
using nlohmann::json;
constexpr auto version = "trade-fill/1";

struct Name {
    uint64_t a, b, revision;
    std::string stem() const {
        return std::to_string(a) + "-" + std::to_string(b) + ".r" + std::to_string(revision);
    }
};

std::optional<Name> filename(std::string_view path, std::string_view suffix) {
    if (!path.ends_with(suffix)) return {};
    path.remove_suffix(suffix.size());
    const auto dash = path.find('-'), r = path.find(".r");
    if (dash == path.npos || r == path.npos || r <= dash) return {};
    try {
        Name name{number(path.substr(0, dash)), number(path.substr(dash + 1, r - dash - 1)), number(path.substr(r + 2))};
        if (name.revision) return name;
    } catch (const std::runtime_error&) {}
    return {};
}

std::string hash(std::string_view data) {
    return QCryptographicHash::hash(QByteArrayView(data.data(), data.size()),
                                    QCryptographicHash::Sha256).toHex().toStdString();
}

std::string bytes(const fs::path& path) {
    require(fs::is_regular_file(fs::symlink_status(path)), "expected a regular trade-fill file");
    std::ifstream stream(path, std::ios::binary);
    std::string data(fs::file_size(path), '\0');
    require(stream.read(data.data(), data.size()) && stream.peek() == EOF && !stream.bad(), "trade-fill read failed");
    return data;
}

void sync(const fs::path& dir) {
    int error = 0;
    require(persistence::syncDirectory(dir, error), "trade-fill directory fsync failed");
}

void immutable(const fs::path& path, const std::string& data) {
    fs::path temp;
    {
        // QTemporaryFile::close can leave the native handle open for reuse,
        // blocking both FlushFileBuffers and the exclusive move on Windows.
        QTemporaryFile file(QString::fromStdU16String(path.u16string()) + ".XXXXXX");
        require(file.open() && file.write(data.data(), data.size()) == qint64(data.size()) && file.flush(),
                "trade-fill temporary write failed");
        temp = fs::path(file.fileName().toStdU16String());
        file.setAutoRemove(false);
    }
    auto cleanup = qScopeGuard([&] { std::error_code ec; fs::remove(temp, ec); });
    int error = 0;
    require(persistence::syncFilePath(temp, error), "trade-fill temporary fsync failed");
    // Never clobber another revision, even if its name appeared after enumeration.
#ifdef _WIN32
    const bool renamed = MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_WRITE_THROUGH);
#elif defined(__APPLE__)
    const bool renamed = renamex_np(temp.c_str(), path.c_str(), RENAME_EXCL) == 0;
#else
    const bool renamed = renameat2(AT_FDCWD, temp.c_str(), AT_FDCWD, path.c_str(), RENAME_NOREPLACE) == 0;
#endif
    require(renamed, "trade-fill exclusive rename failed");
    cleanup.dismiss();
    sync(path.parent_path());
}

json execution(const Execution& v) {
    return {{"id", std::to_string(v.id)}, {"ms", v.ms}, {"price", v.price}, {"size", v.size},
            {"aggressor", v.aggressor == Side::Buy ? "buy" : "sell"}};
}

Execution endpoint(const json& v) {
    return {number(v.at("id").get<std::string>()), v.at("ms"), v.at("price"), v.at("size"),
            v.at("aggressor") == "buy" ? Side::Buy : Side::Sell};
}

json identity(const std::string& product, Source source, uint64_t revision) {
    return {{"product", product}, {"source", source == Source::Exchange ? "exchange" : "fixture"},
            {"tool", version}, {"revision", revision}};
}

std::string manifest(const std::string& product, Source source, const Name& name, const std::string& digest) {
    auto record = identity(product, source, name.revision);
    record.update({{"a", std::to_string(name.a)}, {"b", std::to_string(name.b)}, {"sha256", digest}});
    return record.dump() + "\n";
}

std::string encode(const Evidence& data, Source source, uint64_t revision) {
    auto header = identity(data.gap.product, source, revision);
    header.update({{"type", "fetch"}, {"a", execution(data.gap.a)}, {"b", execution(data.gap.b)}});
    if (const auto& p = data.first)
        header["first"] = {{"a", std::to_string(p->a)}, {"b", std::to_string(p->b)},
                           {"revision", p->revision}, {"manifest_sha256", p->manifestSha256}};
    std::string out = header.dump() + "\n";
    for (const auto& page : data.pages) {
        const auto& req = page.request;
        out += json{{"type", "page"}, {"product", req.product}, {"after", std::to_string(req.after)},
                    {"limit", req.limit}, {"fetched_ms", page.fetchedMs}, {"status", page.reply.status},
                    {"cb_after", page.reply.cbAfter}, {"body", page.reply.body}}.dump() + "\n";
    }
    for (const auto& v : data.fills) {
        auto row = execution(v);
        row["type"] = "backfilled";
        out += row.dump() + "\n";
    }
    if (data.first) for (auto r : data.missing)
        out += json{{"type", "gone"}, {"first_id", std::to_string(r.first)},
                    {"last_id", std::to_string(r.last)}}.dump() + "\n";
    return out;
}

struct File {
    Evidence evidence;
    Pin pin;
};

File load(const fs::path& dir, Source source, const std::string& product, const Name& name) try {
    const auto metadata = bytes(dir / (name.stem() + ".manifest.json"));
    const auto body = bytes(dir / (name.stem() + ".jsonl"));
    require(manifest(product, source, name, hash(body)) == metadata, "invalid trade-fill manifest, source or hash");
    size_t pos = 0;
    const auto line = [&] {
        auto end = body.find('\n', pos);
        require(end != body.npos, "incomplete trade-fill JSONL");
        auto row = json::parse(body.begin() + pos, body.begin() + end);
        pos = end + 1;
        return row;
    };
    const auto h = line();
    Gap gap{product, endpoint(h.at("a")), endpoint(h.at("b"))};
    require(gap.a.id == name.a && gap.b.id == name.b, "wrong trade-fill bounds");
    auto evidence = validate(gap, [&](const Request&) {
        const auto p = line();
        return Page{{p.at("product"), number(p.at("after").get<std::string>()), p.at("limit")},
                    p.at("fetched_ms"), {p.at("status"), p.at("body"), p.at("cb_after"), {}}};
    });
    if (h.contains("first")) {
        const auto& p = h.at("first");
        evidence.first = Pin{product, number(p.at("a").get<std::string>()), number(p.at("b").get<std::string>()),
                             p.at("revision"), p.at("manifest_sha256")};
    }
    // Reproduce the exact derived rows from the original HTTP bytes. A hash
    // alone would also validate a consistently hashed, invalid derivation.
    require(encode(evidence, source, name.revision) == body, "trade-fill evidence mismatch");
    return {std::move(evidence), {product, name.a, name.b, name.revision, hash(metadata)}};
} catch (const json::exception&) {
    // A parser diagnostic can quote a raw response body.
    throw std::runtime_error("invalid trade-fill JSON");
}

void proveFirst(const fs::path& dir, Source source, const Evidence& data) {
    if (!data.first) return;
    const auto& pin = *data.first;
    const auto file = load(dir, source, data.gap.product, {pin.a, pin.b, pin.revision});
    const auto& first = file.evidence;
    require(file.pin == pin && !first.first && !data.missing.empty(), "invalid first trade-fill observation");
    require(data.pages.front().fetchedMs - first.pages.back().fetchedMs >= retryAbsentMs,
            "trade-fill retry too early");
    require(std::any_of(first.missing.begin(), first.missing.end(), [&](Interval range) {
        return range.first <= data.gap.a.id + 1 && range.last >= data.gap.b.id - 1;
    }), "first observation did not bracket the absence");
    const auto corroborate = [&](const Execution& v) {
        for (const auto& bound : {data.gap.a, data.gap.b})
            require(v.id != bound.id || v == bound, "conflicting absence evidence");
    };
    corroborate(first.gap.a);
    corroborate(first.gap.b);
    for (const auto& v : first.fills) corroborate(v);
}

void add(Index& index, const Evidence& data, const Pin& pin) {
    index.pins.push_back(pin);
    const auto record = [&](const Execution& v, bool fill) {
        auto& entry = index.ids[v.id];
        if (std::find(entry.values.begin(), entry.values.end(), v) == entry.values.end()) entry.values.push_back(v);
        entry.backfilled |= fill;
        const auto ns = data.subMsNs.at(v.id);
        if (entry.subMsNs && ns != *entry.subMsNs) entry.timeConflict = true;
        entry.subMsNs = ns;
    };
    record(data.gap.a, false);
    record(data.gap.b, false);
    for (const auto& v : data.fills) record(v, true);
    for (const auto& range : data.missing) {
        if (data.first) index.goneRanges.push_back(range);
        else index.firstObservations.push_back({range, data.pages.back().fetchedMs, pin});
    }
}
} // namespace

void prepare(const fs::path& dir) {
    require(dir.is_absolute() && dir != dir.root_path(), "provide an absolute trade-fill directory");
    if (!fs::exists(fs::symlink_status(dir))) {
        if (!fs::exists(dir.parent_path())) prepare(dir.parent_path());
        fs::create_directory(dir);
        sync(dir.parent_path());
    }
    require(fs::is_directory(fs::symlink_status(dir)), "invalid trade-fill directory");
}

void publish(const fs::path& root, Source source, const Evidence& data, Index& index) {
    const auto& gap = data.gap;
    const auto dir = root / "coinbase" / gap.product;
    prepare(root / "coinbase");
    prepare(dir);
    proveFirst(dir, source, data);
    Name name{gap.a.id, gap.b.id, 1};
    for (const auto& path : fs::directory_iterator(dir)) {
        const auto base = path.path().filename().string();
        auto n = filename(base, ".manifest.json");
        if (!n) n = filename(base, ".jsonl"); // Include an orphan left before manifest publication.
        if (!n || name.a != n->a || name.b != n->b || name.revision > n->revision) continue;
        require(n->revision != UINT64_MAX, "trade-fill revision overflow");
        name.revision = n->revision + 1;
    }
    const auto body = encode(data, source, name.revision);
    const auto meta = manifest(gap.product, source, name, hash(body));
    immutable(dir / (name.stem() + ".jsonl"), body);
    immutable(dir / (name.stem() + ".manifest.json"), meta);
    add(index, data, {gap.product, name.a, name.b, name.revision, hash(meta)});
}
} // namespace detail

Inventory inventory(const fs::path& root, const std::string& product) {
    using namespace detail;
    validateInstrumentId(product, Venue::Coinbase);
    require(root.is_absolute() && root != root.root_path(), "provide an absolute trade-fill directory");
    const auto dir = root / "coinbase" / product;
    for (const auto& path : {root, root / "coinbase", dir}) {
        const auto status = fs::symlink_status(path);
        if (!fs::exists(status)) return {};
        require(fs::is_directory(status), "invalid trade-fill directory");
    }
    Inventory result;
    for (const auto& item : fs::directory_iterator(dir)) {
        const auto name = item.path().filename().string();
        if (!filename(name, ".manifest.json") && !filename(name, ".jsonl")) continue;
        int64_t changed = 0, ns = 0;
#if defined(__APPLE__) || defined(__linux__)
        struct stat st{};
        require(::lstat(item.path().c_str(), &st) == 0, "trade-fill stat failed");
#if defined(__APPLE__)
        changed = st.st_ctimespec.tv_sec; ns = st.st_ctimespec.tv_nsec;
#else
        changed = st.st_ctim.tv_sec; ns = st.st_ctim.tv_nsec;
#endif
#endif
        if (fs::is_regular_file(item.symlink_status()))
            result[name] = {item.file_size(), item.last_write_time(), changed, ns};
        else result[name] = {UINTMAX_MAX, {}, changed, ns};
    }
    return result;
}
void verifyPin(const fs::path& root, const Pin& pin, Source source) {
    using namespace detail;
    validateInstrumentId(pin.product, Venue::Coinbase);
    const auto dir = root / "coinbase" / pin.product;
    const auto file = load(dir, source, pin.product, {pin.a, pin.b, pin.revision});
    require(file.pin == pin, "pinned manifest changed");
    proveFirst(dir, source, file.evidence);
}

Index read(const fs::path& root, const std::string& product, std::span<const Pin> required, Source source) try {
    using namespace detail;
    validateInstrumentId(product, Venue::Coinbase);
    require(root.is_absolute() && root != root.root_path(), "provide an absolute trade-fill directory");
    Index index{product};
    const auto dir = root / "coinbase" / product;
    for (const auto& path : {root, root / "coinbase", dir}) {
        const auto status = fs::symlink_status(path);
        if (fs::exists(status)) require(fs::is_directory(status), "invalid trade-fill directory");
    }
    std::map<std::pair<uint64_t, uint64_t>, std::vector<uint64_t>> revisions;
    if (fs::exists(dir)) for (const auto& path : fs::directory_iterator(dir)) {
        if (const auto n = filename(path.path().filename().string(), ".manifest.json"))
            revisions[{n->a, n->b}].push_back(n->revision);
    }
    for (auto& [bounds, numbers] : revisions) {
        std::sort(numbers.rbegin(), numbers.rend());
        for (auto revision : numbers) {
            try {
                const auto file = load(dir, source, product, {bounds.first, bounds.second, revision});
                proveFirst(dir, source, file.evidence);
                add(index, file.evidence, file.pin);
                break;
            } catch (const std::exception& e) {
                sLog_Error("Invalid trade-fill revision product=" << product << " a=" << bounds.first
                           << " b=" << bounds.second << " revision=" << revision
                           << " error=" << logging::logString(e.what(), 256));
            }
        }
    }
    // Validate even superseded pins. A failed higher revision must never turn
    // into an apparently successful load of a prior one for an existing seal.
    for (const auto& pin : required) {
        if (std::find(index.pins.begin(), index.pins.end(), pin) != index.pins.end()) continue;
        require(pin.product == product, "pinned product mismatch");
        verifyPin(root, pin, source);
    }
    return index;
} catch (const std::exception& e) {
    sLog_Error("Trade-fill catalog failed product=" << logging::logString(product)
               << " required=" << required.size() << " error=" << logging::logString(e.what(), 256));
    throw;
}

bool Index::gone(uint64_t id) const {
    if (ids.contains(id)) return false;
    return std::any_of(goneRanges.begin(), goneRanges.end(), [&](auto r) { return r.first <= id && id <= r.last; });
}

std::vector<Pin> Index::dependencies(uint64_t a, uint64_t b) const {
    std::vector<Pin> selected;
    for (const auto& pin : pins) if (pin.a <= b && pin.b >= a) selected.push_back(pin);
    return selected;
}
} // namespace sentinel::flow::fill
