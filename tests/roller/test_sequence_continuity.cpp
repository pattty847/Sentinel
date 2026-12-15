// One Coinbase sequence decision for every consumer. Each table row is written
// as a real RAWL2 journal and read back by the bare validator, by JournalFeed
// (journal replay) and by the capture verifier; all three must report the same
// decision for every frame and receipt. The live engine adopts the validator in
// a later landing; its column is the disabled pending test at the end.
#include "marketdata/SequenceContinuity.hpp"
#include "roller/Roller.hpp"
#include "capture/CaptureVerifier.hpp"
#include "capture/CaptureRouting.hpp"
#include "legacy_v2_fixture.hpp"
#include "roller/AnchorStore.hpp"
#include "AnchorResumeCheck.hpp"
#include "../marketdata/fixtures/coinbase_messages.hpp"
#include <QTemporaryDir>
#include <QtGlobal>
#include <fstream>
#include <gtest/gtest.h>

namespace {
namespace cap = sentinel::capture;
namespace fs = std::filesystem;
using namespace sentinel::roller;
using sentinel::marketdata::SequenceContinuity;
using Reason = SequenceContinuity::Reason;
using Field = SequenceContinuity::Field;
using nlohmann::json;
using K = cap::Kind;
constexpr auto btc = "BTC-USD";
constexpr int64_t day = 1798761600000LL, minute = 60000, hour = 60 * minute;
constexpr uint64_t max53 = SequenceContinuity::MaxSequence;

json meta(std::string product = btc) {
    return {{"tool_version", "test"}, {"product_metadata", {{"product_id", product},
        {"quote_increment", "0.01"}, {"base_increment", "0.00000001"}}}};
}
cap::Record record(K kind, int64_t ms, std::string body = "{}", uint64_t conn = 1) {
    return {kind, {(day + ms) * 1000000, (ms + hour + 1) * 1000000}, conn, std::move(body)}; // steady stays positive before day
}
// S snapshot, U update, H heartbeat, T trade (BTC); F snapshot of ETH-USD.
// A null sequence removes the field.
cap::Record event(char type, json seq, int64_t ms, uint64_t conn = 1) {
    auto frame = fixtures::coinbaseL2Snapshot(type == 'F' ? "ETH-USD" : btc, {{99, 2}}, {{101, 3}});
    if (type == 'U') frame = fixtures::coinbaseL2Update(btc, {{"bid", 99, 5}});
    if (type == 'H') frame = {{"channel", "heartbeats"}, {"events", json::array()}};
    if (type == 'T') {
        frame = fixtures::coinbaseTrade(btc, 100, 1, "BUY", std::to_string(1000 + ms));
        frame["events"] = json::array({{{"type", "update"}, {"trades", frame["trades"]}}});
        frame.erase("trades");
    }
    frame.erase("timestamp"); // replay uses receive time
    if (!seq.is_null()) frame["sequence_num"] = seq;
    else frame.erase("sequence_num");
    return record(K::Frame, ms, frame.dump(), conn);
}
void write(const fs::path& dir, const std::vector<cap::Record>& records, bool routed) {
    cap::WriterConfig c;
    c.root = QString::fromStdString(dir.string());
    c.symbol = btc;
    if (routed) {
        auto other = c;
        other.symbol = "ETH-USD";
        cap::writeLegacyV2({{c, meta()}, {other, meta(other.symbol)}}, records);
    } else {
        cap::Writer w(c, meta());
        for (const auto& r : records) w.append(r);
        w.close();
    }
}

// One character per decision: A accept, B baseline, U unanchored baseline,
// a accepted receipt; rejects m missing, x malformed, o out of domain,
// g gap, d duplicate, r regression, G receipt gap, M receipt mismatch.
char code(const SequenceContinuity::Result& d, bool receipt) {
    if (!d.rejected()) {
        if (receipt) return 'a';
        if (d.unanchoredStart) return 'U';
        return d.decision == SequenceContinuity::Decision::AcceptBaseline ? 'B' : 'A';
    }
    switch (d.reason) {
    case Reason::Missing: return 'm';
    case Reason::Malformed: return 'x';
    case Reason::OutOfDomain: return 'o';
    case Reason::Gap: return 'g';
    case Reason::Duplicate: return 'd';
    case Reason::Regression: return 'r';
    case Reason::ReceiptGap: return 'G';
    case Reason::ReceiptMismatch: return 'M';
    case Reason::None: break;
    }
    return '?';
}
const std::pair<char, Reason> rejectCodes[] = {{'m', Reason::Missing}, {'x', Reason::Malformed},
    {'o', Reason::OutOfDomain}, {'g', Reason::Gap}, {'d', Reason::Duplicate},
    {'r', Reason::Regression}, {'G', Reason::ReceiptGap}, {'M', Reason::ReceiptMismatch}};

// The bare validator over the stored BTC stream. A journal opened at its first
// record is an entry with no known predecessor (the default state).
std::string decide(const fs::path& root) {
    JournalReader reader(root, btc);
    JournalRecord r;
    SequenceContinuity v;
    std::string out;
    while (reader.next(r)) {
        const auto stream = r.version == 2 ? SequenceContinuity::Stream::Routed : SequenceContinuity::Stream::Direct;
        if (r.record.kind == K::TransportUp) v.connectionStart();
        else if (r.record.kind == K::Frame) {
            const auto j = json::parse(r.record.payload, nullptr, false);
            out += code(v.frame(Field::of(j), SequenceContinuity::kindOf(j, btc), stream), false);
        } else if (r.record.kind == K::FrameReference) {
            const auto j = json::parse(r.record.payload);
            out += code(v.receipt({j.at("first_seq"), j.at("last_seq"), j.at("count"), j.at("sequence_gaps")}), true);
        }
    }
    return out;
}
struct Replayed { std::string trace; std::array<uint64_t, SequenceContinuity::ReasonCount> rejects{}; uint64_t unanchored = 0; };
// JournalFeed callbacks: S U T delivered, / reconnect, ! a sequence reject.
Replayed replay(const fs::path& root) {
    JournalReader reader(root, btc);
    JournalRecord r;
    JournalFeed feed(btc);
    Replayed out;
    uint64_t seen = 0;
    feed.onSnapshot = [&](auto&&...) { out.trace += 'S'; };
    feed.onUpdates = [&](auto&&...) { out.trace += 'U'; };
    feed.onTrade = [&](auto&&...) { out.trace += 'T'; };
    feed.onInvalid = [&](auto, const auto&) {
        if (feed.continuity().rejectedTotal() > seen) { seen = feed.continuity().rejectedTotal(); out.trace += '!'; }
    };
    while (reader.next(r)) {
        if (r.record.kind == K::TransportUp && r.record.connection > 1) out.trace += '/';
        feed.apply(r);
    }
    for (size_t i = 0; i < out.rejects.size(); ++i) out.rejects[i] = feed.continuity().rejected(Reason(i));
    out.unanchored = feed.continuity().unanchoredStarts();
    return out;
}
// Checks one written journal against the expected decisions and replay trace,
// and makes every consumer agree on each reason count.
void agree(const fs::path& root, const QString& verifyPath, const std::string& decisions,
           const std::string& journal, bool verified) {
    EXPECT_EQ(decide(root), decisions);
    const auto replayed = replay(root);
    EXPECT_EQ(replayed.trace, journal);
    const auto report = cap::verify(verifyPath);
    const auto& product = report.json.at("products").at(btc);
    EXPECT_EQ(report.ok, verified) << product.at("details");
    // Book delivery agrees too: every L2 event the verifier replays on a valid
    // book is one that replay delivered.
    EXPECT_EQ(product.at("replayed_l2_events").get<uint64_t>(),
              uint64_t(std::count_if(journal.begin(), journal.end(), [](char c) { return c == 'S' || c == 'U'; })));
    for (const auto& [letter, reason] : rejectCodes) {
        const auto expected = uint64_t(std::count(decisions.begin(), decisions.end(), letter));
        EXPECT_EQ(replayed.rejects[size_t(reason)], expected) << SequenceContinuity::name(reason);
        EXPECT_EQ(product.at("sequence_rejects").at(SequenceContinuity::name(reason)).get<uint64_t>(), expected)
            << SequenceContinuity::name(reason);
    }
    const auto unanchored = uint64_t(std::count(decisions.begin(), decisions.end(), 'U'));
    EXPECT_EQ(replayed.unanchored, unanchored);
    EXPECT_EQ(product.at("unanchored_starts").get<uint64_t>(), unanchored);
}

struct Row {
    std::string name;
    std::vector<cap::Record> records;
    std::string decisions, journal;
    bool verified = false, routed = false, middle = false;
};
std::vector<Row> table() {
    const auto s = event('S', 0, 10), u = event('U', 1, 20);
    const auto down = record(K::TransportDown, 30), up2 = record(K::TransportUp, 40, "{}", 2);
    const auto down2 = record(K::TransportDown, 60, "{}", 2), up3 = record(K::TransportUp, 70, "{}", 3);
    // The 21 rows of the 2026-12-13 differential audit, then the rows the
    // contract adds (strict repair, domain edges, unanchored start).
    return {
        {"start0", {s, u}, "AA", "SU", true},
        // No state survives a transport-up: a first snapshot is the baseline
        // whatever its number; any other first frame withholds the book.
        {"start5", {event('S', 5, 10), event('U', 6, 20)}, "BA", "SU", true},
        {"control5", {event('H', 5, 10), event('S', 6, 20)}, "UA", "S", true},
        {"update5", {event('U', 5, 10), event('S', 6, 20), event('U', 7, 30)}, "UAA", "SU"},
        {"missingS", {event('S', nullptr, 10), event('U', 0, 20)}, "mU", "!"},
        {"missingU", {s, event('U', nullptr, 15), u}, "AmA", "S!"},
        {"stringU", {s, event('U', "1", 15), u}, "AxA", "S!"},
        {"negative", {s, event('U', -1, 15)}, "Ao", "S!"},
        {"maxInt", {event('S', INT64_MAX, 10)}, "o", "!"},
        {"gapSnapshot", {s, event('S', 2, 20), event('U', 3, 30)}, "AgA", "S!"},
        {"gap", {s, event('U', 2, 20)}, "Ag", "S!"},
        {"duplicate", {s, event('U', 0, 20)}, "Ad", "S!"},
        {"backwards", {s, u, event('U', 0, 30)}, "AAr", "SU!"},
        {"freshSnapshot", {s, event('U', 2, 20), event('U', 3, 30), event('S', 4, 40), event('U', 5, 50)}, "AgAAA", "S!SU"},
        {"reset0", {s, u, down, up2, event('S', 0, 50, 2)}, "AAA", "SU/S", true},
        {"reset5", {s, u, down, up2, event('S', 5, 50, 2)}, "AAB", "SU/S", true},
        // Entries without a transport-up fail whole-run completeness on their own.
        {"midstream", {event('S', 10, 10), event('U', 11, 20)}, "BA", "SU", false, false, true},
        {"midMax", {event('S', INT64_MAX, 10)}, "o", "!", false, false, true},
        {"midUpdate", {event('U', 10, 10), event('S', 11, 20)}, "BA", "S", false, false, true},
        {"foreign1", {s, event('F', 1, 15), event('U', 2, 20)}, "AAa", "SU", true, true},
        {"foreign0", {event('F', 0, 5), event('S', 1, 10), event('U', 2, 15)}, "AAa", "SU", true, true},
        // The legacy writer also marks the book invalid; the receipt is the sequence reject.
        {"v2lost1", {s, event('F', 2, 15), event('U', 3, 20)}, "AaAG", "S!", false, true},
        {"trade5", {event('T', 5, 10), event('S', 6, 20)}, "UA", "TS", true},
        {"tradeGap", {s, event('T', 2, 20)}, "Ag", "S!"},
        // Trades are events, not book state: a sequence-valid trade after a reject is delivered.
        {"tradeAfterReject", {s, event('U', 2, 20), event('T', 3, 30), event('S', 4, 40)}, "AgAA", "S!TS"},
        {"snapshotContinuesAReject", {s, event('U', 2, 20), event('S', 3, 30), event('U', 4, 40)}, "AgAA", "S!SU"},
        {"snapshotWithAGap", {s, event('U', 1, 20), event('S', 3, 30), event('U', 4, 40)}, "AAgA", "SU!"},
        {"continuousResnapshot", {s, u, event('S', 2, 30), event('U', 3, 40)}, "AAAA", "SUSU", true},
        {"tradeThenSnapshot", {s, event('T', 1, 15), event('S', 2, 20)}, "AAA", "STS", true},
        {"mid2pow53", {event('S', max53, 10)}, "B", "S", false, false, true},
        {"mid2pow53plus1", {event('S', max53 + 1, 10)}, "o", "!", false, false, true},
        {"pastMaxAfterBaseline", {event('S', max53, 10), event('U', max53 + 1, 20)}, "Bo", "S!", false, false, true},
        {"nonZeroStartsEachConnection", {event('S', 5, 10), down, up2, event('S', 7, 50, 2), event('U', 8, 55, 2)},
            "BBA", "S/SU", true},
        {"nonZeroThenZero", {event('S', 5, 10), down, up2, event('S', 0, 50, 2), event('U', 1, 55, 2)}, "BAA", "S/SU", true},
        {"threeNonZeroStarts", {event('S', 5, 10), down, up2, event('S', 7, 50, 2), down2, up3,
            event('S', 9, 80, 3)}, "BBB", "S/S/S", true},
        {"acrossAnEmptyConnection", {event('U', 5, 10), down, up2, down2, up3, event('S', 7, 80, 3)},
            "UB", "//S"},
    };
}

TEST(SequenceContinuityTable, EveryConsumerAgreesOnEveryRow) {
    for (auto row : table()) {
        SCOPED_TRACE(row.name);
        QTemporaryDir temp;
        ASSERT_TRUE(temp.isValid());
        const fs::path root(temp.path().toStdString());
        if (!row.middle) row.records.insert(row.records.begin(), {record(K::CaptureStarted, 0, "{}", 0), record(K::TransportUp, 1)});
        row.records.push_back(record(K::CaptureStopped, 1000, "{}", row.records.back().connection));
        write(root, row.records, row.routed);
        agree(root, temp.path(), row.decisions, row.journal, row.verified);
    }
}

// Product-only v2 streams without the legacy writer's own invalidation marker:
// the receipts alone must catch a hole between receipts and one inside one.
TEST(SequenceContinuityTable, RoutedReceiptGapsBetweenAndWithinReceipts) {
    for (const bool within : {false, true}) {
        SCOPED_TRACE(within ? "within" : "between");
        QTemporaryDir temp;
        ASSERT_TRUE(temp.isValid());
        cap::WriterConfig cfg;
        cfg.root = temp.path();
        auto m = meta();
        const std::vector<std::string> products{btc, "ETH-USD"};
        m["connection_products"] = products;
        m["routing"] = cap::RoutingId;
        m["run_id"] = "2ee5fec7-869d-4d94-8065-b7447ba1fc12";
        m["run_started_system_ns"] = day * 1000000;
        auto w = cap::LegacyV2FixtureWriter::make(cfg, m);
        w->append(record(K::CaptureStarted, 0, "{}", 0));
        w->append(record(K::TransportUp, 1));
        const auto group = [&](std::vector<cap::Record> batch) {
            cap::RoutingBatch receipt;
            for (auto& r : batch) {
                w->append(r);
                receipt.add(r, cap::frameReceipt(r.payload, products));
            }
            w->append({K::FrameReference, receipt.last, 1, receipt.receipt(btc).dump()});
        };
        if (within) group({event('S', 0, 10), event('U', 2, 20)});
        else { group({event('S', 0, 10)}); group({event('U', 2, 20)}); }
        group({event('U', 3, 30)});
        w->append(record(K::CaptureStopped, 40));
        w->close();
        agree(temp.path().toStdString(), temp.path() + "/BTC-USD", within ? "AAGAa" : "AaAGAa", "SU!", false);
    }
}

// Landing B moves MarketDataCoreEngine onto the validator. Until then this
// pending column must not pass: enable it there, feeding each row's frames
// through FakeWsTransport, and expect the live callbacks to match "journal".
TEST(SequenceContinuityTable, DISABLED_LiveEngineColumnPendingLandingB) {
    FAIL() << "live ingest has not adopted SequenceContinuity yet (landing B)";
}

TEST(SequenceContinuity, DomainIsZeroTo2Pow53) {
    EXPECT_EQ(Field::of(json::object()).type, Field::Type::Absent);
    EXPECT_EQ(Field::of({{"sequence_num", nullptr}}).type, Field::Type::Absent);
    EXPECT_EQ(Field::of({{"sequence_num", "1"}}).type, Field::Type::NotInteger);
    EXPECT_EQ(Field::of({{"sequence_num", 1.0}}).type, Field::Type::NotInteger);
    EXPECT_EQ(Field::of({{"sequence_num", true}}).type, Field::Type::NotInteger);
    EXPECT_EQ(Field::of(json::array()).type, Field::Type::NotInteger);
    const auto decide = [](Field f) {
        SequenceContinuity v;
        return v.frame(f, SequenceContinuity::FrameKind::Snapshot, SequenceContinuity::Stream::Direct);
    };
    EXPECT_EQ(decide(Field::integer(0)).decision, SequenceContinuity::Decision::AcceptBaseline);
    EXPECT_EQ(decide(Field::integer(max53)).decision, SequenceContinuity::Decision::AcceptBaseline);
    EXPECT_EQ(decide(Field::integer(max53 + 1)).reason, Reason::OutOfDomain);
    EXPECT_EQ(decide(Field::signedInteger(INT64_MAX)).reason, Reason::OutOfDomain);
    EXPECT_EQ(decide(Field::of({{"sequence_num", INT64_MAX}})).reason, Reason::OutOfDomain);
    EXPECT_EQ(decide(Field::of({{"sequence_num", UINT64_MAX}})).reason, Reason::OutOfDomain);
    EXPECT_EQ(decide(Field::of({{"sequence_num", -1}})).reason, Reason::OutOfDomain);
    EXPECT_EQ(decide(Field::of({{"sequence_num", INT64_MIN}})).reason, Reason::OutOfDomain);
    EXPECT_EQ(decide(Field::absent()).reason, Reason::Missing);
    EXPECT_EQ(decide(Field::notInteger()).reason, Reason::Malformed);
}

TEST(SequenceContinuity, RejectSetsNeedsSnapshotAndCountsOncePerReason) {
    using SC = SequenceContinuity;
    SC v;
    v.connectionStart();
    EXPECT_TRUE(v.needsSnapshot());
    EXPECT_FALSE(v.frame(Field::integer(0), SC::FrameKind::Snapshot, SC::Stream::Direct).rejected());
    EXPECT_FALSE(v.needsSnapshot());
    EXPECT_EQ(v.frame(Field::integer(3), SC::FrameKind::Other, SC::Stream::Direct).reason, Reason::Gap);
    EXPECT_TRUE(v.needsSnapshot());
    EXPECT_EQ(v.frame(Field::absent(), SC::FrameKind::Other, SC::Stream::Direct).reason, Reason::Missing);
    // The predecessor is the rejected 3: an update continuing it is accepted
    // without restoring the book, a snapshot continuing it restores it.
    EXPECT_FALSE(v.frame(Field::integer(4), SC::FrameKind::Other, SC::Stream::Direct).rejected());
    EXPECT_TRUE(v.needsSnapshot());
    EXPECT_FALSE(v.frame(Field::integer(5), SC::FrameKind::Snapshot, SC::Stream::Direct).rejected());
    EXPECT_FALSE(v.needsSnapshot());
    EXPECT_EQ(v.frame(Field::integer(9), SC::FrameKind::Snapshot, SC::Stream::Direct).reason, Reason::Gap);
    EXPECT_TRUE(v.needsSnapshot()); // a snapshot repairs nothing by itself
    EXPECT_EQ(v.rejected(Reason::Gap), 2u);
    EXPECT_EQ(v.rejected(Reason::Missing), 1u);
    EXPECT_EQ(v.rejectedTotal(), 3u);
}

TEST(SequenceContinuity, RoutedStreamsSkipForwardInsideReceipts) {
    using SC = SequenceContinuity;
    const auto routed = [](SC& v, uint64_t s) { return v.frame(Field::integer(s), SC::FrameKind::Other, SC::Stream::Routed); };
    SC v;
    v.connectionStart();
    // "First is 0" is not applied to a routed product stream.
    EXPECT_EQ(v.frame(Field::integer(3), SC::FrameKind::Snapshot, SC::Stream::Routed).decision, SC::Decision::Accept);
    EXPECT_FALSE(routed(v, 7).rejected());
    EXPECT_FALSE(v.receipt({0, 7, 8, 0}).rejected());
    EXPECT_EQ(routed(v, 7).reason, Reason::Duplicate);
    EXPECT_EQ(routed(v, 5).reason, Reason::Regression);
    EXPECT_FALSE(routed(v, 9).rejected());
    EXPECT_EQ(v.receipt({8, 8, 1, 0}).reason, Reason::ReceiptMismatch); // frame 9 lies outside
    EXPECT_EQ(v.receipt({9, 10, 3, 0}).reason, Reason::ReceiptMismatch);  // count
    EXPECT_EQ(v.receipt({13, 13, 1, 0}).reason, Reason::ReceiptGap);      // 11 and 12 never covered
    EXPECT_EQ(v.receipt({14, 15, 2, 1}).reason, Reason::ReceiptGap);      // reported gap
    EXPECT_FALSE(v.receipt({16, 16, 1, 0}).rejected());
    SC entry; // a mid-stream entry takes its first receipt as the baseline
    EXPECT_FALSE(entry.receipt({40, 41, 2, 0}).rejected());
    EXPECT_EQ(entry.receipt({43, 43, 1, 0}).reason, Reason::ReceiptGap);
}

TEST(SequenceContinuity, RestoreRejectsImpossibleStates) {
    using State = SequenceContinuity::State;
    SequenceContinuity v;
    const auto bad = [&](State s) { EXPECT_THROW(v.restore(s), std::invalid_argument); };
    State s;
    s.predecessor = max53 + 1; bad(s);
    s = {}; s.sawConnectionStart = true; s.predecessor = 0; bad(s);
    s = {}; s.predecessor = 9; s.batchFirst = 5; bad(s);
    s = {}; s.predecessor = 9; s.batchFirst = 6; s.batchLast = 5; bad(s);
    s = {}; s.predecessor = 9; s.batchFirst = 5; s.batchLast = 9; s.nextReceipt = 0; s.needsSnapshot = false;
    EXPECT_NO_THROW(v.restore(s));
    EXPECT_EQ(v.state(), s);
}

// Anchor import carries the whole validator state: the feed after import makes
// exactly the decisions an uninterrupted feed makes.
struct Fed {
    JournalFeed feed{btc};
    std::string trace;
    uint64_t seen = 0;
    Fed() { attach(); }
    explicit Fed(const json& state) { feed.importState(state); attach(); }
    void attach() {
        feed.onSnapshot = [this](auto&&...) { trace += 'S'; };
        feed.onUpdates = [this](auto&&...) { trace += 'U'; };
        feed.onInvalid = [this](auto, const auto&) {
            if (feed.continuity().rejectedTotal() > seen) { seen = feed.continuity().rejectedTotal(); trace += '!'; }
        };
    }
    void operator()(cap::Record r, bool gap = false, int version = 1) { feed.apply({r, {btc, "run", 0, 0}, {}, gap, version}); }
};

TEST(SequenceContinuityAnchor, ImportPreservesPredecessorAcrossTheBoundary) {
    Fed before;
    before(event('S', 10, 10));
    const auto state = before.feed.exportState();
    EXPECT_EQ(state.at("version"), 3);
    EXPECT_EQ(state.at("continuity").at("predecessor"), 10);
    Fed after(state);
    EXPECT_EQ(after.feed.exportState(), state);
    after(event('U', 11, 20));
    after(event('U', 13, 30));
    after(event('U', 14, 40));
    after(event('S', 15, 50));
    after(event('U', 30, 60), true); // journal gap: an entry without a predecessor
    after(event('S', 31, 70));
    EXPECT_EQ(after.trace, "U!SS");
}

TEST(SequenceContinuityAnchor, ImportRightAfterTransportUpKeepsTheStartPending) {
    Fed before;
    before(record(K::TransportUp, 1));
    const auto state = before.feed.exportState();
    EXPECT_TRUE(state.at("continuity").at("sawConnectionStart").get<bool>());
    Fed snapshot(state);
    snapshot(event('S', 5, 10));
    snapshot(event('U', 6, 20));
    EXPECT_EQ(snapshot.trace, "SU"); // the connection's first snapshot is its baseline
    Fed update(state);
    update(event('U', 5, 10));
    update(event('S', 6, 20));
    EXPECT_EQ(update.trace, "S"); // the book waits for a snapshot
    EXPECT_EQ(update.feed.continuity().unanchoredStarts(), 1u);
}

TEST(SequenceContinuityAnchor, ImportAfterARejectKeepsTheReanchoredPredecessor) {
    Fed before;
    before(event('S', 0, 10));
    before(event('U', 2, 20));
    const auto state = before.feed.exportState();
    EXPECT_TRUE(state.at("continuity").at("needsSnapshot").get<bool>());
    Fed after(state);
    EXPECT_EQ(after.feed.continuity().state().predecessor, std::optional<uint64_t>(2));
    EXPECT_TRUE(after.feed.continuity().needsSnapshot());
    after(event('U', 3, 30));
    after(event('S', 5, 40));
    after(event('U', 6, 50));
    after(event('S', 7, 60));
    after(event('U', 8, 70));
    EXPECT_EQ(after.trace, "!SU");
}

// Owner decision round 3: nothing the validator knows survives a transport-up.
TEST(SequenceContinuity, ATransportUpForgetsEverything) {
    using SC = SequenceContinuity;
    for (const auto stream : {SC::Stream::Direct, SC::Stream::Routed}) {
        SC v;
        v.connectionStart();
        (void)v.frame(Field::integer(0), SC::FrameKind::Snapshot, stream);
        (void)v.frame(Field::integer(9), SC::FrameKind::Other, stream); // gap or skip
        (void)v.receipt({0, 3, 4, 0});
        v.connectionStart();
        SC::State fresh;
        fresh.sawConnectionStart = true;
        EXPECT_EQ(v.state(), fresh);
    }
}

TEST(SequenceContinuityAnchor, ImportKeepsTheRoutedBatchAwaitingItsReceipt) {
    Fed before;
    before(record(K::TransportUp, 1), false, 2);
    before(event('S', 3, 10), false, 2);
    Fed after(before.feed.exportState());
    after(record(K::FrameReference, 20, R"({"first_seq":0,"last_seq":2,"count":3,"sequence_gaps":0})"), false, 2);
    EXPECT_EQ(after.trace, "!");
    EXPECT_EQ(after.feed.continuity().rejected(Reason::ReceiptMismatch), 1u);
}

TEST(SequenceContinuityAnchor, OldAndImpossibleStatesAreCacheMisses) {
    Fed fed;
    fed(event('S', 0, 10));
    auto state = fed.feed.exportState();
    JournalFeed target(btc);
    auto old = state;
    old["version"] = 1; old.erase("continuity"); old["sequence"] = 0;
    EXPECT_THROW(target.importState(old), std::runtime_error);
    auto contradictory = state;
    contradictory["continuity"]["needsSnapshot"] = true;
    EXPECT_THROW(target.importState(contradictory), std::runtime_error);
    auto outside = state;
    outside["continuity"]["predecessor"] = max53 + 1;
    EXPECT_THROW(target.importState(outside), std::runtime_error);
    EXPECT_NO_THROW(target.importState(state));
}

TEST(SequenceContinuity, RoutedBatchKeepsItsExtremaAcrossARejectedRegression) {
    using SC = SequenceContinuity;
    const auto routed = [](SC& v, uint64_t s) { return v.frame(Field::integer(s), SC::FrameKind::Other, SC::Stream::Routed); };
    SC v;
    v.connectionStart();
    EXPECT_FALSE(routed(v, 10).rejected());
    EXPECT_EQ(routed(v, 5).reason, Reason::Regression);
    EXPECT_FALSE(routed(v, 6).rejected());
    EXPECT_EQ(v.state().batchFirst, std::optional<uint64_t>(6));
    EXPECT_EQ(v.state().batchLast, std::optional<uint64_t>(10));
    SC restored;
    ASSERT_NO_THROW(restored.restore(v.state()));
    auto narrow = restored;
    EXPECT_EQ(narrow.receipt({0, 9, 10, 0}).reason, Reason::ReceiptMismatch); // frame 10 lies outside
    EXPECT_FALSE(restored.receipt({0, 10, 11, 0}).rejected());
}

TEST(SequenceContinuity, ReceiptStateExistsOnlyOnRoutedStreams) {
    using SC = SequenceContinuity;
    SC direct;
    direct.connectionStart();
    EXPECT_FALSE(direct.frame(Field::integer(0), SC::FrameKind::Snapshot, SC::Stream::Direct).rejected());
    EXPECT_FALSE(direct.state().nextReceipt);
    SC routed; // a receipt before any product frame after a start must still begin at 0
    routed.connectionStart();
    EXPECT_EQ(routed.receipt({3, 4, 2, 0}).reason, Reason::ReceiptGap);
    SC fresh;
    fresh.connectionStart();
    EXPECT_FALSE(fresh.receipt({0, 4, 5, 0}).rejected());
}

namespace {
// Rewrites every Coinbase anchor under root to feed state version 1, as the
// binary before version 3 wrote it.
void downgradeAnchors(const fs::path& out) {
    for (const auto& e : fs::recursive_directory_iterator(out / btc / "anchors")) {
        if (e.path().extension() != ".anchor") continue;
        auto a = AnchorStore::load(e.path());
        auto state = json::from_cbor(a.feed.bytes);
        const auto feed = state.at("feed");
        state["feed"] = {{"version", 1}, {"product", feed.at("product")}, {"run", feed.at("run")},
            {"connection", feed.at("connection")}, {"lastLocal", feed.at("lastLocal")},
            {"sequence", feed.at("continuity").at("predecessor")}, {"anchored", feed.at("anchored")}};
        a.feed.bytes = json::to_cbor(state);
        fs::remove(e.path());
        AnchorStore::write(out, a);
    }
}
std::map<std::string, std::string> hmc2Files(const fs::path& root) {
    std::map<std::string, std::string> out;
    if (!fs::exists(root)) return out;
    for (const auto& e : fs::recursive_directory_iterator(root)) {
        if (e.path().extension() != ".hmc2") continue;
        std::ifstream in(e.path(), std::ios::binary);
        out[fs::relative(e.path(), root).string()] = {std::istreambuf_iterator<char>(in), {}};
    }
    return out;
}
std::vector<cap::Record> quarterJournal() {
    std::vector<cap::Record> r{record(K::CaptureStarted, 0, "{}", 0), record(K::TransportUp, 1), event('S', 0, minute)};
    for (int t = 1; t <= 80; ++t) r.push_back(event(t % 4 ? 'H' : 'U', t, minute + t * 30000));
    r.push_back(record(K::CaptureStopped, minute + 81 * 30000));
    return r;
}
}

// Owner rule (no backward compatibility): an anchor whose Coinbase feed state
// predates version 3 is a cache miss like any unusable anchor; the day replays
// cold and still produces the continuous output.
TEST(SequenceContinuityAnchor, RollTreatsAVersion1AnchorAsACacheMiss) {
    QTemporaryDir temp;
    ASSERT_TRUE(temp.isValid());
    const fs::path root(temp.path().toStdString());
    write(root / "raw", quarterJournal(), false);
    RollOptions full{root / "raw", root / "full", btc, day, day + 24 * hour};
    full.productWriterLease = true;
    roll(full);
    RollOptions o{root / "raw", root / "resumed", btc, day, day + 24 * hour};
    o.productWriterLease = true;
    o.nextRecord = [n = 0](JournalReader& r, JournalRecord& j) mutable { return ++n <= 36 && r.next(j); };
    roll(o);
    downgradeAnchors(o.outputRoot);
    o.nextRecord = {};
    const auto resumed = roll(o);
    const auto& d = resumed.at("days")[0];
    EXPECT_FALSE(d.contains("anchorBoundaryMs")) << d;
    EXPECT_NE(d.value("anchorRejection", "").find("feed anchor version/product mismatch"), std::string::npos) << d;
    EXPECT_EQ(hmc2Files(o.outputRoot), hmc2Files(full.outputRoot));
}

// The byte gate checks tip anchors by resuming from each one with production
// code. It must pass a clean continuous roll and fail both review mutations:
// a corrupt envelope, and a well-formed state that remembers a rejected start.
TEST(SequenceContinuityAnchor, GateResumesFromEachAnchorAndCatchesBadOnes) {
    QTemporaryDir temp;
    ASSERT_TRUE(temp.isValid());
    const fs::path root(temp.path().toStdString());
    write(root / "raw", quarterJournal(), false);
    RollOptions full{root / "raw", root / "full", btc, day, day + 24 * hour};
    full.productWriterLease = true;
    roll(full);
    const auto clean = gate::checkAnchors(root / "raw", root / "full", root / "work", btc, day);
    ASSERT_EQ(clean.size(), 3u); // 0000, 0015, 0030
    for (const auto& c : clean) {
        EXPECT_EQ(c.problem, "") << c.anchor;
        EXPECT_GT(c.rows, 0u) << c.anchor;
    }
    const auto mutated = [&](const char* name, void (*mutate)(const fs::path&)) {
        const auto copy = root / name;
        fs::copy(root / "full", copy, fs::copy_options::recursive);
        mutate(copy / btc / "anchors" / "2027-01-01" / "0015.anchor");
        return gate::checkAnchors(root / "raw", copy, root / (std::string(name) + "-work"), btc, day);
    };
    // The resume before the mutated anchor flags it too; the one after is clean.
    const auto crc = mutated("crc", [](const fs::path& p) { gate::flipLastByte(p); });
    EXPECT_NE(crc[1].problem.find("CRC mismatch"), std::string::npos) << crc[1].problem;
    const auto shifted = mutated("shifted", [](const fs::path& p) { gate::shiftPredecessor(p, 1); });
    EXPECT_EQ(shifted[1].problem.rfind("next anchor differs: 0030.anchor", 0), 0u) << shifted[1].problem;
    // Well-formed but refused by roll() (an old feed state): a fallback roll
    // must not pass for a resume.
    const auto old = mutated("old", [](const fs::path& p) {
        auto a = AnchorStore::load(p);
        auto state = json::from_cbor(a.feed.bytes);
        state["feed"]["version"] = 1;
        a.feed.bytes = json::to_cbor(state);
        fs::remove(p);
        AnchorStore::write(p.parent_path().parent_path().parent_path().parent_path(), a);
    });
    EXPECT_EQ(old[1].problem, "not restored: feed anchor version/product mismatch");
    for (const auto& checks : {crc, shifted, old}) {
        EXPECT_EQ(checks[0].problem, "next anchor differs: 0015.anchor");
        EXPECT_EQ(checks[2].problem, "");
    }
}

// Completeness: a final resume that restores correctly and emits a correct
// prefix but stops early must fail (expected minutes come from the continuous
// roll, and the resume must reach its committed watermark).
TEST(SequenceContinuityAnchor, GateFailsAResumeThatStopsEarly) {
    QTemporaryDir temp;
    ASSERT_TRUE(temp.isValid());
    const fs::path root(temp.path().toStdString());
    write(root / "raw", quarterJournal(), false);
    RollOptions full{root / "raw", root / "full", btc, day, day + 24 * hour};
    full.productWriterLease = true;
    roll(full);
    const auto checks = gate::checkAnchors(root / "raw", root / "full", root / "work", btc, day,
        [](int64_t anchorMs, int64_t receiveMs) { return anchorMs == day + 30 * minute && receiveMs >= day + 35 * minute; });
    ASSERT_EQ(checks.size(), 3u);
    EXPECT_EQ(checks[0].problem, "");
    EXPECT_EQ(checks[1].problem, "");
    EXPECT_EQ(checks[2].problem.rfind("quarter minutes differ", 0), 0u) << checks[2].problem;
}

// The same for the committed watermark: after the last observed minute the
// journal goes on without a book (a reconnect whose first frame is not a
// snapshot), so the continuous roll commits empty minutes. A final resume
// that stops early has every row right but not the watermark.
TEST(SequenceContinuityAnchor, GateFailsAResumeThatStopsBeforeTheWatermark) {
    QTemporaryDir temp;
    ASSERT_TRUE(temp.isValid());
    const fs::path root(temp.path().toStdString());
    auto records = quarterJournal();
    records.pop_back(); // CaptureStopped
    records.push_back(record(K::TransportDown, 42 * minute, "{}", 1));
    records.push_back(record(K::TransportUp, 42 * minute + 1, "{}", 2));
    for (int t = 0; t < 20; ++t) records.push_back(event('H', 100 + t, 42 * minute + 30000 * (t + 1), 2));
    records.push_back(record(K::CaptureStopped, 53 * minute, "{}", 2));
    write(root / "raw", records, false);
    RollOptions full{root / "raw", root / "full", btc, day, day + 24 * hour};
    full.productWriterLease = true;
    roll(full);
    const auto clean = gate::checkAnchors(root / "raw", root / "full", root / "clean", btc, day);
    for (const auto& c : clean) EXPECT_EQ(c.problem, "") << c.anchor;
    const auto checks = gate::checkAnchors(root / "raw", root / "full", root / "work", btc, day,
        [](int64_t anchorMs, int64_t receiveMs) { return anchorMs == day + 45 * minute && receiveMs >= day + 48 * minute; });
    ASSERT_EQ(checks.size(), 4u); // 0000, 0015, 0030, 0045
    EXPECT_EQ(checks[2].problem, "");
    EXPECT_EQ(checks[3].problem.rfind("terminal watermark", 0), 0u) << checks[3].problem;
}

// Cold entry versus continuous replay. The cold side is an ordinary day roll
// without anchors; the continuous side feeds the same journal from its first
// record to the same roll (its own inventory holds only a file opened after the
// day, so there is no cold entry). The entry and the HMC2 bytes must agree.
namespace {
using Segments = std::vector<std::vector<cap::Record>>;
// One run, one file per segment, each sealed explicitly.
void writeSegments(const fs::path& dir, const Segments& segments) {
    cap::WriterConfig c;
    c.root = QString::fromStdString(dir.string());
    c.symbol = btc;
    cap::Writer w(c, meta());
    for (size_t i = 0; i < segments.size(); ++i) {
        if (i) w.sealSegment();
        for (const auto& r : segments[i]) w.append(r);
    }
    w.close();
}
std::vector<JournalPos> positions(const fs::path& raw) {
    JournalReader reader(raw, btc);
    std::vector<JournalPos> out;
    for (JournalRecord r; reader.next(r);) out.push_back(r.pos);
    return out;
}
struct Compared { json cold; std::map<std::string, std::string> coldFiles, continuousFiles; size_t rows = 0; };
Compared coldAndContinuous(const fs::path& root) {
    const auto rollDay = [&](const fs::path& journal, const fs::path& out, std::function<bool(JournalReader&, JournalRecord&)> next) {
        RollOptions o{journal, out, btc, day, day + 24 * hour};
        o.writeAnchors = o.useAnchors = false;
        o.productWriterLease = true;
        o.nextRecord = std::move(next);
        return roll(o).at("days")[0];
    };
    write(root / "later", {record(K::CaptureStarted, 48 * hour, "{}", 0)}, false);
    Compared c;
    c.cold = rollDay(root / "raw", root / "cold", {});
    auto all = std::make_shared<JournalReader>(root / "raw", btc);
    rollDay(root / "later", root / "continuous", [all](JournalReader&, JournalRecord& r) { return all->next(r); });
    c.coldFiles = hmc2Files(root / "cold");
    c.continuousFiles = hmc2Files(root / "continuous");
    c.rows = recording::Hmc2Store::readRange(root / "cold", btc, "deep", minute, day, day + 24 * hour).size();
    return c;
}
// After the entry: heartbeats across midnight, then a clean connection whose
// book gives both sides the same rows from minute 2 on.
std::vector<cap::Record> afterMidnight(uint64_t conn, uint64_t next) {
    return {event('H', next, 30000, conn), event('H', next + 1, 90000, conn), record(K::TransportDown, 100000, "{}", conn),
            record(K::TransportUp, 110000, "{}", conn + 1), event('S', 0, 2 * minute, conn + 1),
            event('U', 1, 2 * minute + 30000, conn + 1), event('H', 2, 4 * minute + 2000, conn + 1),
            event('H', 3, 5 * minute + 2000, conn + 1), record(K::CaptureStopped, 6 * minute, "{}", conn + 1)};
}
}

// Review 2's three sealed segments of one direct run, under the round-3 rule:
// every connection is fresh at its transport-up, so S5, S7 and S9 are each a
// baseline and the book is valid at midnight. Replay starts at S9's own
// transport-up; nothing earlier is read.
TEST(SequenceContinuityColdEntry, ThreeSegmentsReplayFromTheEntrysTransportUp) {
    QTemporaryDir temp;
    ASSERT_TRUE(temp.isValid());
    const fs::path root(temp.path().toStdString());
    auto last = Segments::value_type{record(K::TransportUp, -30 * minute, "{}", 3), event('S', 9, -10000, 3),
                                     event('U', 10, -5000, 3)};
    for (auto r : afterMidnight(3, 11)) last.push_back(r);
    writeSegments(root / "raw", {
        {record(K::CaptureStarted, -50 * minute, "{}", 0), record(K::TransportUp, -50 * minute + 1, "{}", 1),
         event('S', 5, -49 * minute, 1), record(K::TransportDown, -48 * minute, "{}", 1)},
        {record(K::TransportUp, -40 * minute, "{}", 2), event('S', 7, -39 * minute, 2),
         record(K::TransportDown, -38 * minute, "{}", 2)},
        last});
    const auto pos = positions(root / "raw");
    const auto c = coldAndContinuous(root);
    ASSERT_TRUE(c.cold.contains("coldEntry")) << c.cold;
    EXPECT_EQ(c.cold.at("coldEntry").at("from").get<JournalPos>(), pos[7]); // S9's transport-up
    EXPECT_EQ(c.cold.at("coldEntry").at("at").get<JournalPos>(), pos[8]);   // S9
    EXPECT_EQ(c.cold.at("coldEntry").at("files"), 1);
    EXPECT_EQ(c.coldFiles, c.continuousFiles);
    EXPECT_EQ(c.rows, 5u); // minutes 0 and 1 from S9, then 2..4 after the reconnect
}

// A reject earlier in the same connection, in an earlier sealed segment, decides
// the entry snapshot: continuous replay rejects S4, so does the cold entry (it
// replays from the transport-up in the first segment); a fresh start at S4 would
// take it as a baseline.
TEST(SequenceContinuityColdEntry, ARejectInAnEarlierSegmentOfTheConnectionCarriesOver) {
    QTemporaryDir temp;
    ASSERT_TRUE(temp.isValid());
    const fs::path root(temp.path().toStdString());
    auto second = Segments::value_type{event('S', 4, -10000, 1), event('U', 5, -5000, 1)};
    for (auto r : afterMidnight(1, 6)) second.push_back(r);
    writeSegments(root / "raw", {
        {record(K::CaptureStarted, -50 * minute, "{}", 0), record(K::TransportUp, -50 * minute + 1, "{}", 1),
         event('S', 0, -49 * minute, 1), event('U', 2, -48 * minute, 1)}, // a gap: rejected, re-anchored at 2
        second});
    const auto pos = positions(root / "raw");
    const auto c = coldAndContinuous(root);
    ASSERT_TRUE(c.cold.contains("coldEntry")) << c.cold;
    EXPECT_EQ(c.cold.at("coldEntry").at("from").get<JournalPos>(), pos[1]);
    EXPECT_EQ(c.cold.at("coldEntry").at("at").get<JournalPos>(), pos[4]); // S4, a gap after 2
    EXPECT_EQ(c.cold.at("coldEntry").at("files"), 2);
    EXPECT_EQ(c.coldFiles, c.continuousFiles);
    EXPECT_EQ(c.rows, 3u); // no book until the reconnect
}

// A connection whose first frame is not a snapshot withholds the book; its
// later snapshot that skips ahead is a gap, rejected on both sides.
TEST(SequenceContinuityColdEntry, AConnectionWithoutAStartingSnapshotWithholdsTheBook) {
    QTemporaryDir temp;
    ASSERT_TRUE(temp.isValid());
    const fs::path root(temp.path().toStdString());
    auto second = Segments::value_type{record(K::TransportUp, -30 * minute, "{}", 2), event('U', 5, -20 * minute, 2),
                                       event('S', 7, -10000, 2)};
    for (auto r : afterMidnight(2, 8)) second.push_back(r);
    writeSegments(root / "raw", {
        {record(K::CaptureStarted, -50 * minute, "{}", 0), record(K::TransportUp, -50 * minute + 1, "{}", 1),
         event('S', 0, -49 * minute, 1), event('U', 1, -48 * minute, 1), record(K::TransportDown, -47 * minute, "{}", 1)},
        second});
    const auto pos = positions(root / "raw");
    const auto c = coldAndContinuous(root);
    ASSERT_TRUE(c.cold.contains("coldEntry")) << c.cold;
    EXPECT_EQ(c.cold.at("coldEntry").at("from").get<JournalPos>(), pos[5]);
    EXPECT_EQ(c.cold.at("coldEntry").at("at").get<JournalPos>(), pos[7]); // S7
    EXPECT_EQ(c.coldFiles, c.continuousFiles);
    EXPECT_EQ(c.rows, 3u);
}

// Review 2, case 2: a heartbeat with a nested sequence_num key. Replay reads
// the root field (1), so S3 is a gap; the cold entry uses the same parser.
TEST(SequenceContinuityColdEntry, ANestedSequenceKeyIsReadLikeContinuousReplay) {
    QTemporaryDir temp;
    ASSERT_TRUE(temp.isValid());
    const fs::path root(temp.path().toStdString());
    const json nested = {{"channel", "heartbeats"}, {"metadata", {{"sequence_num", 2}}}, {"sequence_num", 1},
                         {"events", json::array()}};
    std::vector<cap::Record> records{record(K::CaptureStarted, -50 * minute, "{}", 0),
        record(K::TransportUp, -50 * minute + 1, "{}", 1), event('S', 0, -49 * minute, 1),
        record(K::Frame, -48 * minute, nested.dump(), 1), event('S', 3, -10000, 1), event('U', 4, -5000, 1)};
    for (auto r : afterMidnight(1, 5)) records.push_back(r);
    writeSegments(root / "raw", {records});
    const auto pos = positions(root / "raw");
    const auto c = coldAndContinuous(root);
    ASSERT_TRUE(c.cold.contains("coldEntry")) << c.cold;
    EXPECT_EQ(c.cold.at("coldEntry").at("from").get<JournalPos>(), pos[1]);
    EXPECT_EQ(c.cold.at("coldEntry").at("at").get<JournalPos>(), pos[4]); // S3
    EXPECT_EQ(c.coldFiles, c.continuousFiles);
    EXPECT_EQ(c.rows, 3u);
}

// Replay before the cold entry point only builds sequence state: nothing is
// delivered, and the trade-id window (seeded separately) is untouched.
TEST(SequenceContinuityColdEntry, PrimingDeliversNothing) {
    JournalFeed feed(btc);
    size_t calls = 0;
    feed.onSnapshot = [&](auto&&...) { ++calls; };
    feed.onUpdates = [&](auto&&...) { ++calls; };
    feed.onTrade = [&](auto&&...) { ++calls; };
    feed.onInvalid = [&](auto&&...) { ++calls; };
    feed.onConnection = [&](auto&&...) { ++calls; };
    feed.onTick = [&](auto&&...) { ++calls; };
    feed.onConnectionChange = [&] { ++calls; };
    const auto at = [](cap::Record r) { return JournalRecord{r, {btc, "run", 0, 0}, {}, false, 1}; };
    feed.prime(at(record(K::TransportUp, 1)));
    feed.prime(at(event('S', 0, 10)));
    feed.prime(at(event('T', 1, 20)));
    feed.prime(at(event('U', 3, 30))); // a gap: rejected without a callback
    EXPECT_EQ(calls, 0u);
    EXPECT_EQ(feed.retainedTradeIds(), 0u);
    EXPECT_EQ(feed.continuity().state().predecessor, std::optional<uint64_t>(3));
    EXPECT_TRUE(feed.continuity().needsSnapshot());
    feed.apply(at(event('S', 4, 40)));
    EXPECT_EQ(calls, 2u); // the snapshot and its tick
}

// Review 3 minor 5: cancelled while priming, the roll neither seeds trade ids
// nor replays (a trade consumer is installed, so seeding would otherwise run).
TEST(SequenceContinuityColdEntry, CancelledPrimingNeitherSeedsNorReplays) {
    QTemporaryDir temp;
    ASSERT_TRUE(temp.isValid());
    const fs::path root(temp.path().toStdString());
    std::vector<cap::Record> records{record(K::CaptureStarted, -50 * minute, "{}", 0),
        record(K::TransportUp, -50 * minute + 1, "{}", 1), event('S', 0, -49 * minute, 1), event('T', 1, -48 * minute, 1),
        event('H', 2, -47 * minute, 1), event('S', 3, -10000, 1)};
    for (auto r : afterMidnight(1, 4)) records.push_back(r);
    writeSegments(root / "raw", {records});
    for (const bool cancel : {false, true}) {
        SCOPED_TRACE(cancel);
        RollOptions o{root / "raw", root / (cancel ? "cancelled" : "plain"), btc, day, day + 24 * hour};
        o.writeAnchors = o.useAnchors = false;
        o.productWriterLease = true;
        o.onFeed = [](JournalFeed& f) { f.onTrade = [](const Trade&) {}; };
        int steps = 0;
        o.beforePrimeRecordForTest = [&] { ++steps; };
        o.cancelled = [&] { return cancel && steps >= 2; };
        const auto report = roll(o);
        const auto& d = report.at("days")[0];
        ASSERT_TRUE(d.contains("coldEntry")) << d;
        EXPECT_EQ(d.at("coldEntry").at("reached").get<bool>(), !cancel);
        if (cancel) {
            EXPECT_EQ(report.at("tradeSeedDecodedRecords"), 0) << report;
            EXPECT_EQ(report.at("records"), 0) << report;
        } else {
            EXPECT_GT(report.at("tradeSeedDecodedRecords").get<uint64_t>(), 0u) << report;
            EXPECT_GT(report.at("records").get<uint64_t>(), 0u) << report;
        }
    }
}

// Review 3 minor 4: the entry search applies nothing, so it cannot alert on a
// connection it sees out of context, and it reads only one record of a later
// file without processing its payload (here a malformed invalidation marker
// that replay itself would refuse).
TEST(SequenceContinuityColdEntry, TheEntrySearchIsSilentAndAppliesNothing) {
    QTemporaryDir temp;
    ASSERT_TRUE(temp.isValid());
    const fs::path root(temp.path().toStdString());
    writeSegments(root / "raw", {
        {record(K::CaptureStarted, -50 * minute, "{}", 0), record(K::TransportUp, -50 * minute + 1, "{}", 1),
         event('U', 5, -49 * minute, 1), record(K::TransportDown, -48 * minute, "{}", 1)},
        {record(K::TransportUp, -30 * minute, "{}", 2), event('U', 7, -20 * minute, 2), event('S', 8, -10000, 2)},
        {record(K::BookInvalidated, -5000, "not json", 2), event('H', 9, 30000, 2)}});
    const auto pos = positions(root / "raw");
    const JournalReader catalog(root / "raw", btc);
    static std::vector<std::string> logged;
    logged.clear();
    const auto previous = qInstallMessageHandler([](QtMsgType, const QMessageLogContext&, const QString& m) {
        logged.push_back(m.toStdString());
    });
    std::optional<JournalFeed::Entry> entry;
    EXPECT_NO_THROW(entry = JournalFeed::coldEntry(catalog, day));
    qInstallMessageHandler(previous);
    EXPECT_EQ(logged, std::vector<std::string>{});
    ASSERT_TRUE(entry);
    EXPECT_EQ(entry->from, pos[4]);
    EXPECT_EQ(entry->at, pos[6]);
    EXPECT_GT(entry->probeDecodedRecords, 0u);
}

// A transport-up forgets everything even when the connection id does not
// change, so it is a replay origin by itself.
TEST(SequenceContinuityColdEntry, ATransportUpOnTheSameConnectionIdIsAnOrigin) {
    QTemporaryDir temp;
    ASSERT_TRUE(temp.isValid());
    const fs::path root(temp.path().toStdString());
    std::vector<cap::Record> records{record(K::CaptureStarted, -50 * minute, "{}", 0),
        record(K::TransportUp, -50 * minute + 1, "{}", 1), event('S', 0, -49 * minute, 1), event('U', 1, -48 * minute, 1),
        record(K::TransportUp, -30 * minute, "{}", 1), event('S', 5, -10000, 1), event('U', 6, -5000, 1)};
    for (auto r : afterMidnight(1, 7)) records.push_back(r);
    writeSegments(root / "raw", {records});
    const auto pos = positions(root / "raw");
    const auto c = coldAndContinuous(root);
    ASSERT_TRUE(c.cold.contains("coldEntry")) << c.cold;
    EXPECT_EQ(c.cold.at("coldEntry").at("from").get<JournalPos>(), pos[4]);
    EXPECT_EQ(c.cold.at("coldEntry").at("at").get<JournalPos>(), pos[5]);
    EXPECT_EQ(c.coldFiles, c.continuousFiles);
    EXPECT_EQ(c.rows, 5u);
}

// A connection change without a transport-up is a journal boundary: continuous
// replay forgets everything there, so replay starts at that record and no
// earlier connection is replayed.
TEST(SequenceContinuityColdEntry, ABoundaryRecordIsItsOwnOrigin) {
    QTemporaryDir temp;
    ASSERT_TRUE(temp.isValid());
    const fs::path root(temp.path().toStdString());
    std::vector<cap::Record> records{record(K::CaptureStarted, -50 * minute, "{}", 0),
        record(K::TransportUp, -50 * minute + 1, "{}", 1), event('S', 0, -49 * minute, 1), event('U', 1, -48 * minute, 1),
        event('S', 50, -10000, 2), event('U', 51, -5000, 2)};
    for (auto r : afterMidnight(2, 52)) records.push_back(r);
    writeSegments(root / "raw", {records});
    const auto pos = positions(root / "raw");
    const auto c = coldAndContinuous(root);
    ASSERT_TRUE(c.cold.contains("coldEntry")) << c.cold;
    EXPECT_EQ(c.cold.at("coldEntry").at("from").get<JournalPos>(), pos[4]);
    EXPECT_EQ(c.cold.at("coldEntry").at("at").get<JournalPos>(), pos[4]);
    EXPECT_EQ(c.coldFiles, c.continuousFiles);
    EXPECT_EQ(c.rows, 5u); // minutes 0 and 1 from the baseline, 2..4 after the reconnect
}

// Trade delivery depends only on the connection and the predecessor
// (JournalFeed.hpp): a trade consumer that starts fresh at ANY record s before
// its window delivers exactly continuous replay's trades from every record w on,
// once [s, w) holds an in-domain integer frame, a receipt or a transport-up.
// Exhaustive over every (s, w), on a direct stream with gaps, a missing
// sequence, duplicates, a regression, a non-zero snapshot start and an
// unanchored start, and on a routed stream with foreign skips and a regression.
namespace {
std::vector<JournalRecord> readAll(const fs::path& root) {
    JournalReader reader(root, btc);
    std::vector<JournalRecord> out;
    for (JournalRecord r; reader.next(r);) out.push_back(r);
    return out;
}
// Trade ids each record delivers, fed from record `s` as a fresh consumer does.
std::vector<std::vector<std::string>> deliveredFrom(const std::vector<JournalRecord>& records, size_t s) {
    JournalFeed feed(btc);
    std::vector<std::vector<std::string>> out(records.size());
    size_t at = 0;
    feed.onTrade = [&](const Trade& t) { out[at].push_back(t.trade_id); };
    for (size_t i = s; i < records.size(); ++i) {
        auto r = records[i];
        if (i == s) r.gapBefore = true; // a new reader's first record
        at = i;
        feed.apply(r);
    }
    return out;
}
bool settles(const JournalRecord& r) {
    if (r.record.kind == K::TransportUp || r.record.kind == K::FrameReference) return true;
    if (r.record.kind != K::Frame) return false;
    const auto f = Field::of(json::parse(r.record.payload, nullptr, false));
    return f.type == Field::Type::Integer && !f.negative && f.value <= max53;
}
size_t checkEveryStart(const std::vector<JournalRecord>& records) {
    const auto continuous = deliveredFrom(records, 0);
    size_t compared = 0, trades = 0;
    for (const auto& d : continuous) trades += d.size();
    EXPECT_GE(trades, 4u); // the fixture is not vacuous
    for (size_t s = 1; s < records.size(); ++s) {
        const auto fresh = deliveredFrom(records, s);
        bool settled = false;
        for (size_t w = s + 1; w < records.size(); ++w) {
            settled = settled || settles(records[w - 1]);
            if (!settled) continue;
            for (size_t i = w; i < records.size(); ++i) EXPECT_EQ(fresh[i], continuous[i]) << "s=" << s << " w=" << w << " i=" << i;
            ++compared;
        }
    }
    return compared;
}
}

TEST(SequenceContinuityTradeEntry, EveryStartBeforeTheWindowDeliversTheWindowsTrades) {
    {
        SCOPED_TRACE("direct");
        QTemporaryDir temp;
        ASSERT_TRUE(temp.isValid());
        const fs::path root(temp.path().toStdString());
        const auto down = [](int64_t ms, uint64_t c) { return record(K::TransportDown, ms, "{}", c); };
        const auto up = [](int64_t ms, uint64_t c) { return record(K::TransportUp, ms, "{}", c); };
        write(root, {record(K::CaptureStarted, 0, "{}", 0), up(1, 1), event('S', 0, 10), event('T', 1, 20),
            event('H', 2, 30), event('U', 4, 40), event('T', 5, 50), event('H', nullptr, 60), event('T', 6, 70),
            event('T', 8, 80), event('T', 9, 85), down(90, 1), up(100, 2), event('S', 5, 110, 2), event('T', 6, 120, 2),
            event('U', 7, 130, 2), down(140, 2), up(150, 3), event('T', 9, 160, 3), event('H', 10, 170, 3),
            event('S', 11, 180, 3), event('T', 12, 190, 3), event('T', 12, 200, 3), event('T', 13, 210, 3),
            event('T', 11, 220, 3), event('T', 12, 230, 3), event('H', 13, 240, 3), record(K::CaptureStopped, 250, "{}", 3)},
            false);
        EXPECT_GT(checkEveryStart(readAll(root)), 200u);
    }
    {
        SCOPED_TRACE("routed");
        QTemporaryDir temp;
        ASSERT_TRUE(temp.isValid());
        const fs::path root(temp.path().toStdString());
        write(root, {record(K::CaptureStarted, 0, "{}", 0), record(K::TransportUp, 1), event('S', 0, 10),
            event('F', 1, 15), event('T', 2, 20), event('F', 3, 25), event('T', 4, 30), event('T', 3, 35),
            event('F', 5, 40), event('T', 6, 45), event('U', 7, 50), event('F', 8, 55), event('T', 9, 60),
            record(K::CaptureStopped, 70)}, true);
        EXPECT_GT(checkEveryStart(readAll(root)), 20u);
    }
}

// The decision reaches durable output: a rejected frame ends observation at
// its receive time, so the minute's coverage and bid TWAP change with it.
TEST(SequenceContinuityRoll, RejectsStopObservationInHmc2) {
    struct Case { const char* name; json first, seq, next; size_t rows; uint32_t observed; double bid; bool verified; };
    const Case cases[] = {
        {"normal", 0, 1, 2, 1, 60000, 3.5, true},
        {"first5", 5, 6, 7, 1, 60000, 3.5, true}, // a first snapshot is the baseline at any number
        {"missingU", 0, nullptr, 1, 1, 30000, 2, false},
        {"stringU", 0, "1", 1, 1, 30000, 2, false},
        {"gap", 0, 2, 3, 1, 30000, 2, false},
        {"duplicate", 0, 0, 1, 1, 30000, 2, false},
        {"outOfDomain", 0, INT64_MAX, 1, 1, 30000, 2, false},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(c.name);
        QTemporaryDir temp;
        ASSERT_TRUE(temp.isValid());
        const fs::path root(temp.path().toStdString());
        const auto raw = root / "raw", out = root / "hmc2";
        write(raw, {record(K::CaptureStarted, 0, "{}", 0), record(K::TransportUp, 1),
                    event('S', c.first, minute), event('U', c.seq, minute + 30000),
                    event('H', c.next, 2 * minute + 2000), record(K::CaptureStopped, 2 * minute + 3000)}, false);
        EXPECT_EQ(cap::verify(QString::fromStdString(raw.string())).ok, c.verified);
        RollOptions o{raw, out, btc, day, day + 24 * hour};
        o.writeAnchors = o.useAnchors = false;
        o.productWriterLease = true;
        roll(o);
        const auto rows = recording::Hmc2Store::readRange(out, btc, "deep", minute, day, day + 2 * minute);
        ASSERT_EQ(rows.size(), c.rows);
        if (!c.rows) continue;
        const auto& row = rows.front();
        EXPECT_EQ(row.observedMs, c.observed);
        const auto bid = std::find_if(row.entries.begin(), row.entries.end(), [](const auto& e) { return !e.isAsk; });
        ASSERT_NE(bid, row.entries.end());
        EXPECT_NEAR(recording::decodeSize(bid->twapCode, row.header.sizeScale), c.bid, .01);
    }
}
} // namespace
