#pragma once
#include "ProfileTypes.hpp"
#include <array>
#include <string_view>

namespace sentinel::profile {
// Frozen in product integer units. Changing a tick changes profile statistics.
// Never infer a profile tick for an unknown symbol or from the current price.
struct ProductTick { std::string_view symbol; int64_t tick, priceScale, baseScale; };
inline constexpr std::array<ProductTick, 7> ProductTicks{{
    {"BTC-USD", 1000, 100, 100'000'000},       // $10
    {"ETH-USD", 20, 100, 100'000'000},         // $0.2
    {"SOL-USD", 1, 100, 100'000'000},          // $0.01
    {"AVAX-USD", 1, 1000, 100'000'000},        // $0.001
    {"DOGE-USD", 1, 100'000, 10},             // $0.00001
    {"FARTCOIN-USD", 2, 100'000, 100},        // $0.00002
    {"PEPE-USD", 1, 100'000'000, 1},          // $0.00000001
}};
inline std::optional<Grid> productGrid(std::string_view symbol) {
    for (const auto& p : ProductTicks)
        if (p.symbol == symbol) return Grid{std::string(symbol), p.tick, p.priceScale, p.baseScale};
    return {};
}
} // namespace sentinel::profile
