#include "servermodel/FlowStore.hpp"
#include "ConfigLoader.hpp"
#include "flow/FlowBarBuilder.hpp"
#include "flow/FlowScales.hpp"
#include "roller/fixtures/FlowJournal.hpp"
#include "roller/JournalFeed.hpp"
#include "roller/JournalReader.hpp"
#include "roller/Roller.hpp"
#include "servermodel/Hmc2Store.hpp"
#include "Crc32.hpp"
#include "FlowLiveTestAccess.hpp"
#include "trading/MarketEventSource.hpp"
#include <gtest/gtest.h>
#include <QTemporaryDir>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QFile>
#include <future>
#include <fstream>
#include <iostream>
#include <bit>
#include <cstdio>
#include <cstring>
#include <mutex>
#if defined(__APPLE__) || defined(__linux__)
#include <sys/stat.h>
#endif


namespace fs = std::filesystem;
namespace flow = sentinel::flow;
using namespace flow_fixture;
using recording::FlowStore;
namespace {
std::mutex seedLogMutex;
std::condition_variable seedLogCv;
std::vector<std::string> *seedLogs = nullptr;
std::string seedFilter;
struct SeedLogs {
    std::vector<std::string> lines;
    QtMessageHandler previous;
    explicit SeedLogs(const char *filter = "Flow startup seed")
        : previous(qInstallMessageHandler([](QtMsgType, const QMessageLogContext&, const QString &message) {
        const auto line = message.toStdString();
        if (line.find("Flow ") == std::string::npos) return;
        std::lock_guard lock(seedLogMutex);
        if (seedLogs && line.find(seedFilter) != std::string::npos) {
            seedLogs->push_back(line);
            seedLogCv.notify_all();
        }
    })) {
        std::lock_guard lock(seedLogMutex);
        seedFilter = filter;
        seedLogs = &lines;
    }
    ~SeedLogs() {
        qInstallMessageHandler(previous);
        std::lock_guard lock(seedLogMutex);
        seedLogs = nullptr;
    }
};
TEST(FlowGrid, FallbackStopsAtNextDayLeadIn) {
    for (const int64_t offset : {24 * Hour + 2000, 24 * Hour + 2001, 3 * 24 * Hour}) {
        SCOPED_TRACE(offset);
        QTemporaryDir temp; const fs::path base = temp.path().toStdString();
        const auto raw = base / "raw", hmc = base / "hmc";
        fs::create_directory(raw); fs::create_directory(hmc);
        Journal journal(raw, "ETH-USD", "0.00000001", "2999", "3001");
        journal.trades(1000, {trade(100, "first", 3000, "BUY", "ETH-USD")});
        if (offset > 24 * Hour + 2001) journal.heartbeat(24 * Hour + 2001);
        journal.snapshot(offset); journal.close();
        FlowStore::Options o; o.root = base / "fld"; o.journalRoot = raw; o.hmc2Root = hmc;
        o.symbols = {"ETH-USD"}; o.hourThrough = [](const std::string&) { return Epoch + 2 * Hour; };
        size_t records = 0;
        o.afterRecordForTest = [&](std::stop_token) { ++records; };
        FlowStore store(o); const auto archive = store.archive("ETH-USD"); ASSERT_TRUE(archive.catalog);
        if (offset == 24 * Hour + 2000) {
            EXPECT_EQ(store.gridFor("ETH-USD", Epoch, *archive.catalog).scales.rowTickUnits, 20);
            EXPECT_EQ(records, 2u);
        } else {
            EXPECT_THROW(store.gridFor("ETH-USD", Epoch, *archive.catalog), std::runtime_error);
            EXPECT_EQ(records, 1u); // neither the out-of-window record nor the later snapshot is applied
        }
    }
}

TEST(FlowGrid, FallbackEqualsRecorderForEveryFixtureDay) {
    QTemporaryDir temp; const fs::path base = temp.path().toStdString();
    const auto raw = base / "raw", hmc = base / "hmc";
    fs::create_directory(raw); fs::create_directory(hmc);
    struct Product { const char *symbol, *bid, *ask, *quote; };
    const Product products[] = {{"BTC-USD", "99999", "100001", "0.01"},
        {"ETH-USD", "2999", "3001", "0.01"}, {"SOL-USD", "149", "151", "0.01"},
        {"AVAX-USD", "29", "31", "0.01"}, {"DOGE-USD", "0.19", "0.21", "0.00001"},
        {"FARTCOIN-USD", "0.99", "1.01", "0.0001"}, {"PEPE-USD", "0.000009", "0.000011", "0.00000001"}};
    size_t compared = 0;
    for (const auto &p : products) {
        Journal journal(raw, p.symbol, "0.00000001", p.bid, p.ask, p.quote);
        for (int d = 0; d < 2; ++d) {
            const auto offset = d * 24 * Hour;
            if (std::string(p.symbol) == "ETH-USD") {
                journal.bid = d ? "5999" : "2999"; journal.ask = d ? "6001" : "3001";
            }
            journal.snapshot(offset - 2 * Hour);
            journal.heartbeat(offset - Minute); // newest pre-midnight segment has no snapshot
            journal.trades(offset + 1000, {trade(offset + 100, "day" + std::to_string(d), std::stod(p.bid), "BUY", p.symbol)});
            if (std::string(p.symbol) == "ETH-USD") {
                journal.bid = d ? "19999" : "9999"; journal.ask = d ? "20001" : "10001";
                journal.reconnect(offset + 2000); // first in-day snapshot crosses a tick rung
            }
            journal.heartbeat(offset + 2 * Minute);
        }
        journal.close();
        sentinel::roller::JournalReader catalog(raw, p.symbol);
        std::stop_source cancelled; cancelled.request_stop();
        EXPECT_THROW(sentinel::roller::JournalFeed::coldEntry(catalog, Epoch, [&] { return cancelled.get_token().stop_requested(); }), std::runtime_error);
        for (int d = 0; d < 2; ++d) {
            const auto day = Epoch + d * 24 * Hour;
            sentinel::roller::RollOptions roll{raw, hmc, p.symbol, day, day + Minute};
            sentinel::roller::roll(roll);
            const auto fallback = FlowStore::journalGridFor(p.symbol, day, catalog);
            recording::Hmc2Reader reader(hmc); recording::ReadControl control;
            std::optional<recording::Hmc2Header> header;
            reader.visit(p.symbol, "near", Minute, day, day + Minute,
                [&](const auto &r) { header = r.header; }, control);
            ASSERT_TRUE(header) << p.symbol << ' ' << day;
            if (std::string(p.symbol) == "ETH-USD") {
                // Midnight uses the last pre-day snapshot, not the reconnect's
                // first in-day snapshot; both days deliberately differ.
                EXPECT_EQ(fallback.scales.rowTickUnits, d ? 50 : 20);
                EXPECT_NE(fallback.scales.rowTickUnits, d ? 200 : 100);
            }
            EXPECT_EQ(fallback.scales.rowTickUnits, header->rowTickUnits);
            EXPECT_EQ(fallback.scales.priceScale, header->priceScale);
            EXPECT_EQ(fallback.sizeFloor, header->sizeScale.floor); ++compared;
        }
    }
    EXPECT_EQ(compared, 14u);
}

// Review 3 major 1: the journal grid fallback enters like the roller. S3 is a
// gap the roller rejects; the roller's grid comes from S4, across a tick rung
// (mid 3499 vs 3501 with a 0.01 quote increment), and so must the fallback's.
TEST(FlowGrid, FallbackGridComesFromTheSnapshotTheRollerAccepts) {
    QTemporaryDir temp; const fs::path base = temp.path().toStdString();
    const auto raw = base / "raw", hmc = base / "hmc";
    fs::create_directory(raw); fs::create_directory(hmc);
    {
        Journal journal(raw, "ETH-USD", "0.00000001", "3498", "3500");
        journal.append(-2 * Hour, sentinel::capture::Kind::TransportUp, "{}");
        journal.snapshot(-2 * Hour);             // S0
        journal.heartbeat(-Hour);                // H1
        journal.sequence = 3;
        journal.snapshot(-Minute);               // S3: a gap, rejected
        journal.bid = "3500"; journal.ask = "3502";
        journal.snapshot(Minute);                // S4 continues 3 and repairs the book
        journal.heartbeat(3 * Minute);
        journal.close();
    }
    sentinel::roller::RollOptions roll{raw, hmc, "ETH-USD", Epoch, Epoch + 2 * Minute};
    sentinel::roller::roll(roll);
    recording::Hmc2Reader reader(hmc); recording::ReadControl control;
    std::optional<recording::Hmc2Header> header;
    reader.visit("ETH-USD", "near", Minute, Epoch, Epoch + 2 * Minute, [&](const auto &r) { header = r.header; }, control);
    ASSERT_TRUE(header);
    EXPECT_EQ(header->rowTickUnits, 50); // $0.50 near tick, from S4
    const sentinel::roller::JournalReader catalog(raw, "ETH-USD");
    const auto fallback = FlowStore::journalGridFor("ETH-USD", Epoch, catalog);
    EXPECT_EQ(fallback.scales.rowTickUnits, header->rowTickUnits);
    EXPECT_EQ(fallback.scales.priceScale, header->priceScale);
}

class FlowStoreTest : public testing::Test {
  protected:
    QTemporaryDir temp;
    fs::path base = temp.path().toStdString(), journal = base / "journal", hmc2 = base / "hmc2", root = base / "flow";
    int64_t through = Epoch + 2 * Hour;
    void SetUp() override {
        ASSERT_TRUE(temp.isValid());
        fs::create_directory(journal);
        fs::create_directory(hmc2);
    }
    FlowStore::Options options() {
        FlowStore::Options o;
        o.root = root;
        o.hmc2Root = hmc2;
        o.journalRoot = journal;
        o.symbols = {"BTC-USD"};
        o.nowMs = [] { return Epoch + 2 * Hour; };
        o.hourThrough = [this](const std::string &) { return through; };
        return o;
    }
    void fixture() {
        Journal j(journal);
        j.snapshot(0);
        j.trades(1000, {trade(800, "1", 100000)});
        j.heartbeat(1500); // every sequence number must be parsed
        j.trades(Minute + 200, {trade(Minute + 100, "2", 100002, "SELL")});
        j.reconnect(2 * Minute);
        j.trades(2 * Minute + 100, {trade(800, "1", 100000), trade(2 * Minute, "3", 100003)}, true);
        j.trades(Hour + 500, {trade(Hour - 100, "4", 100004), trade(Hour + 100, "5", 100005)});
        j.heartbeat(2 * Hour + Minute + 1);
        j.close();
    }
    FlowStore::Options completeSymbols(int days = 1) {
        through = Epoch + days * 24 * Hour;
        auto o = options();
        o.symbols = {"AAA-USD", "BTC-USD"};
        o.nowMs = [this] { return through + Hour; };
        o.lowerPriority = false;
        for (const auto &symbol : o.symbols) {
            Journal j(journal, symbol);
            j.snapshot(0);
            for (int hour = 0; hour < days * 24; ++hour) {
                if (hour && hour % 24 == 0) j.snapshot(hour * Hour);
                j.trades(hour * Hour + 1000, {trade(hour * Hour + 800, std::to_string(hour),
                                                   100000, "BUY", symbol)});
            }
            j.heartbeat(days * 24 * Hour + Minute + 1);
            j.close();
        }
        FlowStore original(o);
        EXPECT_EQ(original.runPass().built, uint64_t(days * 48));
        // Startup tests deliberately block in AAA's newest fallback replay,
        // before the builder can visit BTC. Keep BTC and all completed bars.
        fs::remove(original.filePath("AAA-USD", through - 24 * Hour).string() + ".grid");
        return o;
    }
    fs::path firstJournal() {
        sentinel::roller::JournalReader reader(journal, "BTC-USD");
        return reader.files().front().path;
    }
    void changeFingerprint() {
        const auto path = firstJournal();
        fs::last_write_time(path, fs::last_write_time(path) + std::chrono::seconds(2));
    }
    void recordedGrid(const std::string &symbol, double priceScale, int64_t tickUnits, double midpoint,
                      uint64_t configHash = 42, int64_t bucketRel = 0) {
        recording::Hmc2Store store(hmc2);
        recording::Hmc2Record record;
        record.header = {symbol, "near", Minute, priceScale, tickUnits, {}, configHash};
        record.bucketStartMs = Epoch + bucketRel;
        record.observedMs = Minute;
        record.bidRowLo = record.askRowLo = 0;
        record.bidRowHi = record.askRowHi = 100;
        record.midOpen = record.midClose = record.midMin = record.midMax = midpoint;
        record.entries = {{9, false, recording::encodeSize(2), recording::encodeSize(4)},
                          {9, true, recording::encodeSize(3), recording::encodeSize(6)}};
        ASSERT_TRUE(store.append(record));
    }
    QByteArray bytes(const fs::path &p) {
        QFile f(QString::fromStdString(p.string()));
        if (!f.open(QIODevice::ReadOnly))
            return {};
        return f.readAll();
    }
    void addInventoryFiles(int count) {
        const auto templateBytes = bytes(firstJournal());
        ASSERT_GT(templateBytes.size(), 16);
        uint32_t headerLength = 0;
        for (unsigned i = 0; i < 4; ++i)
            headerLength |= uint32_t(uint8_t(templateBytes[8 + i])) << (8 * i);
        const auto original = nlohmann::json::parse(templateBytes.mid(16, headerLength).toStdString());
        const auto inventoryDir = journal / "BTC-USD" / "inventory";
        fs::create_directories(inventoryDir);
        for (int i = 0; i < count; ++i) {
            auto header = original;
            auto run = header.at("run_id").get<std::string>();
            char suffix[9];
            std::snprintf(suffix, sizeof suffix, "%08x", i + 1);
            run.replace(run.size() - 8, 8, suffix);
            header["run_id"] = run;
            header["opened_system_ns"] = (Epoch + 7 * 86'400'000LL) * 1'000'000;
            header["run_started_system_ns"] = (Epoch + 7 * 86'400'000LL) * 1'000'000;
            const auto encoded = header.dump();
            ASSERT_EQ(encoded.size(), headerLength);
            auto content = templateBytes;
            std::memcpy(content.data() + 16, encoded.data(), encoded.size());
            const auto crc = sentinel::crc32(encoded.data(), encoded.size());
            for (unsigned j = 0; j < 4; ++j)
                content[12 + j] = char(crc >> (8 * j));
            QFile file(QString::fromStdString((inventoryDir / (std::to_string(i) + ".rawl2")).string()));
            ASSERT_TRUE(file.open(QIODevice::WriteOnly));
            ASSERT_EQ(file.write(content), content.size());
        }
    }
};
TEST_F(FlowStoreTest, MatchesIndependentJournalTradesAndCodecAfterReconnectAndLateTrade) {
    fixture();
    FlowStore store(options());
    const auto pass = store.runPass();
    ASSERT_EQ(pass.failed, 0);
    ASSERT_EQ(pass.built, 2);
    trading::JournalTradeEventSource source(journal, "BTC-USD", Epoch, Epoch + 2 * Hour);
    flow::FlowBarBuilder oracle(Minute, 1, 100, 100'000'000, 100'000'000);
    while (auto event = source.next())
        if (event->trade) {
            const auto &t = *event->trade;
            oracle.add({t.tradeId, t.timestampMs, t.price, t.qty,
                        t.side == AggressorSide::Buy    ? flow::Side::Buy
                        : t.side == AggressorSide::Sell ? flow::Side::Sell
                                                        : flow::Side::Unknown});
        }
    const auto expected = oracle.bars();
    const auto actual = store.window("BTC-USD", Epoch, Epoch + 2 * Hour);
    ASSERT_FALSE(actual.building);
    ASSERT_EQ(actual.bars.size(), expected.size());
    ASSERT_EQ(expected.size(), 5);
    for (size_t i = 0; i < expected.size(); ++i) {
        const auto wire = flow::encodeFlowBar(expected[i]);
        EXPECT_EQ(flow::encodeFlowBar(flow::decodeFlowBar(flow::encodeFlowBar(actual.bars[i]))), wire);
    }
    EXPECT_EQ(store.runPass().built, 0);
}
// Review 3 major 2, under the round-3 rule: the bounded replays (the 1 s
// window build and the historical trade query) start fresh at their warm-up
// segment, whose first frame is a gap after an earlier reject of the same
// connection. Trade delivery depends only on the connection and the
// predecessor, so from that frame on the window's trades equal continuous
// replay's, including a reject inside the window.
TEST_F(FlowStoreTest, BoundedReplaysStartFreshAndMatchContinuousReplay) {
    {
        Journal j(journal);
        j.append(0, sentinel::capture::Kind::TransportUp, "{}");
        j.snapshot(0);
        j.trades(1000, {trade(800, "1", 100000)});
        j.sequence += 5;                  // a gap: rejected, re-anchored
        j.heartbeat(10 * Minute);
        j.writer.sealSegment();
        j.sequence += 5;                  // the warm-up segment opens on another gap
        j.trades(20 * Minute, {trade(20 * Minute - 100, "warm", 100001)});
        j.trades(21 * Minute + 500, {trade(21 * Minute + 400, "next", 100002)});
        j.sequence += 2;                  // a gap inside the window: rejected on both
        j.trades(21 * Minute + 900, {trade(21 * Minute + 800, "lost", 100003)});
        j.trades(21 * Minute + 1500, {trade(21 * Minute + 1400, "after", 100004)});
        j.heartbeat(30 * Minute);
        j.close();
    }
    const int64_t from = Epoch + 21 * Minute, to = Epoch + 22 * Minute;
    std::vector<std::string> expected;
    {
        sentinel::roller::JournalReader reader(journal, "BTC-USD");
        sentinel::roller::JournalFeed feed("BTC-USD");
        feed.onTrade = [&](const Trade &t) {
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(t.timestamp.time_since_epoch()).count();
            if (ms >= from && ms < to) expected.push_back(t.trade_id);
        };
        sentinel::roller::JournalRecord r;
        while (reader.next(r)) feed.apply(r);
    }
    ASSERT_EQ(expected, (std::vector<std::string>{"next", "after"}));
    recordedGrid("BTC-USD", 100, 50, 100000);
    FlowStore store(options());
    const auto query = store.readTrades("BTC-USD", from, to, 100);
    std::vector<std::string> queried;
    for (const auto &row : query.rows) queried.push_back(row.id);
    EXPECT_EQ(queried, expected);
    const auto window = store.buildWindow("BTC-USD", from, to);
    uint64_t built = 0;
    for (const auto &bar : window.bars) built += bar.count;
    EXPECT_EQ(built, expected.size());
}

// Review 4 major 1, direct part: the warm-up segment opens on a lifecycle
// marker and an unsequenced frame, then silence; the window's first trade frame
// is a gap continuous replay rejects. A fresh start there would take it as a
// baseline; the bounded replays settle before the window (JournalFeed::tradeEntry)
// and agree with continuous replay on the trades and on the coverage gap.
TEST_F(FlowStoreTest, BoundedReplaysSettleBeforeTheWindow) {
    {
        Journal j(journal);
        j.append(0, sentinel::capture::Kind::TransportUp, "{}");
        j.snapshot(0);
        j.trades(1000, {trade(800, "1", 100000)});
        j.heartbeat(10 * Minute);
        j.writer.sealSegment();
        j.append(20 * Minute, sentinel::capture::Kind::ResyncRequested, R"({"product":"BTC-USD","reason":"level2 silent"})");
        j.append(20 * Minute + 1, sentinel::capture::Kind::Frame, R"({"channel":"heartbeats"})"); // unsequenced
        j.sequence += 5;                  // the window's first trade frame is a gap
        j.trades(21 * Minute + 500, {trade(21 * Minute + 400, "gap", 100001)});
        j.trades(21 * Minute + 1500, {trade(21 * Minute + 1400, "after", 100002)});
        j.heartbeat(30 * Minute);
        j.close();
    }
    const int64_t from = Epoch + 21 * Minute, to = Epoch + 22 * Minute;
    std::vector<std::string> expected;
    {
        sentinel::roller::JournalReader reader(journal, "BTC-USD");
        sentinel::roller::JournalFeed feed("BTC-USD");
        feed.onTrade = [&](const Trade &t) {
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(t.timestamp.time_since_epoch()).count();
            if (ms >= from && ms < to) expected.push_back(t.trade_id);
        };
        sentinel::roller::JournalRecord r;
        while (reader.next(r)) feed.apply(r);
    }
    ASSERT_EQ(expected, (std::vector<std::string>{"after"}));
    recordedGrid("BTC-USD", 100, 50, 100000);
    FlowStore store(options());
    const auto query = store.readTrades("BTC-USD", from, to, 100);
    std::vector<std::string> queried;
    for (const auto &row : query.rows) queried.push_back(row.id);
    EXPECT_EQ(queried, expected);
    EXPECT_TRUE(query.partial);                   // the rejected frame is a coverage gap
    EXPECT_EQ(query.coveredToMs, from + 500);
    const auto window = store.buildWindow("BTC-USD", from, to);
    uint64_t built = 0;
    for (const auto &bar : window.bars) built += bar.count;
    EXPECT_EQ(built, expected.size());
}

TEST_F(FlowStoreTest, FingerprintChangeRefusesStaleDayAndRebuildsWithNewRevisions) {
    fixture();
    FlowStore store(options());
    ASSERT_EQ(store.runPass().built, 2);
    const auto path = store.filePath("BTC-USD", Epoch);
    const auto before = bytes(path);
    const auto old = store.window("BTC-USD", Epoch, Epoch + 2 * Hour);
    changeFingerprint();
    const auto stale = store.window("BTC-USD", Epoch, Epoch + 2 * Hour);
    EXPECT_FALSE(stale.building); // window is journal-free; the worker detects source changes.
    EXPECT_EQ(stale.bars, old.bars);
    EXPECT_EQ(store.runPass().built, 2);
    EXPECT_NE(bytes(path), before);
    const auto fresh = store.window("BTC-USD", Epoch, Epoch + 2 * Hour);
    EXPECT_FALSE(fresh.building);
    EXPECT_EQ(fresh.bars, old.bars);
    ASSERT_EQ(fresh.revisions.size(), old.revisions.size());
    for (size_t i = 0; i < fresh.revisions.size(); ++i)
        EXPECT_GT(fresh.revisions[i], old.revisions[i]);
}
TEST_F(FlowStoreTest, CorruptAndTornDaysAreNeverServedAndRebuildOnRestart) {
    fixture();
    FlowStore store(options());
    ASSERT_EQ(store.runPass().built, 2);
    const auto path = store.filePath("BTC-USD", Epoch);
    for (bool truncate : {false, true}) {
        auto damaged = bytes(path);
        if (truncate)
            damaged.truncate(damaged.size() / 2);
        else
            damaged[damaged.size() - 1] ^= 1;
        QFile f(QString::fromStdString(path.string()));
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        ASSERT_EQ(f.write(damaged), damaged.size());
        f.close();
        const auto refused = store.window("BTC-USD", Epoch, Epoch + 2 * Hour);
        EXPECT_TRUE(refused.building);
        EXPECT_TRUE(refused.bars.empty());
        FlowStore restarted(options());
        EXPECT_EQ(restarted.runPass().built, 2);
        EXPECT_FALSE(restarted.window("BTC-USD", Epoch, Epoch + 2 * Hour).building);
    }
}
TEST_F(FlowStoreTest, MissingHoursAndUnsealedHourReturnBuildingAndAreNotWritten) {
    fixture();
    through = Epoch + Hour - 1;
    FlowStore store(options());
    EXPECT_TRUE(store.window("BTC-USD", Epoch, Epoch + 2 * Hour).building);
    EXPECT_EQ(store.runPass().built, 0);
    EXPECT_FALSE(fs::exists(store.filePath("BTC-USD", Epoch)));
    through = Epoch + Hour;
    EXPECT_EQ(store.runPass().built, 1);
    EXPECT_FALSE(store.window("BTC-USD", Epoch, Epoch + Hour).building);
    EXPECT_TRUE(store.window("BTC-USD", Epoch + Hour, Epoch + 2 * Hour).building);
    const auto data = bytes(store.filePath("BTC-USD", Epoch));
    const auto day = flow::decodeFlowDay({reinterpret_cast<const uint8_t *>(data.constData()), size_t(data.size())});
    for (const auto &b : day.bars)
        EXPECT_LT(b.startMs, Epoch + Hour);
    through = Epoch + 2 * Hour;
    EXPECT_EQ(store.runPass().built, 1);
    FlowStore restarted(options());
    EXPECT_EQ(restarted.runPass().built, 0);
    EXPECT_FALSE(restarted.window("BTC-USD", Epoch, Epoch + 2 * Hour).building);
}
TEST_F(FlowStoreTest, EmptySealedHoursRemainCompleteAcrossRestart) {
    Journal j(journal);
    j.snapshot(0);
    j.heartbeat(3 * Hour + Minute);
    j.close();
    through = Epoch + 3 * Hour;
    FlowStore store(options());
    EXPECT_EQ(store.runPass().built, 3);
    FlowStore restarted(options());
    EXPECT_EQ(restarted.runPass().built, 0);
    const auto reply = restarted.window("BTC-USD", Epoch, Epoch + 3 * Hour);
    EXPECT_FALSE(reply.building);
    EXPECT_TRUE(reply.bars.empty());
}
TEST_F(FlowStoreTest, StartupSeedsEverySymbolBeforeFirstSymbolReplays) {
    auto o = completeSymbols();
    std::promise<void> entered;
    auto ready = entered.get_future();
    o.afterRecordForTest = [&](std::stop_token stop) {
        entered.set_value(); // AAA's grid fallback, before BTC's first pass.
        std::mutex mutex;
        std::condition_variable_any cv;
        std::unique_lock lock(mutex);
        cv.wait(lock, stop, [] { return false; });
    };
    FlowStore restarted(o);
    restarted.start();
    ASSERT_EQ(ready.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    EXPECT_EQ(restarted.sealedThroughMs("BTC-USD"), through);
    const auto reply = restarted.window("BTC-USD", Epoch, through);
    EXPECT_FALSE(reply.building);
    ASSERT_EQ(reply.bars.size(), 24u);
    ASSERT_EQ(reply.ranges.size(), 24u);
    for (const auto &range : reply.ranges) EXPECT_EQ(range.status, "complete");
    restarted.stop();
}
TEST_F(FlowStoreTest, DelayedRollerWatermarkSeedsAnotherSymbolDuringBlockedPass) {
    auto o = completeSymbols();
    std::atomic<int64_t> aaaThrough{0}, btcThrough{0};
    o.hourThrough = [&](const std::string &symbol) {
        return symbol == "BTC-USD" ? btcThrough.load() : aaaThrough.load();
    };
    // Both writer watermarks are zero until the builder thread starts.
    o.afterBuilderStartForTest = [&] { aaaThrough = through; };
    std::promise<void> aaaEntered;
    auto aaaReady = aaaEntered.get_future();
    std::atomic<bool> paused{false};
    o.afterRecordForTest = [&](std::stop_token stop) {
        if (paused.exchange(true)) return;
        aaaEntered.set_value();
        std::mutex mutex;
        std::condition_variable_any cv;
        std::unique_lock lock(mutex);
        cv.wait(lock, stop, [] { return false; });
    };
    FlowStore restarted(o);
    restarted.start();
    ASSERT_EQ(aaaReady.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    EXPECT_EQ(restarted.sealedThroughMs("BTC-USD"), 0);
    btcThrough = through; // The roller opens BTC after the flow builder began.
    restarted.wake();
    std::mutex waitMutex;
    std::condition_variable readyCv;
    std::unique_lock lock(waitMutex);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (restarted.sealedThroughMs("BTC-USD") == 0 && std::chrono::steady_clock::now() < deadline)
        readyCv.wait_for(lock, std::chrono::milliseconds(10));
    EXPECT_EQ(restarted.sealedThroughMs("BTC-USD"), through);
    const auto reply = restarted.window("BTC-USD", Epoch, through);
    EXPECT_FALSE(reply.building);
    ASSERT_EQ(reply.bars.size(), 24u);
    for (const auto &range : reply.ranges) EXPECT_EQ(range.status, "complete");
    restarted.stop();
}
TEST_F(FlowStoreTest, FailedStartupSeedBacksOffAndLogsChangesAndRecovery) {
    fixture();
    fs::create_directory(root);
    fs::create_directory_symlink(hmc2, root / "BTC-USD");
    auto o = options();
    auto now = std::chrono::steady_clock::time_point{};
    o.seedNow = [&] { return now; };
    int attempts = 0;
    bool changedError = false;
    o.beforeSeedForTest = [&] {
        ++attempts;
        if (changedError) throw std::runtime_error("injected seed error");
    };
    SeedLogs logs;
    FlowStore store(o);
    const auto pass = [&] { store.runPass(); };
    pass();
    EXPECT_EQ(attempts, 1);
    ASSERT_EQ(logs.lines.size(), 1u);
    for (int second = 1; second < 5; ++second) {
        now += std::chrono::seconds(1);
        pass();
    }
    EXPECT_EQ(attempts, 1);
    now += std::chrono::seconds(1);
    pass();
    EXPECT_EQ(attempts, 2);
    EXPECT_EQ(logs.lines.size(), 1u);
    changedError = true;
    now += std::chrono::seconds(10);
    pass();
    EXPECT_EQ(attempts, 3);
    ASSERT_EQ(logs.lines.size(), 2u);
    EXPECT_NE(logs.lines.back().find("injected seed error"), std::string::npos);
    changedError = false;
    now += std::chrono::seconds(20);
    pass();
    EXPECT_EQ(attempts, 4);
    ASSERT_EQ(logs.lines.size(), 3u);
    EXPECT_NE(logs.lines.back().find("unsafe flow directory"), std::string::npos);
    now += std::chrono::hours(1);
    pass();
    EXPECT_EQ(attempts, 5);
    ASSERT_EQ(logs.lines.size(), 4u);
    EXPECT_NE(logs.lines.back().find("failed"), std::string::npos);
    for (const auto delay : {80, 160, 300}) {
        now += std::chrono::seconds(delay);
        pass();
    }
    EXPECT_EQ(attempts, 8);
    EXPECT_EQ(logs.lines.size(), 4u);
    fs::remove(root / "BTC-USD");
    pass(); // Backoff still holds after the fault is removed.
    now += std::chrono::seconds(299);
    pass();
    EXPECT_EQ(attempts, 8);
    now += std::chrono::seconds(1);
    pass();
    EXPECT_EQ(attempts, 9);
    ASSERT_EQ(logs.lines.size(), 6u);
    EXPECT_NE(logs.lines[4].find("recovered"), std::string::npos);
    EXPECT_NE(logs.lines[5].find("seeded"), std::string::npos);
    EXPECT_EQ(store.sealedThroughMs("BTC-USD"), through);
}
TEST_F(FlowStoreTest, NoJournalFilesSkipsSeedAttemptsForFiveSeconds) {
    auto o = options();
    auto now = std::chrono::steady_clock::time_point{};
    o.seedNow = [&] { return now; };
    int attempts = 0;
    o.beforeSeedForTest = [&] { ++attempts; };
    FlowStore store(o);
    store.runPass();
    EXPECT_EQ(attempts, 1);
    for (int second = 1; second < 5; ++second) {
        now += std::chrono::seconds(1);
        store.runPass();
        EXPECT_EQ(attempts, 1) << second;
    }
    now += std::chrono::seconds(1);
    store.runPass();
    EXPECT_EQ(attempts, 2);
    fixture();
    store.runPass();
    EXPECT_EQ(attempts, 2);
    now += std::chrono::seconds(5);
    store.runPass();
    EXPECT_EQ(attempts, 3);
    EXPECT_EQ(store.sealedThroughMs("BTC-USD"), through);
    now += std::chrono::seconds(5);
    store.runPass();
    EXPECT_EQ(attempts, 3);
}
TEST_F(FlowStoreTest, StopInterruptsStartupSeedBackoff) {
    fixture();
    fs::create_directory(root);
    fs::create_directory_symlink(hmc2, root / "BTC-USD");
    auto o = options();
    o.rescan = std::chrono::hours(1);
    const auto seedNow = std::chrono::steady_clock::now() + std::chrono::hours(1);
    o.seedNow = [seedNow] { return seedNow; };
    std::atomic<int> attempts{0};
    o.beforeSeedForTest = [&] { ++attempts; };
    SeedLogs logs;
    FlowStore store(o);
    store.start();
    {
        std::unique_lock lock(seedLogMutex);
        ASSERT_TRUE(seedLogCv.wait_for(lock, std::chrono::seconds(10), [&] {
            return std::any_of(logs.lines.begin(), logs.lines.end(), [](const auto &line) {
                return line.find("Flow startup seed failed") != std::string::npos;
            });
        }));
    }
    store.runPass();
    EXPECT_EQ(attempts, 1); // The seed is now waiting for its first retry deadline.
    auto stopped = std::async(std::launch::async, [&] { store.stop(); });
    EXPECT_EQ(stopped.wait_for(std::chrono::seconds(2)), std::future_status::ready);
}
TEST_F(FlowStoreTest, LateSeedKeepsAlreadyDiscoveredGrid) {
    Journal journalFile(journal, "ETH-USD");
    journalFile.snapshot(0);
    journalFile.trades(1000, {trade(800, "1", 3000, "BUY", "ETH-USD")});
    journalFile.heartbeat(2 * Hour + Minute + 1);
    journalFile.close();
    auto o = options();
    o.symbols = {"ETH-USD"};
    auto now = std::chrono::steady_clock::time_point{};
    o.seedNow = [&] { return now; };
    int seedFailuresRemaining = 2;
    o.beforeSeedForTest = [&] {
        if (seedFailuresRemaining > 0) {
            --seedFailuresRemaining;
            throw std::runtime_error("seed unavailable");
        }
    };
    int gridRecords = 0;
    o.afterRecordForTest = [&](std::stop_token) { ++gridRecords; };
    FlowStore store(o);
    EXPECT_EQ(store.runPass().built, 2u);
    ASSERT_GT(gridRecords, 0);
    gridRecords = 0;
    seedFailuresRemaining = 0;
    now += std::chrono::seconds(5);
    EXPECT_EQ(store.runPass().built, 0u);
    EXPECT_EQ(gridRecords, 0);
}
TEST_F(FlowStoreTest, StartupRejectsCorruptAndStaleOlderDaysBeforeTheirSymbolPass) {
    for (const std::string damage : {"corrupt", "stale", "missing"}) {
        SCOPED_TRACE(damage);
        // Separate synthetic roots for each case; keep a valid recent day as
        // positive proof that seeding ran, even though the old day is refused.
        journal = base / (damage + "-journal");
        root = base / (damage + "-flow");
        fs::create_directory(journal);
        auto o = completeSymbols(damage == "missing" ? 3 : 2);
        std::atomic<int> wakes{0};
        o.afterWakeForTest = [&] { ++wakes; };
        if (damage == "missing") {
            fs::rename(firstJournal().parent_path(), base / "offline-first-day");
        } else if (damage == "stale") {
            changeFingerprint();
        } else {
            FlowStore paths(o);
            const auto path = paths.filePath("BTC-USD", Epoch).string() + ".state";
            auto state = bytes(path);
            ASSERT_FALSE(state.isEmpty());
            state.back() ^= 1;
            QFile f(QString::fromStdString(path));
            ASSERT_TRUE(f.open(QIODevice::WriteOnly));
            ASSERT_EQ(f.write(state), state.size());
        }
        std::promise<void> entered;
        auto ready = entered.get_future();
        o.afterRecordForTest = [&](std::stop_token stop) {
            entered.set_value();
            std::mutex mutex;
            std::condition_variable_any cv;
            std::unique_lock lock(mutex);
            cv.wait(lock, stop, [] { return false; });
        };
        FlowStore restarted(o);
        restarted.start();
        ASSERT_EQ(ready.wait_for(std::chrono::seconds(10)), std::future_status::ready);
        EXPECT_EQ(restarted.sealedThroughMs("BTC-USD"), through);
        const auto recent = restarted.window("BTC-USD", through - 24 * Hour, through);
        EXPECT_FALSE(recent.building);
        EXPECT_EQ(recent.bars.size(), 24u);
        for (const auto &range : recent.ranges) EXPECT_EQ(range.status, "complete");
        const auto old = restarted.window("BTC-USD", Epoch, Epoch + 24 * Hour);
        EXPECT_TRUE(old.building);
        EXPECT_TRUE(old.bars.empty());
        for (const auto &range : old.ranges) EXPECT_EQ(range.status, "building");
        if (damage == "missing") EXPECT_EQ(wakes, 0);
        restarted.stop();
    }
}
TEST_F(FlowStoreTest, RefusesOverlapsAndSymlinksWithEitherSource) {
    for (const auto &forbidden : {hmc2, hmc2 / "flow", base, journal, journal / "flow"}) {
        auto o = options();
        o.root = forbidden;
        EXPECT_THROW(FlowStore{std::move(o)}, std::invalid_argument);
    }
    const auto link = base / "alias";
    fs::create_directory_symlink(hmc2, link);
    auto o = options();
    o.root = link / "flow";
    EXPECT_THROW(FlowStore{std::move(o)}, std::invalid_argument);
    EXPECT_EQ(recording::flowRootFor("", hmc2, journal), fs::weakly_canonical(fs::path(hmc2.string() + "-flow")));
    fixture();
    fs::create_directory(root);
    fs::create_directory_symlink(hmc2, root / "BTC-USD");
    FlowStore store(options());
    EXPECT_GT(store.runPass().failed, 0);
    EXPECT_TRUE(fs::is_empty(hmc2));
}
TEST_F(FlowStoreTest, RefusesRollupAndProtectedRootOverlap) {
    const auto rollups = base / "rollups";
    const auto protectedRoot = base / "protected";
    for (const auto &candidate : {rollups, rollups / "flow", base, protectedRoot,
                                   protectedRoot / "flow"}) {
        auto o = options();
        o.root = candidate;
        o.rollupRoot = rollups;
        o.protectedRoots = {protectedRoot};
        EXPECT_THROW(FlowStore{std::move(o)}, std::invalid_argument);
    }
}
#if defined(__APPLE__) || defined(__linux__)
TEST_F(FlowStoreTest, GridSidecarReusesOnlyBuilderPublishedFallbacks) {
    for (const std::string kind : {"fixed", "midnight", "rejected", "forward"}) {
        SCOPED_TRACE(kind);
        const std::string symbol = kind == "fixed" ? "BTC-USD" : "ETH-USD";
        auto o = options();
        o.symbols = {symbol};
        o.root = base / (kind + "-flow");
        o.journalRoot = base / kind;
        Journal j(o.journalRoot, symbol, "0.00000001", "3498", "3500");
        if (kind == "rejected") {
            j.append(-2 * Hour, sentinel::capture::Kind::TransportUp, "{}");
            j.snapshot(-2 * Hour);
            j.heartbeat(-Hour);
            j.sequence = 3;
            j.snapshot(-Minute); // A sequence gap. The accepted snapshot crosses a rung.
            j.bid = "3500"; j.ask = "3502";
            j.snapshot(Minute);
        } else if (kind == "midnight") {
            j.snapshot(0);
            j.bid = "3500"; j.ask = "3502";
            j.reconnect(1000);
        } else if (kind == "forward") {
            j.snapshot(1000); // No cold entry.
        } else {
            j.heartbeat(1000); // BTC needs no book.
        }
        j.trades(2 * Minute, {trade(2 * Minute, "1", 3500, "BUY", symbol)});
        j.heartbeat(Hour);
        j.heartbeat(2 * Hour + Minute + 1);
        j.close();
        const int64_t units = kind == "fixed" ? 100 : kind == "rejected" ? 50 : 20;
        const recording::FlowStoreGridValues expected{
            {units * .01, units, 100, 100'000'000, 100'000'000}, 1e-8, 0, false};
        std::vector<uint64_t> decoded;
        o.gridDecodedForTest = [&](uint64_t n) { decoded.push_back(n); };
        const sentinel::roller::JournalReader catalog(o.journalRoot, symbol);
        EXPECT_EQ(FlowStore::journalGridFor(symbol, Epoch, catalog), expected);
        FlowStore first(o);
        const auto day = first.filePath(symbol, Epoch);
        const auto memo = day.string() + ".grid";
        EXPECT_EQ(first.gridFor(symbol, Epoch, catalog), expected);
        ASSERT_EQ(decoded.size(), 1u);
        EXPECT_GT(decoded.front(), 0u);
        first.buildWindow(symbol, Epoch, Epoch + Minute);
        EXPECT_FALSE(fs::exists(o.root));
        decoded.clear();
        ASSERT_EQ(first.runPass().failed, 0u);
        ASSERT_FALSE(decoded.empty());
        EXPECT_EQ(decoded.front(), 0u);
        const auto saved = bytes(memo), bars = bytes(day), state = bytes(day.string() + ".state");
        ASSERT_FALSE(saved.isEmpty());
        ASSERT_FALSE(bars.isEmpty());
        ASSERT_FALSE(state.isEmpty());
        fs::last_write_time(memo, fs::last_write_time(memo) - std::chrono::seconds(2));
        const auto modified = fs::last_write_time(memo);

        decoded.clear();
        EXPECT_EQ(FlowStore(o).gridFor(symbol, Epoch, catalog), expected);
        EXPECT_EQ(decoded, (std::vector<uint64_t>{0}));
        decoded.clear();
        FlowStore restart(o);
        const auto pass = restart.runPass();
        EXPECT_EQ(pass.failed, 0u);
        EXPECT_EQ(pass.built, 0u);
        ASSERT_FALSE(decoded.empty());
        EXPECT_EQ(decoded.front(), 0u);
        EXPECT_EQ(restart.sealedThroughMs(symbol), first.sealedThroughMs(symbol));
        EXPECT_EQ(bytes(memo), saved);
        EXPECT_EQ(fs::last_write_time(memo), modified);
        EXPECT_EQ(bytes(day), bars);
        EXPECT_EQ(bytes(day.string() + ".state"), state);
        if (kind == "midnight") {
            // The same prefix no longer has a superseded lookahead.
            const auto tail = catalog.files().back().path;
            fs::rename(tail, tail.string() + ".aside");
            const sentinel::roller::JournalReader shorter(o.journalRoot, symbol);
            decoded.clear();
            EXPECT_EQ(FlowStore(o).gridFor(symbol, Epoch, shorter), expected);
            ASSERT_EQ(decoded.size(), 1u);
            EXPECT_GT(decoded.front(), 0u);
        }
    }
}

TEST_F(FlowStoreTest, GridSidecarAndMemoryRejectAStartAliasedBeyondThePrefix) {
    auto o = options();
    o.symbols = {"ETH-USD"};
    Journal j(journal, "ETH-USD", "0.00000001", "2999", "3001");
    j.snapshot(0);
    j.heartbeat(Hour);
    j.heartbeat(2 * Hour + Minute + 1);
    j.close();
    uint64_t decoded = 0;
    o.gridDecodedForTest = [&](uint64_t n) { decoded = n; };
    FlowStore first(o);
    ASSERT_EQ(first.runPass().failed, 0u);
    const auto original = first.archive("ETH-USD");
    EXPECT_EQ(first.gridFor("ETH-USD", Epoch, *original.catalog).scales.rowTickUnits, 20);
    EXPECT_EQ(decoded, 0u);
    EXPECT_TRUE(fs::exists(first.filePath("ETH-USD", Epoch).string() + ".grid"));

    // A later run reuses the first run ID and block ordinal. selectStart resolves
    // to its snapshot even though nothing in the sealed prefix changed.
    Journal later(journal, "ETH-USD", "0.00000001", "5999", "6001");
    later.snapshot(3 * Hour);
    later.close();
    const auto &prior = original.catalog->files().front();
    const auto alias = journal / "ETH-USD/2027/01/01/03.rawl2";
    const auto name = QString::fromStdString(alias.string());
    auto header = sentinel::capture::readHeader(name);
    const auto size = header.dump().size();
    header["run_id"] = prior.run;
    header["run_started_system_ns"] = prior.runStartedNs + 1;
    auto encoded = header.dump();
    ASSERT_EQ(encoded.size(), size);
    const auto crc = sentinel::crc32(encoded.data(), encoded.size());
    QFile file(name);
    ASSERT_TRUE(file.open(QIODevice::ReadWrite));
    ASSERT_TRUE(file.seek(12));
    for (unsigned i = 0; i < 4; ++i) ASSERT_TRUE(file.putChar(char(crc >> (8 * i))));
    ASSERT_EQ(file.write(encoded.data(), encoded.size()), encoded.size());
    file.close();
    const sentinel::roller::JournalReader changed(journal, "ETH-USD");
    const auto oracle = FlowStore::journalGridFor("ETH-USD", Epoch, changed);
    ASSERT_EQ(oracle.scales.rowTickUnits, 50);
    EXPECT_EQ(first.gridFor("ETH-USD", Epoch, changed), oracle);
    EXPECT_GT(decoded, 0u);
    decoded = 0;
    EXPECT_EQ(FlowStore(o).gridFor("ETH-USD", Epoch, changed), oracle);
    EXPECT_GT(decoded, 0u);
}

TEST_F(FlowStoreTest, GridSidecarRejectsStaleMalformedAndMissingFiles) {
    fixture();
    auto o = options();
    uint64_t decoded = 0;
    o.gridDecodedForTest = [&](uint64_t n) { decoded = n; };
    FlowStore builder(o);
    ASSERT_EQ(builder.runPass().failed, 0u);
    const auto day = builder.filePath("BTC-USD", Epoch);
    const auto memo = day.string() + ".grid";
    const auto saved = bytes(memo), bars = bytes(day), state = bytes(day.string() + ".state");
    ASSERT_GT(saved.size(), 128);
    const sentinel::roller::JournalReader catalog(journal, "BTC-USD");
    const auto expected = FlowStore::journalGridFor("BTC-USD", Epoch, catalog);
    auto miss = [&](const QByteArray &data) {
        if (data.isEmpty()) {
            ASSERT_TRUE(fs::remove(memo));
        } else {
            QFile file(QString::fromStdString(memo));
            ASSERT_TRUE(file.open(QIODevice::WriteOnly));
            ASSERT_EQ(file.write(data), data.size());
        }
        decoded = 0;
        EXPECT_EQ(FlowStore(o).gridFor("BTC-USD", Epoch, catalog), expected);
        EXPECT_GT(decoded, 0u);
        EXPECT_EQ(bytes(memo), data); // Read-only calls never repair a miss.
    };
    miss(saved.chopped(1));
    miss(QByteArray(1 << 20, 'x'));
    auto bad = saved;
    bad.back() ^= 1;
    miss(bad);
    auto recheck = [&](QByteArray body) {
        miss(body + QCryptographicHash::hash(body, QCryptographicHash::Sha256));
    };
    for (const int offset : {3, 4, 5, 61, 69, 93}) {
        SCOPED_TRACE(offset); // Cache version, scale version, lateness, config, HMC2, start length.
        auto body = saved.chopped(32);
        body[offset] ^= 1;
        recheck(body);
    }
    for (const int offset : {13, 21, 29, 37, 45, 53}) {
        SCOPED_TRACE(offset);
        auto body = saved.chopped(32);
        std::memset(body.data() + offset, 0, 8);
        recheck(body);
    }
    for (const int offset : {13, 53}) {
        auto body = saved.chopped(32);
        std::memset(body.data() + offset, 0xff, 8); // NaN
        recheck(body);
    }
    for (const auto index : {saved.size() - 33, saved.size() - 40, saved.size() - 48}) {
        SCOPED_TRACE(index); // Wrong symbol, day, prefix with a valid checksum.
        auto body = saved.chopped(32);
        body[index] ^= 1;
        recheck(body);
    }
    miss({});
    FlowStore restart(o);
    ASSERT_EQ(restart.runPass().built, 0u);
    EXPECT_EQ(bytes(memo), saved);
    EXPECT_EQ(bytes(day), bars);
    EXPECT_EQ(bytes(day.string() + ".state"), state);
    recordedGrid("BTC-USD", 100, 50, 100000);
    const auto hmc = FlowStore(o).gridFor("BTC-USD", Epoch, catalog);
    EXPECT_TRUE(hmc.hasHmc2);
    EXPECT_EQ(hmc.scales.rowTickUnits, 50);
    fs::resize_file(hmc2 / "BTC-USD/near-60000/2027-01-01.hmc2", 0);
    EXPECT_THROW(FlowStore(o).gridFor("BTC-USD", Epoch, catalog), std::runtime_error);
    EXPECT_EQ(bytes(memo), saved);
}

TEST_F(FlowStoreTest, GridSidecarRefusesNonRegularPathsWithoutFailingThePass) {
    fixture();
    auto o = options();
    uint64_t decoded = 0;
    o.gridDecodedForTest = [&](uint64_t n) { decoded = n; };
    FlowStore builder(o);
    ASSERT_EQ(builder.runPass().failed, 0u);
    const auto memo = builder.filePath("BTC-USD", Epoch).string() + ".grid";
    const auto target = base / "target";
    ASSERT_TRUE(fs::exists(memo));
    fs::rename(memo, target);
    const auto saved = bytes(target);
    const auto modified = fs::last_write_time(target);
    for (const std::string kind : {"symlink", "directory", "pipe"}) {
        SCOPED_TRACE(kind);
        if (kind == "symlink") fs::create_symlink(target, memo);
        if (kind == "directory") fs::create_directory(memo);
        if (kind == "pipe") ASSERT_EQ(::mkfifo(memo.c_str(), 0600), 0);
        const auto type = fs::symlink_status(memo).type();
        decoded = 0;
        const auto pass = FlowStore(o).runPass();
        EXPECT_EQ(pass.failed, 0u);
        EXPECT_EQ(pass.built, 0u);
        EXPECT_GT(decoded, 0u);
        EXPECT_EQ(fs::symlink_status(memo).type(), type);
        EXPECT_EQ(bytes(target), saved);
        EXPECT_EQ(fs::last_write_time(target), modified);
        ASSERT_TRUE(fs::remove(memo));
    }
}

TEST_F(FlowStoreTest, GridSidecarFailedPublicationIsNotRetriedOnEveryHour) {
    fixture();
    through = Epoch + Hour;
    auto o = options();
    uint64_t decoded = 0;
    o.gridDecodedForTest = [&](uint64_t n) { decoded = n; };
    FlowStore store(o);
    const auto memo = store.filePath("BTC-USD", Epoch).string() + ".grid";
    fs::create_directories(memo);
    ASSERT_EQ(store.runPass().built, 1u);
    EXPECT_GT(decoded, 0u);
    ASSERT_TRUE(fs::remove(memo));
    through += Hour;
    EXPECT_EQ(store.runPass().built, 1u);
    EXPECT_EQ(decoded, 0u);
    EXPECT_FALSE(fs::exists(memo));
    EXPECT_EQ(FlowStore(o).runPass().failed, 0u);
    EXPECT_TRUE(fs::is_regular_file(memo));
}

TEST_F(FlowStoreTest, GridSidecarSkipsUnstableAndCancelledResults) {
    fixture();
    auto o = options();
    o.gridDecodedForTest = [&](uint64_t n) {
        ASSERT_GT(n, 0u);
        changeFingerprint();
    };
    FlowStore unstable(o);
    const auto memo = unstable.filePath("BTC-USD", Epoch).string() + ".grid";
    ASSERT_EQ(unstable.runPass().built, 2u);
    EXPECT_FALSE(fs::exists(memo));

    std::stop_source stop;
    o.gridDecodedForTest = [&](uint64_t n) { if (!n) stop.request_stop(); };
    FlowStore readerFirst(o);
    const auto archive = readerFirst.archive("BTC-USD");
    readerFirst.gridFor("BTC-USD", Epoch, *archive.catalog);
    ASSERT_FALSE(stop.stop_requested());
    const auto cancelled = readerFirst.runPass(stop.get_token());
    EXPECT_TRUE(cancelled.stopped);
    EXPECT_EQ(cancelled.failed, 0u);
    EXPECT_FALSE(fs::exists(memo));
    EXPECT_EQ(readerFirst.runPass().failed, 0u);
    EXPECT_TRUE(fs::is_regular_file(memo));
    std::stop_source restart;
    o.gridDecodedForTest = [&](uint64_t n) { if (!n) restart.request_stop(); };
    EXPECT_ANY_THROW(FlowStore(o).gridFor("BTC-USD", Epoch, *archive.catalog, restart.get_token()));
}

TEST_F(FlowStoreTest, ReuseOnlyUnchangedSealedFallbackGridPrefix) {
    Journal j(journal, "ETH-USD", "0.00000001", "2999", "3001");
    j.snapshot(-3 * Hour);
    for (int n = 1; n <= 1024; ++n) j.heartbeat(-3 * Hour + n);
    j.heartbeat(-2 * Hour);
    j.bid = "5999";
    j.ask = "6001";
    j.snapshot(-Hour);
    j.heartbeat(1); // Lookahead for the last pre-midnight candidate.
    j.heartbeat(Hour + 1);
    j.writer.flush();
    auto o = options();
    o.symbols = {"ETH-USD"};
    unsigned probes = 0, forward = 0;
    std::vector<uint64_t> decoded;
    o.gridDecodedForTest = [&](uint64_t n) { decoded.push_back(n); };
    o.afterAnchorRecordForTest = [&] { ++probes; };
    o.afterRecordForTest = [&](std::stop_token) { ++forward; };
    FlowStore store(o);
    auto read = [&](FlowStore &owner) {
        const auto archive = owner.archive("ETH-USD");
        return owner.gridFor("ETH-USD", Epoch, *archive.catalog);
    };
    const auto cold = read(store);
    ASSERT_GT(probes, 0u);
    ASSERT_GT(forward, 0u);
    probes = forward = 0;
    EXPECT_EQ(read(store), cold);
    j.heartbeat(2 * Hour + 1);
    j.writer.flush();
    EXPECT_EQ(read(store), cold);
    EXPECT_EQ(probes, 0u);
    EXPECT_EQ(forward, 0u);
    ASSERT_EQ(decoded.size(), 3u);
    EXPECT_GT(decoded.front(), 2048u);
    EXPECT_EQ(decoded[1], 0u);
    EXPECT_EQ(decoded[2], 0u);
    std::cout << "grid decoded cold=" << decoded.front() << " repeat=" << decoded[1]
              << " append=" << decoded[2] << '\n';

    decoded.clear();
    store.buildWindow("ETH-USD", Epoch, Epoch + Minute);
    ASSERT_EQ(decoded, (std::vector<uint64_t>{0}));
    decoded.clear();
    store.runPass();
    ASSERT_FALSE(decoded.empty());
    EXPECT_EQ(decoded.front(), 0u);

    auto checkDisk = [&](bool hit) {
        FlowStore next(o);
        probes = 0;
        EXPECT_EQ(read(next), cold);
        EXPECT_EQ(probes == 0, hit);
    };
    checkDisk(true);
    const auto archive = store.archive("ETH-USD");
    for (const auto i : {0u, 3u}) { // predecessor outside the replay run, then lookahead
        const auto path = archive.catalog->files().at(i).path;
        fs::last_write_time(path, fs::last_write_time(path) + std::chrono::seconds(2));
        probes = 0;
        EXPECT_EQ(read(store), cold);
        EXPECT_GT(probes, 0u);
        checkDisk(false);
        FlowStore(o).runPass();
        checkDisk(true); // Start each mutation with a valid disk entry.
    }
    const auto prior = archive.catalog->files().front().path;
    const auto copy = prior.string() + ".copy";
    fs::copy_file(prior, copy);
    fs::last_write_time(copy, fs::last_write_time(prior));
    fs::rename(copy, prior);
    probes = 0;
    EXPECT_EQ(read(store), cold);
    EXPECT_GT(probes, 0u);
    checkDisk(false);
    FlowStore(o).runPass();
    checkDisk(true);
    // Removing and restoring the newer snapshot must switch the tick rung.
    const auto newer = archive.catalog->files().at(2).path;
    fs::rename(newer, newer.string() + ".aside");
    EXPECT_NE(read(store).scales.rowTickUnits, cold.scales.rowTickUnits);
    FlowStore missing(o);
    EXPECT_NE(read(missing).scales.rowTickUnits, cold.scales.rowTickUnits);
    fs::rename(newer.string() + ".aside", newer);
    EXPECT_EQ(read(store), cold);
    FlowStore restart(o);
    probes = 0;
    EXPECT_EQ(read(restart), cold);
    EXPECT_GT(probes, 0u);
    recordedGrid("ETH-USD", 100, 50, 3000);
    EXPECT_TRUE(read(store).hasHmc2);
    j.close();
}

TEST_F(FlowStoreTest, FirstDayFallbackWaitsForSupersessionBeforeReuse) {
    Journal j(journal);
    j.snapshot(1000); // No midnight entry, grid comes from forward replay.
    j.writer.flush();
    auto o = options();
    unsigned records = 0;
    o.afterRecordForTest = [&](std::stop_token) { ++records; };
    FlowStore store(o);
    auto read = [&] {
        const auto archive = store.archive("BTC-USD");
        return store.gridFor("BTC-USD", Epoch, *archive.catalog);
    };
    const auto live = read();
    records = 0;
    EXPECT_EQ(read(), live);
    EXPECT_GT(records, 0u);
    store.runPass();
    EXPECT_FALSE(fs::exists(store.filePath("BTC-USD", Epoch).string() + ".grid"));
    j.heartbeat(Hour + 1);
    j.writer.flush();
    EXPECT_EQ(read(), live);
    records = 0;
    EXPECT_EQ(read(), live);
    EXPECT_EQ(records, 0u);
    j.close();
}

TEST_F(FlowStoreTest, ForwardSnapshotBeyondLookaheadIsNeverReused) {
    Journal j(journal, "ETH-USD", "0.00000001", "2999", "3001");
    j.heartbeat(1); // No midnight candidate. The prefix covers this first file only.
    j.snapshot(Hour + 1);
    j.bid = "5999";
    j.ask = "6001";
    j.reconnect(2 * Hour + 1);
    j.heartbeat(3 * Hour);
    j.close();
    auto o = options();
    o.symbols = {"ETH-USD"};
    uint64_t decoded = 0;
    o.gridDecodedForTest = [&](uint64_t n) { decoded = n; };
    FlowStore store(o);
    const auto original = store.archive("ETH-USD");
    const auto first = store.gridFor("ETH-USD", Epoch, *original.catalog);
    EXPECT_EQ(first.scales.rowTickUnits, 20);
    EXPECT_EQ(store.gridFor("ETH-USD", Epoch, *original.catalog), first);
    EXPECT_GT(decoded, 0u);
    store.runPass();
    EXPECT_FALSE(fs::exists(store.filePath("ETH-USD", Epoch).string() + ".grid"));

    // The prefix is unchanged, but now the reconnect supplies the first usable price.
    const auto anchor = original.catalog->files().at(1).path;
    fs::rename(anchor, anchor.string() + ".aside");
    const auto changed = store.archive("ETH-USD");
    const auto oracle = FlowStore::journalGridFor("ETH-USD", Epoch, *changed.catalog);
    ASSERT_NE(oracle.scales.rowTickUnits, first.scales.rowTickUnits);
    EXPECT_EQ(store.gridFor("ETH-USD", Epoch, *changed.catalog), oracle);
    EXPECT_GT(decoded, 0u);
}

TEST_F(FlowStoreTest, DamagedOrUnsealedLookaheadPreventsReuse) {
    for (const bool removeFooter : {false, true}) {
        SCOPED_TRACE(removeFooter);
        auto o = options();
        o.journalRoot = base / (removeFooter ? "unsealed" : "corrupt");
        o.root = base / (removeFooter ? "unsealed-flow" : "corrupt-flow");
        Journal j(o.journalRoot);
        j.snapshot(0);
        j.heartbeat(Hour);
        j.writer.flush();
        j.heartbeat(Hour + 1); // Lookahead can recover at the second block.
        j.heartbeat(2 * Hour);
        j.close();
        const sentinel::roller::JournalReader catalog(o.journalRoot, "BTC-USD");
        const auto path = catalog.files().at(1).path;
        const auto file = QString::fromStdString(path.string());
        const auto scan = sentinel::capture::scan(file);
        ASSERT_TRUE(scan.indexed);
        ASSERT_EQ(scan.index.size(), 2u);
        if (removeFooter) {
            const auto footer = bytes(path).lastIndexOf("IDX1");
            ASSERT_GT(footer, 0);
            fs::resize_file(path, footer);
        } else {
            QFile raw(file);
            ASSERT_TRUE(raw.open(QIODevice::ReadWrite));
            const auto offset = scan.index[1].offset - 1; // Last byte of first payload, intact footer.
            ASSERT_TRUE(raw.seek(offset));
            char byte;
            ASSERT_TRUE(raw.getChar(&byte));
            ASSERT_TRUE(raw.seek(offset));
            ASSERT_TRUE(raw.putChar(byte ^ 1));
        }
        uint64_t decoded = 0;
        o.gridDecodedForTest = [&](uint64_t n) { decoded = n; };
        FlowStore store(o);
        const auto archive = store.archive("BTC-USD");
        const auto expected = FlowStore::journalGridFor("BTC-USD", Epoch, *archive.catalog);
        EXPECT_EQ(store.gridFor("BTC-USD", Epoch, *archive.catalog), expected);
        EXPECT_EQ(store.gridFor("BTC-USD", Epoch, *archive.catalog), expected);
        EXPECT_GT(decoded, 0u);
        decoded = 0;
        store.runPass();
        EXPECT_GT(decoded, 0u);
        EXPECT_FALSE(fs::exists(store.filePath("BTC-USD", Epoch).string() + ".grid"));
    }
}

// This checks observed replacement and cancellation. Restoring mtime still changes
// ctime, so this scenario alone does not isolate the post-scan identity comparison.
TEST_F(FlowStoreTest, ChangedDuringProbeAndCancelledGridsAreNotReused) {
    Journal j(journal);
    j.snapshot(0);
    j.heartbeat(Hour);
    j.heartbeat(2 * Hour);
    j.close();
    const auto path = firstJournal();
    const auto original = fs::last_write_time(path);
    auto o = options();
    std::stop_source stop;
    int scans = 0;
    o.gridDecodedForTest = [&](uint64_t n) {
        ASSERT_GT(n, 0u);
        if (++scans == 1) fs::last_write_time(path, original + std::chrono::seconds(2));
        if (scans == 2) stop.request_stop();
    };
    FlowStore store(o);
    const auto archive = store.archive("BTC-USD");
    const auto grid = store.gridFor("BTC-USD", Epoch, *archive.catalog);
    fs::last_write_time(path, original);
    EXPECT_ANY_THROW(store.gridFor("BTC-USD", Epoch, *archive.catalog, stop.get_token()));
    EXPECT_EQ(store.gridFor("BTC-USD", Epoch, *archive.catalog), grid);
    EXPECT_EQ(scans, 3);
}

#endif

TEST_F(FlowStoreTest, StopDuringGridAnchorDoesNotCountBuildFailure) {
    Journal j(journal, "ETH-USD", "0.00000001", "2999", "3001");
    j.snapshot(-1000); j.heartbeat(-500);
    j.trades(1000, {trade(100, "first", 3000, "BUY", "ETH-USD")});
    j.heartbeat(2 * Hour + Minute); j.close();
    auto o = options(); o.symbols = {"ETH-USD"};
    std::stop_source stop; size_t anchorRecords = 0;
    o.afterAnchorRecordForTest = [&] { ++anchorRecords; stop.request_stop(); };
    FlowStore store(o);
    const auto result = store.runPass(stop.get_token());
    EXPECT_EQ(anchorRecords, 1u);
    EXPECT_TRUE(result.stopped); EXPECT_EQ(result.failed, 0u); EXPECT_EQ(result.built, 0u);
    EXPECT_FALSE(fs::exists(store.filePath("ETH-USD", Epoch)));
}

TEST_F(FlowStoreTest, BuildsNewestHourFirstAndStopJoinsDuringReplay) {
    fixture();
    recordedGrid("BTC-USD", 100, 50, 100000);
    auto o = options();
    std::promise<void> entered;
    auto ready = entered.get_future();
    std::atomic<int> records{0};
    o.afterRecordForTest = [&](std::stop_token stop) {
        if (++records != 2)
            return;
        entered.set_value();
        std::mutex mutex;
        std::condition_variable_any cv;
        std::unique_lock lock(mutex);
        cv.wait(lock, stop, [] { return false; });
    };
    o.lowerPriority = false;
    FlowStore store(o);
    store.start();
    ASSERT_EQ(ready.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    const auto start = std::chrono::steady_clock::now();
    store.stop();
    store.stop();
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(2));
    EXPECT_FALSE(fs::exists(store.filePath("BTC-USD", Epoch)));
    o.afterRecordForTest = {};
    int commits = 0;
    o.beforeCommitForTest = [&](const fs::path &) {
        if (++commits == 1)
            throw std::runtime_error("simulated interruption");
    };
    FlowStore partial(o);
    const auto pass = partial.runPass();
    EXPECT_EQ(pass.built, 0);
    EXPECT_EQ(pass.failed, 1);
    EXPECT_TRUE(partial.window("BTC-USD", Epoch, Epoch + 2 * Hour).building);
    FlowStore restarted(options());
    EXPECT_EQ(restarted.runPass().built, 2);
}
TEST_F(FlowStoreTest, MismatchedCompletionSidecarIsRefusedAndRebuilt) {
    fixture();
    FlowStore store(options());
    ASSERT_EQ(store.runPass().built, 2);
    auto path = store.filePath("BTC-USD", Epoch);
    path += ".state";
    QFile f(QString::fromStdString(path.string()));
    ASSERT_TRUE(f.open(QIODevice::ReadWrite));
    ASSERT_TRUE(f.seek(4));
    ASSERT_EQ(f.write("\xff", 1), 1);
    f.close();
    EXPECT_TRUE(store.window("BTC-USD", Epoch, Epoch + Hour).bars.empty());
    EXPECT_EQ(store.runPass().built, 2);
}
TEST_F(FlowStoreTest, NewJournalSegmentExtendsDayWithoutRebuildingUnchangedHours) {
    fixture();
    FlowStore store(options());
    ASSERT_EQ(store.runPass().built, 2);
    const auto before = store.window("BTC-USD", Epoch, Epoch + 2 * Hour);
    Journal next(journal);
    next.snapshot(2 * Hour + 2 * Minute);
    next.trades(2 * Hour + 3 * Minute, {trade(2 * Hour + 3 * Minute, "6", 100006)});
    next.heartbeat(3 * Hour + Minute + 1);
    next.close();
    through = Epoch + 3 * Hour;
    EXPECT_TRUE(store.window("BTC-USD", Epoch, Epoch + 3 * Hour).building);
    EXPECT_EQ(store.runPass().built, 1);
    const auto after = store.window("BTC-USD", Epoch, Epoch + 3 * Hour);
    EXPECT_FALSE(after.building);
    EXPECT_EQ(after.bars.size(), before.bars.size() + 1);
    ASSERT_FALSE(after.bars.empty());
    EXPECT_EQ(after.bars.back().startMs, Epoch + 2 * Hour + 3 * Minute);
}
TEST_F(FlowStoreTest, LoadsFlowDirectoryConfigAndKeepsEmptyDefault) {
    ServerConfig cfg;
    EXPECT_TRUE(cfg.recording.flowDir.empty());
    const auto path = base / "server.yaml";
    {
        std::ofstream f(path);
        f << "server:\n  recording:\n    flow_dir: " << root.string() << "\n";
    }
    ASSERT_TRUE(ConfigLoader::loadServerConfig(path.string(), &cfg));
    EXPECT_EQ(cfg.recording.flowDir, root.string());
}
TEST_F(FlowStoreTest, ChangedJournalDuringReplayDiscardsBuild) {
    fixture();
    auto o = options();
    int records = 0;
    o.afterRecordForTest = [&](std::stop_token) {
        if (++records == 2)
            changeFingerprint();
    };
    FlowStore raced(o);
    const auto pass = raced.runPass();
    EXPECT_EQ(pass.failed, 0);
    EXPECT_EQ(pass.built, 0);
    EXPECT_FALSE(fs::exists(raced.filePath("BTC-USD", Epoch)));
    FlowStore retry(options());
    EXPECT_EQ(retry.runPass().built, 2);
    EXPECT_FALSE(retry.window("BTC-USD", Epoch, Epoch + 2 * Hour).building);
}
TEST_F(FlowStoreTest, InterruptedSourceRebuildResumesWithSameRevisionGeneration) {
    fixture();
    FlowStore original(options());
    ASSERT_EQ(original.runPass().built, 2);
    const auto old = original.window("BTC-USD", Epoch, Epoch + 2 * Hour);
    changeFingerprint();
    auto o = options();
    int commits = 0;
    o.beforeCommitForTest = [&](const fs::path &) {
        if (++commits == 1)
            throw std::runtime_error("simulated rebuild interruption");
    };
    FlowStore interrupted(o);
    EXPECT_EQ(interrupted.runPass().built, 0);
    FlowStore resumed(options());
    EXPECT_EQ(resumed.runPass().built, 2);
    const auto fresh = resumed.window("BTC-USD", Epoch, Epoch + 2 * Hour);
    ASSERT_EQ(fresh.revisions.size(), old.revisions.size());
    for (size_t i = 0; i < fresh.revisions.size(); ++i)
        EXPECT_EQ(fresh.revisions[i], old.revisions[i] + 1);
}
TEST_F(FlowStoreTest, ActiveTailAppendsDuringBuildAndServeDoNotStarveSealedHours) {
    through = Epoch + Hour;
    Journal live(journal);
    live.snapshot(0);
    live.trades(1000, {trade(800, "1", 100000)});
    live.heartbeat(Hour + Minute + 1);
    live.writer.flush();
    auto o = options();
    int catalogs = 0;
    o.afterCatalogConstructForTest = [&] { ++catalogs; };
    int records = 0;
    o.afterRecordForTest = [&](std::stop_token) {
        if (++records == 2) {
            live.heartbeat(Hour + 2 * Minute);
            live.writer.flush();
        }
    };
    FlowStore store(o);
    ASSERT_EQ(store.runPass().built, 1);
    EXPECT_EQ(catalogs, 1);
    live.heartbeat(Hour + 3 * Minute);
    live.writer.flush();
    EXPECT_EQ(store.runPass().built, 0);
    EXPECT_EQ(catalogs, 1); // only the active tail grew
    const auto reply = store.window("BTC-USD", Epoch, Epoch + Hour);
    EXPECT_FALSE(reply.building);
    ASSERT_EQ(reply.bars.size(), 1);
    EXPECT_EQ(reply.bars[0].count, 1);
    FlowStore restart(options());
    EXPECT_EQ(restart.runPass().built, 0);
    live.close();
    EXPECT_FALSE(restart.window("BTC-USD", Epoch, Epoch + Hour).building);
}
TEST_F(FlowStoreTest, LiveTailWaitAvoidsGridScanUntilFenceOrDeadline) {
    through = Epoch + Hour;
    Journal live(journal);
    live.snapshot(0);
    live.heartbeat(Hour + 1);
    live.writer.flush();
    auto o = options();
    int64_t now = through;
    int records = 0;
    o.nowMs = [&] { return now; };
    o.afterRecordForTest = [&](std::stop_token) { ++records; };
    SeedLogs logs("Flow hour build failed");
    FlowStore store(o);
    EXPECT_EQ(store.runPass().built, 0);
    now += Minute;
    EXPECT_EQ(store.runPass().built, 0);
    EXPECT_EQ(records, 0);
    EXPECT_TRUE(logs.lines.empty());
    EXPECT_TRUE(store.window("BTC-USD", Epoch, through).building);
    EXPECT_EQ(store.sealedThroughMs("BTC-USD"), Epoch);
    ++now;
    EXPECT_EQ(store.runPass().built, 0);
    ASSERT_EQ(logs.lines.size(), 1u);
    EXPECT_NE(logs.lines.front().find("count=1 reason=journal tail unavailable"), std::string::npos);
    now = through;
    live.heartbeat(Hour + Minute + 1);
    live.writer.flush();
    EXPECT_EQ(store.runPass().built, 1);
    EXPECT_GT(records, 0);
    EXPECT_EQ(store.sealedThroughMs("BTC-USD"), through);
    live.close();
}

TEST_F(FlowStoreTest, WaitingForNewestTailDoesNotDelayBacklogOrHideClockRollback) {
    Journal live(journal);
    live.snapshot(0);
    live.heartbeat(2 * Hour + 1);
    live.writer.flush();
    SeedLogs logs("Flow hour build failed");
    auto o = options();
    int64_t now = through;
    o.nowMs = [&] { return now; };
    FlowStore store(o);
    EXPECT_EQ(store.runPass().built, 1);
    EXPECT_EQ(store.sealedThroughMs("BTC-USD"), Epoch + Hour);
    EXPECT_EQ(store.runPass().built, 0);
    EXPECT_TRUE(logs.lines.empty());
    --now;
    EXPECT_EQ(store.runPass().built, 0);
    EXPECT_EQ(logs.lines.size(), 1u);
    live.close();
    now = through;
    EXPECT_EQ(store.runPass().built, 1);
    FlowStore restart(o);
    EXPECT_EQ(restart.runPass().built, 0);
    EXPECT_EQ(restart.sealedThroughMs("BTC-USD"), through);
}

TEST_F(FlowStoreTest, OpenJournalMustProveReceiveTailBeforePublishing) {
    through = Epoch + Hour;
    Journal live(journal);
    live.snapshot(0);
    live.trades(1000, {trade(800, "1", 100000)});
    live.heartbeat(Hour + 1000);
    live.writer.flush();
    FlowStore store(options());
    EXPECT_EQ(store.runPass().built, 0);
    EXPECT_TRUE(store.window("BTC-USD", Epoch, Epoch + Hour).building);
    EXPECT_FALSE(fs::exists(store.filePath("BTC-USD", Epoch)));
    live.trades(Hour + 2000, {trade(Hour - 100, "2", 100001)});
    live.heartbeat(Hour + Minute + 1);
    live.writer.flush();
    ASSERT_EQ(store.runPass().built, 1);
    const auto reply = store.window("BTC-USD", Epoch, Epoch + Hour);
    EXPECT_FALSE(reply.building);
    EXPECT_EQ(reply.bars.size(), 2);
    live.close();
}
TEST_F(FlowStoreTest, RecorderGridAndProductScalesMatchLiveModelBytes) {
    int argc = 1;
    char name[] = "flow-scale";
    char *argv[] = {name, nullptr};
    QCoreApplication app(argc, argv);
    for (const auto &[symbol, baseIncrement, quoteIncrement, bid, ask, priceScale, tickUnits, price] :
         {std::tuple<std::string, std::string, std::string, std::string, std::string, double, int64_t, double>{
              "BTC-USD", "0.00000001", "0.01", "99999", "100001", 100, 50, 100000.5},
          {"PEPE-USD", "0.01", "0.00000001", "0.0009999", "0.0010001", 100'000'000, 10, 0.0010001}}) {
        const auto caseJournal = journal / symbol;
        fs::create_directories(caseJournal);
        Journal j(caseJournal, symbol, baseIncrement, bid, ask, quoteIncrement);
        j.snapshot(0);
        j.trades(1000, {trade(800, "1", price, "BUY", symbol)});
        j.trades(Minute + 1000, {trade(Minute + 800, "2", price, "SELL", symbol)});
        j.heartbeat(Hour + Minute + 1);
        j.close();
        recordedGrid(symbol, priceScale, tickUnits, price);
        auto o = options();
        o.symbols = {symbol};
        o.journalRoot = caseJournal;
        through = Epoch + Hour;
        int replayRecords = 0;
        o.afterRecordForTest = [&](std::stop_token) { ++replayRecords; };
        FlowStore store(o);
        const auto started = std::chrono::steady_clock::now();
        ASSERT_EQ(store.runPass().built, 1) << symbol;
        const auto dayMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - started).count();
        std::cout << "flow-day symbol=" << symbol << " replay_records=" << replayRecords
                  << " build_ms=" << dayMs << '\n';
        EXPECT_EQ(replayRecords, 3); // snapshot and two trade frames, once each
        ServerConfig config;
        config.recording.enabled = false;
        config.rollerShadow.enabled = false;
        config.rollerShadow.products = {symbol};
        ServerDataModel live(config);
        FlowLiveTestAccess::stopTimer(live);
        const nlohmann::json metadata = {{"product_id", symbol}, {"base_increment", baseIncrement},
                                         {"quote_increment", quoteIncrement}};
        sentinel::roller::Grid grid;
        if (symbol == "PEPE-USD")
            grid = sentinel::roller::deriveGrid(metadata, price);
        else {
            grid.priceScale = priceScale;
            grid.nearTick = double(tickUnits) / priceScale;
        }
        live.onFlowGrid(symbol, Epoch, grid, metadata);
        sentinel::roller::JournalReader reader(caseJournal, symbol);
        sentinel::roller::JournalFeed feed(symbol);
        feed.onTrade = [&](const ::Trade &t) { live.onTrade(t); };
        sentinel::roller::JournalRecord input;
        while (reader.next(input))
            feed.apply(input);
        const auto expected = FlowLiveTestAccess::series(live, symbol, Epoch, Minute).builder.bars();
        const auto actual = store.window(symbol, Epoch, Epoch + Hour);
        ASSERT_FALSE(actual.building);
        ASSERT_EQ(actual.bars.size(), expected.size());
        ASSERT_EQ(actual.bars.size(), 2u);
        for (size_t i = 0; i < expected.size(); ++i)
            EXPECT_EQ(flow::encodeFlowBar(flow::decodeFlowBar(flow::encodeFlowBar(actual.bars[i]))),
                      flow::encodeFlowBar(flow::decodeFlowBar(flow::encodeFlowBar(expected[i]))));
        const auto decoded = flow::decodeFlowBar(flow::encodeFlowBar(actual.bars.front()));
        EXPECT_EQ(std::bit_cast<uint64_t>(decoded.nativeTick), std::bit_cast<uint64_t>(grid.nearTick));
        EXPECT_EQ(actual.bars.front().baseScale, symbol == "PEPE-USD" ? 100 : 100'000'000);
    }
}
TEST_F(FlowStoreTest, ChangedRecorderGridRebuildsDay) {
    fixture();
    recordedGrid("BTC-USD", 100, 50, 100000);
    FlowStore store(options());
    ASSERT_EQ(store.runPass().built, 2);
    const auto old = store.window("BTC-USD", Epoch, Epoch + 2 * Hour);
    ASSERT_FALSE(old.bars.empty());
    EXPECT_DOUBLE_EQ(old.bars.front().nativeTick, 0.5);
    recordedGrid("BTC-USD", 100, 50, 100000, 42, Minute);
    EXPECT_EQ(store.runPass().built, 0);
    const auto unchanged = store.window("BTC-USD", Epoch, Epoch + 2 * Hour);
    EXPECT_EQ(unchanged.revisions, old.revisions);
    FlowStore restarted(options());
    EXPECT_EQ(restarted.runPass().built, 0);
    recordedGrid("BTC-USD", 100, 25, 100000, 43);
    EXPECT_EQ(store.runPass().built, 2);
    const auto fresh = store.window("BTC-USD", Epoch, Epoch + 2 * Hour);
    ASSERT_FALSE(fresh.bars.empty());
    EXPECT_DOUBLE_EQ(fresh.bars.front().nativeTick, 0.25);
    EXPECT_EQ(fresh.revisions.front(), old.revisions.front() + 1);
}
TEST_F(FlowStoreTest, LargeSegmentStopJoinsUnderTwoSeconds) {
    Journal j(journal);
    j.snapshot(0);
    for (int i = 0; i < 30'000; ++i)
        j.heartbeat(i % (Hour - Minute));
    j.heartbeat(Hour + Minute + 1);
    j.close();
    recordedGrid("BTC-USD", 100, 50, 100000);
    const auto catalogStart = std::chrono::steady_clock::now();
    sentinel::roller::JournalReader catalog(journal, "BTC-USD");
    const auto catalogMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - catalogStart).count();
    std::cout << "large-segment catalog_ms=" << catalogMs << " files=" << catalog.files().size() << '\n';
    through = Epoch + Hour;
    auto o = options();
    o.lowerPriority = false;
    std::promise<void> entered;
    auto ready = entered.get_future();
    std::atomic<int> records{0};
    o.afterRecordForTest = [&](std::stop_token stop) {
        if (++records != 1000)
            return;
        entered.set_value();
        std::mutex mutex;
        std::condition_variable_any cv;
        std::unique_lock lock(mutex);
        cv.wait(lock, stop, [] { return false; });
    };
    FlowStore store(o);
    store.start();
    ASSERT_EQ(ready.wait_for(std::chrono::seconds(15)), std::future_status::ready);
    const auto start = std::chrono::steady_clock::now();
    store.stop();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - start).count();
    std::cout << "large-segment stop_ms=" << ms << " records=" << records << '\n';
    EXPECT_LT(ms, 2000);
    EXPECT_FALSE(fs::exists(store.filePath("BTC-USD", Epoch)));
}
TEST_F(FlowStoreTest, LargeInventoryUsesCachedCatalogAndStopsDuringStatWalk) {
    Journal j(journal);
    j.snapshot(0);
    j.heartbeat(Hour + Minute + 1);
    j.close();
    recordedGrid("BTC-USD", 100, 50, 100000);
    // 500 files keep the walk long enough to pause mid-walk at file 100 and to show the
    // catalog is built once. Each file costs several file operations per pass; 3000 of
    // them took 25 s behind fsync-heavy tests and timed the binary out (0.6 s alone).
    const auto createStart = std::chrono::steady_clock::now();
    addInventoryFiles(500);
    std::cout << "large-inventory create_ms=" << std::chrono::duration_cast<std::chrono::milliseconds>(
                     std::chrono::steady_clock::now() - createStart).count() << '\n';
    const auto ctorStart = std::chrono::steady_clock::now();
    sentinel::roller::JournalReader catalog(journal, "BTC-USD");
    const auto ctorMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - ctorStart).count();
    std::cout << "large-inventory constructor_ms=" << ctorMs << " files=" << catalog.files().size() << '\n';
    ASSERT_GE(catalog.files().size(), 501u);
    through = Epoch + Hour;
    auto o = options();
    o.lowerPriority = false;
    std::atomic<int> constructors{0}, walked{0};
    std::atomic<bool> pauseWalk{false};
    std::promise<void> entered;
    auto ready = entered.get_future();
    o.afterCatalogConstructForTest = [&] { ++constructors; };
    o.afterInventoryFileForTest = [&](std::stop_token stop) {
        if (!pauseWalk || ++walked != 100)
            return;
        entered.set_value();
        std::mutex mutex;
        std::condition_variable_any cv;
        std::unique_lock lock(mutex);
        cv.wait(lock, stop, [] { return false; });
    };
    FlowStore store(o);
    ASSERT_EQ(store.runPass().built, 1);
    ASSERT_EQ(constructors, 1);
    pauseWalk = true;
    store.start();
    ASSERT_EQ(ready.wait_for(std::chrono::seconds(15)), std::future_status::ready);
    const auto start = std::chrono::steady_clock::now();
    store.stop();
    const auto stopMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - start).count();
    std::cout << "large-inventory stop_ms=" << stopMs << " walked=" << walked << '\n';
    EXPECT_LT(stopMs, 2000);
    EXPECT_EQ(constructors, 1);
}
TEST_F(FlowStoreTest, TornStatePreservesRevisionHintAndScaleVersionRebuilds) {
    fixture();
    FlowStore original(options());
    ASSERT_EQ(original.runPass().built, 2);
    const auto old = original.window("BTC-USD", Epoch, Epoch + 2 * Hour);
    auto path = original.filePath("BTC-USD", Epoch);
    path += ".state";
    QFile file(QString::fromStdString(path.string()));
    ASSERT_TRUE(file.open(QIODevice::ReadWrite));
    // Flip the last byte (the SHA-256 tail) rather than overwrite it: the digest covers
    // journal mtimes, so a fixed replacement byte equals the original 1 run in 256 and
    // leaves the sidecar intact.
    ASSERT_TRUE(file.seek(file.size() - 1));
    const char last = file.read(1).at(0);
    ASSERT_TRUE(file.seek(file.size() - 1));
    const char flipped = char(last ^ 1);
    ASSERT_EQ(file.write(&flipped, 1), 1);
    file.close();
    FlowStore repaired(options());
    ASSERT_EQ(repaired.runPass().built, 2);
    const auto newer = repaired.window("BTC-USD", Epoch, Epoch + 2 * Hour);
    ASSERT_FALSE(newer.revisions.empty());
    EXPECT_EQ(newer.revisions.front(), old.revisions.front() + 1);
    ASSERT_TRUE(file.open(QIODevice::ReadWrite));
    ASSERT_TRUE(file.seek(4));
    ASSERT_EQ(file.write("\0", 1), 1);
    file.close();
    FlowStore versioned(options());
    ASSERT_EQ(versioned.runPass().built, 2);
    const auto fresh = versioned.window("BTC-USD", Epoch, Epoch + 2 * Hour);
    ASSERT_FALSE(fresh.revisions.empty());
    EXPECT_EQ(fresh.revisions.front(), newer.revisions.front() + 1);
}
} // namespace

