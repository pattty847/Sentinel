#pragma once

#include "TradeHistoryWire.hpp"
#include <stop_token>
#include <string>

class ServerDataModel;

namespace TradeHistoryPage {
// Reads the model, journal and exchange clock on the history worker.
// The session retains refusals, cancellation composition, busy flags and post-back.
std::string build(ServerDataModel* model, protocol::tradewire::Page& page, std::stop_token stop);
} // namespace TradeHistoryPage
