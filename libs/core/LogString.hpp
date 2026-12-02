#pragma once

#include <algorithm>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>

namespace sentinel::logging {

// The cap counts input bytes. Truncation backs up over UTF-8 continuation bytes;
// JSON replacement keeps malformed input from escaping the log line or throwing.
inline std::string logString(std::string_view value, size_t cap = 64) {
    size_t end = std::min(value.size(), cap);
    if (end < value.size()) {
        while (end > 0 && (static_cast<unsigned char>(value[end]) & 0xc0) == 0x80) --end;
    }
    const bool cut = end < value.size();
    const auto bare = [](unsigned char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
               (c >= '0' && c <= '9') || c == '.' || c == '_' ||
               c == ':' || c == '/' || c == '@' || c == '+' || c == '-';
    };
    if (!cut && !value.empty() && std::all_of(value.begin(), value.end(), bare))
        return std::string(value);
    std::string rendered(value.substr(0, end));
    const auto quoted = nlohmann::json(rendered).dump(
        -1, ' ', false, nlohmann::json::error_handler_t::replace);
    std::string safe;
    safe.reserve(quoted.size());
    constexpr char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < quoted.size(); ++i) {
        const auto byte = static_cast<unsigned char>(quoted[i]);
        if (byte == 0x7f) {
            safe += "\\u007f";
        } else if (byte == 0xc2 && i + 1 < quoted.size() &&
                   static_cast<unsigned char>(quoted[i + 1]) >= 0x80 &&
                   static_cast<unsigned char>(quoted[i + 1]) <= 0x9f) {
            const auto control = static_cast<unsigned char>(quoted[++i]);
            safe += "\\u00";
            safe += hex[control >> 4];
            safe += hex[control & 0x0f];
        } else {
            safe += quoted[i];
        }
    }
    if (cut) safe += "...";
    return safe;
}

} // namespace sentinel::logging