TEST_F(FlowStoreTest, ClosedAbsentDaysAreTerminalOnBothPathsWithoutMovingSeal) {
    fixture();
    through = 0; // Source discovery must not depend on a recorder watermark.
    FlowStore store(options());
    const auto unknown = store.window("BTC-USD", Epoch - 48 * Hour, Epoch - 47 * Hour);
    EXPECT_TRUE(unknown.building); // No inventory yet: do not guess absence.
    EXPECT_EQ(store.runPass().failed, 0u);
    for (const auto from : {Epoch - 48 * Hour, Epoch - 12 * Hour}) {
        const auto minute = store.window("BTC-USD", from, from + Hour);
        const auto second = store.buildWindow("BTC-USD", from, from + Hour);
        for (const auto* result : {&minute, &second}) {
            ASSERT_EQ(result->ranges.size(), 1u);
            EXPECT_EQ(result->ranges.front().status, "unrecorded");
            EXPECT_EQ(result->ranges.front().revision, 0u);
            EXPECT_TRUE(result->bars.empty());
            EXPECT_FALSE(result->building);
        }
    }
    EXPECT_EQ(store.sealedThroughMs("BTC-USD"), 0);
}
TEST_F(FlowStoreTest, EmptyInventoryDistinguishesClosedDayFromTodayAndFuture) {
    through = 0;
    FlowStore store(options());
    EXPECT_EQ(store.runPass().failed, 0u);
    for (const auto from : {Epoch - 48 * Hour, Epoch, Epoch + 24 * Hour}) {
        const auto minute = store.window("BTC-USD", from, from + Hour);
        const auto second = store.buildWindow("BTC-USD", from, from + Hour);
        const bool closed = from < Epoch;
        ASSERT_EQ(minute.ranges.size(), 1u);
        ASSERT_EQ(second.ranges.size(), 1u);
        EXPECT_EQ(minute.ranges.front().status, closed ? "unrecorded" : "building");
        EXPECT_EQ(second.ranges.front().status, closed ? "unrecorded" : "partial");
        EXPECT_EQ(minute.building, !closed);
    }
}
TEST_F(FlowStoreTest, MissingDayBetweenJournalsIsNotBuiltFromOlderSnapshot) {
    Journal older(journal);
    older.snapshot(-72 * Hour); older.heartbeat(-72 * Hour + Minute); older.close();
    fixture();
    FlowStore store(options());
    store.runPass();
    const auto from = Epoch - 36 * Hour;
    EXPECT_FALSE(fs::exists(store.filePath("BTC-USD", Epoch - 48 * Hour)));
    EXPECT_EQ(store.window("BTC-USD", from, from + Hour).ranges.front().status, "unrecorded");
    EXPECT_EQ(store.buildWindow("BTC-USD", from, from + Hour).ranges.front().status, "unrecorded");
}
TEST_F(FlowStoreTest, DiscoveredJournalReplacesAbsenceAndBuildsWithJournalGridFallback) {
    through = 0;
    FlowStore store(options());
    store.runPass();
    const auto from = Epoch - 24 * Hour;
    ASSERT_EQ(store.window("BTC-USD", from, from + Minute).ranges.front().status, "unrecorded");
    Journal j(journal);
    j.snapshot(-24 * Hour);
    j.trades(-24 * Hour + 1000, {trade(-24 * Hour + 800, "10", 100000)});
    j.trades(-24 * Hour + 2 * Minute, {trade(-24 * Hour + 2 * Minute, "11", 100000)});
    j.heartbeat(-23 * Hour + Minute + 1); j.close();
    store.runPass(); // Publish the newly discovered source without building it yet.
    const auto pending = store.window("BTC-USD", from, from + Minute);
    ASSERT_EQ(pending.ranges.front().status, "building");
    EXPECT_TRUE(pending.building);
    const auto second = store.buildWindow("BTC-USD", from, from + Minute);
    ASSERT_EQ(second.ranges.front().status, "partial"); // earliest minute has no preceding witness
    ASSERT_EQ(store.buildWindow("BTC-USD", from + Minute, from + 2 * Minute).ranges.front().status,
              "complete"); // witnessed empty minute, no FLD1 needed
    ASSERT_EQ(second.bars.size(), 1u);
    through = from + Hour;
    ASSERT_EQ(store.runPass().built, 1u);
    const auto built = store.window("BTC-USD", from, from + Minute);
    ASSERT_EQ(built.ranges.front().status, "complete");
    ASSERT_EQ(built.bars.size(), 1u);
    EXPECT_EQ(built.ranges.front().revision, 1u);
    EXPECT_EQ(built.revisions.front(), 1u);
}
TEST_F(FlowStoreTest, NextDayReceiveTailCanContainPreviousDaysTrade) {
    Journal j(journal);
    j.snapshot(0);
    j.trades(1000, {trade(-1000, "late-midnight", 100000)});
    j.heartbeat(Minute + 1); j.close();
    FlowStore store(options());
    store.runPass();
    const auto from = Epoch - Minute;
    EXPECT_EQ(store.window("BTC-USD", from, Epoch).ranges.front().status, "partial");
    const auto second = store.buildWindow("BTC-USD", from, Epoch);
    EXPECT_EQ(second.ranges.front().status, "partial");
    // The existing before-first-record guard stays conservative at this boundary.
    EXPECT_NE(second.ranges.front().status, "unrecorded");
}

