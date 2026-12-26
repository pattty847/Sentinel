#pragma once
// The heatmap's now column: the newest resting book, binned on the CPU. It is one
// observation, not an average, so an order pulled from the book is gone from the next copy.
#include "servermodel/RecordingCodec.hpp"
#include <array>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace heatmap::gpu {
// An immutable copy of one symbol's book. Level i of a side rests at (base + i) * tick.
struct NowBook {
    std::string symbol;
    uint64_t serial = 0; // changes with the content
    double tick = 0;     // 0: no book (none received yet, or withdrawn)
    int64_t base = 0;
    // Absolute levels [knownLo, knownEnd) whose every resting order is listed here. A price
    // inside without an order is known empty; a price outside is unknown.
    int64_t knownLo = 0, knownEnd = 0;
    std::vector<std::pair<uint32_t, double>> bids, asks; // (i, size)
    bool available() const { return tick > 0 && knownEnd > knownLo; }
};
// The display bins [lo, end) that lie wholly inside the known levels; empty when there is no
// book or displayTick is not a whole multiple of its tick.
struct NowBins {
    int64_t lo = 0, end = 0, group = 0; // group: levels per bin
};
NowBins nowBins(const NowBook &book, double displayTick);
// Cell words of bins [firstBin, firstBin + rows), top row first, as heatmap_bin.comp writes
// them: each side's exact sizes summed, the larger side drawn, a tie drawn as bid. Bins that
// are not wholly known are "no data". `sums` is scratch.
void binNowColumn(const NowBook &book, double displayTick, int64_t firstBin, uint32_t rows,
                  const recording::SizeScale &scale, std::vector<std::array<double, 2>> &sums,
                  std::vector<uint32_t> &cells);
// The same cells as exact sizes: every occupied bin in [firstBin, endBin), lowest first.
struct NowLevel {
    int64_t bin = 0;
    double size = 0;
    bool ask = false;
};
std::vector<NowLevel> nowLevels(const NowBook &book, double displayTick, int64_t firstBin, int64_t endBin);
} // namespace heatmap::gpu
