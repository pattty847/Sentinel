#include "ProfileGeometry.hpp"
#include <algorithm>
#include <cmath>

namespace profile_render {
Rows buildRows(const ProfileResult& result, Measure measure) {
    Rows out;
    if (!result.profile) return out;
    const auto& d = result.profile->data();
    out.tick = double(d.grid.profileTick) / d.grid.priceScale;
    out.periods = std::ceil(double(d.spec.t1 - d.spec.t0) / d.spec.periodLen);
    out.partial = !d.coverage.isComplete();
    if (!d.extent) return out;
    out.highPrice = (double(d.extent->highRow) + 1) * out.tick;
    const auto& va = (measure == Measure::Time ? result.time : result.volume).valueArea;
    double maxVolume = 0;
    if (measure == Measure::Volume)
        for (size_t i = 0; i < d.buy.size(); ++i) maxVolume = std::max(maxVolume, double(d.buy[i]) + double(d.sell[i]));
    out.values.reserve(d.timeCount.size());
    for (size_t i = d.timeCount.size(); i-- > 0;) {
        const auto row = d.extent->lowRow + int64_t(i);
        auto category = RowClass::Outside;
        if (va && row >= va->lowRow && row <= va->highRow) category = RowClass::ValueArea;
        if (va && row == va->poc) category = RowClass::Poc;
        const double width = measure == Measure::Time ? double(d.timeCount[i]) :
            maxVolume > 0 ? (double(d.buy[i]) + double(d.sell[i])) / maxVolume * out.periods : 0;
        out.values.push_back({float(width), uint32_t(category)});
    }
    return out;
}
double gapPixels(double blockWidth) { return std::clamp((blockWidth - 2) / 4, 0.0, 1.0); }
Projection project(const Rows& rows, const sentinel::profile::ProfileSpec& spec,
                   const chart_raster::RasterCamera& camera, const QRectF& pane) {
    Projection p;
    if (!camera.valid || !(camera.dpr > 0) || pane.isEmpty() || !(rows.tick > 0)) return p;
    p.blockPx = camera.pxPerMs() * spec.periodLen;
    p.rowPx = camera.pxPerPrice() * rows.tick;
    if (!(p.blockPx > 0) || !(p.rowPx > 0) || !std::isfinite(p.blockPx + p.rowPx)) return {};
    const double x = pane.left() + camera.xDev(double(spec.t0)) / camera.dpr;
    const double end = pane.left() + camera.xDev(double(spec.t1)) / camera.dpr;
    const double y = pane.top() + camera.yDev(rows.highPrice) / camera.dpr;
    if (!std::isfinite(x + end + y)) return {};
    // Cover the full pane height so even an empty, partial session can mark its edge.
    p.rect = QRectF(x, pane.top(), end - x, pane.height()).intersected(pane);
    p.column = (p.rect.left() - x) * camera.dpr / p.blockPx;
    p.columns = p.rect.width() * camera.dpr / p.blockPx;
    p.row = (p.rect.top() - y) * camera.dpr / p.rowPx;
    p.rows = p.rect.height() * camera.dpr / p.rowPx;
    return p;
}
namespace {
double integral(double x, double width, double gap, Measure measure) {
    x = std::clamp(x, 0.0, width);
    if (measure == Measure::Volume) return x;
    const double full = std::floor(x);
    return full * (1 - gap) + std::min(x - full, 1 - gap);
}
}
std::array<double, 3> coverage(std::span<const Row> rows, Measure measure, double gap, const QRectF& box) {
    std::array<double, 3> out{};
    if (box.isEmpty()) return out;
    const auto first = size_t(std::clamp(std::floor(box.top()), 0.0, double(rows.size())));
    const auto end = size_t(std::clamp(std::ceil(box.bottom()), 0.0, double(rows.size())));
    for (size_t r = first; r < end; ++r) {
        const auto& row = rows[r];
        const double y = std::max(0.0, std::min(box.bottom(), double(r + 1)) - std::max(box.top(), double(r)));
        const double x = integral(box.right(), row.width, gap, measure) - integral(box.left(), row.width, gap, measure);
        out[std::min(row.category, 2u)] += x * y / (box.width() * box.height());
    }
    return out;
}
} // namespace profile_render