TEST_F(FlowStoreTest, MidnightNeedsNewInventoryBeforeDeclaringYesterdayAbsent) {
    int64_t now = Epoch + Hour;
    auto o = options(); o.nowMs = [&] { return now; };
    through = 0;
    FlowStore store(o);
    store.runPass();
    now = Epoch + 25 * Hour;
    EXPECT_EQ(store.window("BTC-USD", Epoch, Epoch + Hour).ranges.front().status, "building");
    store.runPass();
    EXPECT_EQ(store.window("BTC-USD", Epoch, Epoch + Hour).ranges.front().status, "unrecorded");
}
TEST_F(FlowStoreTest, InventoryFailureWithdrawsAbsenceProof) {
    through = 0;
    FlowStore store(options());
    store.runPass();
    const auto from = Epoch - 48 * Hour;
    ASSERT_EQ(store.window("BTC-USD", from, from + Hour).ranges.front().status, "unrecorded");
    fs::rename(journal, base / "offline-journal"); // Synthetic fixture only.
    EXPECT_EQ(store.runPass().failed, 1u);
    EXPECT_EQ(store.window("BTC-USD", from, from + Hour).ranges.front().status, "building");
}

TEST_F(FlowStoreTest, CorruptFlowFileIsNotEvidenceOfUnrecordedHistory) {
    through = 0;
    FlowStore store(options());
    store.runPass();
    const auto from = Epoch - 48 * Hour;
    const auto path = store.filePath("BTC-USD", from);
    fs::create_directories(path.parent_path());
    std::ofstream(path) << "corrupt synthetic FLD1";
    EXPECT_EQ(store.window("BTC-USD", from, from + Hour).ranges.front().status, "building");
    EXPECT_EQ(store.buildWindow("BTC-USD", from, from + Hour).ranges.front().status, "partial");
}

