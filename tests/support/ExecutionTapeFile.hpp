#pragma once
// Writes small replay inputs (datasources/ExecutionTape.hpp) and pins their identity.
#include "datasources/ExecutionTape.hpp"
#include <QByteArray>
#include <QCryptographicHash>
#include <QFile>
#include <QString>
#include <QtEndian>
#include <vector>

namespace tapefile {
struct Row {
    quint64 id, rank, ms, price, size, side;
};
// 2026-12-17 23:59:50 UTC: a synthetic run crosses midnight after ten seconds.
inline constexpr quint64 kStart = 1'797'551'990'000, kMidnight = 1'797'552'000'000;
inline constexpr quint64 kFirstId = 5'000, kFirstRank = 70'030;

// `count` dense executions `stepMs` apart. Every third one shares its predecessor's
// millisecond. Prices walk in cents; sizes are in satoshis.
inline std::vector<Row> dense(size_t count, quint64 stepMs = 10) {
    std::vector<Row> rows;
    for (size_t i = 0; i < count; ++i) {
        const quint64 at = i % 3 == 2 ? i - 1 : i;
        rows.push_back({kFirstId + i, kFirstRank + i, kStart + at * stepMs, 4'500'000 + (i * 37) % 900,
                        1'000 + i % 7, i % 3});
    }
    return rows;
}
inline QByteArray encode(const std::vector<Row>& rows) {
    QByteArray out("W518DAY1");
    const auto put = [&out](quint64 value) {
        char bytes[8];
        qToLittleEndian(value, bytes);
        out.append(bytes, 8);
    };
    for (const quint64 v : {quint64(rows.size()), quint64(100), quint64(100'000'000), kStart, kStart + 86'400'000}) put(v);
    for (const auto& r : rows)
        for (const quint64 v : {r.id, r.rank, r.ms, r.price, r.size, r.side}) put(v);
    return out;
}
inline ExecutionTapeIdentity identity(const QByteArray& bytes, quint64 id = kFirstId + 5, quint64 rank = kFirstRank + 5) {
    return {QCryptographicHash::hash(bytes, QCryptographicHash::Sha256), id, rank};
}
inline bool write(const QString& path, const QByteArray& bytes) {
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
}
} // namespace tapefile
