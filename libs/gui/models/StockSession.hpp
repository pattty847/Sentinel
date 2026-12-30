#pragma once
#include <QtGlobal>
#include <cstdint>

// One stretch of a stock's trading day outside regular hours, from the schedule its provider announced.
struct StockSession {
    enum class Kind : uint8_t { Premarket, AfterHours, Overnight };
    qint64 startMs = 0, endMs = 0; // UTC, exclusive end
    Kind kind = Kind::Premarket;
    bool operator==(const StockSession&) const = default;
};
