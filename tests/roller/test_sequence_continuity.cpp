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
#include "../marketdata/fixtures/coinbase_messages.hpp"
#include <QTemporaryDir>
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
// z non-zero start, g gap, d duplicate, r regression, G receipt gap, M receipt mismatch.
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
    case Reason::NonZeroStart: return 'z';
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
    {'o', Reason::OutOfDomain}, {'z', Reason::NonZeroStart}, {'g', Reason::Gap}, {'d', Reason::Duplicate},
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
        {"start5", {event('S', 5, 10), event('U', 6, 20)}, "zA", "!"},
        {"control5", {event('H', 5, 10), event('S', 6, 20)}, "zA", "!S"},
        {"missingS", {event('S', nullptr, 10), event('U', 0, 20)}, "mA", "!"},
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
        {"reset5", {s, u, down, up2, event('S', 5, 50, 2)}, "AAz", "SU/!"},
        // Entries without a transport-up fail whole-run completeness on their own.
        {"midstream", {event('S', 10, 10), event('U', 11, 20)}, "BA", "SU", false, false, true},
        {"midMax", {event('S', INT64_MAX, 10)}, "o", "!", false, false, true},
        {"midUpdate", {event('U', 10, 10), event('S', 11, 20)}, "BA", "S", false, false, true},
        {"foreign1", {s, event('F', 1, 15), event('U', 2, 20)}, "AAa", "SU", true, true},
        {"foreign0", {event('F', 0, 5), event('S', 1, 10), event('U', 2, 15)}, "AAa", "SU", true, true},
        // The legacy writer also marks the book invalid; the receipt is the sequence reject.
        {"v2lost1", {s, event('F', 2, 15), event('U', 3, 20)}, "AaAG", "S!", false, true},
        {"trade5", {event('T', 5, 10), event('S', 6, 20)}, "zA", "!S"},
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
        {"unanchoredStart", {event('S', 5, 10), down, up2, event('S', 7, 50, 2), event('U', 8, 55, 2)}, "zUA", "!/SU"},
        {"nonZeroThenZero", {event('S', 5, 10), down, up2, event('S', 0, 50, 2), event('U', 1, 55, 2)}, "zAA", "!/SU"},
        {"unanchoredOncePerIncident", {event('S', 5, 10), down, up2, event('S', 7, 50, 2), down2, up3,
            event('S', 9, 80, 3)}, "zUz", "!/S/!"},
        {"unanchoredAcrossEmptyConnection", {event('S', 5, 10), down, up2, down2, up3, event('S', 7, 80, 3)},
            "zU", "!//S"},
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

