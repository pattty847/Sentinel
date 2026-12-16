#pragma once
#include "drawing/ChartDrawing.hpp"
#include "chart/core/ChartPorts.hpp"

namespace chart {
enum class SnapResult { Unavailable, Miss, One, Both, Collapse };

std::optional<QPointF> candleTarget(QPointF, const TimeAxisMapping&, const CandleBar&);
// An empty handle means snap both endpoints as one atomic edit.
SnapResult snapDrawing(Drawing&, std::optional<int> handle, const TimeAxisMapping&,
                       const QString& symbol, const ICandleSource*);
}
