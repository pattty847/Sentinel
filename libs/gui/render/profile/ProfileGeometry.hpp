#pragma once
#include "datasources/ProfileSnapshot.hpp"
#include "render/FrameContext.hpp"
#include <QRectF>
#include <array>
#include <span>

namespace profile_render {
using Measure = sentinel::profile::Measure;
enum class RowClass : uint32_t { Outside, ValueArea, Poc };
// std430 row: width in period units and the engine's fixed-tick class.
struct Row { float width = 0; uint32_t category = 0; };
static_assert(sizeof(Row) == 8);
struct Rows {
    std::vector<Row> values; // high price to low price
    double highPrice = 0, tick = 0, periods = 0;
    bool building = false;
    uint32_t poc = 0; // one-based row index, zero when absent
};
Rows buildRows(const ProfileResult&, Measure);
// Full gap is one device pixel. Between 2 and 6 device px the gap fades linearly.
double gapPixels(double blockWidth);
struct Projection {
    QRectF rect; // already intersected with the price pane, including the right gutter exclusion
    double column = 0, columns = 0, row = 0, rows = 0;
    double blockPx = 0, rowPx = 0;
    double liveEdge = -1; // column at the newest data minute's end; -1 means no live mark
    bool valid() const { return !rect.isEmpty() && blockPx > 0 && rowPx > 0; }
};
Projection project(const Rows&, const sentinel::profile::ProfileSpec&, const FrameContext&, int64_t lastDataMinuteEndMs);
// Base analytic box filter, per class. Every intersecting row contributes.
std::array<double, 3> coverage(std::span<const Row>, Measure, double gapFraction,
                               const QRectF& footprint);
// Final pixel coverage: a subpixel POC occupies its centre's device pixel at full
// colour; all other pixels retain the base filter. Horizontal gaps still apply.
std::array<double, 3> pixelCoverage(const Rows&, Measure, double gapFraction, const QRectF& footprint);
} // namespace profile_render
