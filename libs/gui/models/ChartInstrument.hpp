#pragma once
#include <QString>
#include <vector>
#include <string_view>

namespace instrument {
inline const std::vector<int64_t> equityIntervals{900000, 14400000, 86400000, 604800000, 2592000000LL};
// Stable chart identity. Provider symbols, permissions and caches belong to the feed.
// EQ:<ticker> has calendar bars on a clock axis. TICK:<pair> has candles of N executions
// on an axis that counts executions, not milliseconds (chart/core/ExecutionAxis.hpp).
inline constexpr int64_t unitsPerExecution = 1000;
inline bool calendarBars(QStringView key) { return key.startsWith(u"EQ:"); }
inline bool executionAxis(QStringView key) { return key.startsWith(u"TICK:"); }
inline bool candlesOnly(QStringView key) { return calendarBars(key) || executionAxis(key); }
inline bool candlesOnly(std::string_view key) { return key.starts_with("EQ:") || key.starts_with("TICK:"); }
// The provider's name without the chart prefix.
inline QString providerSymbol(const QString& key) { return candlesOnly(key) ? key.section(':', 1) : key; }
}
