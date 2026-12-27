#include "roller/Roller.hpp"
#include "roller/ShadowRoller.hpp"
#include "../support/TestPaths.hpp"
#include "../support/SequencedWriter.hpp"
#include "roller/ResnapshotPolicy.hpp"
#include "marketdata/dispatch/BookParser.hpp"
#include "legacy_v2_fixture.hpp"
#include "Crc32.hpp"
#include <gtest/gtest.h>
#include <QTemporaryDir>
#include <QFile>
#include <QCryptographicHash>
#include <fstream>
#include <future>

using namespace sentinel;
using namespace sentinel::roller;
using nlohmann::json;
namespace fs = std::filesystem;
namespace {
constexpr int64_t Epoch=1'798'761'600'000; // 2027-01-01 UTC, aligned day
json metadata(std::string product="BTC-USD") {
    return {{"product_metadata",{{"product_id",product},{"quote_increment","0.01"},{"base_increment","0.00000001"}}}};
}
capture::Record record(int64_t ms,capture::Kind kind,std::string payload,uint64_t conn=1) {
    return {kind,{(Epoch+ms)*1'000'000,(ms+1)*1'000'000},conn,std::move(payload)};
}
std::string snapshot(std::string product="BTC-USD") {
    return json({{"channel","l2_data"},{"events",json::array({{{"type","snapshot"},{"product_id",product},
        {"updates",json::array({{{"side","bid"},{"price_level","99999.99"},{"new_quantity","2"}},
                               {{"side","offer"},{"price_level","100000.01"},{"new_quantity","3"}},
                               {{"side","bid"},{"price_level","99998"},{"new_quantity","0"}}})}}})}}).dump();
}
std::string update(int i) {
    return json({{"channel","l2_data"},{"events",json::array({{{"type","update"},{"product_id","BTC-USD"},
        {"updates",json::array({{{"side","bid"},{"price_level","99999.99"},{"new_quantity",std::to_string(2+i%7)}}})}}})}}).dump();
}
std::vector<fs::path> paths(const fs::path& root,std::string extension) {
    std::vector<fs::path> out;
    for(const auto& e:fs::recursive_directory_iterator(root)) if(e.path().extension()==extension) out.push_back(e.path());
    std::sort(out.begin(),out.end()); return out;
}
std::string contents(const fs::path& path) { std::ifstream in(path,std::ios::binary); return {std::istreambuf_iterator<char>(in),{}}; }
void save(const fs::path& path,const std::string& bytes) { std::ofstream out(path,std::ios::binary); out<<bytes; }
std::map<std::string,std::string> files(const fs::path& root) {
    std::map<std::string,std::string> out;
    for(const auto& p:paths(root,".hmc2")) out[fs::relative(p,root).string()]=contents(p);
    return out;
}
void fixture(const fs::path& root,int seconds=245,bool seal=true) {
    capture::WriterConfig c; c.root=QString::fromStdString(root.string()); c.fsyncBlocks=0;
    testsupport::SequencedWriter w(c,metadata());
    w.append(record(0,capture::Kind::TransportUp,"{}"));
    w.append(record(0,capture::Kind::Frame,snapshot()));
    for(int t=1;t<=seconds;++t) w.append(record(t*1000,capture::Kind::Frame,t%5==0?update(t):"{\"channel\":\"heartbeats\"}"));
    if(seal) w.close(); else w.flush();
}
RollOptions options(const fs::path& raw,const fs::path& out) { return {raw,out,"BTC-USD",Epoch,Epoch+240'000}; }
}
TEST(Roller, PriceIndependentGridSharesMetadataOverridesAndValidation) {
    auto meta = metadata()["product_metadata"];
    meta["quote_increment"] = "0.25"; meta["base_increment"] = "0.1";
    for (const auto overrides : {json::object(), json{{"near_tick",1.1},{"deep_tick",7.1},{"size_floor",0.5}}}) {
        const auto fixed = priceIndependentGrid(meta, overrides); ASSERT_TRUE(fixed);
        for (const auto price : {10., 3000., 100000.}) {
            const auto derived = deriveGrid(meta, price, overrides);
            EXPECT_EQ(fixed->priceScale, derived.priceScale);
            EXPECT_EQ(fixed->nearTick, derived.nearTick);
            EXPECT_EQ(fixed->deepTick, derived.deepTick);
            EXPECT_EQ(fixed->sizeFloor, derived.sizeFloor);
        }
    }
    EXPECT_THROW(priceIndependentGrid(meta, {{"deep_tick",-1}}), std::runtime_error);
    meta["product_id"] = "ETH-USD"; EXPECT_FALSE(priceIndependentGrid(meta));
    meta["product_id"] = "BTC-USD"; meta["base_increment"] = "bad";
    EXPECT_THROW(priceIndependentGrid(meta), std::runtime_error);
}

TEST(Roller, GridsAndClamping) {
    struct Case {const char* p;double price;const char* quote;double scale,near,deep;};
    for(const auto& c:std::vector<Case>{{"BTC-USD",100000,"0.01",100,1,5},{"ETH-USD",4000,"0.01",100,.5,2},
        {"SOL-USD",200,"0.01",100,.02,.1},{"DOGE-USD",.2,"0.00001",1e5,.00002,.0001},
        {"PEPE-USD",.00001,"0.00000001",1e8,1e-8,5e-8},{"FARTCOIN-USD",1,"0.00001",1e5,.0001,.0005},
        {"AVAX-USD",30,"0.001",1000,.002,.01}}) {
        auto m=metadata(c.p)["product_metadata"]; m["quote_increment"]=c.quote;
        m["base_increment"] = std::string(c.p)=="DOGE-USD" ? "0.1" :
            std::string(c.p)=="PEPE-USD" ? "1" : std::string(c.p)=="FARTCOIN-USD" ? "0.01" : "0.00000001";
        const auto g=deriveGrid(m,c.price);
        EXPECT_DOUBLE_EQ(g.priceScale,c.scale)<<c.p;
        EXPECT_DOUBLE_EQ(g.nearTick,c.near)<<c.p;
        EXPECT_DOUBLE_EQ(g.deepTick,c.deep)<<c.p;
        EXPECT_DOUBLE_EQ(g.sizeFloor,std::stod(m["base_increment"].get<std::string>()));
    }
    auto m=metadata("ETH-USD")["product_metadata"];
    EXPECT_DOUBLE_EQ(deriveGrid(m,100,{{"near_tick",.001}}).nearTick,.01);
    EXPECT_THROW(deriveGrid(m,0),std::runtime_error);
    EXPECT_THROW(deriveGrid(m,100,{{"price_scale",1}}),std::runtime_error);
    EXPECT_THROW(deriveGrid(m,100,{{"deep_tick",-1}}),std::runtime_error);
    // Explicit ticks still win independently of the default ladder policy.
    const auto explicitDeep=deriveGrid(m,4000,{{"deep_tick",3}});
    EXPECT_DOUBLE_EQ(explicitDeep.nearTick,.5); EXPECT_DOUBLE_EQ(explicitDeep.deepTick,3);
    const auto explicitBoth=deriveGrid(m,4000,{{"near_tick",.02},{"deep_tick",.07}});
    EXPECT_DOUBLE_EQ(explicitBoth.nearTick,.02); EXPECT_DOUBLE_EQ(explicitBoth.deepTick,.07);
    // A native increment between rungs: .03 -> .05 -> .1, then round deep to .12.
    m["quote_increment"]="0.03";
    const auto native=deriveGrid(m,100);
    EXPECT_DOUBLE_EQ(native.nearTick,.03); EXPECT_DOUBLE_EQ(native.deepTick,.12);
    m["quote_increment"]="bad"; EXPECT_THROW(deriveGrid(m,100),std::runtime_error);
}
TEST(Roller, KalshiHeaderInventoryFrameDeliveryAndNoSnapshotAnchor) {
    for (const auto& symbol : {std::string("KXNBAGAME-26NOV18PHIORL-") + std::string(25, 'A'), std::string("KXTEST-1.5")}) {
        QTemporaryDir temp(testpaths::qenv("ROLLER_TEST_ROOT", "/test-XXXXXX")); ASSERT_TRUE(temp.isValid());
        capture::WriterConfig cfg; cfg.root = temp.path(); cfg.symbol = symbol; cfg.fsyncBlocks = 0;
        const json meta = {{"venue", "kalshi"}, {"product_metadata", {{"product_id", symbol}}},
            {"instrument", {{"price_min", "0.0000"}, {"price_max", "1.0000"}, {"size_increment", "0.01"},
                {"price_ranges", json::array({{{"start", "0.0000"}, {"end", "1.0000"}, {"step", "0.0100"}}})}}}};
        capture::Writer writer(cfg, meta);
        writer.append(record(0, capture::Kind::CaptureStarted, "{}"));
        writer.append(record(1, capture::Kind::Frame, R"({"type":"orderbook_delta","msg":{"price":"0.5600","delta":"86.65"}})"));
        writer.close();
        JournalReader reader(temp.path().toStdString(), symbol);
        ASSERT_EQ(reader.files().size(), 1); EXPECT_EQ(reader.files()[0].venue, Venue::Kalshi);
        EXPECT_EQ(*reader.files()[0].instrument, meta.at("instrument"));
        JournalRecord r; ASSERT_TRUE(reader.next(r)); EXPECT_EQ(r.record.kind, capture::Kind::CaptureStarted);
        JournalFeed feed(symbol);
        feed.apply(r); // Account for the shared initial journal boundary first.
        int invalid = 0, updates = 0, snapshots = 0;
        feed.onInvalid = [&](auto, const auto&) { ++invalid; };
        feed.onUpdates = [&](auto, auto, auto) { ++updates; };
        feed.onSnapshot = [&](auto, auto, auto) { ++snapshots; };
        ASSERT_TRUE(reader.next(r)); EXPECT_EQ(r.record.kind, capture::Kind::Frame);
        EXPECT_NO_THROW(feed.apply(r));
        EXPECT_EQ(invalid, 1); EXPECT_EQ(updates, 0); EXPECT_EQ(snapshots, 0);
        EXPECT_FALSE(JournalFeed::coldEntry(reader, Epoch + 100));
    }
}
TEST(Roller, ReaderVersionsPositionsAndOpenPolling) {
    QTemporaryDir temp(testpaths::qenv("ROLLER_TEST_ROOT", "/test-XXXXXX")); fs::path root=temp.path().toStdString();
    fixture(root/"v1",2,false);
    JournalReader reader(root/"v1","BTC-USD"); JournalRecord r;
    std::vector<JournalRecord> records;
    while(reader.next(r)) records.push_back(r);
    auto stamped=json::parse(snapshot()); stamped["sequence_num"]=0; // first frame after the fixture's transport-up
    ASSERT_EQ(records.size(),4); EXPECT_TRUE(reader.pending()); EXPECT_EQ(records[1].record.payload,stamped.dump());
    JournalReader resume(root/"v1","BTC-USD",records[1].pos);
    ASSERT_TRUE(resume.next(r)); EXPECT_EQ(r.pos,records[1].pos); EXPECT_EQ(r.record.payload,stamped.dump());
    auto invalid=records[1].pos; invalid.record=999;
    EXPECT_THROW({JournalReader bad(root/"v1","BTC-USD",invalid); while(bad.next(r)) {}},std::runtime_error);
    capture::WriterConfig c; c.root=QString::fromStdString((root/"v2").string()); c.fsyncBlocks=0;
    auto m=metadata(); m["connection_products"]={"BTC-USD","ETH-USD"}; m["routing"]="product-ranges-v2"; m["run_id"]="v2-fixture";m["run_started_system_ns"]=Epoch*1'000'000;
    auto w=capture::LegacyV2FixtureWriter::make(c,m);
    w->append(record(0,capture::Kind::Frame,snapshot()));
    w->append(record(1000,capture::Kind::FrameReference,"{\"sequence_gaps\":0}")); w->close();
    JournalReader v2(root/"v2","BTC-USD"); ASSERT_TRUE(v2.next(r)); EXPECT_EQ(r.version,2);
    ASSERT_TRUE(v2.next(r)); EXPECT_EQ(r.record.kind,capture::Kind::FrameReference);
    EXPECT_FALSE(v2.next(r)); EXPECT_FALSE(v2.pending());
}
TEST(Roller, PendingFramingDeferredUntilSealedOrSuperseded) {
    QTemporaryDir temp(testpaths::qenv("ROLLER_TEST_ROOT", "/test-XXXXXX")); fs::path root=temp.path().toStdString(); fixture(root,3);
    const auto path=paths(root,".rawl2")[0]; const auto original=contents(path);
    const auto scan=capture::scan(QString::fromStdString(path.string()));
    ASSERT_GE(scan.index.size(),2);
    auto broken=original;
    broken[scan.index[0].offset]='X';
    // Sealed file: later valid framing is interior damage even in tailing mode.
    save(path,broken);
    EXPECT_THROW({capture::RecordReader reader(QString::fromStdString(path.string()),true); capture::Record r; while(reader.next(r)){}},std::runtime_error);
    // Open file with the same bytes: defer the interior-framing judgment.
    broken.resize(original.find("IDX1",scan.index.back().offset)); save(path,broken);
    capture::RecordReader open(QString::fromStdString(path.string()),true); capture::Record r;
    EXPECT_FALSE(open.next(r)); EXPECT_TRUE(open.result().pendingTail); EXPECT_FALSE(open.result().tornTail);
    { JournalReader pending(root,"BTC-USD"); JournalRecord item; ASSERT_TRUE(pending.next(item)); EXPECT_TRUE(item.gapBefore); while(pending.next(item)) {} EXPECT_TRUE(pending.pending()); }
    // A newer run's header, independent of filenames/mtime, seals the old tail's fate.
    capture::WriterConfig cfg;cfg.root=QString::fromStdString(root.string());cfg.fsyncBlocks=0;
    auto meta=metadata();meta["run_id"]="superseding-run";
    meta["run_started_system_ns"]=scan.header.at("run_started_system_ns").get<int64_t>()+1;
    meta["connection_products"]={"BTC-USD","ETH-USD"};meta["routing"]="product-ranges-v2";
    auto newer=capture::LegacyV2FixtureWriter::make(cfg,meta);
    newer->append(record(5000,capture::Kind::Frame,snapshot()));newer->close();
    JournalReader superseded(root,"BTC-USD");
    JournalRecord item;
    // Skip the damaged first block, but deliver every intact successor in order.
    const auto oldRun = scan.header.at("run_id").get<std::string>();
    for (size_t i = 1; i < scan.index.size(); ++i) {
        for (uint32_t j = 0; j < scan.index[i].records; ++j) {
            ASSERT_TRUE(superseded.next(item));
            EXPECT_EQ(item.pos, (JournalPos{"BTC-USD", oldRun, scan.index[i].ordinal, j}));
            EXPECT_EQ(item.gapBefore, i == 1 && j == 0);
        }
    }
    ASSERT_TRUE(superseded.next(item));
    EXPECT_EQ(item.pos.run, "superseding-run");
    EXPECT_EQ(item.record.payload, snapshot());
    EXPECT_TRUE(item.gapBefore);
    // Check before the newer file's EOF overwrites the old file's pending state.
    EXPECT_FALSE(superseded.pending());
    EXPECT_EQ(superseded.damaged(), 2u); // corrupt block and missing closing index
    EXPECT_FALSE(superseded.next(item));
    EXPECT_THROW(capture::scan(QString::fromStdString(path.string())),std::runtime_error);
    // Complete CRC errors are never pending.
    broken=original; broken[scan.index[0].offset+44]^=1; save(path,broken);
    EXPECT_THROW({capture::RecordReader bad(QString::fromStdString(path.string()),true); while(bad.next(r)){}},std::runtime_error);
    // Genuine terminal partial block remains recoverable when superseded.
    broken=original.substr(0,scan.index.back().offset+8); save(path,broken);
    EXPECT_TRUE(capture::scan(QString::fromStdString(path.string())).tornTail);
}
TEST(Roller, FeedFiltersProductsClocksAndLifecycle) {
    JournalFeed feed("BTC-USD"); int ticks=0,snaps=0,updates=0,invalid=0,trades=0;
    int64_t time=0;
    feed.onTick=[&](int64_t t){++ticks;time=t;};
    feed.onSnapshot=[&](int64_t t,int64_t local,std::vector<recording::Level> levels){++snaps;EXPECT_EQ(t,local);EXPECT_EQ(levels.size(),2);};
    feed.onUpdates=[&](int64_t,int64_t,std::vector<recording::Level>){++updates;};
    feed.onInvalid=[&](int64_t,const std::string&){++invalid;};
    feed.onTrade=[&](const Trade& t){++trades;EXPECT_EQ(t.timestamp.time_since_epoch(),std::chrono::milliseconds(Epoch+6000));};
    testsupport::SequenceStamp stamp;
    const auto apply=[&](int64_t ms,capture::Kind kind,std::string p){feed.apply({stamp(record(ms,kind,std::move(p))),{"BTC-USD","run",0,0},{},false,2});};
    auto withBadTime=json::parse(snapshot());withBadTime["timestamp"]="";
    apply(0,capture::Kind::Frame,withBadTime.dump());
    apply(1000,capture::Kind::Frame,snapshot("ETH-USD"));
    apply(2000,capture::Kind::BookInvalidated,"{\"product\":\"ETH-USD\"}");
    apply(3000,capture::Kind::Frame,update(0)); EXPECT_EQ(updates,1);
    apply(4000,capture::Kind::BookInvalidated,"{\"product\":\"BTC-USD\"}");
    apply(5000,capture::Kind::Frame,update(0)); EXPECT_EQ(updates,1);
    apply(6000,capture::Kind::Frame,"{\"channel\":\"market_trades\",\"events\":[{\"trades\":[{\"product_id\":\"BTC-USD\",\"price\":\"100\",\"size\":\"1\"}]}]}");
    apply(7000,capture::Kind::FrameReference,R"({"first_seq":0,"last_seq":4,"count":5,"sequence_gaps":0})");
    EXPECT_EQ(ticks,8);EXPECT_EQ(snaps,1);EXPECT_EQ(invalid,2);EXPECT_EQ(trades,1);EXPECT_EQ(time,Epoch+7000);
}
TEST(Roller, FeedSortsWholeTradeFramesAndDedupesResentSnapshots) {
    QTemporaryDir temp(testpaths::qenv("ROLLER_TEST_ROOT", "/trades-XXXXXX"));
    ASSERT_TRUE(temp.isValid());
    const auto trade=[](const char* id,const char* time,const char* product="BTC-USD",const char* price="100") {
        return json{{"product_id",product},{"trade_id",id},{"time",time},
                    {"side","BUY"},{"price",price},{"size","1"}};
    };
    const auto one=trade("1","2027-01-01T00:00:01.000Z");
    const auto two=trade("2","2027-01-01T00:00:02.000Z");
    const auto ten=trade("10","2027-01-01T00:00:02.000Z");
    const auto opaque=trade("1x","2027-01-01T00:00:02.000Z");
    const auto newest=trade("900","2027-01-01T00:00:06.000Z");
    const auto later=trade("3","2027-01-01T00:00:07.000Z");
    const auto foreign=trade("1","2027-01-01T00:00:00.000Z","ETH-USD");
    const auto duplicateTwo=trade("2","2027-01-01T00:00:02.000Z","BTC-USD","200");
    const json first={{"channel","market_trades"},{"trades",json::array({newest,opaque,ten,two})},
        {"events",json::array({{{"type","update"},{"trades",json::array({duplicateTwo,one,foreign})}}})}};
    const json resent={{"channel","market_trades"},{"events",json::array({
        {{"type","snapshot"},{"trades",json::array({later,newest,opaque,ten,two,one,foreign})}}})}};
    capture::WriterConfig config;config.root=temp.path();config.fsyncBlocks=0;
    {
        testsupport::SequencedWriter writer(config,metadata());
        writer.append(record(0,capture::Kind::TransportUp,"{}"));
        writer.append(record(6000,capture::Kind::Frame,first.dump()));
        writer.append(record(7000,capture::Kind::TransportDown,"{}"));
        writer.append(record(8000,capture::Kind::TransportUp,"{}",2));
        writer.append(record(9000,capture::Kind::Frame,resent.dump(),2)); // Reconnect snapshot.
        writer.append(record(10000,capture::Kind::Frame,resent.dump(),2)); // Mid-connection snapshot.
        auto repeated=resent;repeated["events"][0]["type"]="update";
        writer.append(record(11000,capture::Kind::Frame,repeated.dump(),2));
        writer.close();
    }
    JournalFeed feed("BTC-USD"),eth("ETH-USD");
    std::vector<Trade> emitted;std::vector<std::string> foreignIds;
    feed.onTrade=[&](const Trade& t){emitted.push_back(t);};
    eth.onTrade=[&](const Trade& t){foreignIds.push_back(t.trade_id);};
    JournalReader reader(temp.path().toStdString(),"BTC-USD");JournalRecord input;
    while(reader.next(input)){feed.apply(input);eth.apply(input);}
    ASSERT_EQ(emitted.size(),6u); // Pre-fix emits 24 BTC trades, including the re-sent IDs.
    std::vector<std::string> ids;
    for(const auto& t:emitted) ids.push_back(t.trade_id);
    EXPECT_EQ(ids,(std::vector<std::string>{"1","2","10","1x","900","3"}));
    EXPECT_TRUE(std::is_sorted(emitted.begin(),emitted.end(),[](const auto& a,const auto& b){
        return a.timestamp<b.timestamp;
    }));
    // Stable tie ordering keeps the first occurrence when time and ID are identical.
    EXPECT_DOUBLE_EQ(emitted[1].price,100);
    EXPECT_EQ(foreignIds,(std::vector<std::string>{"1"}));
}
TEST(Roller, FeedTradeIdWindowIsBoundedAndEvictsOldest) {
    QTemporaryDir temp(testpaths::qenv("ROLLER_TEST_ROOT", "/trade-window-XXXXXX"));
    ASSERT_TRUE(temp.isValid());
    const auto trade=[](size_t id) {
        return json{{"product_id","BTC-USD"},{"trade_id",std::to_string(id)},
            {"time","2027-01-01T00:00:01.000Z"},{"side","BUY"},{"price","100"},{"size","1"}};
    };
    constexpr size_t capacity=JournalFeed::TradeIdWindowCapacity;
    constexpr size_t unique=2*capacity+3; // Exercise more than two full ring rotations.
    capture::WriterConfig config;config.root=temp.path();config.fsyncBlocks=0;
    {
        testsupport::SequencedWriter writer(config,metadata());
        for(size_t start=1;start<=unique;start+=100) {
            auto trades=json::array();
            for(size_t id=start;id<=unique&&id<start+100;++id) trades.push_back(trade(id));
            writer.append(record(1000,capture::Kind::Frame,
                json({{"channel","market_trades"},{"trades",std::move(trades)}}).dump()));
        }
        // An evicted ID may emit again; duplicates still retained must stay suppressed.
        writer.append(record(2000,capture::Kind::Frame,json({{"channel","market_trades"},
            {"trades",json::array({trade(unique),trade(1),trade(1),trade(unique)})}}).dump()));
        writer.close();
    }
    JournalFeed feed("BTC-USD");size_t emitted=0;std::string lastId;
    feed.onTrade=[&](const Trade& t){++emitted;lastId=t.trade_id;};
    JournalReader reader(temp.path().toStdString(),"BTC-USD");JournalRecord input;
    while(reader.next(input)) {
        feed.apply(input);
        EXPECT_LE(feed.retainedTradeIds(),std::min(emitted,capacity));
        ASSERT_LE(feed.retainedTradeIds(),capacity);
    }
    EXPECT_EQ(emitted,unique+1);
    EXPECT_EQ(lastId,"1");
    EXPECT_EQ(feed.retainedTradeIds(),capacity-3);
    // Four occurrences (1,1,unique,unique) evict four oldest slots.
    std::unordered_set<std::string> expected{"1"};
    for(size_t id=capacity+8;id<=unique;++id) expected.insert(std::to_string(id));
    ASSERT_EQ(expected.size(),capacity-3);
    EXPECT_EQ(feed.tradeIds(),expected);
    const auto stateBefore=feed.exportState();
    const auto copy=feed.tradeIds();
    auto blank=trade(0);blank["trade_id"]="";
    feed.apply({record(3000,capture::Kind::Frame,json({{"channel","market_trades"},
        {"sequence_num",json::parse(input.record.payload).at("sequence_num").get<uint64_t>()+1},
        {"trades",json::array({trade(unique+1),blank,blank})}}).dump()),input.pos,input.metadata,false,input.version});
    EXPECT_EQ(emitted,unique+4); // Empty IDs never dedupe.
    EXPECT_EQ(copy,expected); // Independent of later input.
    EXPECT_EQ(feed.retainedTradeIds(),capacity-5);
    EXPECT_TRUE(feed.tradeIds().contains(std::to_string(unique+1)));
    EXPECT_FALSE(feed.tradeIds().contains(std::to_string(capacity+5)));
    EXPECT_FALSE(feed.tradeIds().contains(""));
    // Serialization never carries the ID window.
    auto stateAfter=feed.exportState();
    EXPECT_EQ(stateAfter.at("lastLocal").get<int64_t>(),Epoch+3000);
    stateAfter["lastLocal"]=stateBefore.at("lastLocal");
    stateAfter["continuity"]=stateBefore.at("continuity"); // the frame advanced the sequence
    EXPECT_EQ(stateAfter,stateBefore);
    EXPECT_EQ(stateBefore.size(),7u);
    JournalFeed restored("BTC-USD");restored.importState(stateBefore);
    EXPECT_TRUE(restored.tradeIds().empty());
}
TEST(Roller, RunIdentityCrashResumeAndIdempotence) {
    QTemporaryDir temp(testpaths::qenv("ROLLER_TEST_ROOT", "/test-XXXXXX")); fs::path root=temp.path().toStdString(); fixture(root/"raw",3665);
    auto a=options(root/"raw",root/"a"); a.toMs=Epoch+3'660'000; const auto report=roll(a);
    EXPECT_EQ(report["days"][0]["committedThroughMs"],Epoch+3'660'000);
    auto b=a; b.outputRoot=root/"b"; roll(b); EXPECT_EQ(files(a.outputRoot),files(b.outputRoot));
    auto c=a; c.outputRoot=root/"crash";
    c.afterRecordForTest=[](uint64_t n){if(n==128)throw std::runtime_error("simulated crash");};
    EXPECT_THROW(roll(c),std::runtime_error);
    ASSERT_TRUE(fs::exists(c.outputRoot/"BTC-USD"/"roller.json"));
    const auto checkpoint = json::parse(contents(c.outputRoot/"BTC-USD"/"roller.json"));
    EXPECT_LT(checkpoint.at("committedThroughMs").get<int64_t>(), Epoch+128'000);
    c.afterRecordForTest={}; roll(c); EXPECT_EQ(files(a.outputRoot),files(c.outputRoot));
    const auto before=files(c.outputRoot); roll(c); EXPECT_EQ(files(c.outputRoot),before);
    c.overrides={{"near_tick",2}}; EXPECT_THROW(roll(c),std::logic_error);
}
TEST(Roller, DryRunAndEofDoNotInventTime) {
    QTemporaryDir temp(testpaths::qenv("ROLLER_TEST_ROOT", "/test-XXXXXX")); fs::path root=temp.path().toStdString(); fixture(root/"raw",59,false);
    auto o=options(root/"raw",root/"out"); o.dryRun=true;
    const auto report=roll(o); EXPECT_FALSE(fs::exists(o.outputRoot)); EXPECT_EQ(report["records"],60);
    o.dryRun=false; roll(o); EXPECT_TRUE(files(o.outputRoot).empty());
    // A later snapshot must not change the dry-run day's initially derived grid.
    capture::WriterConfig cfg; cfg.root=QString::fromStdString((root/"eth").string());cfg.symbol="ETH-USD";cfg.fsyncBlocks=0;
    testsupport::SequencedWriter writer(cfg,metadata("ETH-USD"));
    auto snap=json::parse(snapshot("ETH-USD"));
    snap["events"][0]["updates"][0]["price_level"]="100";
    snap["events"][0]["updates"][1]["price_level"]="102";
    writer.append(record(0,capture::Kind::Frame,snap.dump()));
    snap["events"][0]["updates"][0]["price_level"]="200";
    snap["events"][0]["updates"][1]["price_level"]="202";
    writer.append(record(30'000,capture::Kind::Frame,snap.dump()));writer.close();
    o.journalRoot=root/"eth";o.product="ETH-USD";o.dryRun=true;
    EXPECT_EQ(roll(o)["days"][0]["grid"]["nearTick"],.01);
}
TEST(Roller, BlockingQueueAdmitsAtomicOversizedSnapshot) {
    QTemporaryDir temp(testpaths::qenv("ROLLER_TEST_ROOT", "/test-XXXXXX"));
    ASSERT_TRUE(temp.isValid());
    auto c = deriveGrid(metadata()["product_metadata"], 100000).config(temp.path().toStdString());
    c.maxQueuedLevels = 1;
    c.latenessMs = 0;
    // Hold the worker at the first minute's publication until the snapshot
    // encounters the queued update. The wait hook runs under the queue lock.
    std::promise<void> snapshotWaiting;
    auto waiting = snapshotWaiting.get_future();
    c.publisher = [](auto) {};
    c.beforePublicationForTest = [&](bool) {
        EXPECT_EQ(waiting.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    };
    c.beforeQueueWaitForTest = [&] { snapshotWaiting.set_value(); };
    recording::BookRecorder r(c);
    r.onSnapshotAt("BTC-USD", Epoch, Epoch, {{true,99990,2},{false,100010,3}});
    r.drain();
    r.onTick(Epoch + 60'000);
    r.onUpdatesAt("BTC-USD", Epoch + 70'000, Epoch + 70'000, {{false,100002,4}});
    r.onSnapshotAt("BTC-USD", Epoch + 80'000, Epoch + 80'000, {{true,100019,2},{false,100021,3}});
    r.drain();
    r.onTick(Epoch + 120'000);
    r.drain();
    EXPECT_EQ(r.stats().invalidations, 0);
    EXPECT_EQ(r.stats().columnsWritten, 4);
    const auto rows = recording::Hmc2Store::readRange(c.root, "BTC-USD", "near", 60'000, Epoch + 60'000, Epoch + 120'000);
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_DOUBLE_EQ(rows[0].midMin, 99996);   // queued update
    EXPECT_DOUBLE_EQ(rows[0].midClose, 100020); // both sides of the oversized snapshot
}
TEST(Roller, CommitFloorAndCeiling) {
    QTemporaryDir temp(testpaths::qenv("ROLLER_TEST_ROOT", "/test-XXXXXX")); auto c=deriveGrid(metadata()["product_metadata"],100000).config(temp.path().toStdString());
    c.commitFloorMs=Epoch+60'000;c.commitCeilingMs=Epoch+120'000;c.latenessMs=0;
    recording::BookRecorder r(c);r.onSnapshotAt("BTC-USD",Epoch,Epoch,{{true,99999.99,2},{false,100000.01,3}});
    r.onTick(Epoch+180'000);r.drain();
    auto rows=recording::Hmc2Store::readRange(c.root,"BTC-USD","near",60'000,Epoch,Epoch+180'000);
    ASSERT_EQ(rows.size(),1);EXPECT_EQ(rows[0].bucketStartMs,Epoch+60'000);
}
TEST(Roller, DiffQualifiesMasksLateAndDetectsContent) {
    QTemporaryDir temp(testpaths::qenv("ROLLER_TEST_ROOT", "/test-XXXXXX")); fs::path root=temp.path().toStdString();fixture(root/"raw");
    auto a=options(root/"raw",root/"a");roll(a);
    fs::copy(a.outputRoot,root/"b",fs::copy_options::recursive);
    auto rows=recording::Hmc2Store::readRange(root/"b","BTC-USD","near",60'000,Epoch,Epoch+240'000);
    ASSERT_EQ(rows.size(),4);
    { recording::Hmc2Store s(root/"b");rows[1].flags|=recording::kLateEvents;s.append(rows[1]); }
    auto report=diff(root/"a",root/"b","BTC-USD","near",Epoch,Epoch+240'000);
    EXPECT_EQ(report["qualifying"],3);EXPECT_EQ(report["matching"],3);EXPECT_EQ(report["nonqualifying"],1);
    { recording::Hmc2Store s(root/"b");++rows[2].entries[0].twapCode;s.append(rows[2]); }
    report=diff(root/"a",root/"b","BTC-USD","near",Epoch,Epoch+240'000);EXPECT_EQ(report["mismatching"],1);
    const auto& d=report["minutes"][2]["difference"];
    EXPECT_EQ(d["twapCodeDeltaHistogram"]["1"],1);
    EXPECT_EQ(d["twapCodeDeltaHistogram"]["0"],rows[2].entries.size()-1);
    for(bool ask:{false,true}) {
        long double before=0,after=0;
        for(size_t i=0;i<rows[2].entries.size();++i) {
            const auto& e=rows[2].entries[i];if(e.isAsk!=ask)continue;
            before+=recording::decodeSize(e.twapCode-(i==0),rows[2].header.sizeScale);
            after+=recording::decodeSize(e.twapCode,rows[2].header.sizeScale);
        }
        const auto& total=d["totalTwap"][ask?"ask":"bid"];
        EXPECT_DOUBLE_EQ(total["a"].get<double>(),double(before));
        EXPECT_DOUBLE_EQ(total["b"].get<double>(),double(after));
        EXPECT_DOUBLE_EQ(total["delta"].get<double>(),double(after-before));
        EXPECT_DOUBLE_EQ(total["relativeDelta"].get<double>(),double((after-before)/before));
    }
}

namespace {
void partialHourThenSilence(const fs::path& raw) {
    capture::WriterConfig cfg; cfg.root=QString::fromStdString(raw.string()); cfg.fsyncBlocks=0;
    testsupport::SequencedWriter writer(cfg,metadata());
    writer.append(record(0,capture::Kind::Frame,snapshot()));
    writer.append(record(600'000,capture::Kind::BookInvalidated,R"({"product":"BTC-USD"})"));
    // Fence the partial hour separately so its write cannot carry the second hour.
    for (int minute=11; minute<=120; ++minute)
        writer.append(record(minute*60'000+3000,capture::Kind::Frame,R"({"channel":"heartbeats"})"));
    writer.close();
}
void delayedSnapshot(const fs::path& raw) {
    capture::WriterConfig cfg; cfg.root=QString::fromStdString(raw.string()); cfg.fsyncBlocks=0;
    testsupport::SequencedWriter writer(cfg,metadata());
    writer.append(record(600'000,capture::Kind::Frame,snapshot()));
    writer.close();
}
}

TEST(Roller, CheckpointsThroughSilentSecondHour) {
    QTemporaryDir temp; ASSERT_TRUE(temp.isValid());
    const fs::path root=temp.path().toStdString();
    partialHourThenSilence(root/"raw");
    RollOptions o{root/"raw",root/"out","BTC-USD",Epoch,Epoch+7'200'000};
    roll(o);
    const auto cp=loadCheckpoint(o.outputRoot,o.product);
    ASSERT_TRUE(cp);
    EXPECT_EQ(cp->at("committedThroughMs"),o.toMs);
    const auto& day=cp->at("days").at(std::to_string(Epoch));
    EXPECT_EQ(day.at("committedThroughMs"),o.toMs);
    EXPECT_EQ(day.at("receiveThroughMs"),o.toMs+3000);
    for (const auto* layer : {"near","deep"})
        EXPECT_EQ(recording::Hmc2Store::readRange(o.outputRoot,o.product,layer,60'000,Epoch,o.toMs).size(),10u);
    o.onCommitted=[](int64_t) { ADD_FAILURE() << "completed checkpoint rewritten"; };
    roll(o);
}

TEST(Roller, GrowingOracleCheckpointsThroughSilentSecondHour) {
    QTemporaryDir temp; ASSERT_TRUE(temp.isValid());
    const fs::path root=temp.path().toStdString();
    partialHourThenSilence(root/"raw");
    const auto advance=[&](int64_t end) {
        return rollShadowOracleHour(root/"raw",root/"shadow","BTC-USD",Epoch,end);
    };
    ASSERT_EQ(advance(Epoch+3'600'000).at("days").at(0).at("committedThroughMs"),Epoch+3'600'000);
    const auto second=advance(Epoch+7'200'000);
    EXPECT_EQ(second.at("columnsWritten"),0);
    const auto cp=loadCheckpoint(root/"shadow"/"shadow-oracle"/"BTC-USD"/std::to_string(Epoch),"BTC-USD");
    ASSERT_TRUE(cp);
    EXPECT_EQ(cp->at("days").at(std::to_string(Epoch)).at("committedThroughMs"),Epoch+7'200'000);
}

TEST(Roller, DelayedSnapshotCheckpointsWithoutAnchorsOrColumns) {
    QTemporaryDir temp; ASSERT_TRUE(temp.isValid());
    const fs::path root=temp.path().toStdString();
    delayedSnapshot(root/"raw");
    RollOptions o{root/"raw",root/"out","BTC-USD",Epoch,Epoch+3'600'000};
    o.useAnchors=false; o.writeAnchors=false;
    EXPECT_EQ(roll(o).at("columnsWritten"),0);
    const auto cp=loadCheckpoint(o.outputRoot,o.product);
    ASSERT_TRUE(cp);
    EXPECT_EQ(cp->at("committedThroughMs"),Epoch+600'000);
    EXPECT_TRUE(files(o.outputRoot).empty());
    EXPECT_FALSE(fs::exists(o.outputRoot/o.product/"anchors"));
}

// The first unleased checkpoint may only appear in a product directory whose
// entry in the output root is already durable. Once the recorder has opened its
// store, a write-only root still lets roll() create the product directory and
// roller.json but fails exactly the root sync.
TEST(Roller, FirstUnleasedCheckpointWaitsForProductDirectorySync) {
    QTemporaryDir temp; ASSERT_TRUE(temp.isValid());
    const fs::path root=temp.path().toStdString();
    delayedSnapshot(root/"raw");
    RollOptions o{root/"raw",root/"out","BTC-USD",Epoch,Epoch+3'600'000};
    o.useAnchors=false; o.writeAnchors=false;
    const auto product=o.outputRoot/o.product;
    int committed=0;
    o.onCommitted=[&](int64_t) { ++committed; };
    struct Restore {
        fs::path path;
        ~Restore() { std::error_code ec; fs::permissions(path,fs::perms::owner_all,ec); }
    } restore{o.outputRoot};
    bool recorderReady=false, productExistedEarly=false, rootUnreadable=false;
    o.onRecorder=[&](recording::BookRecorder* recorder,const JournalFeed*,int64_t) {
        if (!recorder) return;
        recorderReady=true;
        productExistedEarly=fs::exists(product);
        fs::permissions(o.outputRoot,fs::perms::owner_write|fs::perms::owner_exec);
        std::error_code ec;
        fs::directory_iterator probe(o.outputRoot,ec);
        rootUnreadable=bool(ec);
    };
    std::string error;
    try { roll(o); } catch (const std::exception& e) { error=e.what(); }
    fs::permissions(o.outputRoot,fs::perms::owner_all);
    ASSERT_TRUE(recorderReady) << error;
    if (!rootUnreadable) GTEST_SKIP() << "this user or platform ignores directory read permission";
    EXPECT_FALSE(productExistedEarly);
    EXPECT_EQ(error,"shadow product directory sync failed");
    EXPECT_TRUE(fs::is_directory(product)) << "root synced before the product entry existed";
    EXPECT_FALSE(fs::exists(product/"roller.json")) << "checkpoint written before the root sync";
    EXPECT_EQ(committed,0);
    // The same roll succeeds once the root can be synced.
    o.onRecorder={};
    EXPECT_NO_THROW(roll(o));
    const auto cp=loadCheckpoint(o.outputRoot,o.product);
    ASSERT_TRUE(cp);
    EXPECT_EQ(cp->at("committedThroughMs"),Epoch+600'000);
    EXPECT_EQ(committed,1);
}

TEST(Roller, RebuildAnchorsCheckpointsDelayedSnapshotInScratch) {
    QTemporaryDir temp; ASSERT_TRUE(temp.isValid());
    const fs::path root=temp.path().toStdString();
    delayedSnapshot(root/"raw");
    save(root/"config.yaml","recording:\n  dir: '"+(root/"live").string()+"'\n");
    std::vector<std::string> args={"sentinel-roll","rebuild-anchors",(root/"raw").string(),(root/"out").string(),
        "--products","BTC-USD","--from","2027-01-01","--to","2027-01-01T01:00:00Z","--config",(root/"config.yaml").string()};
    std::vector<char*> argv; for (auto& arg : args) argv.push_back(arg.data());
    testing::internal::CaptureStdout();
    const auto code=rollMain(int(argv.size()),argv.data());
    const auto output=testing::internal::GetCapturedStdout();
    ASSERT_EQ(code,0) << output;
    const auto report=json::parse(output).at(0);
    EXPECT_EQ(report.at("columnsWritten"),0);
    EXPECT_EQ(report.at("days").at(0).at("committedThroughMs"),Epoch+600'000);
    EXPECT_FALSE(paths(root/"out",".anchor").empty());
    EXPECT_FALSE(fs::exists(root/"out"/"BTC-USD"/"roller.json"));
    EXPECT_TRUE(files(root/"out").empty());
}

TEST(Roller, SilenceAcrossMidnightCommitsThePartialMinute) {
    QTemporaryDir temp(testpaths::qenv("ROLLER_TEST_ROOT", "/boundary-XXXXXX"));
    ASSERT_TRUE(temp.isValid()); const fs::path root=temp.path().toStdString();
    constexpr int64_t day=86'400'000;
    capture::WriterConfig cfg; cfg.root=QString::fromStdString((root/"raw").string()); cfg.fsyncBlocks=0;
    testsupport::SequencedWriter writer(cfg,metadata());
    writer.append(record(day-120'000,capture::Kind::Frame,snapshot()));
    writer.append(record(day-30'000,capture::Kind::BookInvalidated,"{\"product\":\"BTC-USD\"}"));
    writer.append(record(day+120'000,capture::Kind::Frame,snapshot()));
    writer.append(record(day+182'000,capture::Kind::Frame,"{\"channel\":\"heartbeats\"}"));
    writer.close();
    RollOptions o{root/"raw",root/"two-days","BTC-USD",Epoch+day-120'000,Epoch+day+180'000};
    roll(o);
    const auto check = [&](const fs::path& output) {
        for (const auto* layer:{"near","deep"}) {
            const auto minutes=recording::Hmc2Store::readRange(output,"BTC-USD",layer,60'000,Epoch+day-120'000,Epoch+day);
            ASSERT_EQ(minutes.size(),2); EXPECT_EQ(minutes.back().bucketStartMs,Epoch+day-60'000);
            EXPECT_EQ(minutes.back().observedMs,30'000);
        }
        EXPECT_FALSE(fs::exists(output/"BTC-USD"/"deep-3600000")); // the recorder writes no hour records
    };
    check(o.outputRoot);
    o.outputRoot=root/"to-midnight"; o.toMs=Epoch+day; roll(o); check(o.outputRoot);
    // A non-day --to boundary must retain the same partial minute too.
    o.outputRoot=root/"to-minute";o.toMs=Epoch+day-60'000; roll(o);
    const auto rows=recording::Hmc2Store::readRange(o.outputRoot,"BTC-USD","near",60'000,o.fromMs,o.toMs);
    ASSERT_EQ(rows.size(),1); EXPECT_EQ(rows[0].observedMs,60'000);
}

TEST(Roller, SequenceErrorAllowsFollowingSnapshotWithoutTransportUp) {
    for (const uint64_t bad : {uint64_t{13},uint64_t{9},uint64_t{10}}) {
        JournalFeed feed("BTC-USD");int snapshots=0,updates=0;
        feed.onSnapshot=[&](int64_t,int64_t,std::vector<recording::Level>){++snapshots;};
        feed.onUpdates=[&](int64_t,int64_t,std::vector<recording::Level>){++updates;};
        const auto apply=[&](uint64_t seq,const std::string& payload) {
            auto j=json::parse(payload); j["sequence_num"]=seq;
            feed.apply({record(0,capture::Kind::Frame,j.dump()),{"BTC-USD","run",0,0},{},false,1});
        };
        apply(10,snapshot()); apply(bad,update(1));
        apply(bad+1,snapshot()); apply(bad+2,update(2));
        EXPECT_EQ(snapshots,2); EXPECT_EQ(updates,1);
    }
}

TEST(Roller, StopWakesBlockedProducerBeforeWorkerDrains) {
    QTemporaryDir temp(testpaths::qenv("ROLLER_TEST_ROOT", "/shutdown-XXXXXX")); ASSERT_TRUE(temp.isValid());
    auto cfg=deriveGrid(metadata()["product_metadata"],100000).config(temp.path().toStdString());
    cfg.maxQueuedLevels=1;
    std::promise<void> workerEntered,releaseWorker,producerWaiting;
    auto release=releaseWorker.get_future().share();std::atomic<bool> first{true};int waiting=0;
    cfg.publisher=[](auto){};
    cfg.publication=recording::RecorderConfig::Publication::Lead;
    cfg.beforePublicationForTest=[&](bool){if(first.exchange(false)){workerEntered.set_value();release.wait();}};
    cfg.beforeQueueWaitForTest=[&]{if(++waiting==2)producerWaiting.set_value();};
    recording::BookRecorder recorder(cfg);
    recorder.onSnapshotAt("BTC-USD",Epoch,Epoch,{{true,99999.99,2},{false,100000.01,3}});recorder.drain();
    recorder.onTick(Epoch+1000);
    workerEntered.get_future().wait();
    recorder.onUpdatesAt("BTC-USD",Epoch+1001,Epoch+1001,{{true,99999.99,4}});
    const auto enqueue=[&]{
        try {recorder.onUpdatesAt("BTC-USD",Epoch+1002,Epoch+1002,{{true,99999.99,5}});return false;}
        catch(const std::runtime_error& e){return std::string(e.what())=="recorder stopped";}
    };
    auto producer=std::async(std::launch::async,enqueue);
    auto secondProducer=std::async(std::launch::async,enqueue);
    producerWaiting.get_future().wait();
    recorder.requestStop();
    const auto status=producer.wait_for(std::chrono::seconds(2));
    const auto secondStatus=secondProducer.wait_for(std::chrono::seconds(2));
    // Release on failure too: the mutation test must fail rather than deadlock.
    releaseWorker.set_value();
    EXPECT_EQ(status,std::future_status::ready);EXPECT_EQ(secondStatus,std::future_status::ready);
    EXPECT_TRUE(producer.get());EXPECT_TRUE(secondProducer.get());
}

TEST(Roller, RefusesUnownedHmc2AndConfiguredRecorderRoots) {
    QTemporaryDir temp(testpaths::qenv("ROLLER_TEST_ROOT", "/roots-XXXXXX"));ASSERT_TRUE(temp.isValid());
    const fs::path root=temp.path().toStdString(); fixture(root/"raw");
    fs::create_directories(root/"unowned"/"BTC-USD"/"near");
    const auto marker=root/"unowned"/"BTC-USD"/"near"/"existing.hmc2";save(marker,"do not touch");
    auto o=options(root/"raw",root/"unowned");
    EXPECT_THROW(roll(o),std::runtime_error);EXPECT_EQ(contents(marker),"do not touch");
    // Exercise the real CLI config discovery from a temporary working directory.
    const auto previous=fs::current_path();
    struct Restore {fs::path path;~Restore(){fs::current_path(path);}} restore{previous};
    fs::create_directories(root/"config");
    save(root/"config"/"server_config.yaml","recording:\n  dir: '"+(root/"live").string()+"'\n");
    fs::current_path(root);
    auto invoke=[&](const fs::path& output) {
        std::vector<std::string> args={"sentinel-roll",(root/"raw").string(),output.string(),"--products","BTC-USD",
            "--from","2027-01-01","--to","2027-01-02"};
        std::vector<char*> argv;for(auto& a:args)argv.push_back(a.data());
        return rollMain(int(argv.size()),argv.data());
    };
    EXPECT_EQ(invoke(root/"live"),1); EXPECT_FALSE(fs::exists(root/"live"));
    fs::create_directory(root/"live");
    fs::create_directory_symlink(root/"live",root/"live-alias");
    EXPECT_EQ(invoke(root/"live-alias"),1);
    EXPECT_EQ(invoke(root/"unowned"),1);EXPECT_EQ(contents(marker),"do not touch");
}

// The history publisher and its publication mode are not checkpoint
// policy. The existing BTC-USD product root keeps its hash, so existing roots
// reopen under the serving path (a changed hash throws "checkpoint policy/range mismatch").
TEST(Roller, PublisherKeepsSliceACheckpointPolicyHash) {
    constexpr uint64_t SliceABtcHash=18293455670244139256ull; // /Volumes/T7/sentinel-data/hmc2/BTC-USD/roller.json
    QTemporaryDir temp(testpaths::qenv("ROLLER_TEST_ROOT", "/test-XXXXXX")); fs::path root=temp.path().toStdString(); fixture(root/"raw");
    auto o=options(root/"raw",root/"out"); o.toMs=Epoch+120'000; o.productWriterLease=true;
    roll(o);
    const auto cp=root/"out"/"BTC-USD"/"roller.json";
    EXPECT_EQ(json::parse(contents(cp)).at("configHash").get<uint64_t>(),SliceABtcHash);
    std::mutex mutex; std::vector<std::shared_ptr<const recording::Hmc2Record>> finals;
    o.toMs=Epoch+240'000;
    o.publisher=[&](std::shared_ptr<const recording::Hmc2Record> r){std::lock_guard lock(mutex);finals.push_back(std::move(r));};
    EXPECT_NO_THROW(roll(o));
    EXPECT_EQ(json::parse(contents(cp)).at("configHash").get<uint64_t>(),SliceABtcHash);
    EXPECT_EQ(json::parse(contents(cp)).at("committedThroughMs").get<int64_t>(),Epoch+240'000);
    // History publishes committed minutes only (2 and 3, both layers), once each.
    ASSERT_EQ(finals.size(),4u);
    for(const auto& r:finals){EXPECT_FALSE(r->flags&recording::kProvisional);EXPECT_EQ(r->committedThroughMs,r->bucketStartMs+60'000);}
}
// D-b1 A9: the journal model tap chains the day's feed (RollOptions::onFeed);
// it is not checkpoint policy and changes neither the hash nor the output.
TEST(Roller, FeedTapKeepsCheckpointPolicyHashAndOutput) {
    constexpr uint64_t SliceABtcHash=18293455670244139256ull; // /Volumes/T7/sentinel-data/hmc2/BTC-USD/roller.json
    QTemporaryDir temp(testpaths::qenv("ROLLER_TEST_ROOT", "/test-XXXXXX")); fs::path root=temp.path().toStdString(); fixture(root/"raw");
    auto plain=options(root/"raw",root/"plain"); plain.toMs=Epoch+240'000; plain.productWriterLease=true;
    roll(plain);
    auto tapped=options(root/"raw",root/"tapped"); tapped.toMs=Epoch+240'000; tapped.productWriterLease=true;
    size_t snapshots=0,updates=0;
    tapped.onFeed=[&](JournalFeed& feed){
        feed.onSnapshot=[&,next=std::move(feed.onSnapshot)](int64_t e,int64_t l,std::vector<recording::Level> v){++snapshots;next(e,l,std::move(v));};
        feed.onUpdates=[&,next=std::move(feed.onUpdates)](int64_t e,int64_t l,std::vector<recording::Level> v){++updates;next(e,l,std::move(v));};
    };
    roll(tapped);
    EXPECT_GT(snapshots,0u); EXPECT_GT(updates,0u);
    for(const auto* name:{"plain","tapped"})
        EXPECT_EQ(json::parse(contents(root/name/"BTC-USD"/"roller.json")).at("configHash").get<uint64_t>(),SliceABtcHash) << name;
    const auto plainFiles=files(root/"plain");
    EXPECT_FALSE(plainFiles.empty()); EXPECT_EQ(plainFiles,files(root/"tapped"));
}
// D-b1 A4: JournalFeed delivers the aggressor side (Coinbase reports the maker).
TEST(Roller, FeedFlipsMakerSideToAggressorOnce) {
    JournalFeed feed("BTC-USD"); std::vector<AggressorSide> sides;
    feed.onTrade=[&](const Trade& t){sides.push_back(t.side);};
    const auto trade=[](const char* side){return json({{"channel","market_trades"},{"events",json::array({{{"trades",
        json::array({{{"product_id","BTC-USD"},{"price","100"},{"size","1"},{"side",side}}})}}})}}).dump();};
    testsupport::SequenceStamp stamp;
    for(const auto* side:{"BUY","SELL","UNKNOWN"})
        feed.apply({stamp(record(1000,capture::Kind::Frame,trade(side))),{"BTC-USD","run",0,0},{},false,2});
    EXPECT_EQ(sides,(std::vector<AggressorSide>{AggressorSide::Sell,AggressorSide::Buy,AggressorSide::Unknown}));
}
// The lead fork shares no store: it coexists with the history recorder's
// product lease, never writes, and claims no committed cutoff.
TEST(Roller, LeadForkNeverPersistsAndClaimsNoCommit) {
    QTemporaryDir temp(testpaths::qenv("ROLLER_TEST_ROOT", "/test-XXXXXX"));
    auto c=deriveGrid(metadata()["product_metadata"],100000).config(temp.path().toStdString());
    c.writerProduct="BTC-USD"; c.latenessMs=0;
    std::vector<std::shared_ptr<const recording::Hmc2Record>> finals,lead;
    c.publisher=[&](auto r){finals.push_back(std::move(r));};
    c.publication=recording::RecorderConfig::Publication::Finals;
    recording::BookRecorder history(c);
    history.onSnapshotAt("BTC-USD",Epoch,Epoch,{{true,99999.99,2},{false,100000.01,3}});
    history.onTick(Epoch+30'000);
    auto fork=history.forkLead([&](auto r){lead.push_back(std::move(r));},500);
    fork->onUpdatesAt("BTC-USD",Epoch+31'000,Epoch+31'000,{{false,100003,7}});
    fork->onTick(Epoch+90'000); fork->drain();
    history.onTick(Epoch+90'000); history.drain();
    ASSERT_FALSE(lead.empty());
    bool held=false;
    for(const auto& r:lead){
        EXPECT_TRUE(r->flags&recording::kProvisional); EXPECT_EQ(r->committedThroughMs,0);
        held=held||(r->header.layer=="near"&&r->bucketStartMs==Epoch&&r->observedMs==60'000&&
            std::any_of(r->entries.begin(),r->entries.end(),[](const auto& e){return e.isAsk&&e.row==100003;}));
    }
    EXPECT_TRUE(held);
    ASSERT_EQ(finals.size(),2u);
    const auto rows=recording::Hmc2Store::readRange(c.root,"BTC-USD","near",60'000,Epoch,Epoch+120'000);
    ASSERT_EQ(rows.size(),1u); // history alone persisted minute 0, without the lead-only level
    EXPECT_TRUE(std::none_of(rows[0].entries.begin(),rows[0].entries.end(),[](const auto& e){return e.row==100003;}));
    EXPECT_EQ(fork->stats().columnsWritten,0u);
}
// A correctly checksummed anchor whose recorder state carries kProvisional is
// refused on import; the roll falls back and writes the same finals as a clean roll.
TEST(Roller, ProvisionalAnchorStateIsRefusedAndRollFallsBack) {
    QTemporaryDir temp(testpaths::qenv("ROLLER_TEST_ROOT", "/provisional-anchor-XXXXXX"));ASSERT_TRUE(temp.isValid());
    const fs::path root=temp.path().toStdString();
    constexpr int64_t Minute=60'000;
    {
        capture::WriterConfig c; c.root=QString::fromStdString((root/"raw").string()); c.fsyncBlocks=0;
        testsupport::SequencedWriter w(c,metadata());
        w.append(record(13*Minute,capture::Kind::TransportUp,"{}"));
        w.append(record(13*Minute,capture::Kind::Frame,snapshot()));
        w.append(record(15*Minute,capture::Kind::Frame,update(1)));
        w.append(record(15*Minute+2000,capture::Kind::Frame,update(2)));
        w.close();
    }
    RollOptions clean{root/"raw",root/"clean","BTC-USD",Epoch,Epoch+30*Minute}; clean.writeAnchors=false;
    const auto baseline=roll(clean);
    RollOptions o{root/"raw",root/"out","BTC-USD",Epoch,Epoch+30*Minute};
    o.anchorFailuresFatal=true;
    // Stop just after the 00:15 record so the next roll resumes from its anchor.
    o.nextRecord=[n=0](JournalReader& r,JournalRecord& j) mutable {return ++n<=3&&r.next(j);};
    bool injected=false;
    o.anchorExportForTest=[&](recording::BookRecorder& rec) {
        auto state=rec.exportState();
        auto j=json::from_cbor(state.begin(),state.end()-4);
        auto& pending=j.at("symbols").at("BTC-USD").at("pending");
        if(pending.empty()) return state;
        for(auto& r:pending) {
            auto& flags=r.at("flags");
            EXPECT_EQ(flags.get<uint32_t>()&recording::kProvisional,0u);
            flags=flags.get<uint32_t>()|recording::kProvisional;
        }
        injected=true;
        state=json::to_cbor(j);
        const auto crc=sentinel::crc32(state.data(),state.size());
        for(int i=0;i<4;++i) state.push_back(uint8_t(crc>>(8*i)));
        return state;
    };
    const auto first=roll(o);
    ASSERT_TRUE(injected);
    ASSERT_EQ(first["days"][0]["committedThroughMs"],Epoch+14*Minute);
    o.nextRecord={}; o.anchorExportForTest={};
    const auto resumed=roll(o);
    const auto& day=resumed.at("days")[0];
    EXPECT_EQ(day.value("anchorRejection",""),"BookRecorder state: provisional record in state");
    EXPECT_LT(day.value("anchorBoundaryMs",int64_t{0}),Epoch+15*Minute); // only the clean 00:00 anchor may restore
    EXPECT_EQ(day["committedThroughMs"],baseline["days"][0]["committedThroughMs"]);
    EXPECT_EQ(day["committedThroughMs"],Epoch+15*Minute);
    EXPECT_EQ(files(o.outputRoot),files(clean.outputRoot));
    for(const auto* layer:{"near","deep"}) {
        const auto rows=recording::Hmc2Store::readRange(o.outputRoot,"BTC-USD",layer,Minute,Epoch,Epoch+30*Minute);
        ASSERT_EQ(rows.size(),2u) << layer;
        for(const auto& r:rows) EXPECT_FALSE(r.flags&recording::kProvisional) << layer << " " << r.bucketStartMs;
    }
}
// After the flip the roller root is live: unscoped batch is refused there, and
// --product-lease (shared root, exclusive product) may repair beside it.
TEST(Roller, RollCliProductLeaseMayWriteRollerServedRoot) {
    QTemporaryDir temp(testpaths::qenv("ROLLER_TEST_ROOT", "/roots-XXXXXX"));ASSERT_TRUE(temp.isValid());
    const fs::path root=temp.path().toStdString(); fixture(root/"raw");
    const auto previous=fs::current_path();
    struct Restore {fs::path path;~Restore(){fs::current_path(path);}} restore{previous};
    fs::create_directories(root/"config");
    save(root/"config"/"server_config.yaml","recording:\n  dir: '"+(root/"primary").string()+"'\n  source: roller\n"
         "roller_shadow:\n  dir: '"+(root/"hmc2").string()+"'\n");
    fs::current_path(root);
    auto invoke=[&](bool lease) {
        std::vector<std::string> args={"sentinel-roll",(root/"raw").string(),(root/"hmc2").string(),"--products","BTC-USD",
            "--from","2027-01-01T00:00:00Z","--to","2027-01-01T00:04:00Z"};
        if(lease) args.push_back("--product-lease");
        std::vector<char*> argv;for(auto& a:args)argv.push_back(a.data());
        return rollMain(int(argv.size()),argv.data());
    };
    EXPECT_EQ(invoke(false),1); EXPECT_FALSE(fs::exists(root/"hmc2"));
    EXPECT_EQ(invoke(true),0);
    EXPECT_TRUE(fs::exists(root/"hmc2"/".writer-BTC-USD.lock"));
    EXPECT_FALSE(recording::Hmc2Store::readRange(root/"hmc2","BTC-USD","near",60'000,Epoch,Epoch+240'000).empty());
}

// The served root comes from the merged server config
// (config/server_config.yaml, then the private config/.server_config.yaml).
TEST(Roller, RollCliRefusesRollerRootFromSplitOverride) {
    QTemporaryDir temp(testpaths::qenv("ROLLER_TEST_ROOT", "/roots-XXXXXX"));ASSERT_TRUE(temp.isValid());
    const fs::path root=temp.path().toStdString(); fixture(root/"raw");
    const auto previous=fs::current_path();
    struct Restore {fs::path path;~Restore(){fs::current_path(path);}} restore{previous};
    fs::create_directories(root/"config");
    save(root/"config"/"server_config.yaml","recording:\n  dir: '"+(root/"primary").string()+"'\n  source: primary\n"
         "roller_shadow:\n  dir: '"+(root/"hmc2").string()+"'\n");
    save(root/"config"/".server_config.yaml","recording:\n  source: roller\n");
    fs::current_path(root);
    auto invoke=[&](bool lease) {
        std::vector<std::string> args={"sentinel-roll",(root/"raw").string(),(root/"hmc2").string(),"--products","BTC-USD",
            "--from","2027-01-01T00:00:00Z","--to","2027-01-01T00:04:00Z"};
        if(lease) args.push_back("--product-lease");
        std::vector<char*> argv;for(auto& a:args)argv.push_back(a.data());
        return rollMain(int(argv.size()),argv.data());
    };
    EXPECT_EQ(invoke(false),1); EXPECT_FALSE(fs::exists(root/"hmc2"));
    // Per-document checks stay: a public file naming it served still refuses,
    // even when the override turns serving off.
    save(root/"config"/".server_config.yaml","recording:\n  source: primary\n");
    save(root/"config"/"server_config.yaml","recording:\n  dir: '"+(root/"primary").string()+"'\n  source: roller\n"
         "roller_shadow:\n  dir: '"+(root/"hmc2").string()+"'\n");
    EXPECT_EQ(invoke(false),1); // conservative: the public file alone still names it served
    save(root/"config"/".server_config.yaml","recording:\n  source: roller\n");
    EXPECT_EQ(invoke(true),0);
}

TEST(Roller, RealJournalCrashResumeRestoresLargeDeltaBase) {
    QTemporaryDir temp(testpaths::qenv("ROLLER_TEST_ROOT", "/real-resume-XXXXXX"));ASSERT_TRUE(temp.isValid());
    const fs::path root=temp.path().toStdString();fs::create_directories(root/"raw");
    fs::copy_file(testpaths::source("tests/roller/fixtures/btc-prefix.rawl2"),root/"raw"/"btc.rawl2");
    const auto from=parseTime("2026-10-01T04:53:00Z"),to=from+180'000;
    RollOptions o{root/"raw",root/"clean","BTC-USD",from,to};roll(o);
    JournalReader reader(root/"raw","BTC-USD");JournalRecord item;uint64_t crashAt=0;
    while(reader.next(item)){++crashAt;if(item.record.time.systemNs/1'000'000>=from+130'000)break;}
    auto resumed=o;resumed.outputRoot=root/"resumed";
    resumed.afterRecordForTest=[&](uint64_t n){if(n==crashAt)throw std::runtime_error("simulated crash");};
    EXPECT_THROW(roll(resumed),std::runtime_error);
    const auto cp=json::parse(contents(resumed.outputRoot/"BTC-USD"/"roller.json"));
    const auto persisted=recording::Hmc2Store::readRange(resumed.outputRoot,"BTC-USD","deep",60'000,from,to);
    ASSERT_GE(persisted.size(),2);EXPECT_GT(persisted.back().entries.size(),1000);
    EXPECT_GT(persisted.back().bucketStartMs+60'000,cp["committedThroughMs"].get<int64_t>());
    resumed.afterRecordForTest={};roll(resumed);
    EXPECT_EQ(files(o.outputRoot),files(resumed.outputRoot));
    const auto before=files(resumed.outputRoot);roll(resumed);EXPECT_EQ(files(resumed.outputRoot),before);
}

TEST(Roller, CapturedHourBoundaryWaitsForCommittedWatermark) {
    QTemporaryDir temp(testpaths::qenv("ROLLER_TEST_ROOT", "/real-boundary-XXXXXX"));ASSERT_TRUE(temp.isValid());
    const fs::path root=temp.path().toStdString(),fixtures=fs::path(testpaths::source("tests/roller/fixtures"));
    fs::create_directories(root/"raw");
    // Original captured records around the reported 16:00 boundary, reblocked
    // for compression only. No timestamp shifts, omitted records or synthetic ticks.
    fs::copy_file(fixtures/"btc-hour-boundary.rawl2",root/"raw"/"btc.rawl2");
    const auto from=parseTime("2026-10-01T15:00:00Z"),end=from+3'600'000;
    RollOptions o{root/"raw",root/"out","BTC-USD",from,end};
    const auto report=roll(o);
    EXPECT_EQ(report["days"][0]["committedThroughMs"],end);
    for(const auto* layer:{"near","deep"}) {
        const auto minutes=recording::Hmc2Store::readRange(o.outputRoot,"BTC-USD",layer,60'000,from,end);
        ASSERT_EQ(minutes.size(),36); // Snapshot starts at 15:24; earlier minutes are unknown.
        EXPECT_EQ(minutes.back().bucketStartMs,end-60'000);EXPECT_EQ(minutes.back().observedMs,60'000);
    }
    EXPECT_FALSE(fs::exists(o.outputRoot/"BTC-USD"/"deep-3600000"));
    const auto before=files(o.outputRoot);
    const auto checkpoint=contents(o.outputRoot/"BTC-USD"/"roller.json");
    EXPECT_EQ(roll(o)["columnsWritten"],0);
    EXPECT_EQ(files(o.outputRoot),before);EXPECT_EQ(contents(o.outputRoot/"BTC-USD"/"roller.json"),checkpoint);
}

// FM-121 request timing, on an injected clock.
namespace {
using Policy = ResnapshotPolicy;
using Act = Policy::Action;
using namespace std::chrono_literals;
const Policy::Clock::time_point T0{std::chrono::hours(1)};
// Polls with a fresh frame first (the product is live).
Act livePoll(Policy &p, Policy::Clock::time_point t, bool wait = true) {
    p.frame(t);
    return p.poll(t, wait);
}
} // namespace
TEST(ResnapshotPolicy, ForwardedRepliesDoubleTheDelayAndRefusedOnesKeepIt) {
    Policy p({1s, 4s, 60s, 0s, 5s});
    EXPECT_EQ(livePoll(p, T0), Act::Request);
    EXPECT_EQ(p.retryDelay(), 1s);
    EXPECT_EQ(livePoll(p, T0 + 999ms), Act::None);
    p.forwarded(); // 2 s for the request after next
    EXPECT_EQ(livePoll(p, T0 + 1s), Act::Request);
    p.forwarded(); // 4 s
    EXPECT_EQ(livePoll(p, T0 + 2999ms), Act::None);
    EXPECT_EQ(livePoll(p, T0 + 3s), Act::Request);
    p.forwarded(); // capped at 4 s
    EXPECT_EQ(p.retryDelay(), 4s);
    EXPECT_EQ(livePoll(p, T0 + 6999ms), Act::None);
    EXPECT_EQ(livePoll(p, T0 + 7s), Act::Request); // refused: delay kept
    EXPECT_EQ(livePoll(p, T0 + 10999ms), Act::None);
    EXPECT_EQ(livePoll(p, T0 + 11s), Act::Request);
}
// After a long backoff and a recovery longer than `reset`, a new episode asks
// as soon as its grace ends; a short recovery keeps the pending deadline.
TEST(ResnapshotPolicy, HealthyResetClearsThePendingDeadline) {
    Policy p({30s, 600s, 60s, 0s, 5s});
    auto t = T0;
    for (int i = 0; i < 6; ++i) { // 30, 60, ... 600 s
        ASSERT_EQ(livePoll(p, t), Act::Request);
        t += p.retryDelay();
        p.forwarded();
    }
    ASSERT_EQ(livePoll(p, t), Act::Request); // next at t + 600 s
    EXPECT_EQ(p.retryDelay(), 600s);
    EXPECT_EQ(livePoll(p, t + 1s, false), Act::Satisfied);
    EXPECT_FALSE(p.waiting());
    EXPECT_EQ(livePoll(p, t + 30s), Act::None); // short recovery: deadline kept
    EXPECT_EQ(livePoll(p, t + 31s, false), Act::Satisfied);
    EXPECT_EQ(livePoll(p, t + 91s, false), Act::None); // 60 s valid: reset
    EXPECT_EQ(livePoll(p, t + 92s), Act::Request);
    EXPECT_EQ(p.retryDelay(), 30s);
}
// The grace runs from the later of the wait start and the newest connection
// change, for every wait; a change after a request restarts it before a retry.
TEST(ResnapshotPolicy, GraceFollowsTheWaitStartAndEveryConnectionChange) {
    Policy p({1s, 4s, 60s, 10s, 5s});
    EXPECT_EQ(livePoll(p, T0), Act::None);
    EXPECT_TRUE(p.waiting());
    EXPECT_EQ(livePoll(p, T0 + 9999ms), Act::None);
    EXPECT_EQ(livePoll(p, T0 + 10s), Act::Request);
    p.connectionChanged(T0 + 12s); // retry due at T0 + 11 s, now held
    EXPECT_EQ(livePoll(p, T0 + 12s), Act::None);
    EXPECT_EQ(livePoll(p, T0 + 21999ms), Act::None);
    EXPECT_EQ(livePoll(p, T0 + 22s), Act::Request);
    // A change before the wait began does not shorten the wait's own grace.
    Policy q({1s, 4s, 60s, 10s, 5s});
    q.connectionChanged(T0);
    EXPECT_EQ(livePoll(q, T0 + 20s), Act::None);
    EXPECT_EQ(livePoll(q, T0 + 30s), Act::Request);
}
// No record at the live tip within the window (down or reconnecting): none.
TEST(ResnapshotPolicy, NoRecentFrameNoRequest) {
    Policy p({1s, 4s, 60s, 0s, 5s});
    EXPECT_EQ(p.poll(T0, true), Act::None); // never a frame
    p.frame(T0);
    EXPECT_EQ(p.poll(T0 + 5001ms, true), Act::None); // frame too old
    EXPECT_EQ(p.poll(T0 + 6s, true), Act::None);
    p.frame(T0 + 7s);
    EXPECT_EQ(p.poll(T0 + 7s, true), Act::Request);
}
