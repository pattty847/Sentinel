// Live ingest's sequence continuity: MarketDataCoreEngine asks SequenceContinuity
// (the decision journal replay and the capture verifier make) and keeps its own
// recovery action. Behaviour changes from the engine's own check before it:
// a frame with no sequence, a non-integer or a negative/out-of-domain sequence
// now reconnects (it was skipped, or threw into the "malformed message" path),
// and a connection whose first frame is not a snapshot reconnects once.
#include <gtest/gtest.h>
#include "fixtures/live_engine_harness.hpp"
#include "fixtures/coinbase_messages.hpp"
#include "roller/JournalFeed.hpp"
#include "roller/JournalReader.hpp"
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <map>
#include <numeric>

namespace {
using fixtures::LiveEngineHarness;
using Reason = LiveEngineHarness::Reason;
using K = sentinel::capture::Kind;
using nlohmann::json;
constexpr auto btc = "BTC-USD";

json withSequence(json frame, json sequence) {
    if (sequence.is_null()) frame.erase("sequence_num"); else frame["sequence_num"] = std::move(sequence);
    return frame;
}
std::string snapshot(json seq) { return withSequence(fixtures::coinbaseL2Snapshot(btc, {{99, 2}}, {{101, 3}}), seq).dump(); }
std::string update(json seq) { return withSequence(fixtures::coinbaseL2Update(btc, {{"bid", 99, 5}}), seq).dump(); }
std::string nullUpdate() { auto f = fixtures::coinbaseL2Update(btc, {{"bid", 99, 5}}); f["sequence_num"] = nullptr; return f.dump(); }
std::string heartbeat(json seq) { return withSequence({{"channel", "heartbeats"}, {"events", json::array()}}, seq).dump(); }
std::string trade(json seq, const std::string& id = "7") {
    auto frame = fixtures::coinbaseTrade(btc, 100, 1, "BUY", id);
    frame["events"] = json::array({{{"type", "update"}, {"trades", frame["trades"]}}});
    frame.erase("trades");
    return withSequence(frame, seq).dump();
}

// Each reject reason: the frame delivers nothing, the book is invalidated and
// the engine reconnects. The previous engine skipped absent and non-integer
// sequences (missing, malformed) and threw for negative ones.
struct RejectCase { const char* name; std::string bad; char code; };
TEST(EngineSequence, EveryRejectReasonReconnectsAndDeliversNothing) {
    const std::vector<RejectCase> cases = {
        {"gap", update(2), 'g'}, {"duplicate", update(0), 'd'}, {"regression", update(0), 'r'},
        {"missing", update(nullptr), 'm'}, {"null", nullUpdate(), 'm'}, {"malformed", update("1"), 'x'},
        {"negative", update(-1), 'o'}, {"pastMax", update((uint64_t{1} << 53) + 1), 'o'},
        {"gapTrade", trade(2), 'g'}, {"gapSnapshot", snapshot(2), 'g'},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(c.name);
        LiveEngineHarness live(btc);
        live.transportUp(1);
        EXPECT_EQ(live.frame(snapshot(0)), 'A');
        const bool regression = std::string(c.name) == "regression";
        if (regression) EXPECT_EQ(live.frame(update(1)), 'A');
        ASSERT_TRUE(live.valid);
        const auto before = live.trace;
        EXPECT_EQ(live.frame(c.bad), c.code);
        EXPECT_EQ(live.trace, before + '!') << "a rejected frame delivers no snapshot, update or trade";
        EXPECT_FALSE(live.valid);
        EXPECT_EQ(live.closes(), 1);
        const auto stats = live.stats();
        uint64_t total = 0;
        for (const auto n : stats.sequenceRejects) total += n;
        EXPECT_EQ(total, 1u);
        live.transportUp(2);
        EXPECT_EQ(live.frame(snapshot(0)), 'A');
        EXPECT_TRUE(live.valid);
        EXPECT_EQ(live.frame(update(1)), 'A');
        EXPECT_EQ(live.closes(), 1);
    }
}

TEST(EngineSequence, UnanchoredStartReconnectsOnceThenASnapshotStartIsValid) {
    LiveEngineHarness live(btc);
    live.transportUp(1);
    EXPECT_EQ(live.frame(trade(5)), 'U');
    EXPECT_EQ(live.trace, "T") << "an accepted unanchored frame delivers what replay delivers";
    EXPECT_FALSE(live.valid);
    EXPECT_EQ(live.closes(), 1);
    EXPECT_EQ(live.unanchored, 1);
    EXPECT_EQ(live.kept, 0);
    live.transportUp(2);
    EXPECT_EQ(live.frame(snapshot(0)), 'A');
    EXPECT_EQ(live.frame(update(1)), 'A');
    EXPECT_TRUE(live.valid);
    EXPECT_EQ(live.closes(), 1);
    EXPECT_EQ(live.stats().unanchoredStarts, 1u);
}

TEST(EngineSequence, SecondUnanchoredStartInARowIsKeptWithTheBookWithheldUntilAContinuingSnapshot) {
    LiveEngineHarness live(btc);
    live.transportUp(1);
    EXPECT_EQ(live.frame(heartbeat(5)), 'U');
    EXPECT_EQ(live.closes(), 1);
    live.transportUp(2);
    EXPECT_EQ(live.frame(update(9)), 'U');
    EXPECT_EQ(live.closes(), 1) << "the second unanchored start in a row is kept";
    EXPECT_EQ(live.kept, 1);
    EXPECT_EQ(live.unanchored, 2);
    EXPECT_EQ(live.frame(update(10)), 'A');
    EXPECT_EQ(live.frame(trade(11)), 'A');
    EXPECT_EQ(live.trace, "/T") << "updates are withheld; trades are events";
    EXPECT_FALSE(live.valid);
    EXPECT_EQ(live.frame(snapshot(12)), 'A');
    EXPECT_TRUE(live.valid);
    EXPECT_EQ(live.frame(update(13)), 'A');
    EXPECT_EQ(live.trace, "/TSU");
    const auto stats = live.stats();
    EXPECT_EQ(stats.unanchoredStarts, 2u);
    EXPECT_EQ(stats.unanchoredKept, 1u);
    EXPECT_EQ(stats.sequence, 13);
}

TEST(EngineSequence, KeptUnanchoredStartRepairsOnlyWithASnapshotThatContinues) {
    LiveEngineHarness live(btc);
    live.transportUp(1);
    EXPECT_EQ(live.frame(heartbeat(5)), 'U');
    live.transportUp(2);
    EXPECT_EQ(live.frame(heartbeat(9)), 'U');
    EXPECT_EQ(live.frame(snapshot(11)), 'g');
    EXPECT_FALSE(live.valid);
    EXPECT_EQ(live.closes(), 2);
}

TEST(EngineSequence, AnAnchoredStartResetsTheReconnectOnceMemory) {
    LiveEngineHarness live(btc);
    live.transportUp(1);
    EXPECT_EQ(live.frame(heartbeat(5)), 'U');
    live.transportUp(2);
    EXPECT_EQ(live.frame(snapshot(0)), 'A');
    live.transportUp(3);
    EXPECT_EQ(live.frame(heartbeat(7)), 'U');
    EXPECT_EQ(live.closes(), 2) << "after an anchored start an unanchored one reconnects again";
    EXPECT_EQ(live.kept, 0);
    live.transportUp(4);
    EXPECT_EQ(live.frame(heartbeat(3)), 'U');
    EXPECT_EQ(live.closes(), 2);
    EXPECT_EQ(live.kept, 1);
}

TEST(EngineSequence, ANonZeroSnapshotStartIsAnAcceptedBaselineWithoutReconnect) {
    LiveEngineHarness live(btc);
    live.transportUp(1);
    EXPECT_EQ(live.frame(snapshot(42)), 'B');
    EXPECT_EQ(live.frame(update(43)), 'A');
    EXPECT_TRUE(live.valid);
    EXPECT_EQ(live.closes(), 0);
    EXPECT_EQ(live.trace, "SU");
    const auto stats = live.stats();
    EXPECT_EQ(stats.baselineStarts, 1u);
    EXPECT_EQ(stats.unanchoredStarts, 0u);
}

// A baseline start is an anchored start: it clears the reconnect-once memory
// that an unanchored start set, so the next unanchored start reconnects again.
TEST(EngineSequence, ANonZeroSnapshotStartResetsTheReconnectOnceMemory) {
    LiveEngineHarness live(btc);
    live.transportUp(1);
    EXPECT_EQ(live.frame(heartbeat(5)), 'U');
    EXPECT_EQ(live.closes(), 1);
    live.transportUp(2);
    EXPECT_EQ(live.frame(snapshot(42)), 'B');
    EXPECT_TRUE(live.valid);
    live.transportUp(3);
    EXPECT_EQ(live.frame(heartbeat(1)), 'U');
    EXPECT_EQ(live.closes(), 2) << "two reconnects: the baseline start cleared the memory";
    EXPECT_EQ(live.kept, 0);
}

// The sequence runs across every channel: an ack or heartbeat continues it.
TEST(EngineSequence, EveryObjectFrameOnEveryChannelIsJudged) {
    LiveEngineHarness live(btc);
    live.transportUp(1);
    EXPECT_EQ(live.frame(snapshot(0)), 'A');
    auto ack = fixtures::coinbaseSubscriptionAck({btc}); ack["sequence_num"] = 1;
    EXPECT_EQ(live.frame(ack.dump()), 'A');
    EXPECT_EQ(live.frame(heartbeat(2)), 'A');
    EXPECT_EQ(live.frame(trade(3)), 'A');
    EXPECT_EQ(live.frame(heartbeat(5)), 'g');
    EXPECT_EQ(live.closes(), 1);
}

// --- THE acceptance check on real recorded connections -----------------------
// SENTINEL_SEQUENCE_REAL_ROOT names a RAWL2 root (a read-only copy of recorded
// hours). Every direct (v1) connection that starts in it, first frames in
// recorded order from its transport-up, goes through the live engine and
// through JournalFeed. Skipped when unset (CI has no recorded data).
struct Connection { std::string product; std::string file; std::vector<sentinel::capture::Record> records; };
std::vector<Connection> realConnections(const std::filesystem::path& root, size_t frames) {
    std::vector<Connection> out;
    for (const auto& dir : std::filesystem::directory_iterator(root)) {
        if (!dir.is_directory()) continue;
        const auto product = dir.path().filename().string();
        sentinel::roller::JournalReader reader(root, product);
        sentinel::roller::JournalRecord r;
        Connection* open = nullptr;
        while (reader.next(r)) {
            if (r.version != 1) { open = nullptr; continue; }
            if (r.record.kind == K::TransportUp) {
                out.push_back({product, r.pos.run, {r.record}});
                open = &out.back();
                continue;
            }
            if (!open || r.gapBefore || r.record.connection != open->records.front().connection) { open = nullptr; continue; }
            if (r.record.kind != K::Frame) { open = nullptr; continue; }
            open->records.push_back(r.record);
            if (open->records.size() > frames) open = nullptr;
        }
    }
    return out;
}
// JournalFeed's decision for each frame, read from its own validator.
std::string replayCodes(const Connection& c) {
    sentinel::roller::JournalFeed feed(c.product);
    std::string codes;
    uint64_t pos = 0;
    for (const auto& record : c.records) {
        const auto before = feed.continuity().state();
        std::array<uint64_t, LiveEngineHarness::Continuity::ReasonCount> rejected{};
        for (size_t i = 0; i < rejected.size(); ++i) rejected[i] = feed.continuity().rejected(Reason(i));
        const auto unanchored = feed.continuity().unanchoredStarts();
        sentinel::roller::JournalRecord in;
        in.record = record; in.pos = {c.product, c.file, 0, uint32_t(pos++)};
        feed.apply(in);
        if (record.kind != K::Frame) continue;
        char code = 'A';
        for (size_t i = 0; i < rejected.size(); ++i)
            if (feed.continuity().rejected(Reason(i)) != rejected[i]) code = LiveEngineHarness::rejectCode(Reason(i));
        if (feed.continuity().unanchoredStarts() != unanchored) code = 'U';
        else if (code == 'A' && before.sawConnectionStart && feed.continuity().state().predecessor &&
                 *feed.continuity().state().predecessor != 0) code = 'B';
        codes += code;
    }
    return codes;
}
TEST(EngineSequenceRealJournal, RecordedConnectionStartsNeverRejectOrReconnect) {
    const char* rootEnv = std::getenv("SENTINEL_SEQUENCE_REAL_ROOT");
    if (!rootEnv || !*rootEnv) GTEST_SKIP() << "SENTINEL_SEQUENCE_REAL_ROOT is not set";
    const auto connections = realConnections(rootEnv, 500);
    ASSERT_FALSE(connections.empty());
    std::map<std::string, size_t> perProduct;
    std::map<std::string, size_t> firstChannels;
    size_t frames = 0;
    double validatorNs = 0;
    size_t validatorFrames = 0;
    for (const auto& c : connections) {
        SCOPED_TRACE(c.product + " " + c.file + " conn=" + std::to_string(c.records.front().connection));
        if (c.records.size() < 2) continue; // an empty connection decides nothing
        ++perProduct[c.product];
        frames += c.records.size() - 1;
        firstChannels[json::parse(c.records[1].payload).value("channel", "?") + "@" +
                      json::parse(c.records[1].payload).value("sequence_num", json()).dump()]++;
        std::string head;
        for (size_t i = 1; i < std::min<size_t>(c.records.size(), 5); ++i) {
            const auto j = json::parse(c.records[i].payload);
            head += " " + j.value("channel", "?") + "@" + j.value("sequence_num", json()).dump();
        }
        std::cout << "REAL_JOURNAL connection product=" << c.product << " run=" << c.file
                  << " conn=" << c.records.front().connection << " up_system_ns=" << c.records.front().time.systemNs
                  << " frames=" << c.records.size() - 1 << " first:" << head << '\n';
        LiveEngineHarness live(c.product);
        const auto liveCodes = live.feed(c.records);
        EXPECT_EQ(live.rejects, 0);
        EXPECT_EQ(live.unanchored, 0);
        EXPECT_EQ(live.kept, 0);
        EXPECT_EQ(live.closes(), 0) << "no reconnect request";
        EXPECT_GE(live.snapshots, 1);
        EXPECT_TRUE(live.valid) << "book valid after the snapshot";
        EXPECT_EQ(liveCodes.size(), c.records.size() - 1);
        EXPECT_EQ(liveCodes, replayCodes(c)) << "live decision == JournalFeed decision, frame by frame";
        EXPECT_EQ(liveCodes, std::string(liveCodes.size(), 'A'));
        // Per-frame cost of the validator call itself on real frames.
        LiveEngineHarness::Continuity v;
        v.connectionStart();
        std::vector<json> parsed;
        for (size_t i = 1; i < c.records.size(); ++i) parsed.push_back(json::parse(c.records[i].payload));
        const auto t0 = std::chrono::steady_clock::now();
        for (const auto& j : parsed)
            v.frame(LiveEngineHarness::Continuity::Field::of(j), LiveEngineHarness::Continuity::kindOf(j, c.product),
                    LiveEngineHarness::Continuity::Stream::Direct);
        validatorNs += std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count();
        validatorFrames += parsed.size();
    }
    std::cout << "REAL_JOURNAL connections=" << std::accumulate(perProduct.begin(), perProduct.end(), size_t{0},
                     [](size_t n, const auto& p) { return n + p.second; })
              << " frames=" << frames << " products=" << perProduct.size() << '\n';
    for (const auto& [p, n] : perProduct) std::cout << "REAL_JOURNAL product=" << p << " connections=" << n << '\n';
    for (const auto& [ch, n] : firstChannels) std::cout << "REAL_JOURNAL first_frame=" << ch << " connections=" << n << '\n';
    std::cout << "REAL_JOURNAL validator_ns_per_frame=" << (validatorFrames ? validatorNs / double(validatorFrames) : 0) << '\n';
    EXPECT_EQ(perProduct.size(), 7u);
}

sentinel::capture::Record rec(K kind, int64_t i, uint64_t connection, std::string payload = "{}") {
    return {kind, {1'797'000'000'000'000'000LL + i * 1'000'000'000LL, (i + 1) * 1'000'000'000LL}, connection, std::move(payload)};
}
// Beast can complete reads already queued before its posted close lands: the
// frames reach the engine after it requested the reconnect, and capture records
// them. Live judges and counts them like replay (one continuing, one gap, one
// continuing after the re-anchor), delivers nothing and asks for no second
// reconnect. A frame after the transport-down is still the old connection's
// (no connectionStart() before the next transport-up), as in the journal.
TEST(EngineSequence, FramesReadWhileClosingAreJudgedLikeReplayAndDeliverNothing) {
    LiveEngineHarness live(btc);
    Connection c{btc, "run", {}};
    std::string codes;
    int64_t t = 0;
    const auto frame = [&](const std::string& payload, uint64_t connection) {
        c.records.push_back(rec(K::Frame, ++t, connection, payload));
        if (const auto code = live.frame(payload)) codes += code;
    };
    c.records.push_back(rec(K::TransportUp, ++t, 1));
    live.transportUp(1);
    frame(snapshot(0), 1);
    frame(update(1), 1);
    ASSERT_TRUE(live.valid);
    live.requestResnapshot();
    ASSERT_TRUE(live.closing());
    c.records.push_back(rec(K::ResyncRequested, ++t, 1, R"({"product":"BTC-USD","reason":"consumer resnapshot"})"));
    const auto delivered = live.trace;
    const auto trades = live.trades;
    frame(trade(2, "91"), 1);   // continuing
    frame(update(5), 1);        // gap
    frame(heartbeat(6), 1);     // continues the re-anchored predecessor
    EXPECT_EQ(live.trace, delivered + '!') << "closing frames deliver nothing";
    EXPECT_EQ(live.trades, trades);
    EXPECT_EQ(live.closes(), 1) << "no second reconnect request";
    c.records.push_back(rec(K::TransportDown, ++t, 1));
    live.transportDown();
    frame(heartbeat(7), 1);     // read after the down, before the next up
    EXPECT_FALSE(live.valid);
    c.records.push_back(rec(K::TransportUp, ++t, 2));
    live.transportUp(2);
    frame(snapshot(0), 2);
    EXPECT_TRUE(live.valid);
    EXPECT_EQ(codes, "AAAgAAA");
    EXPECT_EQ(codes, replayCodes(c)) << "live decision == JournalFeed decision, frame by frame";
    const auto stats = live.stats();
    EXPECT_EQ(stats.sequenceRejects[size_t(Reason::Gap)], 1u);
    EXPECT_EQ(stats.sequenceFrames, 7u);
}
} // namespace
