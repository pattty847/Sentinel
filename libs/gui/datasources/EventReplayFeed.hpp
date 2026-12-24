#pragma once
// The offline tick-candle replay: launch options and the candle feed that serves them.
// It reads one pinned local file on its own thread and never opens a connection.
#include "EquityFeed.hpp"
#include "ExecutionTape.hpp"
#include <QStringList>

struct EventReplayOptions {
    QString path;
    ExecutionTapeIdentity identity;
    int64_t fromMs = 0; // replay clock at the start; 0: the start of the input
    double speed = 1;   // exchange time per wall time
};

// The one instrument a replay serves.
inline const QString kEventReplaySymbol = QStringLiteral("TICK:BTC-USD");

// --event-replay <file> --event-replay-sha256 <hex> --event-replay-origin <id>:<rank>
// [--event-replay-from <epoch ms>] [--event-replay-speed <0.1..1000>]
// Empty with no error: not requested. The hash and the origin have no default.
std::optional<EventReplayOptions> parseEventReplay(const QStringList& arguments, QString* error);

std::unique_ptr<EquityFeed> makeEventReplayFeed(EventReplayOptions options);
