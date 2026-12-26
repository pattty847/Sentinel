#include "chart/feeds/NowBookFeed.hpp"
#include "marketdata/model/TradeData.h"
#include <algorithm>
#include <cmath>

namespace chart {
bool NowBookFeed::publish(const LiveOrderBook& book) {
    const uint64_t epoch = book.epoch(), version = book.stateVersion();
    const bool restart = &book != source_ || epoch != epoch_;
    if (!restart && version == version_) return false;
    source_ = &book;
    epoch_ = epoch;
    version_ = version;
    if (restart) latest_.knownLo = latest_.knownEnd = 0;
    read(book);
    taken_.reset();
    return true;
}

void NowBookFeed::reset() {
    source_ = nullptr;
    latest_.tick = 0;
    taken_.reset();
}

std::shared_ptr<const heatmap::gpu::NowBook> NowBookFeed::take() {
    if (!taken_) {
        latest_.serial = ++serial_;
        taken_ = std::make_shared<const heatmap::gpu::NowBook>(latest_);
    }
    return taken_;
}

void NowBookFeed::read(const LiveOrderBook& book) {
    auto& out = latest_;
    out.tick = 0;
    if (!(book.getTickSize() > 0)) return;
    out.symbol = book.getProductId();
    const auto view = book.captureDenseNonZero(out.bids, out.asks, std::max(book.getBidCount(), book.getAskCount()));
    const double base = view.minPrice / view.tickSize;
    out.base = std::llround(base);
    if (std::abs(base - double(out.base)) >= 1e-6) return; // off the tick grid: unknown
    out.tick = view.tickSize;
    for (const auto* side : {&out.bids, &out.asks}) { // sorted from the best level outwards
        if (side->empty()) continue;
        const auto [lo, hi] = std::minmax(side->front().first, side->back().first);
        const bool none = out.knownEnd <= out.knownLo;
        out.knownLo = none ? out.base + lo : std::min(out.knownLo, out.base + int64_t(lo));
        out.knownEnd = none ? out.base + hi + 1 : std::max(out.knownEnd, out.base + int64_t(hi) + 1);
    }
}
} // namespace chart
