// Keep Coinbase header serialization byte-identical: venue is absent, and
// the existing field values and ordered JSON serialization remain unchanged.
// Coinbase writer metadata is opaque, as at base; only readers require its
// product schema. Kalshi writers validate their instrument before creating files.
#include "RawCapture.hpp"
#include "CaptureRouting.hpp"
#include "SentinelLogging.hpp"
#include <QDateTime>
#include <QCryptographicHash>
#include <QDir>
#include <QFileInfo>
#include <QStorageInfo>
#include <QUuid>
#include <QTimeZone>
#include "Crc32.hpp"
#include "servermodel/PersistenceIo.hpp"
#include <zstd.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <coroutine>
#include <exception>
#include <limits>
#include <stdexcept>
#ifdef _WIN32
#include <io.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace sentinel::capture {
namespace {
constexpr std::string_view Magic = "RAWL2\r\n\1";
constexpr uint32_t MaxHeaderBytes = 1024 * 1024;
constexpr uint32_t BlockHeaderBytes = 48;
constexpr uint32_t IndexEntryBytes = 44;
constexpr int64_t HourNs = 3600LL * 1000000000LL;

[[noreturn]] void fail(const std::string& message) { throw std::runtime_error("RAWL2: " + message); }
uint32_t crc(std::string_view bytes) {
    return sentinel::crc32(bytes.data(), bytes.size());
}
void put32(std::string& bytes, uint32_t value) {
    for (int i = 0; i < 4; ++i) bytes.push_back(static_cast<char>(value >> (i * 8)));
}
void put64(std::string& bytes, uint64_t value) {
    for (int i = 0; i < 8; ++i) bytes.push_back(static_cast<char>(value >> (i * 8)));
}
uint64_t get(std::string_view bytes, size_t& pos, size_t width) {
    if (pos > bytes.size() || width > bytes.size() - pos) fail("truncated field");
    uint64_t value = 0;
    for (size_t i = 0; i < width; ++i) value |= uint64_t(static_cast<unsigned char>(bytes[pos++])) << (i * 8);
    return value;
}
std::string read(QFile& file, qint64 count) {
    const auto bytes = file.read(count);
    if (bytes.size() != count) fail("read failure: " + file.errorString().toStdString());
    return bytes.toStdString();
}
void syncFd(int fd) {
#ifdef _WIN32
    if (::_commit(fd) != 0) fail("commit failed: " + std::string(std::strerror(errno)));
#else
    int error = 0;
    if (!sentinel::persistence::syncFileDescriptor(fd, error))
        fail("durable sync failed: " + std::string(std::strerror(error)));
#endif
}
void syncDirectory(const QString& directory) {
#ifndef _WIN32
    const int fd = ::open(QFile::encodeName(directory).constData(), O_RDONLY | O_DIRECTORY);
    if (fd < 0) fail("cannot open directory for fsync: " + directory.toStdString());
    try { syncFd(fd); } catch (...) { ::close(fd); throw; }
    ::close(fd);
#else
    (void)directory;
#endif
}
void makeDirectories(const QString& directory) {
    std::vector<QString> created;
    QString parent = directory;
    while (!QFileInfo::exists(parent)) {
        created.push_back(parent);
        const auto next = QFileInfo(parent).absolutePath();
        if (next == parent) fail("no existing ancestor");
        parent = next;
    }
    if (!QDir().mkpath(directory)) fail("cannot create " + directory.toStdString());
    for (const auto& path : created) {
        syncDirectory(path);
        syncDirectory(QFileInfo(path).absolutePath());
    }
}
std::string encodeIndex(const std::vector<BlockIndex>& index) {
    std::string bytes;
    put32(bytes, static_cast<uint32_t>(index.size()));
    for (const auto& entry : index) {
        put64(bytes, entry.offset);
        put64(bytes, entry.firstSystemNs);
        put64(bytes, entry.lastSystemNs);
        put64(bytes, entry.ordinal);
        put32(bytes, entry.records);
        put32(bytes, entry.compressedBytes);
        put32(bytes, entry.rawBytes);
    }
    return bytes;
}
// An unframed suffix is recoverable only if no valid block/index framing
// follows it. Scan in bounded chunks, so interior corruption cannot masquerade
// as a torn tail just because the damaged block's magic was overwritten.
bool hasFollowingFraming(QFile& file, qint64 start, qint64 end, bool closingIndexOnly = false) {
    for (auto offset = start; offset < end; offset += 65533) {
        if (!file.seek(offset)) fail("tail scan seek failed");
        const auto bytes = read(file, std::min<qint64>(65536, end - offset));
        for (size_t i = 0; i + 4 <= bytes.size(); ++i) {
            const auto magic = std::string_view(bytes).substr(i, 4);
            const auto candidate = offset + qint64(i);
            if (!closingIndexOnly && magic == "BLK1" && end - candidate >= BlockHeaderBytes) {
                if (!file.seek(candidate)) fail("tail scan seek failed");
                const auto header = read(file, BlockHeaderBytes);
                size_t pos = 44;
                if (crc(std::string_view(header).substr(0, 44)) == get(header, pos, 4)) return true;
            } else if (magic == "IDX1" && end - candidate >= 12) {
                if (!file.seek(candidate + 4)) fail("tail scan seek failed");
                const auto length = read(file, 4);
                size_t pos = 0;
                const auto size = get(length, pos, 4);
                if (size < 4 || size > 4 + uint64_t(MaxIndexEntries) * IndexEntryBytes ||
                    size + 4 > uint64_t(end - file.pos())) continue;
                const auto body = read(file, size);
                const auto checksum = read(file, 4); pos = 0;
                if ((!closingIndexOnly || candidate + 12 + qint64(size) == end) && crc(body) == get(checksum, pos, 4)) return true;
            }
        }
    }
    return false;
}
// Recovery trusts either a fully checked closing index or the next complete,
// CRC-protected header with the exact successor ordinal. Never search by magic
// alone. All scans have fixed byte/memory bounds, independent of damaged lengths.
bool recoveryLimits(const BlockIndex& e) {
    return e.rawBytes && e.rawBytes <= MaxBlockBytes && e.compressedBytes &&
        e.compressedBytes <= ZSTD_compressBound(MaxBlockBytes) && e.records &&
        e.records <= e.rawBytes / 32 && e.firstSystemNs >= 0 && e.lastSystemNs >= 0;
}
std::optional<BlockIndex> recoveryHeader(std::string_view header, uint64_t offset, uint64_t ordinal) {
    if (header.size() != BlockHeaderBytes || header.substr(0, 4) != "BLK1") return {};
    size_t pos = 44;
    if (crc(header.substr(0, 44)) != get(header, pos, 4)) return {};
    BlockIndex e; e.offset = offset; pos = 4;
    e.compressedBytes = get(header, pos, 4); e.rawBytes = get(header, pos, 4); e.records = get(header, pos, 4);
    e.firstSystemNs = get(header, pos, 8); e.lastSystemNs = get(header, pos, 8); e.ordinal = get(header, pos, 8);
    if (!recoveryLimits(e) || e.ordinal != ordinal) return {};
    return e;
}
struct RecoveryIndex {
    qint64 offset;
    std::vector<BlockIndex> entries;
};
std::optional<RecoveryIndex> recoveryIndex(QFile& file, qint64 begin, qint64 end, uint64_t firstOrdinal,
                                           uint64_t& bytesRead) {
    const auto readRange = [&](qint64 from, qint64 to) {
        if (!file.seek(from)) fail("recovery index seek failed");
        auto bytes = read(file, to - from);
        bytesRead += bytes.size();
        return bytes;
    };
    const auto fullStart = std::max(begin, end - qint64(16 + uint64_t(MaxIndexEntries) * IndexEntryBytes));
    auto start = std::max(fullStart, end - qint64(16 + 4096 * IndexEntryBytes));
    auto tail = readRange(start, end);
    uint64_t crcBudget = 2 * uint64_t(end - fullStart);
    size_t searchBefore = tail.size();
    for (;;) {
        const auto at = searchBefore ? tail.rfind("IDX1", searchBefore - 1) : std::string::npos;
        if (at == std::string::npos) {
            if (start == fullStart) return {};
            // Search only new starts, including magic spanning the two reads.
            searchBefore = size_t(start - fullStart);
            tail.insert(0, readRange(fullStart, start));
            start = fullStart;
            continue;
        }
        searchBefore = at;
        if (tail.size() - at < 16) continue;
        size_t pos = at + 4;
        const auto size = get(tail, pos, 4);
        if (size < 4 || size > 4 + uint64_t(MaxIndexEntries) * IndexEntryBytes || size + 12 != tail.size() - at) continue;
        const auto body = std::string_view(tail).substr(at + 8, size);
        pos = 0; const auto count = get(body, pos, 4);
        if (count > MaxIndexEntries || size != 4 + count * IndexEntryBytes) continue;
        if (size > crcBudget) return {};
        crcBudget -= size;
        pos = at + 8 + size;
        if (crc(body) != get(tail, pos, 4)) continue;
        RecoveryIndex index{start + qint64(at), {}};
        uint64_t expectedOffset = begin; pos = 4;
        bool valid = firstOrdinal <= UINT64_MAX - count;
        for (uint64_t i = 0; valid && i < count; ++i) {
            BlockIndex e;
            e.offset = get(body, pos, 8); e.firstSystemNs = get(body, pos, 8); e.lastSystemNs = get(body, pos, 8);
            e.ordinal = get(body, pos, 8); e.records = get(body, pos, 4);
            e.compressedBytes = get(body, pos, 4); e.rawBytes = get(body, pos, 4);
            valid = recoveryLimits(e) && e.ordinal == firstOrdinal + i && e.offset == expectedOffset &&
                e.offset <= uint64_t(index.offset) && uint64_t(index.offset) - e.offset >= BlockHeaderBytes + uint64_t(e.compressedBytes);
            if (valid) { expectedOffset += BlockHeaderBytes + e.compressedBytes; index.entries.push_back(e); }
        }
        if (valid && expectedOffset == uint64_t(index.offset)) return index;
    }
}
std::optional<BlockIndex> recoverySuccessor(QFile& file, qint64 damaged, qint64 end, uint64_t ordinal) {
    // A legal block cannot put its successor farther away than this. An
    // unprovable suffix (including adjacent damaged headers) is abandoned.
    const auto limit = damaged + std::min(end - damaged, qint64(BlockHeaderBytes + ZSTD_compressBound(MaxBlockBytes)) + 4);
    for (auto offset = damaged + 1; offset < limit; offset += 65533) {
        if (!file.seek(offset)) fail("recovery scan seek failed");
        const auto chunk = read(file, std::min<qint64>(65536, limit - offset));
        for (auto at = chunk.find("BLK1"); at != std::string::npos; at = chunk.find("BLK1", at + 1)) {
            const auto candidate = offset + qint64(at);
            if (end - candidate < BlockHeaderBytes) continue;
            if (!file.seek(candidate)) fail("recovery candidate seek failed");
            const auto e = recoveryHeader(read(file, BlockHeaderBytes), candidate, ordinal);
            if (e && end - candidate - BlockHeaderBytes >= e->compressedBytes) return e;
        }
    }
    return {};
}
nlohmann::json headerFrom(QFile& file) {
    if (file.size() < 16) fail("incomplete file header");
    const auto prefix = read(file, 16);
    const auto version = static_cast<unsigned char>(prefix[7]);
    if (std::string_view(prefix).substr(0, 7) != Magic.substr(0, 7) || (version != 1 && version != 2))
        fail("bad magic/version");
    size_t pos = 8;
    const auto size = get(prefix, pos, 4);
    const auto checksum = get(prefix, pos, 4);
    if (size == 0 || size > MaxHeaderBytes || size > uint64_t(file.size() - file.pos())) fail("bad header length");
    const auto data = read(file, size);
    if (crc(data) != checksum) fail("header CRC mismatch");
    auto header = nlohmann::json::parse(data);
    if (header.at("format_version") != version) fail("unsupported version");
    for (const char* field : {"segment", "first_block_ordinal", "run_started_system_ns", "opened_system_ns", "opened_steady_ns"}) {
        const auto& value = header.at(field);
        if (!value.is_number_integer() || (!value.is_number_unsigned() && value.get<int64_t>() < 0))
            fail(std::string("invalid header field: ") + field);
        if (std::string_view(field).ends_with("_ns") && value.get<uint64_t>() > uint64_t(INT64_MAX))
            fail("header timestamp overflow");
    }
    const auto run = header.at("run_id").get<std::string>();
    if (run.empty() || run.size() > 128) fail("invalid run id");
    const auto& product = header.at("product_metadata");
    const auto spec = InstrumentSpec::fromHeader(header);
    if (spec.venue == Venue::Kalshi) {
        const auto channels = header.find("channels");
        if (channels == header.end() || !channels->is_array() || channels->empty() ||
            std::any_of(channels->begin(), channels->end(), [](const auto& channel) {
                return !channel.is_string() || channel.template get_ref<const std::string&>().empty();
            }))
            fail("invalid Kalshi channels");
    }
    if (header.at("products") != nlohmann::json::array({product.at("product_id")})) fail("product metadata/subscription mismatch");
    if (version == 2) {
        if (spec.venue != Venue::Coinbase) fail("v2 routing requires Coinbase");
        const auto products = header.at("connection_products").get<std::vector<std::string>>();
        if (products.size() < 2 || products.size() > MaxProducts || !std::is_sorted(products.begin(), products.end()) ||
            std::adjacent_find(products.begin(), products.end()) != products.end() ||
            !std::binary_search(products.begin(), products.end(), product.at("product_id").get<std::string>()))
            fail("invalid connection products");
        for (const auto& symbol : products) validateSymbol(symbol);
        if (header.at("routing") != RoutingId) fail("unsupported routing");
    }
    return header;
}
} // namespace

