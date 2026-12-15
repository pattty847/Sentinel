// Journal lifecycle and one-tick-per-record ordering are shared. Coinbase
// sequence decisions come only from SequenceContinuity; Kalshi owns integer state.
#include "JournalFeed.hpp"
#include <cmath>
#include "marketdata/dispatch/BookParser.hpp"
#include "marketdata/dispatch/MessageDispatcher.hpp"
#include "SentinelLogging.hpp"
#include <algorithm>
#include <charconv>
#include <tuple>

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
    const auto kind = Continuity::kindOf(j, product_);
    const auto decision = continuity_.frame(Continuity::Field::of(j), kind, stream);
    if (probe_) { probe_->frame = true; probe_->kind = kind; probe_->decision = decision; }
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
            if (decision.unanchoredStart && !muted_)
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
    if (probe_) *probe_ = Probe{};
    const auto& r = input.record;
    const auto local = r.time.systemNs / 1'000'000;
    using capture::Kind;
    const auto venue = input.venue;
    if (venue != venue_) {
        if (!run_.empty()) invalid(lastLocal_ ? lastLocal_ : local, "journal venue changed");
        continuity_.boundary(); kalshi_.reset(); venue_ = venue;
        if (probe_) probe_->boundary = true;
    }
    if (input.gapBefore || run_ != input.pos.run || connection_ != r.connection) {
        invalid(lastLocal_ ? lastLocal_ : local, "journal boundary"); kalshi_.reset();
        // The next connection of the same run, seen from its transport-up, is
        // an observed start, not an unknown entry: it keeps the start history.
        if (input.gapBefore || run_ != input.pos.run || r.kind != Kind::TransportUp) {
            continuity_.boundary();
            if (probe_) probe_->boundary = true;
        }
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
void JournalFeed::prime(const JournalRecord& input) {
    // Callbacks are swapped out and back (also on a throw): nothing reaches a
    // consumer, and with onTrade empty the trade-id window is not touched (the
    // roller seeds it at the entry point, as for any snapshot fallback).
    struct Muted {
        JournalFeed& f;
        decltype(JournalFeed::onSnapshot) snapshot;
        decltype(JournalFeed::onUpdates) updates;
        decltype(JournalFeed::onInvalid) invalid;
        decltype(JournalFeed::onTrade) trade;
        decltype(JournalFeed::onConnection) connection;
        decltype(JournalFeed::onTick) tick;
        decltype(JournalFeed::onConnectionChange) change;
        void swapAll() {
            std::swap(snapshot, f.onSnapshot); std::swap(updates, f.onUpdates); std::swap(invalid, f.onInvalid);
            std::swap(trade, f.onTrade); std::swap(connection, f.onConnection); std::swap(tick, f.onTick);
            std::swap(change, f.onConnectionChange);
        }
        explicit Muted(JournalFeed& feed) : f(feed) { swapAll(); f.muted_ = true; }
        ~Muted() { swapAll(); f.muted_ = false; }
    } muted(*this);
    apply(input);
}
std::optional<JournalFeed::ColdEntry> JournalFeed::coldEntry(const JournalReader& catalog, int64_t receiveMs,
                                                             const std::function<bool()>& cancelled) {
    // A point in journal order: catalog file, then block and record.
    struct Point { size_t file = 0; JournalPos pos; int64_t ms = 0; };
    const auto key = [](const Point& p) { return std::tuple(p.file, p.pos.block, p.pos.record); };
    struct Reset { Point origin, effective; }; // replay from origin; exact from effective on
    const auto& files = catalog.files();
    std::optional<Point> at;
    std::optional<Reset> best;
    size_t probed = 0;
    // Walk files backwards. Each file is replayed by a fresh JournalFeed from its
    // first record, which is an unknown entry unless continuous replay also
    // starts a chain there. Only the first record's own boundary depends on
    // what came before; the previous file's probe reads on into this file to
    // classify it, and past it while one of its connection starts is undecided.
    for (size_t i = files.size(); i-- > 0;) {
        const auto& f = files[i];
        if (!at && f.openedNs / 1'000'000 > receiveMs) continue;
        ++probed;
        const bool chainStart = i == 0 || files[i-1].run != f.run || files[i-1].venue != f.venue;
        auto cursor = JournalReader::atFile(catalog, i);
        JournalFeed feed(catalog.product());
        Probe probe;
        feed.probe_ = &probe;
        std::optional<Point> up, fileAt; // up: transport-up whose start is undecided
        std::vector<Reset> resets;
        JournalRecord r;
        bool first = true;
        while (cursor.next(r)) {
            if (cancelled && cancelled()) return {};
            const auto file = cursor.fileIndex();
            const bool extension = file != i;
            feed.apply(r);
            const Point here{file, r.pos, r.record.time.systemNs / 1'000'000};
            if (probe.boundary) {
                if (!first || chainStart) resets.push_back({here, here});
                up.reset();
            }
            if (probe.frame && probe.decision.zeroStart && up) resets.push_back({*up, here});
            if (r.record.kind == capture::Kind::TransportUp) {
                if (extension) break; // the next file's own connection
                up = here;
            } else if (up && !feed.continuity().state().sawConnectionStart) {
                up.reset(); // its start was decided, at 0 or not
            }
            if (!extension && probe.frame && probe.kind == Continuity::FrameKind::Snapshot &&
                here.ms <= receiveMs && f.openedNs / 1'000'000 <= receiveMs)
                fileAt = here;
            first = false;
            if (extension && !up) break;
        }
        if (!at) at = fileAt;
        if (!at) continue;
        for (const auto& reset : resets)
            if (key(reset.effective) <= key(*at) && (!best || key(best->effective) < key(reset.effective)))
                best = reset;
        if (best) break;
    }
    if (!at) return {};
    if (!best) throw std::logic_error("journal cold entry without a replay origin");
    return ColdEntry{best->origin.pos, at->pos, best->origin.ms, at->ms, at->file - best->origin.file + 1, probed};
}
} // namespace sentinel::roller
