#pragma once

#include <QRectF>
#include <QString>
#include <vector>

#include "ChartTextAtlas.hpp"
#include "ChartTextPrimitives.hpp"

namespace AxisLayout {

constexpr int kAutoAxisLabelBasePx = 13;
constexpr int kAutoAxisLabelMinPx = 12;
constexpr int kAutoAxisLabelMaxPx = 15;
constexpr int kPriceAxisMinWidthPx = 56;
// The bar countdown ("12:34:56") keeps its size in a column this many digits wide.
constexpr int kPriceAxisMinChars = 6;
// Room at the largest label size for a six-digit price with all twelve decimals (a chart whose
// tick has not arrived).
constexpr int kPriceAxisMaxWidthPx = 210;
constexpr int kTimeAxisMinHeightPx = 24;
constexpr int kTimeAxisMaxHeightPx = 40;
constexpr int kAxisDimensionHysteresisPx = 4;

// Price labels occupy the full price-pane height.
QRectF priceLabelRect(double canvasWidth, double canvasHeight, double gutter,
                      double axisWidth);
int clampAxisLabelPx(int px);
int resolveAutoAxisLabelPx(double logicalDpiY);
int resolveEffectiveAxisLabelPx(double logicalDpiY,
                                int configOverridePx,
                                int envOverridePx);
int applyDimensionHysteresis(int currentPx,
                             int targetPx,
                             int thresholdPx = kAxisDimensionHysteresisPx);
// The column for the widest of `labels`; without any it keeps currentPx.
int measurePriceAxisWidthPx(const ChartTextAtlas& atlas,
                            float axisScale,
                            const std::vector<QString>& labels,
                            int currentPx = 0);
int measureTimeAxisHeightPx(const ChartTextAtlas& atlas,
                            float axisScale,
                            int currentPx = 0);
bool runFitsRect(const ChartTextAtlas& atlas,
                 const ChartTextRun& run,
                 const QRectF& rect,
                 QRectF* outRunRect = nullptr);

} // namespace AxisLayout