struct Writer::CompressionState {
    std::unique_ptr<ZSTD_CCtx, decltype(&ZSTD_freeCCtx)> context{ZSTD_createCCtx(), &ZSTD_freeCCtx};
    std::string buffer;
    CompressionState() { if (!context) fail("cannot allocate zstd context"); }
};

Stamp Stamp::now() {
    return {std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count(),
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()};
}
void validateSymbol(const std::string& symbol, Venue venue) {
    validateInstrumentId(symbol, venue);
}

QString validateRoot(const QString& root) {
    if (!QDir::isAbsolutePath(root)) fail("root must be absolute");
    const auto absolute = QDir::cleanPath(root);
    QString existing = absolute;
    QStringList suffix;
    while (!QFileInfo::exists(existing)) {
        const QFileInfo info(existing);
        suffix.prepend(info.fileName());
        const auto parent = info.absolutePath();
        if (parent == existing) fail("root volume is not mounted");
        existing = parent;
    }
    if (!QFileInfo(existing).isDir()) fail("root ancestor is not a directory");
    const QStorageInfo storage(existing);
    // macOS APFS firmlinks make QStorageInfo report the sealed, read-only /
    // volume for writable /private/var. Exclusive file creation checks writes.
    if (!storage.isValid() || !storage.isReady()) fail("root volume is not mounted");
    const auto checkVolume = [&](const QString& path) {
        if (path.startsWith("/Volumes/")) {
            const auto volume = "/Volumes/" + path.mid(9).section('/', 0, 0);
            // QStorageInfo otherwise silently resolves a missing external volume to /.
            const QStorageInfo expected(volume);
            if (!QFileInfo(volume).isDir() || !expected.isReady() || QDir::cleanPath(expected.rootPath()) != volume)
                fail("required volume is not mounted: " + volume.toStdString());
        }
    };
    checkVolume(absolute);
    QString canonical = QFileInfo(existing).canonicalFilePath();
    if (canonical.isEmpty()) fail("cannot canonicalize root");
    for (const auto& part : suffix) canonical += '/' + part;
    checkVolume(canonical);
    const QString forbidden = "/Volumes/T7/sentinel-data/recording";
    const auto forbiddenCanonical = QFileInfo(forbidden).canonicalFilePath();
    for (const auto& path : {absolute, canonical}) {
        if (path == forbidden || path.startsWith(forbidden + '/') ||
            (!forbiddenCanonical.isEmpty() && (path == forbiddenCanonical || path.startsWith(forbiddenCanonical + '/'))))
            fail("refusing the server recording directory");
    }
    return canonical;
}