TEST(SequenceContinuityAnchor, ImportRightAfterTransportUpStillRequiresZero) {
    Fed before;
    before(record(K::TransportUp, 1));
    const auto state = before.feed.exportState();
    EXPECT_TRUE(state.at("continuity").at("sawConnectionStart").get<bool>());
    Fed five(state);
    five(event('S', 5, 10));
    EXPECT_EQ(five.trace, "!");
    EXPECT_EQ(five.feed.continuity().rejected(Reason::NonZeroStart), 1u);
    Fed zero(state);
    zero(event('S', 0, 10));
    EXPECT_EQ(zero.trace, "S");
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

TEST(SequenceContinuityAnchor, ImportKeepsTheRejectedStartForTheNextConnection) {
    Fed before;
    before(record(K::TransportUp, 1));
    before(event('S', 5, 10));
    before(record(K::TransportDown, 20));
    before(record(K::TransportUp, 30, "{}", 2));
    Fed after(before.feed.exportState());
    after(event('S', 7, 40, 2));
    EXPECT_EQ(after.trace, "S");
    EXPECT_EQ(after.feed.continuity().unanchoredStarts(), 1u);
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

// The temporary bridge for Coinbase feed state version 1 accepts a proven
// healthy direct stream only.
TEST(SequenceContinuityAnchor, LegacyStateConvertsOnlyForAHealthyDirectStream) {
    const json old = {{"version", 1}, {"product", btc}, {"run", "run"}, {"connection", 3},
                      {"lastLocal", day}, {"sequence", 41}, {"anchored", true}};
    const auto converted = JournalFeed::upgradeCoinbaseV1State(old, false);
    Fed fed;
    fed(event('S', 0, 10));
    auto expected = fed.feed.exportState();
    expected["run"] = "run"; expected["connection"] = 3; expected["lastLocal"] = day;
    expected["continuity"]["predecessor"] = 41;
    EXPECT_EQ(converted, expected);
    JournalFeed imported(btc);
    ASSERT_NO_THROW(imported.importState(converted));
    auto unanchored = old; unanchored["anchored"] = false;
    EXPECT_TRUE(JournalFeed::upgradeCoinbaseV1State(unanchored, false).at("continuity").at("needsSnapshot").get<bool>());
    const auto refused = [&](json state, bool routed) {
        EXPECT_THROW(JournalFeed::upgradeCoinbaseV1State(state, routed), std::runtime_error) << state.dump();
    };
    refused(old, true);
    auto noPredecessor = old; noPredecessor["sequence"] = nullptr; refused(noPredecessor, false);
    auto outside = old; outside["sequence"] = max53 + 1; refused(outside, false);
    auto negative = old; negative["sequence"] = -1; refused(negative, false);
    auto extra = old; extra["venue"] = "kalshi"; refused(extra, false);
    auto newer = old; newer["version"] = 2; refused(newer, false);
    auto badAnchored = old; badAnchored["anchored"] = 1; refused(badAnchored, false);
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

TEST(SequenceContinuityAnchor, RollRestoresAConvertedDirectAnchorLikeTheContinuousRoll) {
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
    ASSERT_TRUE(d.contains("anchorBoundaryMs")) << d;
    EXPECT_FALSE(d.contains("anchorRejection")) << d;
    EXPECT_EQ(hmc2Files(o.outputRoot), hmc2Files(full.outputRoot));
    // Anchors written after the restore are version 3 only; older sidecars stay
    // as written and convert again if they are ever used.
    size_t newer = 0;
    for (const auto& e : fs::recursive_directory_iterator(o.outputRoot / btc / "anchors")) {
        if (e.path().extension() != ".anchor") continue;
        const auto a = AnchorStore::load(e.path());
        if (a.boundaryMs <= d.at("anchorBoundaryMs").get<int64_t>()) continue;
        ++newer;
        EXPECT_EQ(json::from_cbor(a.feed.bytes).at("feed").at("version"), 3) << e.path();
    }
    EXPECT_GT(newer, 0u);
}

TEST(SequenceContinuityAnchor, RollRefusesAConvertedRoutedAnchor) {
    QTemporaryDir temp;
    ASSERT_TRUE(temp.isValid());
    const fs::path root(temp.path().toStdString());
    write(root / "raw", quarterJournal(), true);
    RollOptions o{root / "raw", root / "resumed", btc, day, day + 24 * hour};
    o.productWriterLease = true;
    o.nextRecord = [n = 0](JournalReader& r, JournalRecord& j) mutable { return ++n <= 40 && r.next(j); };
    roll(o);
    downgradeAnchors(o.outputRoot);
    o.nextRecord = {};
    const auto resumed = roll(o);
    const auto& d = resumed.at("days")[0];
    EXPECT_FALSE(d.contains("anchorBoundaryMs")) << d;
    EXPECT_NE(d.value("anchorRejection", "").find("legacy feed state refused: routed stream"), std::string::npos) << d;
}

// A cold day roll that starts at a snapshot selected before day start makes
// the decisions continuous replay makes (review finding 5).
TEST(SequenceContinuityRoll, ColdStartSnapshotSelectionMatchesContinuousReplay) {
    const auto rollDay = [](const fs::path& raw, const fs::path& out, uint64_t* unanchored) {
        RollOptions o{raw, out, btc, day, day + 24 * hour};
        o.writeAnchors = o.useAnchors = false;
        o.productWriterLease = true;
        o.onFeed = [unanchored](JournalFeed& f) {
            f.onSnapshot = [unanchored, &f, next = std::move(f.onSnapshot)](int64_t e, int64_t l, std::vector<recording::Level> v) {
                *unanchored = f.continuity().unanchoredStarts();
                next(e, l, std::move(v));
            };
        };
        roll(o);
        return recording::Hmc2Store::readRange(out, btc, "deep", minute, day, day + 3 * minute);
    };
    const auto continuous = [](const fs::path& raw) {
        JournalReader reader(raw, btc);
        JournalFeed feed(btc);
        JournalRecord r;
        std::string trace;
        feed.onSnapshot = [&](auto&&...) { trace += 'S'; };
        feed.onUpdates = [&](auto&&...) { trace += 'U'; };
        while (reader.next(r)) feed.apply(r);
        return std::pair(trace, feed.continuity().unanchoredStarts());
    };
    {
        SCOPED_TRACE("TransportUp, S5, U6 at the day boundary, after an earlier valid connection");
        QTemporaryDir temp;
        ASSERT_TRUE(temp.isValid());
        const fs::path root(temp.path().toStdString());
        write(root / "raw", {record(K::CaptureStarted, -6 * minute, "{}", 0), record(K::TransportUp, -6 * minute + 1),
            event('S', 0, -5 * minute), event('U', 1, -4 * minute), record(K::TransportDown, -3 * minute),
            record(K::TransportUp, -2 * minute, "{}", 2), event('S', 5, -minute, 2), event('U', 6, -30000, 2),
            event('H', 7, 30000, 2), event('H', 8, 2 * minute + 2000, 2), record(K::CaptureStopped, 2 * minute + 3000, "{}", 2)},
            false);
        EXPECT_EQ(continuous(root / "raw").first, "SU"); // nothing after S5
        uint64_t unanchored = 0;
        EXPECT_TRUE(rollDay(root / "raw", root / "out", &unanchored).empty());
    }
    {
        SCOPED_TRACE("the second non-zero start keeps its flag through a cold start");
        QTemporaryDir temp;
        ASSERT_TRUE(temp.isValid());
        const fs::path root(temp.path().toStdString());
        write(root / "raw", {record(K::CaptureStarted, -6 * minute, "{}", 0), record(K::TransportUp, -6 * minute + 1),
            event('S', 5, -5 * minute), record(K::TransportDown, -3 * minute), record(K::TransportUp, -2 * minute, "{}", 2),
            event('S', 7, -minute, 2), event('U', 8, 30000, 2), event('H', 9, 2 * minute + 2000, 2),
            record(K::CaptureStopped, 2 * minute + 3000, "{}", 2)}, false);
        EXPECT_EQ(continuous(root / "raw"), std::pair(std::string("SU"), uint64_t(1)));
        uint64_t unanchored = 0;
        const auto rows = rollDay(root / "raw", root / "out", &unanchored);
        ASSERT_FALSE(rows.empty());
        EXPECT_EQ(rows.front().observedMs, 60000u);
        EXPECT_EQ(unanchored, 1u);
    }
}

// The decision reaches durable output: a rejected frame ends observation at
// its receive time, so the minute's coverage and bid TWAP change with it.
TEST(SequenceContinuityRoll, RejectsStopObservationInHmc2) {
    struct Case { const char* name; json first, seq, next; size_t rows; uint32_t observed; double bid; bool verified; };
    const Case cases[] = {
        {"normal", 0, 1, 2, 1, 60000, 3.5, true},
        {"first5", 5, 6, 7, 0, 0, 0, false},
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
