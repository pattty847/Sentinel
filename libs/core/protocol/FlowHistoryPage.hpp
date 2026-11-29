#pragma once

#include "servermodel/ServerDataModel.hpp"
#include "SentinelStreamProtocol.hpp"
#include <nlohmann/json.hpp>
#include <cstdint>
#include <stop_token>
#include <string>
#include <vector>

namespace flow_history {
using Json = nlohmann::json;
using Reply = recording::FlowStore::Reply;
constexpr size_t MaxFrameBytes = protocol::SentinelProtocol::kFlowHistoryMaxFrameBytes;
struct Request {
    uint64_t req = 0;
    std::string symbol;
    int64_t tf = 0, from = 0, to = 0;
};

struct Page {
    Json metadata;
    std::vector<sentinel::flow::FlowBar> bars;
};

void append32(std::string& out, uint32_t value);
std::string envelope(Json header, const std::vector<std::vector<uint8_t>>& bars = {});
Json header(const Request& q);
std::string refused(const Request& q, const std::string& error);
void append(Reply& to, Reply from, int64_t begin, int64_t end);
std::string rangeStatus(const Json& ranges);
void appendSourceGaps(Reply& source, const Reply& stored, const Reply& live, int64_t seam);
// Store reads remain on the history worker; the snapshot is captured on the model thread.
Page buildPage(const Request& q, const ServerDataModel::FlowHistorySnapshot& snapshot,
               int64_t sealedThroughMs, std::stop_token stop = {});
std::string build(const Request& q, const ServerDataModel::FlowHistorySnapshot& snapshot,
                  std::stop_token stop = {});
} // namespace flow_history