QString prepareDirectory(const QString& directory) {
    const auto canonical = validateRoot(directory);
    makeDirectories(canonical);
    return canonical;
}

Writer::Writer(WriterConfig config, nlohmann::json metadata) : Writer(std::move(config), std::move(metadata), false) {}
Writer::Writer(WriterConfig config, nlohmann::json metadata, bool legacyV2)
    : m_config(std::move(config)), m_metadata(std::move(metadata)) {
    const bool multi = m_metadata.contains("connection_products") || m_metadata.contains("routing");
    if (multi != legacyV2) fail(legacyV2 ? "v2 fixture needs connection products" :
                                           "multi-product (RAWL2 v2) capture writing was removed");
    const auto venue = venueFromHeader(m_metadata);
    validateSymbol(m_config.symbol, venue);
    if (venue == Venue::Kalshi) {
        const auto spec = InstrumentSpec::fromHeader(m_metadata);
        if (spec.id != m_config.symbol) fail("product metadata/subscription mismatch");
        if (multi) fail("v2 routing requires Coinbase");
    }
    m_config.root = validateRoot(m_config.root);
    if (m_config.blockBytes == 0 || m_config.blockBytes > MaxRecordBytes || m_config.blockInterval.count() < 1 ||
        m_config.blockInterval > std::chrono::seconds(60) || m_config.compressionLevel < 1 || m_config.compressionLevel > 19)
        fail("invalid block configuration");
    const auto now = Stamp::now();
    m_metadata["format_version"] = multi ? 2 : 1;
    if (!multi) {
        m_metadata["run_id"] = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
        m_metadata["run_started_system_ns"] = now.systemNs;
    }
    m_metadata["products"] = nlohmann::json::array({m_config.symbol});
    m_metadata["channels"] = venue == Venue::Kalshi
        ? nlohmann::json::array({"orderbook_delta", "trade", "ticker", "market_lifecycle_v2"})
        : nlohmann::json::array({"level2", "market_trades", "heartbeats"});
    m_metadata["config"] = {{"root", m_config.root.toStdString()}, {"block_bytes", m_config.blockBytes},
        {"block_ms", m_config.blockInterval.count()}, {"fsync_blocks", m_config.fsyncBlocks},
        {"zstd_level", m_config.compressionLevel}};
    m_block.reserve(m_config.blockBytes);
    m_compression = std::make_unique<CompressionState>();
}
Writer::~Writer() { if (m_count) retract(); }
void Writer::write(const std::string& bytes) {
    if (m_file.write(bytes.data(), bytes.size()) != qint64(bytes.size()))
        fail("write failed: " + m_file.errorString().toStdString());
    m_stats.fileBytes += bytes.size();
}
void Writer::sync() {
    if (!m_file.flush()) fail("flush failed: " + m_file.errorString().toStdString());
    syncFd(m_file.handle());
    m_uncommittedRecord.reset(); m_uncommittedFrame.reset();
}
void Writer::open(Stamp time) {
    validateRoot(m_config.root);
    const auto date = QDateTime::fromMSecsSinceEpoch(time.systemNs / 1000000, QTimeZone::UTC);
    const auto directory = m_config.root + '/' + QString::fromStdString(m_config.symbol) + '/' + date.toString("yyyy/MM/dd");
    validateRoot(directory);
    makeDirectories(directory);
    const auto stem = directory + '/' + date.toString("HH");
    m_path = stem + ".rawl2";
    m_file.setFileName(m_path);
    if (!m_file.open(QIODevice::WriteOnly | QIODevice::NewOnly)) {
        if (!QFileInfo::exists(m_path)) fail("cannot create " + m_path.toStdString() + ": " + m_file.errorString().toStdString());
        m_path = stem + '.' + QString::fromStdString(m_metadata.at("run_id").get<std::string>()) +
                 '.' + QString::number(m_segment) + ".rawl2";
        m_file.setFileName(m_path);
        if (!m_file.open(QIODevice::WriteOnly | QIODevice::NewOnly)) fail("cannot create new segment: " + m_path.toStdString());
    }
    m_hour = time.systemNs / HourNs;
    m_index.clear();
    auto header = m_metadata;
    header["segment"] = m_segment++;
    header["first_block_ordinal"] = m_ordinal;
    header["opened_system_ns"] = time.systemNs;
    header["opened_steady_ns"] = time.steadyNs;
    const auto json = header.dump();
    if (json.size() > MaxHeaderBytes) fail("header too large");
    std::string prefix(Magic);
    prefix[7] = static_cast<char>(m_metadata.at("format_version").get<int>());
    put32(prefix, static_cast<uint32_t>(json.size()));
    put32(prefix, crc(json));
    write(prefix); write(json);
    sync();
    syncDirectory(directory);
    ++m_stats.files;
    sLog_App("Capture segment opened: path=" << m_path << " segment=" << m_segment - 1);
}
void Writer::append(const Record& record) try {
    if (m_closed) fail("append after close");
    if (record.payload.size() > MaxRecordBytes || record.time.systemNs < 0 || record.time.steadyNs < 0)
        fail("record exceeds limits");
    if (record.kind < Kind::Frame || record.kind > (m_metadata.at("format_version") == 2 ? Kind::FrameReference : Kind::EngineError)) fail("unknown record kind");
    const auto size = 32 + record.payload.size();
    const bool rotate = m_file.isOpen() && (record.time.systemNs / HourNs != m_hour || m_index.size() >= MaxIndexEntries);
    const bool closeBlock = m_count && (rotate || m_block.size() + size > m_config.blockBytes ||
        record.time.steadyNs - m_first.steadyNs >= m_config.blockInterval.count() * 1000000);
    const auto encode = [&](std::string& out) {
        put32(out, static_cast<uint32_t>(28 + record.payload.size()));
        put32(out, static_cast<uint32_t>(record.kind));
        put64(out, record.time.systemNs); put64(out, record.time.steadyNs); put64(out, record.connection);
        out += record.payload;
    };
    // Reserve the FINAL position and publish BEFORE even the preceding block's
    // flush, hour seal, or new-file header I/O. A failed boundary retracts both
    // the preceding uncommitted suffix and this newly published record.
    m_appendedBlock = m_ordinal + (closeBlock ? 1 : 0);
    m_retracted = false;
    std::string framed;
    if (m_config.onJournal) {
        framed.reserve(size); encode(framed);
        m_config.onJournal({JournalEventKind::Record,
            m_metadata.at("run_id").get_ref<const std::string&>(), *m_appendedBlock,
            closeBlock ? 0 : m_count, true, framed});
    }
    if (rotate) seal();
    if (!m_file.isOpen()) open(record.time);
    if (closeBlock) flush();
    if (m_index.size() >= MaxIndexEntries) { seal(); open(record.time); }
    const RecordLocation location{record.time, record.connection, record.kind};
    if (!m_uncommittedRecord) m_uncommittedRecord = location;
    if ((record.kind == Kind::Frame || record.kind == Kind::FrameReference) && !m_uncommittedFrame) m_uncommittedFrame = location;
    if (!m_count) m_first = record.time;
    m_last = record.time;
    if (m_config.onJournal) m_block += framed;
    else encode(m_block);
    ++m_count; ++m_stats.records;
    if (record.kind == Kind::Frame) { ++m_stats.frames; m_stats.frameBytes += record.payload.size(); }
    if (m_block.size() >= m_config.blockBytes) flush();
} catch (...) { retract(); throw; }
void Writer::flushDue(int64_t steadyNs) {
    if (m_count && steadyNs - m_first.steadyNs >= m_config.blockInterval.count() * 1000000) flush();
}
void Writer::flush() try {
    if (!m_count) return;
    auto& compressed = m_compression->buffer;
    compressed.resize(ZSTD_compressBound(m_block.size()));
    const auto size = ZSTD_compressCCtx(m_compression->context.get(), compressed.data(), compressed.size(),
                                      m_block.data(), m_block.size(), m_config.compressionLevel);
    if (ZSTD_isError(size)) fail(std::string("zstd: ") + ZSTD_getErrorName(size));
    compressed.resize(size);
    const BlockIndex entry{uint64_t(m_file.pos()), m_first.systemNs, m_last.systemNs, m_ordinal++, m_count,
                           static_cast<uint32_t>(size), static_cast<uint32_t>(m_block.size())};
    std::string header("BLK1");
    put32(header, entry.compressedBytes); put32(header, entry.rawBytes); put32(header, entry.records);
    put64(header, entry.firstSystemNs); put64(header, entry.lastSystemNs); put64(header, entry.ordinal);
    put32(header, crc(m_block)); put32(header, crc(header));
    write(header); write(compressed);
    if (!m_file.flush()) fail("block flush failed");
    ++m_stats.blocks;
    if (m_config.fsyncBlocks && m_stats.blocks % m_config.fsyncBlocks == 0) sync();
    m_index.push_back(entry);
    m_durable = std::pair{entry.ordinal, m_count - 1};
    if (m_config.onJournal) m_config.onJournal({JournalEventKind::Durable,
        m_metadata.at("run_id").get_ref<const std::string&>(), entry.ordinal, m_count - 1, true, {}});
    m_block.clear(); m_count = 0;
} catch (...) { retract(); throw; }
void Writer::seal() try {
    if (!m_file.isOpen()) return;
    flush();
    const auto index = encodeIndex(m_index);
    std::string footer("IDX1");
    put32(footer, static_cast<uint32_t>(index.size()));
    footer += index;
    put32(footer, crc(index));
    write(footer); sync(); m_file.close();
} catch (...) { retract(); throw; }
void Writer::sealSegment() { seal(); }
void Writer::close() {
    if (m_closed) return;
    seal(); m_closed = true;
}

