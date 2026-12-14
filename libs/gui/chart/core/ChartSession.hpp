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
    uint64_t lastTradeOrder = 0; // its trade id, ordering fills of one ms; 0: none
    // The live price line's price: the newest trade by exchange time (an accepted trade,
    // lastTradeMs), never an older or replayed one. It stays across a disconnect and
    // reconnect like the last candle's close. lastTrade (any delivered trade) is not it.
    double linePrice = 0.0;
    void setSymbol(const QString& next) {
        symbol = next;
        bookMid = lastTrade = linePrice = 0.0;
        bookMidValid = false;
        lastTradeMs = 0;
        lastTradeOrder = 0;
    }
};

} // namespace chart
