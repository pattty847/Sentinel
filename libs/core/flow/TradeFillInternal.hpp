#pragma once
#include "TradeFill.hpp"
#include <stdexcept>

namespace sentinel::flow::fill::detail {
inline constexpr int64_t retryAbsentMs = 600'000;

inline void require(bool condition, const char* reason) {
    if (!condition) throw std::runtime_error(reason);
}
struct Retry : std::runtime_error { using std::runtime_error::runtime_error; };

struct Evidence {
    Gap gap;
    std::vector<Page> pages;
    std::vector<Execution> fills;
    std::map<uint64_t, uint32_t> subMsNs;
    std::vector<Interval> missing;
    std::optional<Pin> first;
};

uint64_t number(std::string_view text);
void check(const Gap& gap);
Evidence validate(const Gap& gap, const std::function<Page(const Request&)>& next);
void prepare(const std::filesystem::path& dir);
void publish(const std::filesystem::path& root, Source source, const Evidence& data, Index& index);
} // namespace sentinel::flow::fill::detail