std::optional<RecordLocation> Writer::firstUncommitted() const {
    return m_uncommittedFrame ? m_uncommittedFrame : m_uncommittedRecord;
}
void Writer::retract() noexcept {
    if (m_retracted) return;
    m_retracted = true;
    if (m_config.onJournal) m_config.onJournal({JournalEventKind::Retract,
        m_metadata.at("run_id").get_ref<const std::string&>(),
        m_durable ? m_durable->first : 0, m_durable ? m_durable->second : 0, bool(m_durable), {}});
}
void Writer::abandonSegment() {
    retract();
    // An unflushed block may already have been observed by clients. Never reuse
    // its position for the recovery marker, even when compression/write failed.
    if (m_appendedBlock) m_ordinal = std::max(m_ordinal, *m_appendedBlock + 1);
    m_file.close();
    m_block.clear(); m_count = 0; m_index.clear();
    m_uncommittedRecord.reset(); m_uncommittedFrame.reset();
    m_closed = false;
}

nlohmann::json readHeader(const QString& path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) fail("cannot read " + path.toStdString());
    return headerFrom(file);
}
namespace {
struct RecordGenerator {
    struct promise_type {
        Record value;
        std::exception_ptr error;
        RecordGenerator get_return_object() { return RecordGenerator(std::coroutine_handle<promise_type>::from_promise(*this)); }
        std::suspend_always initial_suspend() noexcept { return {}; }
        std::suspend_always final_suspend() noexcept { return {}; }
        std::suspend_always yield_value(Record record) { value = std::move(record); return {}; }
        void return_void() {}
        void unhandled_exception() { error = std::current_exception(); }
    };
    std::coroutine_handle<promise_type> handle;
    explicit RecordGenerator(std::coroutine_handle<promise_type> h) : handle(h) {}
    RecordGenerator(const RecordGenerator&) = delete;
    RecordGenerator& operator=(const RecordGenerator&) = delete;
    ~RecordGenerator() { if (handle) handle.destroy(); }
};
RecordGenerator readRecords(const QString path, ScanResult& result, bool pendingTailAllowed,
                            std::optional<uint64_t> startBlock, CorruptBlockVisitor onCorruptBlock) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) fail("cannot read " + path.toStdString());
    result.header = headerFrom(file);
    // Snapshot length: a concurrent writer's new tail is outside this scan.
    const auto end = file.size();
    result.fileBytes = end;
    result.validBytes = file.pos();
    const auto begin = file.pos();
    const auto firstOrdinal = result.header.at("first_block_ordinal").get<uint64_t>();
    const auto sealed = (onCorruptBlock || startBlock)
        ? recoveryIndex(file, begin, end, firstOrdinal, result.recoveryIndexBytesRead) : std::nullopt;
    if (!file.seek(begin)) fail("recovery header seek failed");
    result.hasRecoveryIndex = sealed.has_value();
    if (sealed) pendingTailAllowed = false;
    if (pendingTailAllowed && !onCorruptBlock) {
        const auto begin = file.pos();
        // A valid terminal IDX1 proves sealing even behind damaged framing.
        pendingTailAllowed = !hasFollowingFraming(file,
            std::max<qint64>(begin, end - qint64(16 + uint64_t(MaxIndexEntries) * IndexEntryBytes)), end, true);
        if (!file.seek(begin)) fail("header seek failed");
    }
    uint64_t nextOrdinal = result.header.at("first_block_ordinal").get<uint64_t>();
    if (startBlock) {
        if (*startBlock < nextOrdinal) fail("seek block before segment");
        const auto begin = file.pos();
        const auto* index = sealed ? &sealed->entries : nullptr;
        if (index) {
            const auto n = *startBlock - nextOrdinal;
            if (n >= index->size()) fail("seek block unavailable");
            result.index.assign(index->begin(), index->begin() + n);
            result.seekSkippedBlocks = n;
            nextOrdinal = *startBlock;
            if (!file.seek((*index)[n].offset)) fail("block seek failed");
        } else if (!file.seek(begin)) fail("header walk seek failed");
    }
    while (file.pos() < end) {
        const auto offset = file.pos();
        if (end - offset < 4) { result.tornTail = true; break; }
        const auto magic = read(file, 4);
        if (onCorruptBlock) {
            if (sealed && offset == sealed->offset) {
                // Entries for skipped headers came from this validated index.
                result.indexed = true;
                result.validBytes = end;
                break;
            }
            const BlockIndex* indexed = sealed && result.index.size() < sealed->entries.size()
                ? &sealed->entries[result.index.size()] : nullptr;
            // Incomplete terminal bytes remain pending/torn as before. A valid
            // footer proves that a short/malformed indexed header is damage.
            if (!indexed && ((magic == "BLK1" && end - offset < BlockHeaderBytes) ||
                             (magic == "IDX1" && end - offset < 8))) {
                result.tornTail = true; break;
            }
            if (!file.seek(offset)) fail("recovery block seek failed");
            const auto header = read(file, std::min<qint64>(BlockHeaderBytes, end - offset));
            const auto checked = recoveryHeader(header, offset, nextOrdinal);
            const bool headerDamaged = !checked || (indexed && *checked != *indexed);
            if (headerDamaged) {
                // Preserve a genuinely incomplete IDX1 tail, but never trust a
                // complete bad index's offsets. Missing indexes are ordinary EOF.
                if (!indexed && magic == "IDX1" && end - offset >= 8) {
                    size_t pos = 4; const auto size = get(header, pos, 4);
                    bool completeByCount = false;
                    if (header.size() >= 12) {
                        const auto count = get(header, pos, 4);
                        completeByCount = count <= MaxIndexEntries && 16 + count * IndexEntryBytes == uint64_t(end - offset);
                    }
                    if (!completeByCount && size >= 4 && size <= 4 + uint64_t(MaxIndexEntries) * IndexEntryBytes &&
                        size + 12 > uint64_t(end - offset)) { result.tornTail = true; break; }
                }
                BlockIndex skipped; skipped.offset = offset; skipped.ordinal = nextOrdinal;
                if (indexed) skipped = *indexed;
                onCorruptBlock(skipped, magic == "IDX1" ? "damaged closing index" :
                    magic == "BLK1" ? "damaged block header" : "damaged block magic/framing");
                // A closing index is not a data block. Reporting its damage
                // must not invent a block ordinal or shift the next segment.
                if (!indexed && magic == "IDX1") {
                    result.validBytes = end;
                    result.tornTail = true;
                    break;
                }
                result.index.push_back(skipped); ++nextOrdinal;
                const auto successor = indexed ? std::optional<BlockIndex>{} : recoverySuccessor(file, offset, end, nextOrdinal);
                const auto resume = indexed ? qint64(indexed->offset + BlockHeaderBytes + indexed->compressedBytes) :
                    successor ? qint64(successor->offset) : end;
                result.validBytes = resume;
                if (!file.seek(resume)) fail("recovery successor seek failed");
                if (!indexed && !successor) result.tornTail = true;
                continue;
            }
            // Restore the strict parser's position; only recovery's boundary
            // validation is new, record decoding below remains shared.
            if (!file.seek(offset + 4)) fail("recovery payload seek failed");
        }
        if (magic == "IDX1") {
            if (end - file.pos() < 4) { result.tornTail = true; break; }
            const auto length = read(file, 4);
            size_t pos = 0;
            const auto size = get(length, pos, 4);
            if (size < 4 || size > 4 + uint64_t(MaxIndexEntries) * IndexEntryBytes) fail("bad index size");
            if (uint64_t(end - file.pos()) < size + 4) { result.tornTail = true; break; }
            const auto data = read(file, size);
            const auto checksum = read(file, 4); pos = 0;
            if (crc(data) != get(checksum, pos, 4)) fail("index CRC mismatch");
            if (data != encodeIndex(result.index)) fail("index differs from scanned blocks");
            if (file.pos() != end) fail("data after index");
            result.indexed = true;
            result.validBytes = file.pos();
            break;
        }
        if (magic != "BLK1") {
            if (!pendingTailAllowed && hasFollowingFraming(file, offset + 1, end))
                fail("interior corruption at offset=" + std::to_string(offset));
            result.tornTail = true;
            break;
        }
        if (end - offset < BlockHeaderBytes) { result.tornTail = true; break; }
        const auto header = magic + read(file, BlockHeaderBytes - 4);
        size_t pos = 44;
        if (crc(std::string_view(header).substr(0, 44)) != get(header, pos, 4)) fail("block header CRC mismatch");
        pos = 4;
        BlockIndex entry;
        entry.offset = offset;
        entry.compressedBytes = get(header, pos, 4); entry.rawBytes = get(header, pos, 4); entry.records = get(header, pos, 4);
        entry.firstSystemNs = get(header, pos, 8); entry.lastSystemNs = get(header, pos, 8); entry.ordinal = get(header, pos, 8);
        const auto checksum = get(header, pos, 4);
        if (!entry.rawBytes || entry.rawBytes > MaxBlockBytes || !entry.compressedBytes ||
            entry.compressedBytes > ZSTD_compressBound(MaxBlockBytes) || !entry.records ||
            entry.records > entry.rawBytes / 32 || entry.ordinal != nextOrdinal || result.index.size() >= MaxIndexEntries)
            fail("invalid block limits/ordinal");
        if (end - file.pos() < entry.compressedBytes) { result.tornTail = true; break; }
        if (startBlock && entry.ordinal < *startBlock) {
            if (!file.seek(file.pos() + entry.compressedBytes)) fail("block skip failed");
            result.index.push_back(entry); ++nextOrdinal; ++result.seekSkippedBlocks;
            result.validBytes = file.pos();
            continue;
        }
        const auto compressed = read(file, entry.compressedBytes);
        const char* damage = nullptr;
        std::string raw;
        if (ZSTD_findFrameCompressedSize(compressed.data(), compressed.size()) != compressed.size()) {
            damage = "invalid zstd frame boundary";
        } else {
            raw.resize(entry.rawBytes);
            const auto size = ZSTD_decompress(raw.data(), raw.size(), compressed.data(), compressed.size());
            if (ZSTD_isError(size) || size != raw.size()) damage = "zstd decompression failed";
            else if (crc(raw) != checksum) damage = "block CRC mismatch";
        }
        if (damage) {
            if (!onCorruptBlock) fail(damage);
            onCorruptBlock(entry, damage);
            // Keep the validated header in the rebuilt index, including skipped
            // blocks: sealing and ordinal checks must remain strict.
            result.index.push_back(entry); ++nextOrdinal;
            result.validBytes = file.pos();
            continue;
        }
        result.decodedRecords += entry.records;
        // Validate the whole block's framing before exposing any record.
        pos = 0;
        for (uint32_t i = 0; i < entry.records; ++i) {
            const auto length = get(raw, pos, 4);
            if (length < 28 || length > MaxRecordBytes + 28 || length > raw.size() - pos) fail("bad record length");
            const auto start = pos;
            const auto kind = get(raw, pos, 4);
            if (kind < uint32_t(Kind::Frame) || kind > uint32_t(result.header.at("format_version") == 2 ? Kind::FrameReference : Kind::EngineError)) fail("bad record kind");
            const auto systemNs = get(raw, pos, 8);
            const auto steadyNs = get(raw, pos, 8);
            if (systemNs > uint64_t(INT64_MAX) || steadyNs > uint64_t(INT64_MAX)) fail("invalid timestamp");
            if ((i == 0 && int64_t(systemNs) != entry.firstSystemNs) ||
                (i + 1 == entry.records && int64_t(systemNs) != entry.lastSystemNs)) fail("block timestamp mismatch");
            pos = start + length;
        }
        if (pos != raw.size()) fail("record count mismatch");
        {
            pos = 0;
            for (uint32_t i = 0; i < entry.records; ++i) {
                const auto length = get(raw, pos, 4);
                Record record;
                record.kind = static_cast<Kind>(get(raw, pos, 4));
                record.time.systemNs = get(raw, pos, 8); record.time.steadyNs = get(raw, pos, 8);
                record.connection = get(raw, pos, 8);
                record.payload = raw.substr(pos, length - 28); pos += length - 28;
                result.recordOrdinal = entry.ordinal;
                result.recordIndex = i;
                co_yield std::move(record);
            }
        }
        result.index.push_back(entry); ++nextOrdinal;
        result.validBytes = file.pos();
    }
    if (pendingTailAllowed && !result.indexed && result.tornTail) {
        result.pendingTail = true;
        result.tornTail = false;
    }
    co_return;
}
} // namespace
struct RecordReader::Impl {
    ScanResult result;
    RecordGenerator generator;
    explicit Impl(const QString& path, bool pending, std::optional<uint64_t> start, CorruptBlockVisitor onCorruptBlock)
        : generator(readRecords(path, result, pending, start, std::move(onCorruptBlock))) {}
};
RecordReader::RecordReader(const QString& path, bool pending, std::optional<uint64_t> start, CorruptBlockVisitor onCorruptBlock)
    : m_impl(std::make_unique<Impl>(path, pending, start, std::move(onCorruptBlock))) {}
RecordReader::~RecordReader() = default;
const ScanResult& RecordReader::result() const { return m_impl->result; }
bool RecordReader::next(Record& record) {
    auto handle = m_impl->generator.handle;
    if (handle.done()) return false;
    handle.resume();
    if (handle.promise().error) std::rethrow_exception(handle.promise().error);
    if (handle.done()) return false;
    record = std::move(handle.promise().value); return true;
}
ScanResult scan(const QString& path, const RecordVisitor& visitor) {
    RecordReader reader(path);
    Record record;
    while (reader.next(record)) if (visitor) visitor(record);
    return reader.result();
}
} // namespace sentinel::capture
