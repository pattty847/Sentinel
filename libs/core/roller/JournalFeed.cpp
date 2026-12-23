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
        {"needsSnapshot",s.needsSnapshot}};
}
Continuity::State continuityOf(const nlohmann::json& j) {
    if (!j.is_object() || j.size() != 3) throw std::runtime_error("invalid feed anchor continuity");
    Continuity::State s;
    s.predecessor = optionalOf(j.at("predecessor"));
    s.sawConnectionStart = j.at("sawConnectionStart").get<bool>();
    s.needsSnapshot = j.at("needsSnapshot").get<bool>();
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
uint32_t subMsNs(std::string_view utc) {
    if (utc.size() < 20 || utc.back() != 'Z') return UINT32_MAX;
    constexpr std::string_view pattern = "0000-00-00T00:00:00";
    for (size_t i = 0; i < pattern.size(); ++i) {
        if (pattern[i] == '0' ? (utc[i] < '0' || utc[i] > '9') : utc[i] != pattern[i])
            return UINT32_MAX;
    }
    if (utc.size() == 20) return 0;
    if (utc[19] != '.' || utc.size() < 22 || utc.size() > 30) return UINT32_MAX;
    uint32_t fraction = 0;
    for (size_t i = 20; i < 29; ++i) {
        const char ch = i + 1 < utc.size() ? utc[i] : '0';
        if (ch < '0' || ch > '9') return UINT32_MAX;
        fraction = fraction * 10 + (ch - '0');
    }
    return fraction % 1'000'000;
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
            if (raw.contains("time")) trade.subMsNs = subMsNs(raw.at("time").get_ref<const std::string&>());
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
                    auto& deliver = pending.fresh ? onTrade : onDuplicateTrade;
                    if (!deliver) continue;
                    // Coinbase market_trades reports the resting maker. Like the
                    // engine boundary, deliver the initiating aggressor side.
                    if (trade.side == AggressorSide::Buy) trade.side = AggressorSide::Sell;
                    else if (trade.side == AggressorSide::Sell) trade.side = AggressorSide::Buy;
                    try { deliver(trade); }
                    catch (const std::exception& error) { throw std::logic_error(error.what()); }
                }
            }
        } catch (const nlohmann::json::exception&) { invalid(local, "malformed journal JSON"); }
          catch (const std::runtime_error& e) { invalid(local, e.what()); }
}
// Routed receipts keep journal replay's rule from before the validator,
// exactly (SequenceContinuity rule 5): only a receipt's own sequence gaps reject.
void JournalFeed::applyReceipt(const std::string& payload, int64_t local) {
    const auto j = nlohmann::json::parse(payload);
    if (continuity_.receipt(j.value("sequence_gaps", uint64_t{0})).rejected())
        invalid(local, "journal routing sequence gap");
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
        // Nothing survives: a transport-up right after forgets everything too.
        invalid(lastLocal_ ? lastLocal_ : local, "journal boundary"); continuity_.boundary(); kalshi_.reset();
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
        applyReceipt(r.payload, local);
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
namespace {
// A point in journal order: catalog file, then block and record.
struct Point {
    size_t file = 0;
    JournalPos pos;
    int64_t ms = 0;
};
auto key(const Point& p) { return std::tuple(p.file, p.pos.block, p.pos.record); }
// Whether continuous replay forgets every sequence state at `r`, given the
// record before it (JournalFeed::apply: a venue, run or connection change, a
// gap, or a transport-up, whose connectionStart() also forgets everything).
bool forgets(const JournalRecord& r, const JournalRecord& previous) {
    return r.gapBefore || r.venue != previous.venue || r.pos.run != previous.pos.run ||
        r.record.connection != previous.record.connection || r.record.kind == capture::Kind::TransportUp;
}
// A Coinbase frame whose sequence sets the predecessor to its value whatever
// came before (SequenceContinuity::anchors).
bool settlingFrame(const JournalRecord& r) {
    if (r.venue != Venue::Coinbase || r.record.kind != capture::Kind::Frame) return false;
    const auto stream = r.version == 2 ? Continuity::Stream::Routed : Continuity::Stream::Direct;
    return Continuity::anchors(Continuity::Field::of(nlohmann::json::parse(r.record.payload, nullptr, false)), stream);
}
bool ownSnapshot(const JournalRecord& r, const std::string& product) {
    if (r.venue == Venue::Kalshi) return JournalReader::kalshiSnapshot(r.record, product);
    if (r.record.kind != capture::Kind::Frame || r.record.payload.find("snapshot") == std::string::npos) return false;
    const auto j = nlohmann::json::parse(r.record.payload, nullptr, false);
    return j.is_object() && Continuity::kindOf(j, product) == Continuity::FrameKind::Snapshot;
}
// The backward walk for every entry kind. With `fixed` the target is that
// record; otherwise it is the latest own snapshot <= receiveMs (in a file
// opened by then) and nullopt when there is none. With `frames` a settling
// frame before the target is an origin too (a trade entry).
std::optional<JournalFeed::Entry> locate(const JournalReader& catalog, const std::optional<JournalPos>& fixed,
                                         int64_t receiveMs, const std::function<bool()>& cancelled,
                                         bool frames = false, JournalFeed::ProbeWork* work = nullptr) {
    const auto& files = catalog.files();
    JournalFeed::Entry entry;
    std::optional<Point> at, reset;
    size_t last = files.size(); // one past the file the walk starts in
    if (fixed) {
        last = 0;
        for (size_t i = 0; i < files.size(); ++i)
            if (files[i].run == fixed->run && files[i].firstBlock <= fixed->block) last = i + 1;
        if (!last) throw std::runtime_error("journal entry position unavailable");
    }
    std::vector<Point> resets;
    for (size_t i = last; i-- > 0;) {
        const auto& f = files[i];
        const bool candidates = !fixed && !at && f.openedNs / 1'000'000 <= receiveMs;
        if (!fixed && !at && !candidates) continue;
        ++entry.probedFiles;
        // The first record forgets everything when continuous replay starts a
        // chain there; otherwise the previous file's probe classifies it, so a
        // probe reads exactly one record of the next file and nothing else.
        const bool chainStart = i == 0 || files[i-1].run != f.run || files[i-1].venue != f.venue;
        auto cursor = JournalReader::atFile(catalog, i);
        JournalRecord r, previous;
        std::optional<Point> fileAt;
        resets.clear();
        bool first = true;
        while (cursor.next(r)) {
            if (cancelled && cancelled()) throw JournalFeed::EntryCancelled();
            const auto file = cursor.fileIndex();
            const Point here{file, r.pos, r.record.time.systemNs / 1'000'000};
            if (first ? chainStart || r.record.kind == capture::Kind::TransportUp : forgets(r, previous))
                resets.push_back(here);
            if (fixed && r.pos == *fixed) { at = here; break; }
            if (file != i && !first) break;
            if (frames && file == i && settlingFrame(r)) resets.push_back(here);
            if (candidates && file == i && here.ms <= receiveMs && ownSnapshot(r, catalog.product())) fileAt = here;
            previous = std::move(r);
            first = false;
        }
        if (work) work->observe(cursor);
        entry.probeDecodedRecords += cursor.decodedRecords();
        if (fixed && !at) throw std::runtime_error("journal entry position unavailable");
        if (!at) at = fileAt;
        if (!at) continue;
        // A Kalshi entry starts at itself, as it always has: no sequence state.
        if (files[at->file].venue == Venue::Kalshi) { reset = at; break; }
        for (const auto& p : resets)
            if (key(p) <= key(*at) && (!reset || key(*reset) < key(p))) reset = p;
        if (reset) break;
    }
    if (!at) return std::nullopt;
    if (!reset) throw std::logic_error("journal entry without a replay origin");
    entry.from = reset->pos; entry.at = at->pos;
    entry.fromMs = reset->ms; entry.atMs = at->ms;
    entry.files = at->file - reset->file + 1;
    entry.venue = files[at->file].venue;
    return entry;
}
}
JournalFeed::Entry JournalFeed::entryAt(const JournalReader& catalog, const JournalPos& at,
                                        const std::function<bool()>& cancelled) {
    return *locate(catalog, at, 0, cancelled);
}
void JournalFeed::ProbeWork::observe(const JournalReader& cursor) {
    filesThrough = std::max(filesThrough, cursor.fileIndex() + 1);
    decoded += cursor.decodedRecords();
    clean = clean && !cursor.damaged() && cursor.currentFileSealed();
}
std::optional<JournalFeed::Entry> JournalFeed::coldEntry(const JournalReader& catalog, int64_t receiveMs,
                                                         const std::function<bool()>& cancelled, ProbeWork* work) {
    return locate(catalog, std::nullopt, receiveMs, cancelled, false, work);
}
std::optional<JournalFeed::Entry> JournalFeed::tradeEntry(const JournalReader& catalog, const JournalPos& start,
                                                          int64_t fenceMs, const std::function<bool()>& cancelled) {
    // Normally the first record settles (a sequenced frame): one record read.
    auto cursor = JournalReader::quietAt(catalog, start);
    JournalRecord r, previous;
    for (bool first = true; cursor.next(r); first = false) {
        if (cancelled && cancelled()) throw EntryCancelled();
        if (first && (r.venue != Venue::Coinbase || r.version == 2)) return std::nullopt;
        // A record that forgets everything is decided exactly even at the fence.
        if (first ? r.record.kind == capture::Kind::TransportUp : forgets(r, previous)) return std::nullopt;
        if (r.record.time.systemNs / 1'000'000 >= fenceMs) return locate(catalog, start, 0, cancelled, true);
        if (settlingFrame(r)) return std::nullopt;
        previous = std::move(r);
    }
    return std::nullopt; // nothing at or after the fence
}
std::optional<bool> JournalFeed::enterTrades(JournalReader& reader, const JournalPos& start, int64_t fenceMs,
                                             const std::function<bool()>& cancelled) {
    std::optional<Entry> entry;
    try { entry = tradeEntry(reader, start, fenceMs, cancelled); }
    catch (const EntryCancelled&) { return std::nullopt; }
    // An origin at the start itself (a boundary) needs nothing primed.
    if (!entry || entry->from == entry->at) return false;
    reader = JournalReader(reader, entry->from);
    if (!primeTo(reader, *entry, cancelled)) return std::nullopt;
    return true;
}
std::optional<uint64_t> JournalFeed::primeTo(JournalReader& reader, const Entry& entry,
                                             const std::function<bool()>& cancelled) {
    uint64_t primed = 0;
    for (JournalRecord r;;) {
        if (cancelled && cancelled()) return std::nullopt;
        if (!reader.next(r)) throw std::runtime_error("journal entry not reached");
        if (r.pos == entry.at) { reader.putBack(std::move(r)); return primed; }
        prime(r); ++primed;
    }
}
} // namespace sentinel::roller
