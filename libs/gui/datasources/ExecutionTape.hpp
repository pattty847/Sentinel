#pragma once
// One verified, read-only run of executions for offline replay, held compactly in RAM.
//
// Input file, little-endian: "W518DAY1", then u64 row count, price scale, size scale, and
// the half-open exchange-time window [from, to) in ms; then per execution six u64: venue id,
// rank, exchange ms, scaled price, scaled size, aggressor (0 unknown, 1 buy, 2 sell).
//
// Nothing is accepted until the bytes that were decoded match the caller's SHA-256 and the
// caller's pinned id carries its pinned rank. Ids and ranks must both run without a break
// from the first row to that pin, so a rank never comes from a file edge or a viewport. The
// first missing id ends the usable run and is reported as a gap.
#include "marketdata/EventCandleReducer.hpp"
#include <QByteArray>
#include <QString>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

struct ExecutionTapeIdentity {
    QByteArray sha256; // 32 raw bytes
    uint64_t originId = 0, originRank = 0;
};

class ExecutionTape {
public:
    static constexpr uint64_t kMaxRows = 4'000'000; // about 92 MiB held
    struct Gap {
        uint64_t afterId = 0, nextId = 0; // the ids between them are missing
    };
    struct Loaded {
        std::shared_ptr<const ExecutionTape> tape; // null: refused, see error
        QString error;
    };
    // Reads the file once, on the caller's thread. `cancelled` ends a long read.
    static Loaded load(const QString& path, const ExecutionTapeIdentity& identity,
                       const std::function<bool()>& cancelled = {});

    size_t size() const { return rows_.size(); }
    sentinel::marketdata::EventExecution at(size_t index) const;
    int64_t exchangeMs(size_t index) const { return windowStart_ + rows_[index].msOffset; }
    sentinel::marketdata::EventCandleReducer::Origin origin() const { return {firstId_, firstRank_, false}; }
    double price(int64_t scaled) const { return double(scaled) / priceScale_; }
    double quantity(int64_t scaled) const { return double(scaled) / sizeScale_; }
    int64_t windowStart() const { return windowStart_; }
    int64_t windowEnd() const { return windowEnd_; }
    const std::optional<Gap>& gap() const { return gap_; }

private:
    // Ids and ranks are consecutive once verified, so the index carries both.
    struct Row {
        int64_t price, size;
        uint32_t msOffset;
        sentinel::flow::Side side;
    };
    static_assert(sizeof(Row) == 24);
    QString readHeader(const char* header, qint64 fileBytes, uint64_t& count);
    QString append(const char* row);
    std::vector<Row> rows_;
    uint64_t firstId_ = 0, firstRank_ = 0;
    int64_t windowStart_ = 0, windowEnd_ = 0;
    double priceScale_ = 1, sizeScale_ = 1;
    std::optional<Gap> gap_;
};
