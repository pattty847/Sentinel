#pragma once
// The hovered candle's readout, QtCore only: which candle holds a time, and its text.
// A candle holds [start, end) of its own boundaries. A time without a candle never borrows a
// neighbour: it is Quiet (proven time with no trades), Future (beyond a forming live bar, or
// past both a stock's newest candle and the clock) or Unknown (time nothing has proven).
#include "chart/core/ChartPorts.hpp"
#include "chart/core/CandleLabelPolicy.hpp"
#include "chart/core/Crosshair.hpp"
#include "PriceDisplayUnit.hpp"
#include <QString>
#include <optional>
#include <vector>

namespace chart::candle_readout {

struct Reading {
    State state = State::Idle;
    CandleBar bar; // Bar only
    // The live 1 BTC series only: the real group behind the bar, or why a slot has none.
    std::optional<LiveVolumeMap::Group> group;
    std::optional<LiveVolumeMap::Gap> gap;
};
// `scratch` keeps its capacity between calls.
Reading read(const ICandleSource* source, const QString& symbol, int64_t timeframeMs, double timeMs,
             std::vector<CandleBar>& scratch, int64_t nowMs);
// The candle at timeMs that the vertical guide may stand on and a drawing may snap to: the one
// read() gives, when it is a real candle of a time axis. Empty for a gap, unknown time, an
// execution axis, and a quiet crypto interval (a carried price, delivered or not). A stock's
// candle counts with no volume too: providers report real premarket candles that way.
std::optional<CandleBar> guideCandle(const ICandleSource* source, const QString& symbol, int64_t timeframeMs,
                                     double timeMs, std::vector<CandleBar>& scratch);
// Its interval alone; holds no time without one.
crosshair::Bar guideBar(const ICandleSource* source, const QString& symbol, int64_t timeframeMs, double timeMs,
                        std::vector<CandleBar>& scratch);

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
Text format(const CandleBar& bar, double rowTick, sentinel::PriceDisplayUnit unit, const QString& baseUnit,
            bool cents = false);

QString timeframeLabel(int64_t timeframeMs, bool executions); // as the header's timeframe buttons
// The interval as the header names it. The 1 BTC series is a quantity: its slot step is never shown.
QString intervalLabel(const QString& symbol, int64_t timeframeMs);
QString tickNote(State state, const TradeIdCoverage& coverage, int64_t step);
// 1 BTC hover detail. A group: its whole trade count and how it closed. A slot
// without a group: why it has no price. Nothing is estimated.
QString volumeNote(const Reading& reading);
// The exchange times of a group's first and last execution in id order, in
// UTC. The last may be the earlier one. Empty without a group.
QString volumeTimes(const Reading& reading);
QString volumeAmount(int64_t satoshis); // "1.00000001 BTC": exact, never rounded to 1.00
QString baseUnit(const QString& symbol);                      // "BTC" of "BTC-USD"; empty when unknown

} // namespace chart::candle_readout
