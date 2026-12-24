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
    bool approvedRecording = false; // --offline-btc-replay: brings its own private session
};

// The one instrument a replay serves.
inline const QString kEventReplaySymbol = QStringLiteral("TICK:BTC-USD");

// The one recording the Tools menu opens: Coinbase BTC-USD, 17-18 December 2026, corrected,
// from 18 December 14:00 UTC at 20x. Its rank origin is experimental, not a product decision.
EventReplayOptions approvedBtcReplay(const QString& path);
// --offline-btc-replay <file>: that recording, with nothing else to choose.
inline const QString kOfflineBtcReplayFlag = QStringLiteral("--offline-btc-replay");

// --event-replay <file> --event-replay-sha256 <hex> --event-replay-origin <id>:<rank>
// [--event-replay-from <epoch ms>] [--event-replay-speed <0.1..1000>]
// Empty with no error: neither form requested. The hash and the origin have no default.
std::optional<EventReplayOptions> parseEventReplay(const QStringList& arguments, QString* error);

std::unique_ptr<EquityFeed> makeEventReplayFeed(EventReplayOptions options);
