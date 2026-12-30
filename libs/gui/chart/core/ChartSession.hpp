#pragma once

#include "chart/core/WeekdayAxis.hpp"
#include <QString>
#include <cstdint>

namespace chart {

struct ChartSession {
    QString symbol;
    int64_t timeframeMs = 100;
    bool timeframeChosen = false; // distinguishes the implicit 100 ms startup default
    bool timeframeRemembered = false; // a user/restored pick wins over every server default
    int64_t candleEndMs = 0; // exclusive edge of a candles-only series
    double bookMid = 0.0;
    bool bookMidValid = false; // the last book top was two-sided (bookMid keeps the last valid one)
    double lastTrade = 0.0;
    int64_t lastTradeMs = 0; // newest accepted trade of this symbol; zero until the first trade
    // The newest accepted trade's price (lastTradeMs: strictly newer exchange time only,
    // never an older or replayed trade): the price line's fallback when no live forming
    // candle exists (ChartViewController::linePrice). lastTrade (any delivered trade) is not it.
    double tradePrice = 0.0;
    // What the stored view's times count: null is elapsed epoch ms, else weekdays. TimeAxisPolicy
    // alone changes it, together with the view.
    const WeekdayAxis* weekdays = nullptr;
    void setSymbol(const QString& next) {
        symbol = next;
        candleEndMs = 0;
        bookMid = lastTrade = tradePrice = 0.0;
        bookMidValid = false;
        lastTradeMs = 0;
    }
};

} // namespace chart
