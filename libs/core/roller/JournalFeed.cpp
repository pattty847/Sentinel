// Journal lifecycle and one-tick-per-record ordering are shared. Coinbase
// sequence decisions come only from SequenceContinuity; Kalshi owns integer state.
#include "JournalFeed.hpp"
#include <cmath>
#include "marketdata/dispatch/BookParser.hpp"
#include "marketdata/dispatch/MessageDispatcher.hpp"
#include "SentinelLogging.hpp"
#include <algorithm>
#include <charconv>
#include <set>

namespace sentinel::roller {
void JournalBook::apply(int64_t envelope, const std::vector<recording::Level>& levels) {
    envelopeMs = envelope;
    for (const auto& l : levels) {
        if (!std::isfinite(l.price) || !std::isfinite(l.size)) continue;
        auto& side = l.isBid ? bids : asks;
        if (l.size > 0) side[l.price] = l.size; else side.erase(l.price);
    }
}
nlohmann::json JournalBook::exportState() const {
    nlohmann::json j = {{"version",1},{"valid",valid},{"envelope",envelopeMs},
                       {"bids",nlohmann::json::array()},{"asks",nlohmann::json::array()}};
    for (const auto& [p,q] : bids) j["bids"].push_back({p,q});
    for (const auto& [p,q] : asks) j["asks"].push_back({p,q});
    return j;
}
JournalBook JournalBook::fromState(const nlohmann::json& j) {
    if (j.at("version") != 1) throw std::runtime_error("book anchor version");
    JournalBook b; b.valid = j.at("valid"); b.envelopeMs = j.at("envelope");
    for (const auto* side : {"bids","asks"}) {
        auto& out = std::string_view(side) == "bids" ? b.bids : b.asks;
        for (const auto& l : j.at(side)) {
            const double p = l.at(0), q = l.at(1);
            if (!std::isfinite(p) || !std::isfinite(q) || q <= 0 || !out.emplace(p,q).second)
                throw std::runtime_error("invalid book anchor level");
        }
    }
    if (!b.valid && (!b.bids.empty() || !b.asks.empty())) throw std::runtime_error("invalid book anchor validity");
    return b;
}
namespace {
using Continuity = marketdata::SequenceContinuity;
nlohmann::json optionalJson(const std::optional<uint64_t>& v) { return v ? nlohmann::json(*v) : nlohmann::json(); }
std::optional<uint64_t> optionalOf(const nlohmann::json& v) {
    if (v.is_null()) return {};
    return v.get<uint64_t>();
}
nlohmann::json continuityJson(const Continuity::State& s) {
    return {{"predecessor",optionalJson(s.predecessor)},{"sawConnectionStart",s.sawConnectionStart},
        {"needsSnapshot",s.needsSnapshot},{"startRejected",s.startRejected},{"nextReceipt",optionalJson(s.nextReceipt)},
        {"batchFirst",optionalJson(s.batchFirst)},{"batchLast",optionalJson(s.batchLast)}};
}
Continuity::State continuityOf(const nlohmann::json& j) {
    if (!j.is_object() || j.size() != 7) throw std::runtime_error("invalid feed anchor continuity");
    Continuity::State s;
    s.predecessor = optionalOf(j.at("predecessor"));
    s.sawConnectionStart = j.at("sawConnectionStart").get<bool>();
    s.needsSnapshot = j.at("needsSnapshot").get<bool>();
    s.startRejected = j.at("startRejected").get<bool>();
    s.nextReceipt = optionalOf(j.at("nextReceipt"));
    s.batchFirst = optionalOf(j.at("batchFirst"));
    s.batchLast = optionalOf(j.at("batchLast"));
    return s;
}
}
// Coinbase state version 3 carries the whole sequence validator state. Anchors
// written before it (version 1) are cache misses, never migrated. Kalshi keeps
// version 2 and its bytes.
nlohmann::json JournalFeed::exportState() const {
    nlohmann::json state = {{"product",product_},{"run",run_},{"connection",connection_},
        {"lastLocal",lastLocal_},{"anchored",anchored_}};
    if (venue_ == Venue::Kalshi) {
        state["version"] = 2; state["sequence"] = nullptr; state["venue"] = "kalshi"; state["kalshi"] = kalshi_.exportState();
    } else {
        state["version"] = 3; state["continuity"] = continuityJson(continuity_.state());
    }
    return state;
}
nlohmann::json JournalFeed::upgradeCoinbaseV1State(const nlohmann::json& old, bool routed) {
    const auto refuse = [](const char* why) { return std::runtime_error(std::string("legacy feed state refused: ") + why); };
    static const std::set<std::string> keys{"version","product","run","connection","lastLocal","sequence","anchored"};
    if (!old.is_object() || old.size() != keys.size()) throw refuse("schema");
    for (const auto& [key, value] : old.items()) if (!keys.contains(key)) throw refuse("schema");
    if (old.at("version") != 1) throw refuse("version");
    if (routed) throw refuse("routed stream");
    const auto& sequence = old.at("sequence");
    if (sequence.is_null()) throw refuse("no predecessor");
    if (!sequence.is_number_integer() || (!sequence.is_number_unsigned() && sequence.get<int64_t>() < 0) ||
        sequence.get<uint64_t>() > Continuity::MaxSequence) throw refuse("sequence domain");
    if (!old.at("anchored").is_boolean()) throw refuse("anchored");
    Continuity::State s;
    s.predecessor = sequence.get<uint64_t>();
    s.needsSnapshot = !old.at("anchored").get<bool>();
    return {{"version",3},{"product",old.at("product")},{"run",old.at("run")},{"connection",old.at("connection")},
            {"lastLocal",old.at("lastLocal")},{"anchored",old.at("anchored")},{"continuity",continuityJson(s)}};
}
void JournalFeed::importState(const nlohmann::json& j) {
    const bool kalshi = j.at("version") == 2 && j.at("venue") == "kalshi";
    if ((!kalshi && j.at("version") != 3) || j.at("product") != product_)
        throw std::runtime_error("feed anchor version/product mismatch");
    auto run = j.at("run").get<std::string>();
    const auto connection = j.at("connection").get<uint64_t>();
    const auto local = j.at("lastLocal").get<int64_t>();
    const auto anchored = j.at("anchored").get<bool>();
    if (run.empty() || run.size() > 256 || local <= 0)
        throw std::runtime_error("invalid feed anchor");
    Continuity continuity;
    if (!kalshi) {
        try { continuity.restore(continuityOf(j.at("continuity"))); }
        catch (const std::invalid_argument& e) { throw std::runtime_error(e.what()); }
        if (anchored && continuity.needsSnapshot()) throw std::runtime_error("invalid feed anchor validity");
    }
    auto decoder = kalshi ? KalshiDecoder::fromState(j.at("kalshi")) : KalshiDecoder{};
    if (kalshi && (!j.at("sequence").is_null() || anchored != decoder.valid()))
        throw std::runtime_error("invalid Kalshi feed anchor");
    venue_ = kalshi ? Venue::Kalshi : Venue::Coinbase;
    kalshi_ = std::move(decoder);
    run_ = std::move(run); connection_ = connection; lastLocal_ = local;
    continuity_.restore(continuity.state()); anchored_ = anchored;
}
namespace {
std::optional<uint64_t> numericTradeId(const std::string& id) {
    uint64_t value = 0;
    const auto result = std::from_chars(id.data(), id.data() + id.size(), value);
    if (result.ec != std::errc{} || result.ptr != id.data() + id.size()) return {};
    return value;
}
}
// Coinbase market_trades resends trades and lists each frame's trades newest-first.
// Every raw-trade reader must dedupe by a bounded trade_id window and sort each
// frame's trades ascending before delivery to ServerDataModel, FlowStore or the DOM dock.
bool JournalFeed::rememberTradeId(const std::string& id) {
    return tradeWindow_.remember(id);
}
// Even trade-only replay must feed every Coinbase frame, including L2, through
// JournalFeed: v1 sequence numbers are contiguous across all channels.
void JournalFeed::collectTrades(const nlohmann::json& j, int64_t local) {
    frameTrades_.clear();
    const auto collect = [&](const nlohmann::json& trades) {
        if (!trades.is_array()) return;
        for (const auto& raw : trades) {
            auto trade = MessageDispatcher::parseTrade(raw,
                std::chrono::system_clock::time_point(std::chrono::milliseconds(local)));
            if (trade.product_id != product_) continue;
            const auto id = numericTradeId(trade.trade_id);
            frameTrades_.push_back({std::move(trade), id, frameTrades_.size()});
        }
    };
    if (j.contains("trades")) collect(j["trades"]);
    if (j.contains("events")) for (const auto& e : j["events"]) if (e.contains("trades")) collect(e["trades"]);
    // Original position makes the ordering stable without stable_sort's scratch allocation.
    std::sort(frameTrades_.begin(), frameTrades_.end(), [](const auto& a, const auto& b) {
        if (a.trade.timestamp != b.trade.timestamp) return a.trade.timestamp < b.trade.timestamp;
        // Numeric Coinbase IDs precede opaque IDs; keep a strict total order for mixed input.
        if (a.numericId.has_value() != b.numericId.has_value()) return a.numericId.has_value();
        if (a.numericId && b.numericId) {
            if (*a.numericId != *b.numericId) return *a.numericId < *b.numericId;
        }
        if (a.trade.trade_id != b.trade.trade_id) return a.trade.trade_id < b.trade.trade_id;
        return a.order < b.order;
    });
}
void JournalFeed::invalid(int64_t local, const std::string& reason) {
    anchored_ = false;
    kalshi_.invalidate();
    if (onInvalid) onInvalid(local, reason);
}
void JournalFeed::applyCoinbase(const JournalRecord& input, int64_t local) {
    const auto& r = input.record;
    const auto stream = input.version == 2 ? Continuity::Stream::Routed : Continuity::Stream::Direct;
    const auto j = nlohmann::json::parse(r.payload, nullptr, false);
    if (!j.is_object()) {
        // Not an envelope, so no sequence decision (the verifier agrees): the
        // book is invalid, the sequence continues from the last frame.
        invalid(local, "malformed journal JSON");
        return;
    }
    // Every object frame is judged exactly once, before anything can throw.
    const auto decision = continuity_.frame(Continuity::Field::of(j), Continuity::kindOf(j, product_), stream);
        try {
            // Trade consumers track seen occurrences independently of
            // sequence acceptance. Rejected frames never deliver,
            // but still age the window exactly as the journal seed scan does.
            const auto channel = j.value("channel", "");
            if (onTrade && channel == "market_trades") {
                collectTrades(j, local);
                for (auto& pending : frameTrades_)
                    pending.fresh = rememberTradeId(pending.trade.trade_id);
            }
            if (decision.rejected())
                throw std::runtime_error(std::string("journal sequence ") + Continuity::name(decision.reason));
            if (decision.unanchoredStart)
                sLog_Warning("JournalFeed unanchored connection start product=" << product_ << " run=" << run_
                    << " connection=" << connection_ << " sequence=" << j.at("sequence_num").dump());
            if (channel == "l2_data") {
                const int64_t envelope = j.contains("timestamp")
                    ? std::chrono::duration_cast<std::chrono::milliseconds>(Cpp20Utils::parseISO8601(j.at("timestamp").get<std::string>(), std::chrono::system_clock::time_point(std::chrono::milliseconds(local))).time_since_epoch()).count()
                    : local;
                if (!j.contains("events") || !j["events"].is_array()) throw std::runtime_error("missing L2 events");
                for (const auto& event : j["events"]) {
                    if (event.value("product_id", "") != product_) continue;
                    const auto type = event.value("type", "");
                    std::vector<recording::Level> levels;
                    if (type == "snapshot") {
                        std::vector<OrderBookLevel> bids, asks;
                        if (dispatch::parseSnapshot(event, bids, asks)) throw std::runtime_error("malformed snapshot");
                        levels.reserve(bids.size() + asks.size());
                        for (const auto& l : bids) levels.push_back({true,l.price,l.size});
                        for (const auto& l : asks) levels.push_back({false,l.price,l.size});
                        if (onSnapshot) {
                            try { onSnapshot(envelope, local, std::move(levels)); }
                            catch (const std::exception& e) { throw std::logic_error(e.what()); }
                        }
                        anchored_ = true;
                    } else if (type == "update") {
                        std::vector<BookLevelUpdate> updates;
                        if (!dispatch::parseUpdates(event, updates)) throw std::runtime_error("malformed update");
                        if (!anchored_ || continuity_.needsSnapshot() || updates.empty()) continue;
                        levels.reserve(updates.size());
                        for (const auto& l : updates) levels.push_back({l.isBid,l.price,l.quantity});
                        if (onUpdates) {
                            try { onUpdates(envelope, local, std::move(levels)); }
                            catch (const std::exception& e) { throw std::logic_error(e.what()); }
                        }
                    }
                }
            } else if (channel == "market_trades" && onTrade) {
                for (auto& pending : frameTrades_) {
                    auto& trade = pending.trade;
                    if (!pending.fresh || !onTrade) continue;
                    // Coinbase market_trades reports the resting maker. Like the
                    // engine boundary, deliver the initiating aggressor side.
                    if (trade.side == AggressorSide::Buy) trade.side = AggressorSide::Sell;
                    else if (trade.side == AggressorSide::Sell) trade.side = AggressorSide::Buy;
                    try { onTrade(trade); }
                    catch (const std::exception& error) { throw std::logic_error(error.what()); }
                }
            }
        } catch (const nlohmann::json::exception&) { invalid(local, "malformed journal JSON"); }
          catch (const std::runtime_error& e) { invalid(local, e.what()); }
}
void JournalFeed::applyReceipt(const std::string& payload, int64_t local) {
    const auto decision = continuity_.receipt(Continuity::Receipt::of(nlohmann::json::parse(payload, nullptr, false)));
    if (decision.rejected()) invalid(local, std::string("journal sequence ") + Continuity::name(decision.reason));
}
void JournalFeed::applyKalshi(const std::string& payload, int64_t local) {
    KalshiDecoder::Result out;
    bool tradeFrame = false;
    try {
        const auto frame = nlohmann::json::parse(payload);
        tradeFrame = frame.is_object() && frame.contains("type") && frame.at("type") == "trade";
        out = kalshi_.apply(frame, product_, local);
    } catch (const nlohmann::json::exception&) {
        if (!tradeFrame) invalid(local, "malformed Kalshi journal JSON");
        return;
    } catch (const std::runtime_error& e) {
        if (!tradeFrame) invalid(local, e.what());
        return;
    }
    // Keep consumer failures fatal, as on the Coinbase path.
    try {
        using Kind = KalshiDecoder::Result::Kind;
        if (out.kind == Kind::Snapshot) {
            if (onSnapshot) onSnapshot(out.envelopeMs, local, std::move(out.levels));
            anchored_ = true;
        } else if (out.kind == Kind::Update) {
            if (onUpdates) onUpdates(out.envelopeMs, local, std::move(out.levels));
        } else if (out.kind == Kind::Trade && onTrade) {
            onTrade(*out.trade);
        }
    } catch (const std::exception& e) { throw std::logic_error(e.what()); }
}
void JournalFeed::apply(const JournalRecord& input) {
    const auto& r = input.record;
    const auto local = r.time.systemNs / 1'000'000;
    using capture::Kind;
    const auto venue = input.venue;
    if (venue != venue_) {
        if (!run_.empty()) invalid(lastLocal_ ? lastLocal_ : local, "journal venue changed");
        continuity_.boundary(); kalshi_.reset(); venue_ = venue;
    }
    if (input.gapBefore || run_ != input.pos.run || connection_ != r.connection) {
        invalid(lastLocal_ ? lastLocal_ : local, "journal boundary"); kalshi_.reset();
        // The next connection of the same run, seen from its transport-up, is
        // an observed start, not an unknown entry: it keeps the start history.
        if (entry_) continuity_.restore(*entry_);
        else if (input.gapBefore || run_ != input.pos.run || r.kind != Kind::TransportUp) continuity_.boundary();
        entry_.reset();
        run_ = input.pos.run; connection_ = r.connection;
        if (onConnectionChange) onConnectionChange();
    }
    if (r.kind == Kind::TransportUp) {
        invalid(local, "transport up"); continuity_.connectionStart(); kalshi_.reset();
        if (onConnectionChange) onConnectionChange();
        if (onConnection) onConnection(true);
    } else if (r.kind == Kind::TransportDown || r.kind == Kind::CaptureStopped) {
        invalid(local, "transport down/stop");
        if (onConnectionChange) onConnectionChange();
        if (onConnection) onConnection(false);
    } else if (r.kind == Kind::BookInvalidated || r.kind == Kind::ResyncRequested) {
        const auto j = nlohmann::json::parse(r.payload);
        const auto product = j.value("product", "");
        if (product.empty() || product == product_) invalid(local, j.value("reason", "journal invalidation"));
    } else if (r.kind == Kind::FrameReference) {
        // V2 receipts certify foreign sequence ranges, but never supply book state.
        if (venue_ == Venue::Coinbase) applyReceipt(r.payload, local);
    } else if (r.kind == Kind::Frame) {
        if (venue_ == Venue::Kalshi) applyKalshi(r.payload, local);
        else applyCoinbase(input, local);
    }
    // Exactly one tick for every journal record, including receipts/lifecycle.
    if (onTick) onTick(local);
    lastLocal_ = local;
}
} // namespace sentinel::roller
