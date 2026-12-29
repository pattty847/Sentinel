#include "chart/feeds/VolumeFeed.hpp"
#include "models/ChartInstrument.hpp"
#include <algorithm>
#include <cmath>
#include <limits>

namespace chart {
namespace {
bool usable(const CandleSeriesBuffer::CandleBar& b) {
    return std::isfinite(b.open) && std::isfinite(b.close) && std::isfinite(b.high) &&
           std::isfinite(b.low) && std::isfinite(b.volume) && b.volume > 0;
}
bool overlaps(const CandleSeriesBuffer::CandleBar& bar, const VolumeWindow& window, bool equity) {
    const double end = equity ? double(bar.timeEndMs) : double(bar.timeStartMs) + window.columnMs;
    return end > bar.timeStartMs && end > window.start && bar.timeStartMs < window.end;
}
} // namespace

VolumeWindow VolumeWindow::visible(const TimeAxisMapping& m, qint64 tf) {
    const double start = m.visibleDataStartMs(), end = m.visibleDataEndMs();
    if (!m.valid || tf <= 0 || !(m.appendMs > 0) || !(end > start) ||
        !(start - std::max(2.0 * tf, m.appendMs) >= double(std::numeric_limits<qint64>::min())) ||
        !(end < double(std::numeric_limits<qint64>::max()))) return {};
    return {tf, m.appendMs, start, end};
}

VolumeSnapshot& VolumeFeed::begin(VolumeWindow window) {
    auto& out = state_.pending_;
    out.bars.clear();
    out.maximum = 0;
    out.window = selected_ = window;
    state_.fresh_ = true;
    dirty_ = false;
    return out;
}

void VolumeFeed::withdraw() {
    if (dirty_ || selected_.seriesMs) begin({});
}

bool VolumeFeed::markDirty(const CandleSeriesBuffer& buffer, const QString& symbol, qint64 start, qint64 end) {
    if (dirty_ || !selected_.seriesMs) return false;
    // A replacement may shorten the left bar's explicit end past the edge.
    if (end < selected_.start && start < sliceStart_) return false;
    // An append to a full ring can evict a visible bar even while panned back.
    if (start >= selected_.end &&
        (slice_.empty() || buffer.oldestTimeMs(symbol, selected_.seriesMs) <= slice_.front().timeStartMs))
        return false;
    dirty_ = true;
    return true;
}

void VolumeFeed::publish(const CandleSeriesBuffer* buffer, const QString& symbol, qint64 tf,
                         const TimeAxisMapping& mapping) {
    const auto window = buffer && !symbol.isEmpty() ? VolumeWindow::visible(mapping, tf) : VolumeWindow{};
    if (!dirty_ && selected_ == window) return;
    auto& out = begin(window);
    if (!window.seriesMs) return;
    // The slice indexes starts. Include the bucket cut by the drawn left
    // edge and allow for session hours and calendar months off the UTC grid.
    const bool equity = instrument::candlesOnly(symbol);
    const double from = equity ? window.start - 2.0 * tf
                               : std::floor(window.start / window.columnMs) * window.columnMs;
    sliceStart_ = qint64(std::floor(from));
    if (!buffer->getVisibleSlice(symbol, tf, sliceStart_, qint64(std::ceil(window.end)), slice_)) return;
    out.bars.reserve(slice_.size());
    for (const auto& bar : slice_) {
        if (!usable(bar) || !overlaps(bar, window, equity)) continue;
        if (!mapping.viewportColumns && bar.timeStartMs < mapping.actualDataStartMs) continue;
        out.bars.push_back({bar.timeStartMs, bar.volume, bar.close >= bar.open, equity ? bar.timeEndMs : 0});
        out.maximum = std::max(out.maximum, bar.volume);
    }
}
} // namespace chart
