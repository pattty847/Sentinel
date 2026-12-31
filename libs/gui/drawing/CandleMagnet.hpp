#pragma once
#include "drawing/ChartDrawing.hpp"
#include "chart/core/ChartPorts.hpp"

namespace chart {
// The magnet's two strengths: how far up or down a point reaches, inclusive, logical px.
inline constexpr double kWeakReachPx = 9.5, kStrongReachPx = 14;

// The price a point at `p` takes from the candle whose interval holds it: the nearest of high,
// low, open and close within `reachPx` up or down, at the candle's middle. Any place across the
// candle's width counts. Empty for a candle that is not drawn on its own.
std::optional<QPointF> candleTarget(QPointF p, const TimeAxisMapping&, const CandleBar&,
                                    double reachPx = kWeakReachPx);
}
