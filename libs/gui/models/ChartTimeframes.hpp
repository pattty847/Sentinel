#pragma once
#include <cstdint>
#include <string_view>

namespace chartheader {
// Shared by the header and persisted-selection validation.
inline constexpr int64_t kTimeframesMs[] = {100, 1000, 60000, 300000, 900000, 3600000, 14400000, 86400000};

// Match one of the header's actual clock labels. Only minute labels may omit
// the suffix. In particular, the calendar month (M) is distinct from a minute (m).
constexpr bool matchesTimeframeEntry(std::u16string_view entry, std::u16string_view label) {
    if (entry.empty() || label.empty()) return false;
    if (entry == label) return true;
    if (label.ends_with(u'm')) return entry == label.substr(0, label.size() - 1);
    return (entry == u"1d" && label == u"1D") || (entry == u"1w" && label == u"1W");
}
}
