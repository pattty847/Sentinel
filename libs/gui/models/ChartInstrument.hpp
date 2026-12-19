#pragma once
#include <QString>
#include <string_view>

namespace instrument {
// Stable chart identity. Provider symbols, permissions and caches belong to the feed.
inline bool candlesOnly(QStringView key) { return key.startsWith(u"EQ:"); }
inline bool candlesOnly(std::string_view key) { return key.substr(0, 3) == "EQ:"; }
}
