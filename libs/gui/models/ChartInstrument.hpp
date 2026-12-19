#pragma once
#include <QString>
#include <vector>
#include <string_view>

namespace instrument {
inline const std::vector<int64_t> equityIntervals{14400000, 86400000, 604800000, 2592000000LL};
// Stable chart identity. Provider symbols, permissions and caches belong to the feed.
inline bool candlesOnly(QStringView key) { return key.startsWith(u"EQ:"); }
inline bool candlesOnly(std::string_view key) { return key.substr(0, 3) == "EQ:"; }
}
