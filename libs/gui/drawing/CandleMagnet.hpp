#pragma once
#include "drawing/ChartDrawing.hpp"
#include "chart/core/ChartPorts.hpp"

namespace chart {
// The price a point at `p` takes from the candle whose interval holds it: the nearest of high,
// low, open and close within 10 logical px up or down, at the candle's middle. Any place across
// the candle's width counts. Empty for a candle that is not drawn on its own.
std::optional<QPointF> candleTarget(QPointF p, const TimeAxisMapping&, const CandleBar&);
}
