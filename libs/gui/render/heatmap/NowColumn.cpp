#include "render/heatmap/NowColumn.hpp"
#include "heatmap/HeatmapTiles.hpp"
#include <cmath>
#include <map>

namespace heatmap::gpu {
namespace {
// The larger side is drawn, a tie as bid.
std::pair<double, bool> dominant(const std::array<double, 2> &sums) {
    const bool ask = sums[1] > sums[0];
    return {sums[ask], ask};
}
} // namespace

NowBins nowBins(const NowBook &book, double displayTick) {
    if (!book.available() || !(displayTick > 0) || !std::isfinite(displayTick)) return {};
    const double ratio = displayTick / book.tick;
    if (!(ratio < 0x1p52)) return {};
    const int64_t group = std::llround(ratio);
    if (group < 1 || std::abs(ratio - double(group)) >= 1e-6) return {};
    return {-recording::floorDiv(-book.knownLo, group), recording::floorDiv(book.knownEnd, group), group};
}

void binNowColumn(const NowBook &book, double displayTick, int64_t firstBin, uint32_t rows,
                  const recording::SizeScale &scale, std::vector<std::array<double, 2>> &sums,
                  std::vector<uint32_t> &cells) {
    cells.assign(rows, tiles::cellWord(tiles::kCellNoData));
    const auto known = nowBins(book, displayTick);
    if (known.end <= known.lo) return;
    sums.assign(rows, {});
    const auto add = [&](const auto &levels, size_t side) {
        for (const auto &[index, size] : levels) {
            const int64_t row = recording::floorDiv(book.base + int64_t(index), known.group) - firstBin;
            if (row >= 0 && row < int64_t(rows)) sums[size_t(row)][side] += size;
        }
    };
    add(book.bids, 0);
    add(book.asks, 1);
    for (uint32_t row = 0; row < rows; ++row) {
        const int64_t bin = firstBin + int64_t(row);
        if (bin < known.lo || bin >= known.end) continue;
        const auto [size, askSide] = dominant(sums[row]);
        cells[rows - 1 - row] = tiles::cellWord(tiles::kCellValid, recording::encodeSize(size, scale), askSide);
    }
}

std::vector<NowLevel> nowLevels(const NowBook &book, double displayTick, int64_t firstBin, int64_t endBin) {
    const auto known = nowBins(book, displayTick);
    const int64_t lo = std::max(known.lo, firstBin), end = std::min(known.end, endBin);
    std::vector<NowLevel> out;
    if (end <= lo) return out;
    std::map<int64_t, std::array<double, 2>> sums; // only occupied bins: the range can be 16M wide
    const auto add = [&](const auto &levels, size_t side) {
        for (const auto &[index, size] : levels) {
            const int64_t bin = recording::floorDiv(book.base + int64_t(index), known.group);
            if (bin >= lo && bin < end) sums[bin][side] += size;
        }
    };
    add(book.bids, 0);
    add(book.asks, 1);
    out.reserve(sums.size());
    for (const auto &[bin, both] : sums) {
        const auto [size, askSide] = dominant(both);
        if (size > 0) out.push_back({bin, size, askSide});
    }
    return out;
}
} // namespace heatmap::gpu