TEST_F(FlowStoreTest, FirstJournalAt0453LeavesLeadingClosedHoursUnrecorded) {
    constexpr auto day = Epoch - 24 * Hour;
    Journal j(journal);
    j.snapshot(-20 * Hour + 53 * Minute);
    j.heartbeat(Minute + 1); j.close();
    through = 0;
    FlowStore store(options());
    ASSERT_EQ(store.runPass().failed, 0u);
    for (int h = 0; h < 4; ++h) {
        const auto from = day + h * Hour;
        const auto minute = store.window("BTC-USD", from, from + Hour);
        const auto second = store.buildWindow("BTC-USD", from, from + Hour);
        ASSERT_EQ(minute.ranges.size(), 1u);
        ASSERT_EQ(second.ranges.size(), 1u);
        EXPECT_EQ(minute.ranges.front().status, "unrecorded");
        EXPECT_EQ(second.ranges.front().status, "unrecorded");
        EXPECT_FALSE(minute.building);
        EXPECT_TRUE(minute.bars.empty());
        EXPECT_TRUE(second.bars.empty());
    }
    // The hour containing the first segment must still await its build.
    EXPECT_EQ(store.window("BTC-USD", day + 4 * Hour, day + 5 * Hour).ranges.front().status, "building");
    through = Epoch;
    ASSERT_EQ(store.runPass().built, 20u);
    const auto leading = store.window("BTC-USD", day, day + 4 * Hour);
    EXPECT_FALSE(leading.building);
    for (const auto& range : leading.ranges) EXPECT_EQ(range.status, "unrecorded");
    for (int h = 0; h < 4; ++h) {
        const auto from = day + h * Hour;
        EXPECT_EQ(store.buildWindow("BTC-USD", from, from + Hour).ranges.front().status,
                  "unrecorded");
    }
    EXPECT_EQ(store.window("BTC-USD", day + 4 * Hour, day + 5 * Hour).ranges.front().status, "complete");
}
TEST_F(FlowStoreTest, LeadingHourProofRequiresAbsentPreviousDay) {
    Journal j(journal);
    j.snapshot(-20 * Hour + Minute); j.close(); // First segment opens at 04:01.
    through = 0;
    FlowStore store(options());
    ASSERT_EQ(store.runPass().failed, 0u);
    constexpr auto day = Epoch - 24 * Hour;
    EXPECT_EQ(store.window("BTC-USD", day + 3 * Hour, day + 4 * Hour).ranges.front().status, "unrecorded");
    EXPECT_EQ(store.window("BTC-USD", day + 2 * Hour, day + 3 * Hour).ranges.front().status, "unrecorded");
    Journal previous(journal);
    previous.snapshot(-25 * Hour); previous.close();
    ASSERT_EQ(store.runPass().failed, 0u);
    EXPECT_EQ(store.window("BTC-USD", day + 3 * Hour, day + 4 * Hour).ranges.front().status, "building");
    EXPECT_EQ(store.window("BTC-USD", day + 2 * Hour, day + 3 * Hour).ranges.front().status, "building");
}
TEST_F(FlowStoreTest, MissingPreviouslyInventoriedProductDirectoryWithdrawsProof) {
    fixture();
    through = 0;
    FlowStore store(options());
    ASSERT_EQ(store.runPass().failed, 0u);
    const auto from = Epoch - 48 * Hour;
    ASSERT_EQ(store.window("BTC-USD", from, from + Hour).ranges.front().status, "unrecorded");
    const auto product = journal / "BTC-USD", offline = base / "offline-product";
    fs::rename(product, offline); // Synthetic fixture; the journal root stays available.
    ASSERT_TRUE(fs::is_directory(journal));
    EXPECT_THROW(store.buildWindow("BTC-USD", from, from + Hour), std::runtime_error);
    EXPECT_EQ(store.window("BTC-USD", from, from + Hour).ranges.front().status, "building");
    EXPECT_EQ(store.runPass().failed, 1u);
    EXPECT_EQ(store.window("BTC-USD", from, from + Hour).ranges.front().status, "building");
    // A second-history request must not republish an empty root-fallback catalog.
    EXPECT_THROW(store.buildWindow("BTC-USD", from, from + Hour), std::runtime_error);
    EXPECT_EQ(store.window("BTC-USD", from, from + Hour).ranges.front().status, "building");
    EXPECT_EQ(store.runPass().failed, 1u);
    fs::rename(offline, product);
    EXPECT_EQ(store.runPass().failed, 0u);
    EXPECT_EQ(store.window("BTC-USD", from, from + Hour).ranges.front().status, "unrecorded");
}
TEST_F(FlowStoreTest, MissingPreviouslyEmptyProductDirectoryIsNotAnEmptyInventory) {
    fs::create_directory(journal / "BTC-USD");
    through = 0;
    FlowStore store(options());
    ASSERT_EQ(store.runPass().failed, 0u);
    fs::rename(journal / "BTC-USD", base / "offline-empty-product");
    EXPECT_EQ(store.runPass().failed, 1u);
    EXPECT_EQ(store.window("BTC-USD", Epoch - 48 * Hour, Epoch - 47 * Hour).ranges.front().status, "building");
}

TEST_F(FlowStoreTest, SurvivingMinuteFileWithNoProductJournalsCannotProveSeconds) {
    Journal j(journal);
    j.snapshot(-24 * Hour);
    j.trades(-24 * Hour + 1000, {trade(-24 * Hour + 800, "stored", 100000)});
    j.heartbeat(-23 * Hour + Minute + 1); j.close();
    through = Epoch - 23 * Hour;
    {
        FlowStore store(options());
        ASSERT_EQ(store.runPass().built, 1u);
        ASSERT_EQ(store.window("BTC-USD", Epoch - 24 * Hour, through).bars.size(), 1u);
    }
    fs::rename(journal / "BTC-USD", base / "offline-product");
    // A fresh store has never inventoried the product directory. Root fallback
    // is allowed, but the persisted minute file still cannot prove second data.
    FlowStore restarted(options());
    ASSERT_EQ(restarted.runPass().failed, 0u);
    const auto second = restarted.buildWindow("BTC-USD", Epoch - 24 * Hour, through);
    ASSERT_EQ(second.ranges.size(), 1u);
    EXPECT_EQ(second.ranges.front().status, "partial");
    EXPECT_TRUE(second.bars.empty());
}
