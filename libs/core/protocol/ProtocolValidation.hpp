#pragma once
// Pure validation predicates for protocol message gating (INV-020).
// No logging or side effects — callers wrap with their own diagnostics.
#include <nlohmann/json.hpp>
#include "SentinelStreamProtocol.hpp"

namespace protocol::validation {

inline int extractSchemaVersion(const nlohmann::json& msg) {
    const auto it = msg.find("schema_version");
    if (it == msg.end() || !it->is_number_integer()) return -1;
    return it->get<int>();
}

inline bool isSchemaCompatible(const nlohmann::json& msg, int supportedVersion) {
    return extractSchemaVersion(msg) == supportedVersion;
}

} // namespace protocol::validation
