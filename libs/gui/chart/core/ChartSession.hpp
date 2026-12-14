#pragma once

#include <QString>
#include <cstdint>

namespace chart {

struct ChartSession {
    QString symbol;
    int64_t timeframeMs = 100;
    bool timeframeChosen = false; // distinguishes the implicit 100 ms startup default
    bool timeframeRemembered = false; // a user/restored pick wins over every server default
    double bookMid = 0.0;
    bool bookMidValid = false; // the last book top was two-sided (bookMid keeps the last valid one)
    double lastTrade = 0.0;
    int64_t lastTradeMs = 0; // newest accepted trade of this symbol; zero until the first trade
    // The newest accepted trade's price (lastTradeMs: strictly newer exchange time only,
    // never an older or replayed trade). lastTrade (any delivered trade) is not it.
    double tradePrice = 0.0;
    // The forming candle of the shown stream: the newest live bar (server seq > 0) of
    // this symbol at lineCandle.timeframeMs. Reset by a symbol or timeframe switch.
    struct LineCandle {
        int64_t timeframeMs = 0, startMs = 0, seq = 0;
        double close = 0.0;
    } lineCandle;
    // The live price line: the forming candle's close whenever one exists, so the line and
    // the candle are one value from one source (the server picks which trade closes it);
    // before the first live candle of the stream, the newest trade. It stays across a
    // disconnect and reconnect like the last candle's close.
    double linePrice() const {
        return lineCandle.timeframeMs == timeframeMs && lineCandle.close > 0 ? lineCandle.close : tradePrice;
    }
    void setSymbol(const QString& next) {
        symbol = next;
        bookMid = lastTrade = tradePrice = 0.0;
        lineCandle = {};
        bookMidValid = false;
        lastTradeMs = 0;
    }
};

} // namespace chart
