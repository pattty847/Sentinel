#pragma once
// The hovered candle's readout, QtCore only: which candle holds a time, and its text.
// A candle holds [start, end) of its own boundaries. A time without a candle never borrows a
// neighbour: it is Quiet (proven time with no trades), Future (beyond a forming live bar) or
// Unknown (time nothing has proven).
#include "chart/core/ChartPorts.hpp"
#include "chart/core/CandleLabelPolicy.hpp"
#include "PriceDisplayUnit.hpp"
#include <QString>
#include <vector>

namespace chart::candle_readout {

struct Reading {
    State state = State::Idle;
    CandleBar bar; // Bar only
};
// `scratch` keeps its capacity between calls.
Reading read(const ICandleSource* source, const QString& symbol, int64_t timeframeMs, double timeMs,
             std::vector<CandleBar>& scratch, int64_t nowMs);

struct Text {
    QString open, high, low, close, change, volume;
    int direction = 0; // the sign of `change` as printed: 0 when it prints 0.00%
    bool operator==(const Text&) const = default;
};
// The raw price step the readout prints to: the chart's row (rowTick; 0: none), or finer when a
// row is coarser than the 0.01% the change resolves.
double priceStep(double rowTick, double price, sentinel::PriceDisplayUnit unit);
QString formatPrice(double price, double step, sentinel::PriceDisplayUnit unit);
// (close - open) / open: "+0.05%", "-0.05%", "0.00%"; empty when open is not a positive price.
QString formatChange(double open, double close, int& direction);
// Base units, two decimals and grouped ("1,234.50"); more decimals for a small size, k/M/B from a million.
QString formatVolume(double volume);
Text format(const CandleBar& bar, double rowTick, sentinel::PriceDisplayUnit unit, const QString& baseUnit);

QString timeframeLabel(int64_t timeframeMs, bool executions); // as the header's timeframe buttons
QString tickNote(State state, const TradeIdCoverage& coverage, int64_t step);
QString baseUnit(const QString& symbol);                      // "BTC" of "BTC-USD"; empty when unknown

} // namespace chart::candle_readout
