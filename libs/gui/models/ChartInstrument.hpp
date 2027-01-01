#pragma once
#include <QString>
#include <vector>
#include <string_view>

namespace instrument {
inline const std::vector<int64_t> equityIntervals{900000, 14400000, 86400000, 604800000, 2592000000LL};
// Stable chart identity. Provider symbols, permissions and caches belong to the feed.
// EQ:<ticker> uses a calendar clock. Replay counts verified executions.
// The one live tick series instead uses absolute numeric trade ID positions.
// The one live 1 BTC series uses equal display slots: a slot is a place on
// the chart, never an execution count, a rank, a trade ID or a duration.
// Both are local views of the one held BTC-USD lease and are never subscribed.
inline constexpr int64_t unitsPerExecution = 1000;
inline constexpr int64_t unitsPerTradeId = 1000;
inline constexpr int64_t unitsPerVolumeSlot = 1000;
inline const QString liveBtc = QStringLiteral("TICK:LIVE:BTC-USD");
inline const QString liveBtcVolume = QStringLiteral("TICK:VOLUME:BTC-USD");
inline const QString btc = QStringLiteral("BTC-USD");
inline bool liveTicks(QStringView key) { return key == liveBtc; }
inline bool liveTicks(std::string_view key) { return key == "TICK:LIVE:BTC-USD"; }
inline bool liveVolume(QStringView key) { return key == liveBtcVolume; }
inline bool liveVolume(std::string_view key) { return key == "TICK:VOLUME:BTC-USD"; }
inline bool liveSeries(QStringView key) { return liveTicks(key) || liveVolume(key); }
inline bool liveSeries(std::string_view key) { return liveTicks(key) || liveVolume(key); }
inline const QString& marketSymbol(const QString& key) { return liveSeries(key) ? btc : key; }
inline bool calendarBars(QStringView key) { return key.startsWith(u"EQ:"); }
// The stock charts with intervals short enough to show premarket, after-hours and overnight time.
inline bool intradayStock(QStringView key, int64_t ms) { return calendarBars(key) && ms > 0 && ms < 86400000; }
inline bool executionAxis(QStringView key) { return key.startsWith(u"TICK:"); }
// What the positions of a chart's horizontal axis count. Two axes can share a numeric step
// (a 1 BTC slot and a one-second candle are both 1000), so a step alone never identifies one.
enum class PositionAxis : uint8_t { Time, Executions, TradeIds, VolumeSlots };
inline PositionAxis positionAxis(QStringView key) {
    if (liveVolume(key)) return PositionAxis::VolumeSlots;
    if (liveTicks(key)) return PositionAxis::TradeIds;
    return executionAxis(key) ? PositionAxis::Executions : PositionAxis::Time;
}
inline bool candlesOnly(QStringView key) { return calendarBars(key) || executionAxis(key); }
inline bool candlesOnly(std::string_view key) { return key.starts_with("EQ:") || key.starts_with("TICK:"); }
// The provider's name without the chart prefix.
inline QString providerSymbol(const QString& key) {
    if (liveSeries(key)) return btc;
    return candlesOnly(key) ? key.section(':', 1) : key;
}
}
