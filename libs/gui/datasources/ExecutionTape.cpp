#include "ExecutionTape.hpp"
#include <QCryptographicHash>
#include <QFile>
#include <QtEndian>
#include <algorithm>
#include <cstring>
#include <limits>

namespace {
constexpr qint64 kRowBytes = 48; // the header has the same length
constexpr qint64 kReadRows = 8192;
constexpr uint64_t kMaxScale = 1'000'000'000'000;
constexpr uint64_t kMaxInt = uint64_t(std::numeric_limits<int64_t>::max());

uint64_t word(const char* bytes, int index) { return qFromLittleEndian<quint64>(bytes + 8 * index); }

QString refuse(const char* reason) { return QString::fromLatin1(reason); }
} // namespace

QString ExecutionTape::readHeader(const char* header, qint64 fileBytes, uint64_t& count) {
    if (std::memcmp(header, "W518DAY1", 8) != 0) return refuse("not a replay input");
    count = word(header, 1);
    if (count == 0 || count > kMaxRows) return refuse("row count outside the supported range");
    if (fileBytes != kRowBytes * qint64(count + 1)) return refuse("file length does not match its row count");
    const uint64_t priceScale = word(header, 2), sizeScale = word(header, 3);
    if (priceScale == 0 || priceScale > kMaxScale || sizeScale == 0 || sizeScale > kMaxScale)
        return refuse("invalid price or size scale");
    const uint64_t from = word(header, 4), to = word(header, 5);
    if (from >= to || to > kMaxInt || to - from > std::numeric_limits<uint32_t>::max())
        return refuse("invalid time window");
    priceScale_ = double(priceScale);
    sizeScale_ = double(sizeScale);
    windowStart_ = int64_t(from);
    windowEnd_ = int64_t(to);
    rows_.reserve(count);
    return {};
}

// Rows after a gap are not kept: no candle may span it and their ranks prove nothing.
QString ExecutionTape::append(const char* row) {
    const uint64_t id = word(row, 0), rank = word(row, 1), ms = word(row, 2);
    const uint64_t price = word(row, 3), size = word(row, 4), side = word(row, 5);
    if (ms < uint64_t(windowStart_) || ms >= uint64_t(windowEnd_)) return refuse("execution outside the time window");
    if (price == 0 || price > kMaxInt || size == 0 || size > kMaxInt || side > 2) return refuse("invalid execution");
    if (gap_) return {};
    if (rows_.empty()) {
        firstId_ = id;
        firstRank_ = rank;
    } else {
        const uint64_t lastId = firstId_ + rows_.size() - 1;
        if (id <= lastId) return refuse("executions are repeated or out of order");
        if (id != lastId + 1) {
            gap_ = Gap{lastId, id};
            return {};
        }
        if (rank != firstRank_ + rows_.size()) return refuse("ranks are not consecutive");
    }
    rows_.push_back({int64_t(price), int64_t(size), uint32_t(ms - uint64_t(windowStart_)), sentinel::flow::Side(side)});
    return {};
}

ExecutionTape::Loaded ExecutionTape::load(const QString& path, const ExecutionTapeIdentity& identity,
                                          const std::function<bool()>& cancelled) {
    if (identity.sha256.size() != 32) return {nullptr, refuse("no pinned SHA-256")};
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return {nullptr, refuse("cannot open the input")};
    QCryptographicHash hash(QCryptographicHash::Sha256);
    const QByteArray header = file.read(kRowBytes);
    if (header.size() != kRowBytes) return {nullptr, refuse("not a replay input")};
    hash.addData(header);
    auto tape = std::make_shared<ExecutionTape>();
    uint64_t left = 0;
    if (const auto error = tape->readHeader(header.constData(), file.size(), left); !error.isEmpty())
        return {nullptr, error};
    while (left > 0) {
        if (cancelled && cancelled()) return {nullptr, refuse("cancelled")};
        const qint64 rows = qint64(std::min<uint64_t>(left, kReadRows));
        const QByteArray block = file.read(rows * kRowBytes);
        if (block.size() != rows * kRowBytes) return {nullptr, refuse("the input ended early")};
        hash.addData(block);
        for (qint64 i = 0; i < rows; ++i)
            if (const auto error = tape->append(block.constData() + i * kRowBytes); !error.isEmpty())
                return {nullptr, error};
        left -= uint64_t(rows);
    }
    if (hash.result() != identity.sha256) return {nullptr, refuse("SHA-256 differs from the pinned input")};
    const bool pinned = identity.originId >= tape->firstId_ && identity.originId - tape->firstId_ < tape->size() &&
                        tape->firstRank_ + (identity.originId - tape->firstId_) == identity.originRank;
    if (!pinned) return {nullptr, refuse("the pinned rank origin is not in the input's unbroken run")};
    return {std::move(tape), {}};
}

sentinel::marketdata::EventExecution ExecutionTape::at(size_t index) const {
    const Row& row = rows_[index];
    return {firstId_ + index, firstRank_ + index, windowStart_ + row.msOffset, row.price, row.size, row.side, false};
}
