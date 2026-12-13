#pragma once
#include <cstdint>

namespace chartheader {
// Shared by the header and persisted-selection validation.
inline constexpr int64_t kTimeframesMs[] = {100, 1000, 60000, 300000, 900000, 3600000, 14400000, 86400000};
}
