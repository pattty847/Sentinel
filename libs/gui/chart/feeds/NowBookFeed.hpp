#pragma once
#include "render/heatmap/NowColumn.hpp"
#include <memory>

class LiveOrderBook;

namespace chart {
// The replica book for the heatmap's now column. publish() runs on every book update (GUI
// thread) and take() at render sync (GUI thread blocked). Every publication is read, so a
// level that arrived and was pulled again between two frames still extends the proven range.
class NowBookFeed {
public:
    // True when the book changed since the last call: the now column needs a frame.
    bool publish(const LiveOrderBook& book);
    void reset(); // another symbol: no book until its first update
    std::shared_ptr<const heatmap::gpu::NowBook> take(); // never null
    bool held() const { return latest_.available(); }
private:
    void read(const LiveOrderBook& book);
    const LiveOrderBook* source_ = nullptr; // identity only
    uint64_t epoch_ = 0, version_ = 0, serial_ = 0;
    // The newest book, reused. Its known range starts over with each epoch (a snapshot, a
    // withdrawal) and only grows inside one: the server sends every level of one unbroken
    // price band, so all prices between two received levels are known.
    heatmap::gpu::NowBook latest_;
    std::shared_ptr<const heatmap::gpu::NowBook> taken_;
};
} // namespace chart
