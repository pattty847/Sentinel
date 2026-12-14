#include "roller/AnchorStore.hpp"
#include "../support/TestPaths.hpp"
#include "metrics/MetricsRegistry.hpp"
#include <mutex>
#include "roller/Roller.hpp"
#include "roller/Grid.hpp"
#include "roller/JournalFeed.hpp"
#include "Crc32.hpp"
#include <gtest/gtest.h>
#include <QTemporaryDir>
#include <QDateTime>
#include <QTimeZone>
#include <atomic>
#include <fstream>
#include <iostream>
#include <numeric>
#include <zstd.h>
#include "heap_in_use.hpp"
#include <cstdlib>
#include <new>

using namespace sentinel;
using namespace sentinel::roller;
using namespace recording;
namespace fs = std::filesystem;
using nlohmann::json;
// Cumulative bytes requested through operator new in this test binary, so a test
// can prove a call allocates no second copy of what it is handed.
static std::atomic<uint64_t> newBytes{0};
void* operator new(std::size_t n) {
    newBytes.fetch_add(n,std::memory_order_relaxed);
    if (void* p=std::malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}
void* operator new[](std::size_t n) { return operator new(n); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
namespace {
constexpr int64_t Day = 86'400'000, Minute = 60'000, Quarter = 900'000;
constexpr int64_t Epoch = 1'791'158'400'000; // 2026-10-05 UTC
uint64_t replayDecoded(const json& report) {
    return report.at("decodedRecords").get<uint64_t>() - report.at("tradeSeedDecodedRecords").get<uint64_t>();
}
json meta(const std::string& p = "BTC-USD") {
    return {{"product_id",p},{"quote_increment","0.01"},{"base_increment","0.00000001"}};
}
std::map<std::string,std::string> files(const fs::path& root) {
    std::map<std::string,std::string> out;
    for (const auto& e : fs::recursive_directory_iterator(root)) if (e.path().extension() == ".hmc2") {
        std::ifstream in(e.path(),std::ios::binary);
        out[fs::relative(e.path(),root).string()] = {std::istreambuf_iterator<char>(in),{}};
    }
    return out;
}
void copyPrefix(const fs::path& a, const fs::path& b) {
    fs::create_directories(b);
    for (const auto& e : fs::recursive_directory_iterator(a)) if (e.path().extension() == ".hmc2") {
        const auto dst = b/fs::relative(e.path(),a);
        fs::create_directories(dst.parent_path()); fs::copy_file(e.path(),dst);
    }
}
ReplayAnchor anchor() {
    ReplayAnchor a;
    a.identity = {"BTC-USD",Epoch,Epoch,Epoch+Day,123}; a.boundaryMs = Epoch;
    a.pos = {"BTC-USD","run",15,3}; a.gridSnapshot = {"BTC-USD","previous-run",0,1};
    a.referenceMid = 100000; a.metadata = meta();
    a.feed.bytes = {1,2,3}; a.book.bytes = {4,5}; a.recorder.bytes = {6,7,8};
    return a;
}
void sameWatermarks(BookRecorder& a, BookRecorder& b, const std::string& p) {
    for (const auto* layer : {"near","deep"}) {
        const auto x=a.watermarks(p,layer), y=b.watermarks(p,layer);
        EXPECT_EQ(x.minuteThroughMs,y.minuteThroughMs); EXPECT_EQ(x.hourThroughMs,y.hourThroughMs);
        EXPECT_EQ(x.lastColumnMs,y.lastColumnMs);
    }
}
void fixStateCrc(std::vector<uint8_t>& b) {
    const auto crc=sentinel::crc32(b.data(),b.size()-4);
    for (unsigned i=0;i<4;++i) b[b.size()-4+i]=uint8_t(crc>>(i*8));
}
}
TEST(AnchorStore, RoundTripAndAtomicReplacement) {
    QTemporaryDir tmp; const fs::path root=tmp.path().toStdString(); auto a=anchor();
    AnchorStore::write(root,a);
    const auto path=AnchorStore::path(root,a);
    EXPECT_EQ(path.filename(),"0000.anchor");
    std::string reason;
    auto loaded=AnchorStore::read(path,a.identity,a.boundaryMs,a.pos,&reason);
    ASSERT_TRUE(loaded) << reason;
    EXPECT_EQ(AnchorStore::encode(*loaded),AnchorStore::encode(a));
    a.recorder.bytes={9,8,7}; AnchorStore::write(root,a);
    loaded=AnchorStore::read(path,a.identity,a.boundaryMs,a.pos);
    ASSERT_TRUE(loaded); EXPECT_EQ(loaded->recorder.bytes,a.recorder.bytes);
    EXPECT_EQ(std::distance(fs::directory_iterator(path.parent_path()),fs::directory_iterator{}),1);
}
TEST(AnchorStore, RejectsCorruptionVersionsIdentityAndFuturePositions) {
    QTemporaryDir tmp; const fs::path root=tmp.path().toStdString(); auto a=anchor();
    AnchorStore::write(root,a); const auto path=AnchorStore::path(root,a);
    auto b=AnchorStore::encode(a); b.resize(b.size()-1); EXPECT_THROW(AnchorStore::decode(b),std::runtime_error);
    b=AnchorStore::encode(a); b[b.size()-1]^=1; EXPECT_THROW(AnchorStore::decode(b),std::runtime_error);
    b=AnchorStore::encode(a); b[8]=2; EXPECT_THROW(AnchorStore::decode(b),std::runtime_error);
    b=AnchorStore::encode(a); b[0]^=1; EXPECT_THROW(AnchorStore::decode(b),std::runtime_error);
    b=AnchorStore::encode(a); b.push_back(0); EXPECT_THROW(AnchorStore::decode(b),std::runtime_error);
    auto expected=a.identity; ++expected.configHash; EXPECT_FALSE(AnchorStore::read(path,expected,a.boundaryMs));
    expected=a.identity; expected.fromMs+=Minute; EXPECT_FALSE(AnchorStore::read(path,expected,a.boundaryMs));
    expected=a.identity; expected.product="PEPE-USD"; EXPECT_FALSE(AnchorStore::read(path,expected,a.boundaryMs));
    auto ceiling=a.pos; --ceiling.record; EXPECT_FALSE(AnchorStore::read(path,a.identity,a.boundaryMs,ceiling));
    ceiling=a.pos; ceiling.run="other"; EXPECT_FALSE(AnchorStore::read(path,a.identity,a.boundaryMs,ceiling));
    EXPECT_FALSE(AnchorStore::read(path,a.identity,a.boundaryMs-1));
    EXPECT_FALSE(AnchorStore::read(path.string()+"missing",a.identity,a.boundaryMs));
    a.feed.version=0; EXPECT_THROW(AnchorStore::encode(a),std::runtime_error);
}
TEST(RecorderState, SyntheticContinuationPreservesEveryFieldAndOutput) {
    QTemporaryDir tmp; const fs::path root=tmp.path().toStdString();
    auto cfg=deriveGrid(meta(),100000).config(root/"a"); cfg.commitFloorMs=Epoch;
    BookRecorder original(cfg);
    original.onSnapshotAt("BTC-USD",Epoch,Epoch+137,{{true,99999,0.123456789012345},{false,100001,3}});
    auto send=[&](BookRecorder& r,int64_t t) {
        const auto local=Epoch+t+137;
        if (t==910000) r.onInvalid("BTC-USD",local,"test invalidation");
        else if (t==920000) r.onSnapshotAt("BTC-USD",Epoch+t,local,{{true,99999,1.1},{false,100001,3.1}});
        else {
            r.onUpdatesAt("BTC-USD",Epoch+t-(t%7000==0?2200:0),local,
                {{true,99999,double(t%17)*0.100000000000001},{false,100001,t==930000?0:3.1}});
        }
        r.onTick(local);
    };
    for (int64_t t=1000;t<=Quarter;t+=1000) send(original,t);
    auto bytes=original.exportState(); copyPrefix(root/"a",root/"b");
    cfg.root=root/"b"; BookRecorder restored(cfg); restored.importState(bytes);
    EXPECT_EQ(bytes,restored.exportState()); sameWatermarks(original,restored,"BTC-USD");
    for (int64_t t=Quarter+1000;t<=7'203'000;t+=1000) {
        send(original,t); send(restored,t);
        if (t%Quarter==0 || t==910000 || t==930000) {
            const auto state=original.exportState(); restored.drain();
            EXPECT_EQ(state,restored.exportState()) << t;
        }
    }
    original.drain(); restored.drain(); sameWatermarks(original,restored,"BTC-USD");
    EXPECT_TRUE(files(root/"a")==files(root/"b"));
    const auto hours=Hmc2Store::readRange(root/"b","BTC-USD","deep",3'600'000,Epoch,Epoch+7'200'000);
    EXPECT_EQ(hours.size(),2);
}
TEST(RecorderState, InvalidOneSidedAndPublicationBoundaries) {
    for (int mode=0;mode<3;++mode) {
        QTemporaryDir tmp; const fs::path root=tmp.path().toStdString();
        auto cfg=deriveGrid(meta(),100000).config(root/"a");
        cfg.commitFloorMs=Epoch;
        std::atomic<size_t> publishes{0};
        cfg.publisher=[&](auto) { ++publishes; };
        BookRecorder a(cfg);
        a.onSnapshotAt("BTC-USD",Epoch,Epoch+177,{{true,99999,0.125},{false,100001,3}});
        a.onUpdatesAt("BTC-USD",Epoch+60001,Epoch+60178,{{false,100001,0}});
        if(mode==1) a.onInvalid("BTC-USD",Epoch+60179,"upstream gap");
        if(mode==2) a.onTick(Epoch+67000);
        const auto state=a.exportState(); copyPrefix(root/"a",root/"b");
        cfg.root=root/"b"; BookRecorder b(cfg);
        const auto before=publishes.load();
        b.importState(state);
        EXPECT_EQ(before,publishes.load());
        EXPECT_EQ(state,b.exportState()) << "mode=" << mode;
        for (auto* r:{&a,&b}) {
            r->onTick(Epoch+91000);
            r->onSnapshotAt("BTC-USD",Epoch+92000,Epoch+92177,{{true,99999,2},{false,100001,3}});
            r->onTick(Epoch+183000);
        }
        a.drain(); b.drain(); sameWatermarks(a,b,"BTC-USD");
        EXPECT_EQ(a.exportState(),b.exportState()); EXPECT_TRUE(files(root/"a")==files(root/"b"));
    }
}
TEST(RecorderState, AccumulatorsRoundTripWithoutRounding) {
    QTemporaryDir tmp;
    auto cfg=deriveGrid(meta(),100000).config(tmp.path().toStdString());
    BookRecorder src(cfg);
    constexpr double quantity=0.123456789012345;
    src.onSnapshotAt("BTC-USD",Epoch,Epoch,{{true,99999,quantity},{false,100001,3}});
    auto bytes=src.exportState();
    const auto j=json::from_cbor(bytes.begin(),bytes.end()-4);
    const auto& rows=j.at("symbols").at("BTC-USD").at("layers").at(0).at("rows");
    bool checked=false;
    for (const auto& row:rows) if (!row.at(1).get<bool>()) {
        EXPECT_EQ(std::stold(row.at(2).get<std::string>()),static_cast<long double>(quantity));
        checked=true;
    }
    EXPECT_TRUE(checked);
}
TEST(RecorderState, RejectsBadStateWithoutInstallingOrPublishing) {
    QTemporaryDir tmp; const fs::path root=tmp.path().toStdString();
    auto cfg=deriveGrid(meta(),100000).config(root/"a"); BookRecorder src(cfg);
    src.onSnapshotAt("BTC-USD",Epoch,Epoch,{{true,99999,2},{false,100001,3}});
    const auto state=src.exportState(); cfg.root=root/"b";
    int publications=0; cfg.publisher=[&](auto){++publications;};
    BookRecorder dst(cfg); const auto empty=dst.exportState();
    auto bad=state; bad[bad.size()-1]^=1; EXPECT_THROW(dst.importState(bad),std::runtime_error);
    EXPECT_EQ(dst.exportState(),empty);
    auto j=json::from_cbor(state.begin(),state.end()-4); j["version"]=1; // obsolete primary-recorder anchor state is a cache miss
    bad=json::to_cbor(j); bad.resize(bad.size()+4); fixStateCrc(bad);
    EXPECT_THROW(dst.importState(bad),std::runtime_error); EXPECT_EQ(dst.exportState(),empty);
    j["version"]=2; j["symbols"]["BTC-USD"]["layers"][1]["header"]["configHash"]=0;
    bad=json::to_cbor(j); bad.resize(bad.size()+4); fixStateCrc(bad);
    EXPECT_THROW(dst.importState(bad),std::runtime_error); EXPECT_EQ(dst.exportState(),empty);
    dst.importState(state); EXPECT_EQ(publications,0); EXPECT_EQ(dst.exportState(),state);
    EXPECT_THROW(dst.importState(state),std::runtime_error);
    cfg.root=root/"c"; ++cfg.latenessMs; BookRecorder wrong(cfg);
    EXPECT_THROW(wrong.importState(state),std::runtime_error);
    --cfg.latenessMs; cfg.root=root/"d"; cfg.writerProduct="PEPE-USD";
    BookRecorder wrongScope(cfg);
    EXPECT_THROW(wrongScope.importState(state),std::runtime_error);
}
TEST(JournalSeek, IndexedAndUnsealedDecodeOnlySelectedBlockAndSuffix) {
    for (bool sealed : {true,false}) {
        QTemporaryDir tmp; fs::path root=tmp.path().toStdString();
        capture::WriterConfig cfg; cfg.root=QString::fromStdString(root.string()); cfg.fsyncBlocks=0;
        capture::Writer writer(cfg,{{"product_metadata",meta()}});
        for (int i=0;i<100;++i) {
            writer.append({capture::Kind::Frame,{(Epoch+i*1000)*1'000'000,i*1'000'000LL},1,"{}"});
            if (i%10==9) writer.flush();
        }
        if (sealed) writer.close();
        JournalReader all(root,"BTC-USD"); JournalRecord r; std::vector<JournalRecord> records;
        while(all.next(r)) records.push_back(r);
        ASSERT_EQ(records.size(),100);
        JournalReader seek(root,"BTC-USD",records[75].pos); size_t n=75;
        while(seek.next(r)) { ASSERT_LT(n,records.size()); EXPECT_EQ(r.pos,records[n].pos); EXPECT_EQ(r.record,records[n++].record); }
        EXPECT_EQ(n,100); EXPECT_EQ(seek.decodedRecords(),30); EXPECT_EQ(all.decodedRecords(),100);
        auto bad=records.back().pos; bad.record=100;
        EXPECT_THROW({JournalReader missing(root,"BTC-USD",bad); missing.next(r);},std::runtime_error);
    }
}
TEST(JournalSeek, CorruptSelectedBlockAndIndexAreRejected) {
    QTemporaryDir tmp; fs::path root=tmp.path().toStdString();
    capture::WriterConfig cfg; cfg.root=QString::fromStdString(root.string()); cfg.fsyncBlocks=0;
    capture::Writer writer(cfg,{{"product_metadata",meta()}});
    for (int i=0;i<4;++i) {
        writer.append({capture::Kind::Frame,{(Epoch+i*1000)*1'000'000,i*1'000'000LL},1,"{}"}); writer.flush();
    }
    writer.close(); JournalReader reader(root,"BTC-USD");
    const auto path=reader.files().front().path;
    const auto scan=capture::scan(QString::fromStdString(path.string()));
    ASSERT_EQ(scan.index.size(),4);
    std::ifstream in(path,std::ios::binary); const std::string original{std::istreambuf_iterator<char>(in),{}};
    const auto save=[&](const std::string& bytes) { std::ofstream out(path,std::ios::binary|std::ios::trunc); out.write(bytes.data(),bytes.size()); };
    auto bytes=original; bytes[scan.index[2].offset+48]^=1; save(bytes);
    capture::Record r;
    EXPECT_THROW({capture::RecordReader bad(QString::fromStdString(path.string()),false,scan.index[2].ordinal); bad.next(r);},std::runtime_error);
    bytes=original; bytes.back()^=1; save(bytes);
    EXPECT_THROW({capture::RecordReader bad(QString::fromStdString(path.string()),false,scan.index[2].ordinal); while (bad.next(r)) {}},std::runtime_error);
    size_t damagedIndexes=0;
    capture::RecordReader recovering(QString::fromStdString(path.string()),false,scan.index[2].ordinal,
        [&](const auto&,const char*) { ++damagedIndexes; });
    while (recovering.next(r)) {}
    EXPECT_EQ(damagedIndexes,1);
    EXPECT_EQ(recovering.result().index.size(),4);
    EXPECT_EQ(recovering.result().seekSkippedBlocks,2);
    // Earlier payloads belong to the trusted prefix for a seek; a full scan
    // still rejects their CRC failure. No relaxation of the default verifier.
    bytes=original; bytes[scan.index[0].offset+48]^=1; save(bytes);
    EXPECT_THROW(capture::scan(QString::fromStdString(path.string())),std::runtime_error);
    capture::RecordReader seek(QString::fromStdString(path.string()),false,scan.index[2].ordinal);
    EXPECT_TRUE(seek.next(r)); EXPECT_EQ(r.time.systemNs,(Epoch+2000)*1'000'000);
}
TEST(RecorderState, RealBtcAndPepeHour) {
    const char* input=std::getenv("SENTINEL_ANCHOR_REAL_ROOT");
    if (!input) GTEST_SKIP() << "set SENTINEL_ANCHOR_REAL_ROOT for read-only captured-hour validation";
    for (const auto* product : {"BTC-USD","PEPE-USD"}) {
        QTemporaryDir tmp; const fs::path root=tmp.path().toStdString();
        const fs::path raw=fs::path(input)/product/"2026"/"10"/"05";
        JournalReader reader(raw,product); JournalFeed feed(product); JournalRecord r;
        std::unique_ptr<BookRecorder> a,b; RecorderConfig cfg; ReplayAnchor saved;
        int64_t first=0, boundary=0, end=0; size_t suffix=0;
        feed.onSnapshot=[&](int64_t t,int64_t local,std::vector<Level> levels) {
            if (!a) {
                double bid=0,ask=std::numeric_limits<double>::infinity();
                for (const auto& l:levels) if(l.size>0) { if(l.isBid) bid=std::max(bid,l.price); else ask=std::min(ask,l.price); }
                if (!(bid>0) || !std::isfinite(ask)) return;
                const auto mid=std::midpoint(bid,ask);
                cfg=deriveGrid(r.metadata,mid).config(root/"a");
                first=local; boundary=(first/Quarter+1)*Quarter; end=(first/3'600'000+2)*3'600'000+5000;
                cfg.commitFloorMs=first/Minute*Minute;
                a=std::make_unique<BookRecorder>(cfg);
                saved.identity={product,first/Day*Day,first/Day*Day,first/Day*Day+Day,123};
                saved.referenceMid=mid; saved.gridSnapshot=r.pos; saved.metadata=r.metadata;
            }
            a->onSnapshotAt(product,t,local,levels); if(b) b->onSnapshotAt(product,t,local,std::move(levels));
        };
        feed.onUpdates=[&](int64_t t,int64_t local,std::vector<Level> levels) {
            if(a) a->onUpdatesAt(product,t,local,levels); if(b) b->onUpdatesAt(product,t,local,std::move(levels));
        };
        feed.onInvalid=[&](int64_t t,const std::string& reason) { if(a) a->onInvalid(product,t,reason); if(b) b->onInvalid(product,t,reason); };
        feed.onTick=[&](int64_t t) { if(a) a->onTick(t); if(b) b->onTick(t); };
        while(reader.next(r)) {
            feed.apply(r);
            const auto local=r.record.time.systemNs/1'000'000;
            if(a && !b && local>=boundary) {
                saved.recorder.bytes=a->exportState(); saved.boundaryMs=boundary; saved.pos=r.pos;
                AnchorStore::write(root/"anchors",saved);
                auto loaded=AnchorStore::read(AnchorStore::path(root/"anchors",saved),saved.identity,boundary,saved.pos);
                ASSERT_TRUE(loaded);
                copyPrefix(root/"a",root/"b"); cfg.root=root/"b";
                b=std::make_unique<BookRecorder>(cfg); b->importState(loaded->recorder.bytes);
                EXPECT_EQ(saved.recorder.bytes,b->exportState()); sameWatermarks(*a,*b,product);
                std::cout << "ANCHOR_EXPORT product=" << product << " recorder_bytes=" << saved.recorder.bytes.size()
                          << " sidecar_bytes=" << fs::file_size(AnchorStore::path(root/"anchors",saved)) << '\n';
            } else if(b) ++suffix;
            if(a && local>=end) break;
        }
        ASSERT_TRUE(a); ASSERT_TRUE(b); ASSERT_GT(suffix,0);
        ASSERT_GE(r.record.time.systemNs/1'000'000-first,3'600'000);
        a->drain(); b->drain(); sameWatermarks(*a,*b,product);
        EXPECT_EQ(a->exportState(),b->exportState());
        const auto fa=files(root/"a"),fb=files(root/"b"); ASSERT_FALSE(fa.empty()); EXPECT_TRUE(fa==fb);
        const auto hours=Hmc2Store::readRange(root/"b",product,"deep",3'600'000,first/3'600'000*3'600'000,end);
        ASSERT_FALSE(hours.empty());
        std::cout << "ANCHOR_PARITY product=" << product << " suffix_records=" << suffix
                  << " files=" << fa.size() << " hours=" << hours.size() << " byte_diff=0 watermarks=identical\n";
    }
}

TEST(AnchorStore, RetentionKeepsMidnightAndTouchesOnlyExpiredIntraday) {
    QTemporaryDir tmp; const fs::path root=tmp.path().toStdString();
    auto a=anchor(); AnchorStore::write(root,a); const auto midnight=AnchorStore::path(root,a);
    a.boundaryMs+=Quarter; AnchorStore::write(root,a); const auto old=AnchorStore::path(root,a);
    a.identity.dayMs+=Day; a.identity.fromMs+=Day; a.identity.toMs+=Day; a.boundaryMs+=Day;
    AnchorStore::write(root,a); const auto recent=AnchorStore::path(root,a);
    const auto unrelated=old.parent_path()/"journal.rawl2"; std::ofstream(unrelated)<<"untouched";
    AnchorStore::prune(root,"BTC-USD",Epoch+2*Day+2*Quarter);
    EXPECT_TRUE(fs::exists(midnight)); EXPECT_FALSE(fs::exists(old)); EXPECT_TRUE(fs::exists(recent));
    EXPECT_TRUE(fs::exists(unrelated));
}
TEST(FeedState, ImportHasNoCallbacksAndPreservesSequenceAndInvalidation) {
    JournalFeed a("BTC-USD"),b("BTC-USD");
    json j={{"version",3},{"product","BTC-USD"},{"run","run"},{"connection",7},
        {"lastLocal",Epoch},{"anchored",true},{"continuity",{{"predecessor",17},{"sawConnectionStart",false},
        {"needsSnapshot",false},{"startRejected",false},{"nextReceipt",nullptr},{"batchFirst",nullptr},{"batchLast",nullptr}}}};
    int invalid=0,ticks=0,snapshots=0;
    b.onInvalid=[&](auto,const auto&){++invalid;}; b.onTick=[&](auto){++ticks;};
    b.onSnapshot=[&](auto,auto,auto){++snapshots;};
    a.importState(j); b.importState(a.exportState());
    EXPECT_EQ(j,b.exportState()); EXPECT_EQ(invalid+ticks+snapshots,0);
    JournalRecord r{{capture::Kind::Frame,{(Epoch+1000)*1000000,0},7,
        R"({"channel":"heartbeats","sequence_num":18})"},{"BTC-USD","run",4,2},meta(),false,1};
    b.apply(r); EXPECT_EQ(invalid,0); EXPECT_EQ(ticks,1);
    b.apply(r); EXPECT_EQ(invalid,1); EXPECT_FALSE(b.exportState()["anchored"].get<bool>());
    const auto before=b.exportState(); j["product"]="PEPE-USD";
    EXPECT_THROW(b.importState(j),std::runtime_error); EXPECT_EQ(before,b.exportState());
}
namespace {
std::string bookFrame(const std::string& product, bool snapshot, int i) {
    return json({{"channel","l2_data"},{"sequence_num",i+1},
        {"events",json::array({{{"type",snapshot?"snapshot":"update"},{"product_id",product},
        {"updates",json::array({{{"side","bid"},{"price_level","99999"},{"new_quantity",std::to_string(1+i%7)}},
                              {{"side","offer"},{"price_level","100001"},{"new_quantity","3.12345678901234"}}})}}})}}).dump();
}
void replayFixture(const fs::path& root, int64_t duration=2*3'600'000, int64_t first=0, bool resnapshot=false) {
    capture::WriterConfig cfg; cfg.root=QString::fromStdString(root.string()); cfg.fsyncBlocks=0;
    capture::Writer w(cfg,{{"product_metadata",meta()}});
    // Original grid snapshot is in the previous day's file. Today has no snapshot.
    w.append({capture::Kind::Frame,{(Epoch-1000)*1000000,0},1,bookFrame("BTC-USD",true,0)});
    for (int64_t t=first;t<=duration+5000;t+=1000)
        w.append({capture::Kind::Frame,{(Epoch+t)*1000000,(t+1000)*1000000},1,bookFrame("BTC-USD",resnapshot && t==45*Minute,int((t-first)/1000)+1)});
    w.close();
}
void parity(const fs::path& a,const fs::path& b,const std::string& product,int64_t end) {
    EXPECT_TRUE(files(a)==files(b)) << "HMC2 bytes";
    for (const auto* layer:{"near","deep"}) for (int64_t tf:{Minute,int64_t(3'600'000)})
        EXPECT_EQ(diff(a,b,product,layer,Epoch,end,tf,true).at("mismatching"),0) << layer << '/' << tf;
}
}
TEST(AnchorReplay, EveryQuarterBoundedResumeAndIndependentMidnight) {
    QTemporaryDir tmp; const fs::path root=tmp.path().toStdString(); replayFixture(root/"raw",2*3'600'000+Minute);
    RollOptions full{root/"raw",root/"full","BTC-USD",Epoch,Epoch+2*3'600'000};
    int64_t lastFull=0; full.onApplied=[&](const auto& r){lastFull=r.record.time.systemNs/1000000;};
    const auto report=roll(full);
    EXPECT_LE(lastFull,full.toMs+5000);
    ASSERT_EQ(AnchorStore::candidates(root/"full","BTC-USD",Epoch).size(),8);
    // Copy only today's journal, excluding the snapshot in yesterday's segment.
    JournalReader inventory(root/"raw","BTC-USD");
    fs::create_directories(root/"today");
    for (const auto& file:inventory.files()) if(file.openedNs/1000000>=Epoch)
        fs::copy_file(file.path,root/"today"/file.path.filename());
    auto resumed=full; resumed.journalRoot=root/"today"; resumed.outputRoot=root/"resumed";
    resumed.anchorRoot=full.outputRoot; resumed.writeAnchors=false;
    for (int quarter=0;quarter<8;++quarter) {
        bool stop=false; int64_t last=0;
        const auto boundary=Epoch+(quarter+1)*Quarter;
        resumed.cancelled=[&]{return stop;};
        resumed.onApplied=[&](const auto& r) { last=r.record.time.systemNs/1000000; if(last>=boundary) stop=true; };
        const auto chunk=roll(resumed);
        ASSERT_TRUE(chunk["days"][0].contains("anchorBoundaryMs")) << chunk.dump();
        EXPECT_EQ(chunk["days"][0]["anchorBoundaryMs"],Epoch+quarter*Quarter) << chunk.dump();
        EXPECT_LE(replayDecoded(chunk),950u);
        EXPECT_EQ(chunk["days"][0]["anchorCandidatesDecoded"],1);
        if (quarter==7) { resumed.cancelled={}; resumed.onApplied={}; roll(resumed); }
    }
    parity(full.outputRoot,resumed.outputRoot,"BTC-USD",full.toMs);
    std::cout<<"ANCHOR_SYNTHETIC every_quarter=8 replay_decoded_bound=950 midnight_independent=true hmc2_diff=0\n";
}
TEST(AnchorReplay, OldOneSidedPolicyRejectsStateAndReplaysWithExistingCheckpoint) {
    QTemporaryDir tmp; const fs::path root=tmp.path().toStdString();
    const auto oldPolicy=[](BookRecorder& recorder) {
        auto bytes=recorder.exportState();
        auto state=json::from_cbor(bytes.begin(),bytes.end()-4);
        state["policy"].erase("oneSidedSuspectMs");
        state["policy"]["oneSidedGraceMs"]=5000;
        bytes=json::to_cbor(state); bytes.resize(bytes.size()+4); fixStateCrc(bytes);
        return bytes;
    };
    auto cfg=deriveGrid(meta(),100000).config(root/"source");
    BookRecorder source(cfg);
    source.onSnapshotAt("BTC-USD",Epoch,Epoch,{{true,99999,2},{false,100001,3}});
    const auto obsolete=oldPolicy(source);
    cfg.root=root/"restored";
    BookRecorder restored(cfg); const auto empty=restored.exportState();
    EXPECT_THROW(restored.importState(obsolete),std::runtime_error);
    EXPECT_EQ(restored.exportState(),empty);

    replayFixture(root/"raw",2*Quarter);
    RollOptions o{root/"raw",root/"out","BTC-USD",Epoch,Epoch+2*Quarter};
    o.anchorExportForTest=oldPolicy;
    roll(o);
    ASSERT_FALSE(AnchorStore::candidates(o.outputRoot,o.product,Epoch).empty());
    ASSERT_TRUE(fs::exists(o.outputRoot/o.product/"roller.json"));
    const auto before=files(o.outputRoot);
    ASSERT_FALSE(before.empty());
    o.writeAnchors=false;
    json report;
    ASSERT_NO_THROW(report=roll(o));
    EXPECT_FALSE(report["days"][0].contains("anchorBoundaryMs"));
    EXPECT_NE(report["days"][0].at("anchorRejection").get<std::string>().find(
                  "state version/policy/float mismatch"),std::string::npos);
    EXPECT_GT(replayDecoded(report),0u);
    EXPECT_EQ(files(o.outputRoot),before);
}
TEST(AnchorReplay, CorruptMissingAndAheadCandidatesFallbackIdentically) {
    QTemporaryDir tmp; const fs::path root=tmp.path().toStdString(); replayFixture(root/"raw");
    RollOptions baseline{root/"raw",root/"full","BTC-USD",Epoch,Epoch+2*3'600'000}; roll(baseline);
    const auto candidates=AnchorStore::candidates(root/"full","BTC-USD",Epoch);
    const auto original=AnchorStore::load(candidates.back());
    for (const auto* mode:{"truncated","crc","policy","missing-midnight","ahead","feed","recorder","obsolete-recorder"}) {
        auto o=baseline; o.outputRoot=root/mode; o.writeAnchors=false;
        auto a=original;
        if(std::string_view(mode)=="policy") ++a.identity.configHash;
        if(std::string_view(mode)=="ahead") a.pos.block+=100000;
        if(std::string_view(mode)=="feed") a.feed.bytes={0};
        if(std::string_view(mode)=="recorder") a.recorder.bytes.back()^=1;
        if(std::string_view(mode)=="obsolete-recorder") {
            auto state=json::from_cbor(a.recorder.bytes.begin(),a.recorder.bytes.end()-4);
            state["version"]=1;
            a.recorder.bytes=json::to_cbor(state);
            a.recorder.bytes.resize(a.recorder.bytes.size()+4);
            fixStateCrc(a.recorder.bytes);
        }
        if(std::string_view(mode)!="missing-midnight") {
            AnchorStore::write(o.outputRoot,a); const auto path=AnchorStore::path(o.outputRoot,a);
            if(std::string_view(mode)=="truncated") fs::resize_file(path,20);
            if(std::string_view(mode)=="crc") {
                auto bytes=AnchorStore::encode(a); bytes.back()^=1;
                std::ofstream out(path,std::ios::binary); out.write(reinterpret_cast<const char*>(bytes.data()),bytes.size());
            }
        }
        const auto report=roll(o);
        EXPECT_FALSE(report["days"][0].contains("anchorBoundaryMs")) << mode;
        parity(baseline.outputRoot,o.outputRoot,"BTC-USD",o.toMs);
    }
}
namespace {
bool sameHmcBytes(const fs::path& a,const fs::path& b) {
    std::map<std::string,uint64_t> left,right;
    const auto inventory=[](const fs::path& root,auto& out) {
        for(const auto& e:fs::recursive_directory_iterator(root)) if(e.path().extension()==".hmc2")
            out[fs::relative(e.path(),root).string()]=e.file_size();
    };
    inventory(a,left); inventory(b,right);
    if(left!=right) return false;
    for(const auto& [name,size]:left) {
        std::ifstream x(a/name,std::ios::binary),y(b/name,std::ios::binary);
        std::array<char,65536> xb,yb;
        while(x) {
            x.read(xb.data(),xb.size()); y.read(yb.data(),yb.size());
            if(x.gcount()!=y.gcount() || !std::equal(xb.begin(),xb.begin()+x.gcount(),yb.begin())) return false;
        }
    }
    return true;
}
}
// Explicit long, read-only captured-day acceptance, run through the queue.
// Every quarter is a separate roll() lifetime. The committed prefix is carried
// forward; all 96 imports together regenerate a complete day from its RAWL2.
TEST(AnchorReplay, RealDayEveryAnchorMidnightAndSevenProductBenchmark) {
    const char* input=std::getenv("SENTINEL_ANCHOR_DAY_ROOT");
    if(!input) GTEST_SKIP()<<"set SENTINEL_ANCHOR_DAY_ROOT for full real-day acceptance";
    QTemporaryDir tmp; const fs::path root=tmp.path().toStdString();
    for(const auto* product:{"BTC-USD","PEPE-USD","ETH-USD","SOL-USD","DOGE-USD","AVAX-USD","FARTCOIN-USD"}) {
        const bool all=std::string_view(product)=="BTC-USD" || std::string_view(product)=="PEPE-USD";
        RollOptions full{input,root/"full"/product,product,Epoch,Epoch+Day};
        full.useAnchors=false;
        const auto baseline=roll(full);
        const auto anchors=AnchorStore::candidates(full.outputRoot,product,Epoch);
        ASSERT_EQ(anchors.size(),96) << product;
        uint64_t minSize=UINT64_MAX,maxSize=0;
        for(const auto& f:anchors) { minSize=std::min<uint64_t>(minSize,fs::file_size(f)); maxSize=std::max<uint64_t>(maxSize,fs::file_size(f)); }
        std::cout<<"ANCHOR_SIZE product="<<product<<" count=96 min="<<minSize<<" max="<<maxSize<<std::endl;
        if(all) {
            // A read-only source view contains only day N and the next day's
            // first hour (the real lateness fence). No day N-1 is present.
            const auto today=root/"today"/product;
            fs::create_directories(today);
            for(const auto* date:{"05","06"}) {
                const auto source=fs::path(input)/product/"2026"/"10"/date;
                for(const auto& f:fs::directory_iterator(source)) if(f.path().extension()==".rawl2" &&
                    (std::string_view(date)=="05" || f.path().filename()=="00.rawl2"))
                    fs::create_symlink(f.path(),today/(std::string(date)+"-"+f.path().filename().string()));
            }
            auto r=full; r.useAnchors=true; r.writeAnchors=false; r.journalRoot=today;
            r.outputRoot=root/"quarter"/product; r.anchorRoot=full.outputRoot;
            uint64_t total=0,maxDecoded=0; int64_t maxWindow=0;
            for(int quarter=0;quarter<96;++quarter) {
                bool stop=false; int64_t first=0,last=0;
                const auto boundary=Epoch+(quarter+1)*Quarter;
                r.cancelled=[&]{return stop;};
                r.onApplied=[&](const auto& record) {
                    last=record.record.time.systemNs/1000000; if(!first) first=last;
                    if(quarter<95 && last>=boundary) stop=true;
                };
                const auto report=roll(r);
                ASSERT_TRUE(report["days"][0].contains("anchorBoundaryMs"))<<product<<' '<<quarter<<' '<<report.dump();
                ASSERT_EQ(report["days"][0]["anchorBoundaryMs"],Epoch+quarter*Quarter)<<product;
                EXPECT_EQ(report["days"][0]["anchorCandidatesDecoded"],1)<<product<<' '<<quarter;
                const auto count=replayDecoded(report);
                maxDecoded=std::max(maxDecoded,count); total+=count;
                maxWindow=std::max(maxWindow,last-first);
                EXPECT_LE(last-first,Quarter+10'000)<<product<<' '<<quarter;
                // Replay excludes the separately reported trade seed scan and
                // includes the selected block's prefix, never a whole preceding day.
                EXPECT_LT(count,replayDecoded(baseline)/10)<<product<<' '<<quarter;
            }
            ASSERT_TRUE(sameHmcBytes(full.outputRoot,r.outputRoot))<<product;
            for(const auto* layer:{"near","deep"}) for(int64_t tf:{Minute,int64_t(3'600'000)})
                EXPECT_EQ(diff(full.outputRoot,r.outputRoot,product,layer,Epoch,Epoch+Day,tf,true)["mismatching"],0);
            std::cout<<"ANCHOR_REAL_DAY product="<<product<<" imports=96 max_decoded="<<maxDecoded
                <<" max_window_ms="<<maxWindow<<" total_decoded="<<total
                <<" midnight_independent=true byte_diff=0 hmc2_diff=0"<<std::endl;
        }
        // Restart at the final committed minute, with identical already-durable
        // HMC2 bytes for both runs. The baseline takes the exchange-snapshot path.
        const auto cpPath=full.outputRoot/product/"roller.json";
        json cp; {std::ifstream in(cpPath);in>>cp;}
        cp["days"][std::to_string(Epoch)]["committedThroughMs"]=Epoch+Day-Minute;
        cp["committedThroughMs"]=Epoch+Day-Minute;
        writeCheckpoint(cpPath,cp);
        auto restart=full; restart.writeAnchors=false;
        const auto before=roll(restart);
        writeCheckpoint(cpPath,cp); restart.useAnchors=true;
        const auto after=roll(restart);
        ASSERT_TRUE(after["days"][0].contains("anchorBoundaryMs"))<<after.dump();
        EXPECT_LT(after.at("wallSeconds").get<double>(),before.at("wallSeconds").get<double>());
        EXPECT_LT(replayDecoded(after),replayDecoded(before)/10);
        std::cout<<"ANCHOR_RESTART product="<<product<<" before_s="<<before["wallSeconds"]
            <<" after_s="<<after["wallSeconds"]<<" before_decoded="<<before["decodedRecords"]
            <<" after_decoded="<<after["decodedRecords"]<<std::endl;
    }
}
TEST(AnchorReplay, AnchorAheadOfCheckpointOrHandshakeIsNotInstalled) {
    QTemporaryDir tmp; const fs::path root=tmp.path().toStdString(); replayFixture(root/"raw");
    RollOptions full{root/"raw",root/"full","BTC-USD",Epoch,Epoch+2*3'600'000}; roll(full);
    auto o=full; o.outputRoot=root/"ahead"; o.writeAnchors=false;
    copyPrefix(full.outputRoot,o.outputRoot);
    const auto candidates=AnchorStore::candidates(full.outputRoot,"BTC-USD",Epoch);
    auto a=AnchorStore::load(candidates[candidates.size()-2]);
    ASSERT_EQ(a.boundaryMs,Epoch+Quarter); AnchorStore::write(o.outputRoot,a);
    json cp; {std::ifstream in(full.outputRoot/"BTC-USD"/"roller.json");in>>cp;}
    JournalReader reader(root/"raw","BTC-USD"); JournalRecord r;
    while(reader.next(r)) if(r.record.time.systemNs/1000000>=Epoch+14*Minute) break;
    cp["days"][std::to_string(Epoch)]["pos"]=r.pos;
    cp["days"][std::to_string(Epoch)]["committedThroughMs"]=Epoch+13*Minute;
    writeCheckpoint(o.outputRoot/"BTC-USD"/"roller.json",cp);
    auto result=roll(o); EXPECT_FALSE(result["days"][0].contains("anchorBoundaryMs"));
    parity(full.outputRoot,o.outputRoot,"BTC-USD",o.toMs);
    o.outputRoot=root/"handshake"; o.anchorRoot=full.outputRoot;
    o.anchorAllowed=[](const auto&){return false;};
    int restores=0; o.onAnchorRestore=[&](const auto&,const auto&,bool,bool,int64_t){++restores;};
    result=roll(o); EXPECT_FALSE(result["days"][0].contains("anchorBoundaryMs")); EXPECT_EQ(restores,0);
    parity(full.outputRoot,o.outputRoot,"BTC-USD",o.toMs);
}
TEST(AnchorReplay, CliRebuildCreatesOnlySidecarsAndMatchesNormalExport) {
    QTemporaryDir tmp; const fs::path root=tmp.path().toStdString(); replayFixture(root/"raw");
    RollOptions full{root/"raw",root/"full","BTC-USD",Epoch,Epoch+2*3'600'000}; roll(full);
    std::ofstream(root/"config.yaml") << "recording:\n  dir: " << (root/"primary").string() << "\n";
    std::vector<std::string> args={"sentinel-roll","rebuild-anchors",(root/"raw").string(),(root/"rebuilt").string(),
        "--products","BTC-USD","--from","2026-10-05T00:00:00Z","--to","2026-10-05T02:00:00Z","--config",(root/"config.yaml").string()};
    std::vector<char*> argv; for(auto& s:args) argv.push_back(s.data());
    ASSERT_EQ(rollMain(int(argv.size()),argv.data()),0);
    EXPECT_TRUE(files(root/"rebuilt").empty());
    const auto normal=AnchorStore::candidates(full.outputRoot,"BTC-USD",Epoch);
    const auto rebuilt=AnchorStore::candidates(root/"rebuilt","BTC-USD",Epoch);
    ASSERT_EQ(normal.size(),rebuilt.size());
    for(size_t i=0;i<normal.size();++i)
        EXPECT_EQ(AnchorStore::encode(AnchorStore::load(normal[i])),AnchorStore::encode(AnchorStore::load(rebuilt[i])));
}
TEST(AnchorReplay, LateFirstRecordKeepsMidnightIndependent) {
    QTemporaryDir tmp; const fs::path root=tmp.path().toStdString();
    replayFixture(root/"raw",2*3'600'000,5*Minute);
    RollOptions full{root/"raw",root/"full","BTC-USD",Epoch,Epoch+2*3'600'000}; roll(full);
    const auto a=AnchorStore::load(AnchorStore::candidates(full.outputRoot,"BTC-USD",Epoch).back());
    EXPECT_LT(json::from_cbor(a.feed.bytes)["feed"]["lastLocal"],Epoch);
    JournalReader inventory(root/"raw","BTC-USD"); fs::create_directories(root/"today");
    for(const auto& f:inventory.files()) if(f.openedNs/1000000>=Epoch)
        fs::copy_file(f.path,root/"today"/f.path.filename());
    auto o=full; o.outputRoot=root/"independent"; o.journalRoot=root/"today";
    o.anchorRoot=full.outputRoot; o.writeAnchors=false;
    const auto report=roll(o); ASSERT_TRUE(report["days"][0].contains("anchorBoundaryMs"));
    parity(full.outputRoot,o.outputRoot,"BTC-USD",o.toMs);
    EXPECT_EQ(Hmc2Store::readRange(o.outputRoot,"BTC-USD","near",Minute,Epoch,Epoch+5*Minute).size(),5);
}
TEST(AnchorReplay, DamagedCommittedOverlapUsesSnapshotFallback) {
    QTemporaryDir tmp; const fs::path root=tmp.path().toStdString();
    replayFixture(root/"raw",2*3'600'000,0,true);
    RollOptions o{root/"raw",root/"resume","BTC-USD",Epoch,Epoch+2*3'600'000};
    o.productWriterLease=true;
    bool stop=false; o.cancelled=[&]{return stop;};
    o.onApplied=[&](const auto& r){ if(r.record.time.systemNs/1000000>=Epoch+40*Minute) stop=true; };
    roll(o); o.cancelled={}; o.onApplied={}; o.writeAnchors=false;
    fs::copy(o.outputRoot,root/"reference",fs::copy_options::recursive);
    JournalReader inventory(root/"raw","BTC-USD"); bool damaged=false;
    for(const auto& f:inventory.files()) {
        const auto scan=capture::scan(QString::fromStdString(f.path.string()));
        for(const auto& block:scan.index) if(block.firstSystemNs/1000000>=Epoch+35*Minute &&
                                           block.firstSystemNs/1000000<Epoch+35*Minute+2000) {
            std::fstream out(f.path,std::ios::binary|std::ios::in|std::ios::out);
            out.seekg(block.offset+48); char byte; out.read(&byte,1); byte^=1;
            out.seekp(block.offset+48); out.write(&byte,1); damaged=true; break;
        }
        if(damaged) break;
    }
    ASSERT_TRUE(damaged);
    auto reference=o; reference.outputRoot=root/"reference"; reference.useAnchors=false; roll(reference);
    json resumed;
    ASSERT_NO_THROW(resumed=roll(o));
    EXPECT_FALSE(resumed["days"][0].contains("anchorBoundaryMs"));
    EXPECT_EQ(resumed["days"][0]["committedThroughMs"],o.toMs);
    parity(reference.outputRoot,o.outputRoot,"BTC-USD",o.toMs);
}
TEST(AnchorReplay, CancelledRangeDoesNotPruneFutureTime) {
    QTemporaryDir tmp; const fs::path root=tmp.path().toStdString(); replayFixture(root/"raw");
    RollOptions o{root/"raw",root/"out","BTC-USD",Epoch,Epoch+2*3'600'000};
    auto a=anchor(); a.identity.dayMs-=2*Day; a.identity.fromMs-=2*Day; a.identity.toMs-=2*Day;
    a.boundaryMs=Epoch-2*Day+2*Quarter; AnchorStore::write(o.outputRoot,a);
    const auto young=AnchorStore::path(o.outputRoot,a);
    a.identity.dayMs-=Day; a.identity.fromMs-=Day; a.identity.toMs-=Day;
    a.boundaryMs=Epoch-2*Day-Quarter; AnchorStore::write(o.outputRoot,a);
    const auto expired=AnchorStore::path(o.outputRoot,a);
    bool stop=false; o.cancelled=[&]{return stop;};
    o.onApplied=[&](const auto& r){ if(r.record.time.systemNs/1000000>=Epoch+Quarter) stop=true; };
    roll(o);
    EXPECT_TRUE(fs::exists(young)); EXPECT_FALSE(fs::exists(expired));
}

namespace {
std::mutex anchorLogMutex;
std::vector<QString>* anchorLogs = nullptr;
struct AnchorLogs {
    std::vector<QString> messages;
    QtMessageHandler previous;
    AnchorLogs() {
        { std::lock_guard lock(anchorLogMutex); anchorLogs = &messages; }
        previous = qInstallMessageHandler([](QtMsgType,const QMessageLogContext&,const QString& message) {
            std::lock_guard lock(anchorLogMutex);
            if (anchorLogs) anchorLogs->push_back(message);
        });
    }
    ~AnchorLogs() { qInstallMessageHandler(previous); std::lock_guard lock(anchorLogMutex); anchorLogs = nullptr; }
    size_t count(const QString& text) {
        std::lock_guard lock(anchorLogMutex);
        return std::count_if(messages.begin(),messages.end(),[&](const auto& m){return m.contains(text);});
    }
};
struct RestorePermissions {
    fs::path path;
    ~RestorePermissions() { std::error_code ec; fs::permissions(path,fs::perms::owner_all,ec); }
};
uint64_t anchorMetric(metrics::MetricsRegistry& registry) {
    const auto text=registry.render();
    const std::string prefix="sentinel_roller_anchor_failures_total{product=\"BTC-USD\"} ";
    const auto at=text.find(prefix);
    if(at==std::string::npos) { ADD_FAILURE()<<text; return 0; }
    return std::stoull(text.substr(at+prefix.size()));
}
}
TEST(AnchorReplay, UnwritableLiveFixtureCacheDoesNotAbort) {
    QTemporaryDir tmp; const fs::path root=tmp.path().toStdString(); fs::create_directories(root/"raw");
    fs::copy_file(testpaths::source("tests/roller/fixtures/btc-prefix.rawl2"),root/"raw"/"btc.rawl2");
    const auto from=parseTime("2026-10-01T04:45:00Z"),to=from+10*Minute;
    RollOptions o{root/"raw",root/"baseline","BTC-USD",from,to}; o.writeAnchors=false;
    const auto baseline=roll(o); ASSERT_EQ(baseline["days"][0]["committedThroughMs"],to);
    metrics::MetricsRegistry registry; registerAnchorMetrics(registry,"BTC-USD");
    EXPECT_NO_THROW(registerAnchorMetrics(registry,"BTC-USD"));
    for (const auto mode : {fs::perms::owner_read|fs::perms::owner_exec, fs::perms::none}) {
        o.outputRoot=root/(mode==fs::perms::none?"inaccessible":"unwritable"); o.writeAnchors=true;
        const auto dir=o.outputRoot/"BTC-USD"/"anchors"; fs::create_directories(dir);
        RestorePermissions restore{dir}; fs::permissions(dir,mode);
        const auto before=anchorMetric(registry); AnchorLogs logs;
        json report; ASSERT_NO_THROW(report=roll(o));
        const auto& day=report["days"][0];
        EXPECT_EQ(day["committedThroughMs"],to);
        const auto failures=day.at("anchorWriteFailures").get<uint64_t>(); EXPECT_GT(failures,0);
        EXPECT_EQ(logs.count("Roller anchor write failed product=BTC-USD"),failures);
        EXPECT_EQ(anchorMetric(registry)-before,failures+day.value("anchorPruneFailures",0u)+day.value("anchorReadFailures",0u));
        if (mode==fs::perms::none) { EXPECT_EQ(day["anchorReadFailures"],1); EXPECT_EQ(day["anchorPruneFailures"],1); }
        fs::permissions(dir,fs::perms::owner_all); // parity reader is not the cache-isolation subject
        EXPECT_EQ(files(root/"baseline"),files(o.outputRoot));
        for(const auto* layer:{"near","deep"})
            EXPECT_EQ(diff(root/"baseline",o.outputRoot,"BTC-USD",layer,from,to,Minute,true)["mismatching"],0);
    }
}
TEST(AnchorReplay, ExportExceptionsAndDegradedStateAreCacheMisses) {
    QTemporaryDir tmp; const fs::path root=tmp.path().toStdString(); replayFixture(root/"raw",2*Quarter);
    RollOptions base{root/"raw",root/"baseline","BTC-USD",Epoch,Epoch+2*Quarter}; base.writeAnchors=false; roll(base);
    for(int mode=0;mode<3;++mode) {
        auto cfg=deriveGrid(meta(),100000).config(root/("degraded"+std::to_string(mode)));

        if(mode==2) { fs::create_directories(cfg.root); std::ofstream(cfg.root/"BTC-USD")<<"blocks recorder product writes"; }
        BookRecorder degraded(cfg);
        degraded.onSnapshotAt("BTC-USD",Epoch,Epoch,{{true,99999,1},{false,100001,1}});
        degraded.onTick(Epoch+123000); degraded.drain();
        if(mode>=2) {
            EXPECT_GT(degraded.stats().diskErrors,0);
            EXPECT_TRUE(degraded.exportState().empty());
        }
        auto o=base; o.outputRoot=root/("out"+std::to_string(mode)); o.writeAnchors=true;
        o.anchorExportForTest=[&](BookRecorder&) -> std::vector<uint8_t> {
            if(mode==0) throw std::runtime_error("injected export failure");
            if(mode==1) throw 17;
            // Exercise a genuinely degraded export without weakening the primary
            // recorder's independent fail-closed checkpoint fence.
            return degraded.exportState();
        };
        AnchorLogs logs; json report; ASSERT_NO_THROW(report=roll(o));
        EXPECT_EQ(report["days"][0]["committedThroughMs"],o.toMs);
        EXPECT_EQ(report["days"][0]["anchorWriteFailures"],2);
        EXPECT_EQ(logs.count("Roller anchor write failed product="),mode>=2?1:2);
        EXPECT_TRUE(AnchorStore::candidates(o.outputRoot,"BTC-USD",Epoch).empty());
        parity(base.outputRoot,o.outputRoot,"BTC-USD",o.toMs);
        o.outputRoot=root/("fatal"+std::to_string(mode)); o.anchorFailuresFatal=true;
        EXPECT_THROW(roll(o),std::runtime_error);
    }
}
TEST(AnchorReplay, WriteTimingAndStrictRebuildFailures) {
    QTemporaryDir tmp; const fs::path root=tmp.path().toStdString(); replayFixture(root/"raw",2*Quarter);
    RollOptions o{root/"raw",root/"out","BTC-USD",Epoch,Epoch+2*Quarter};
    AnchorLogs logs; roll(o);
    EXPECT_EQ(logs.count("Roller anchor written product=BTC-USD"),2);
    EXPECT_EQ(logs.count(" exportMs="),2); EXPECT_EQ(logs.count(" encodeMs="),2);
    EXPECT_EQ(logs.count(" encodedBytes="),2); EXPECT_EQ(logs.count(" writeMs="),2);
    const auto dir=root/"rebuild"/"BTC-USD"/"anchors"; fs::create_directories(dir);
    RestorePermissions restore{dir}; fs::permissions(dir,fs::perms::owner_read|fs::perms::owner_exec);
    std::ofstream(root/"config.yaml")<<"recording:\n  dir: "<<(root/"primary").string()<<"\n";
    std::vector<std::string> args={"sentinel-roll","rebuild-anchors",(root/"raw").string(),(root/"rebuild").string(),
        "--products","BTC-USD","--from","2026-10-05T00:00:00Z","--to","2026-10-05T00:30:00Z","--config",(root/"config.yaml").string()};
    std::vector<char*> argv; for(auto& arg:args) argv.push_back(arg.data());
    EXPECT_EQ(rollMain(int(argv.size()),argv.data()),1);
}
TEST(AnchorReplay, ObsoleteSectionsNeverOpenCandidateJournalAndFallBackToCheckpoint) {
    QTemporaryDir tmp; const fs::path root=tmp.path().toStdString(); replayFixture(root/"raw",2*Quarter);
    RollOptions full{root/"raw",root/"full","BTC-USD",Epoch,Epoch+2*Quarter}; roll(full);
    const auto candidates=AnchorStore::candidates(full.outputRoot,"BTC-USD",Epoch);
    ASSERT_EQ(candidates.size(),2u);
    // Reframe genuine anchors with obsolete section and recorder-state versions.
    // Bypass the current writer's validation while retaining valid compression/CRC.
    for (const auto& path:candidates) {
        auto a=AnchorStore::load(path);
        auto state=json::from_cbor(a.recorder.bytes.begin(),a.recorder.bytes.end()-4);
        state["version"]=1; a.recorder.bytes=json::to_cbor(state);
        a.recorder.bytes.resize(a.recorder.bytes.size()+4); fixStateCrc(a.recorder.bytes);
        const auto encoded=AnchorStore::encode(a);
        const auto length=ZSTD_getFrameContentSize(encoded.data()+20,encoded.size()-24);
        ASSERT_NE(length,ZSTD_CONTENTSIZE_ERROR); ASSERT_LE(length,AnchorStore::MaxBytes);
        std::vector<uint8_t> raw(length);
        ASSERT_EQ(ZSTD_decompress(raw.data(),raw.size(),encoded.data()+20,encoded.size()-24),raw.size());
        auto payload=json::from_cbor(raw);
        for (const auto* name:{"feed","book","recorder"}) payload[name]["version"]=1;
        raw=json::to_cbor(payload);
        std::vector<uint8_t> packed(ZSTD_compressBound(raw.size()));
        const auto size=ZSTD_compress(packed.data(),packed.size(),raw.data(),raw.size(),3);
        ASSERT_FALSE(ZSTD_isError(size));
        std::vector<uint8_t> bytes(encoded.begin(),encoded.begin()+12);
        for (auto n:{uint32_t(raw.size()),uint32_t(size)})
            for (unsigned i=0;i<4;++i) bytes.push_back(uint8_t(n>>(8*i)));
        bytes.insert(bytes.end(),packed.begin(),packed.begin()+size);
        bytes.resize(bytes.size()+4); fixStateCrc(bytes);
        std::ofstream out(path,std::ios::binary);
        out.write(reinterpret_cast<const char*>(bytes.data()),bytes.size());
    }
    json withoutAnchors;
    for (bool useAnchors:{false,true}) {
        auto o=full; o.outputRoot=root/(useAnchors?"obsolete":"baseline");
        copyPrefix(full.outputRoot,o.outputRoot);
        fs::copy_file(full.outputRoot/"BTC-USD"/"roller.json",o.outputRoot/"BTC-USD"/"roller.json");
        o.anchorRoot=full.outputRoot; o.useAnchors=useAnchors; o.writeAnchors=false;
        unsigned candidateJournalOpens=0;
        o.anchorReaderForTest=[&](const JournalPos& pos) {
            ++candidateJournalOpens;
            return std::make_unique<JournalReader>(o.journalRoot,o.product,pos);
        };
        const auto report=roll(o);
        EXPECT_EQ(candidateJournalOpens,0u); // zero opens means zero journal bytes for rejected candidates
        EXPECT_FALSE(report["days"][0].contains("anchorBoundaryMs"));
        if (useAnchors) {
            EXPECT_EQ(report["days"][0]["anchorCandidatesDecoded"],2);
            EXPECT_EQ(report["decodedRecords"],withoutAnchors["decodedRecords"]);
        } else withoutAnchors=report;
        parity(full.outputRoot,o.outputRoot,"BTC-USD",o.toMs);
    }
}
TEST(AnchorReplay, ThrowingOverlapReaderRejectsOlderCandidates) {
    QTemporaryDir tmp; const fs::path root=tmp.path().toStdString(); replayFixture(root/"raw");
    RollOptions full{root/"raw",root/"full","BTC-USD",Epoch,Epoch+2*3'600'000}; roll(full);
    for(int mode=0;mode<2;++mode) {
        auto o=full; o.outputRoot=root/("resume"+std::to_string(mode)); copyPrefix(full.outputRoot,o.outputRoot);
        fs::copy_file(full.outputRoot/"BTC-USD"/"roller.json",o.outputRoot/"BTC-USD"/"roller.json");
        o.anchorRoot=full.outputRoot; o.writeAnchors=false;
        int reads=0;
        o.anchorOverlapReadForTest=[&](JournalReader&,JournalRecord&) -> bool {
            ++reads;
            if(mode==0) throw std::runtime_error("injected overlap read failure");
            throw 42;
        };
        const auto report=roll(o);
        EXPECT_EQ(reads,1); EXPECT_EQ(report["days"][0]["anchorCandidatesDecoded"],1);
        EXPECT_FALSE(report["days"][0].contains("anchorBoundaryMs"));
        parity(full.outputRoot,o.outputRoot,"BTC-USD",o.toMs);
    }
}
TEST(AnchorStore, PruneOnlyStaleRecognizedTemporariesAndReportErrors) {
    QTemporaryDir tmp; const fs::path root=tmp.path().toStdString(); auto a=anchor(); AnchorStore::write(root,a);
    const auto dir=AnchorStore::path(root,a).parent_path();
    for(const auto* name:{"0000.anchor.stale","0015.anchor.stale","0015.anchor.fresh","0010.anchor.stale","0015.anchorX.stale","notes","0015.anchor."}) {
        const auto file=dir/name; std::ofstream(file)<<"test";
        fs::last_write_time(file,fs::file_time_type::clock::now()-std::chrono::hours(std::string_view(name)=="0015.anchor.fresh"?0:2));
    }
    fs::create_symlink(dir/"notes",dir/"0030.anchor.link");
    EXPECT_FALSE(AnchorStore::prune(root,"BTC-USD",Epoch));
    EXPECT_FALSE(fs::exists(dir/"0000.anchor.stale")); EXPECT_FALSE(fs::exists(dir/"0015.anchor.stale"));
    for(const auto* name:{"0000.anchor","0015.anchor.fresh","0010.anchor.stale","0015.anchorX.stale","notes","0015.anchor.","0030.anchor.link"}) EXPECT_TRUE(fs::exists(dir/name))<<name;
    RestorePermissions restore{dir}; fs::permissions(dir,fs::perms::none);
    std::error_code error; EXPECT_NO_THROW(error=AnchorStore::prune(root,"BTC-USD",Epoch)); EXPECT_TRUE(error);
}
TEST(AnchorReplay, PruneFailureIsNonFatalUnlessRebuilding) {
    QTemporaryDir tmp; const fs::path root=tmp.path().toStdString(); replayFixture(root/"raw",2*Quarter);
    RollOptions o{root/"raw",root/"out","BTC-USD",Epoch,Epoch+2*Quarter}; o.useAnchors=false;
    o.anchorRoot=root/"cache";
    const auto dir=o.anchorRoot/"BTC-USD"/"anchors"/"2026-10-04"; fs::create_directories(dir);
    RestorePermissions restore{dir}; fs::permissions(dir,fs::perms::none);
    metrics::MetricsRegistry registry; registerAnchorMetrics(registry,"BTC-USD"); const auto before=anchorMetric(registry);
    AnchorLogs logs; json report; ASSERT_NO_THROW(report=roll(o));
    EXPECT_EQ(report["days"][0]["committedThroughMs"],o.toMs);
    EXPECT_EQ(report["days"][0]["anchorPruneFailures"],1);
    EXPECT_EQ(logs.count("Roller anchor Prune failed product="),1); EXPECT_EQ(anchorMetric(registry),before+1);
    o.anchorFailuresFatal=true; o.outputRoot=root/"fatal";
    EXPECT_THROW(roll(o),std::runtime_error);
}
namespace {
// Coinbase-shaped product metadata of the size real BTC-USD headers carry
// (1,468 bytes as JSON on 2026-11-20). Shared by every record of a file.
json btcMeta() {
    auto m=meta();
    for (const auto* key:{"base_currency_id","quote_currency_id","base_display_symbol","quote_display_symbol",
                          "display_name","product_type","status","status_message","alias","fcm_trading_session_details",
                          "future_product_details","price_increment","approximate_quote_24h_volume","volume_24h",
                          "volume_percentage_change_24h","price_percentage_change_24h","mid_market_price","price",
                          "quote_min_size","quote_max_size","base_min_size","base_max_size","market_types"})
        m[key]=std::string(48,'v');
    for (const auto* key:{"trading_disabled","is_disabled","new","cancel_only","limit_only","post_only","auction_mode","view_only"})
        m[key]=false;
    return m;
}
std::string paddedFrame(int i, size_t padding) {
    auto j=json::parse(bookFrame("BTC-USD",false,i));
    if (padding) j["padding"]=std::string(padding,'p');
    return j.dump();
}
// A 30-minute journal at 1 record/s, except [from,to) at one record per `every`
// ms padded to `padding` bytes, plus `big` records of `bigBytes` from bigAt.
void shapedFixture(const fs::path& root, int64_t from, int64_t to, int64_t every, size_t padding,
                   int64_t bigAt, int big, size_t bigBytes, const json& metadata) {
    capture::WriterConfig cfg; cfg.root=QString::fromStdString(root.string()); cfg.fsyncBlocks=0;
    capture::Writer w(cfg,{{"product_metadata",metadata}});
    w.append({capture::Kind::Frame,{(Epoch-1000)*1000000,0},1,bookFrame("BTC-USD",true,0)});
    int i=1, bigLeft=big;
    for (int64_t t=0;t<=30*Minute+5000;t+=(t>=from && t<to) ? every : 1000) {
        size_t pad=(t>=from && t<to) ? padding : 0;
        if (bigLeft && t>=bigAt) { pad=bigBytes; --bigLeft; }
        w.append({capture::Kind::Frame,{(Epoch+t)*1000000,(t+1000)*1000000},1,paddedFrame(i++,pad)});
    }
    w.close();
}
RollOptions shapedOptions(const fs::path& root, const std::string& out) {
    RollOptions o{root/"raw",root/out,"BTC-USD",Epoch,Epoch+30*Minute};
    o.productWriterLease=true;
    return o;
}
// The stopped server: rolls until the first record at or after stopMs.
void stoppedRoll(RollOptions o, int64_t stopMs) {
    bool stop=false; o.cancelled=[&]{return stop;};
    o.onApplied=[&](const auto& r){ if(r.record.time.systemNs/1000000>=stopMs) stop=true; };
    roll(o);
}
// Every durable file of the product: HMC2, anchors and roller.json.
std::map<std::string,std::string> durable(const fs::path& root) {
    std::map<std::string,std::string> out;
    for (const auto& e:fs::recursive_directory_iterator(root/"BTC-USD")) if (e.is_regular_file()) {
        std::ifstream in(e.path(),std::ios::binary);
        out[fs::relative(e.path(),root).string()]={std::istreambuf_iterator<char>(in),{}};
    }
    return out;
}
struct HeldOverlap { uint64_t records=0, bytes=0, payload=0, oldEstimate=0; };
// What restore holds: the anchor cursor (exclusive) through the checkpoint.
HeldOverlap heldOverlap(const RollOptions& o, int64_t boundaryMs) {
    json cp; { std::ifstream in(o.outputRoot/"BTC-USD"/"roller.json"); in>>cp; }
    const auto end=cp["days"][std::to_string(Epoch)]["pos"].get<JournalPos>();
    JournalReader reader(o.journalRoot,o.product); JournalRecord r; HeldOverlap h; bool started=false;
    h.bytes=HeldRecord::ContainerBytes;
    while (reader.next(r)) {
        if (!started) { started=r.record.time.systemNs/1000000>=boundaryMs; continue; } // the cursor itself was applied
        const auto pos=r.pos;
        h.oldEstimate+=r.record.payload.size()+r.metadata.dump().size()*8+sizeof(r);
        h.payload+=r.record.payload.size();
        h.bytes+=reader.hold(std::move(r)).bytes(); ++h.records;
        if (pos==end) break;
    }
    return h;
}
}
// Shaped like BTC-USD's busiest measured quarter (2026-11-20 15:45, stopped at
// 15:59): about 25,000 records and 120 MB of payload in the committed overlap,
// small shared metadata, and one multi-MB record. Base code charged the
// metadata 8x per record and rejected it against its 256 MiB estimate.
TEST(AnchorReplay, BtcShapedLateQuarterOverlapRestoresFromAnchor) {
    QTemporaryDir tmp; const fs::path root=tmp.path().toStdString();
    shapedFixture(root/"raw",Quarter,2*Quarter,33,4600,Quarter+5*Minute,1,3'800'000,btcMeta());
    auto reference=shapedOptions(root,"reference"); reference.useAnchors=false; reference.writeAnchors=false;
    roll(reference);
    auto o=shapedOptions(root,"restart");
    stoppedRoll(o,Epoch+Quarter+14*Minute);
    const auto held=heldOverlap(o,Epoch+Quarter);
    std::cout<<"ANCHOR_BTC_SHAPED records="<<held.records<<" payload="<<held.payload<<" held="<<held.bytes
             <<" base_estimate="<<held.oldEstimate<<std::endl;
    EXPECT_GT(held.records,23'000u); EXPECT_LT(held.records,27'000u);
    EXPECT_GT(held.payload,110'000'000u); EXPECT_LT(held.payload,130'000'000u);
    EXPECT_GT(held.oldEstimate,256ull*1024*1024) << "base code's estimate must reject this overlap";
    EXPECT_LT(held.bytes,160ull*1024*1024);
    o.writeAnchors=false;
    AnchorLogs logs;
    const auto report=roll(o);
    const auto& day=report["days"][0];
    ASSERT_TRUE(day.contains("anchorBoundaryMs")) << report.dump();
    EXPECT_EQ(day["anchorBoundaryMs"],Epoch+Quarter);
    EXPECT_FALSE(day.contains("anchorRejection")) << report.dump();
    EXPECT_EQ(logs.count("Roller anchor fallback"),0u);
    // One read: the overlap plus the selected block and the rest of the range.
    // Two reads or a day replay would be at least 2x the overlap.
    EXPECT_LE(replayDecoded(report),held.records+6'000);
    EXPECT_EQ(day["committedThroughMs"],o.toMs);
    parity(reference.outputRoot,o.outputRoot,"BTC-USD",o.toMs);
}
// The held bound is 256 MiB of conservatively counted bytes (HeldRecord::bytes,
// checked against the real heap in HeldBytesAreACeilingOnRetainedHeap). Just under restores;
// just over is rejected with the measured size and leaves every durable file
// (HMC2, anchors, roller.json) untouched before the existing fallback runs.
TEST(AnchorReplay, HeldOverlapBoundJustUnderRestoresJustOverFallsBack) {
    constexpr uint64_t Bound=256ull*1024*1024;
    for (const bool over:{false,true}) {
        QTemporaryDir tmp; const fs::path root=tmp.path().toStdString();
        // 5 MB payloads fall in one 5 MiB allocator class: 51 sit just under the bound, 52 just over.
        shapedFixture(root/"raw",0,0,1000,0,Quarter+2*Minute,over ? 52 : 51,5'000'000,meta());
        auto o=shapedOptions(root,"restart");
        stoppedRoll(o,Epoch+Quarter+14*Minute);
        const auto held=heldOverlap(o,Epoch+Quarter);
        std::cout<<"ANCHOR_BOUND over="<<over<<" held="<<held.bytes<<" bound="<<Bound<<std::endl;
        if (over) { ASSERT_GT(held.bytes,Bound); ASSERT_LT(held.bytes,Bound+8*1024*1024); }
        else { ASSERT_LE(held.bytes,Bound); ASSERT_GT(held.bytes,Bound-8*1024*1024); }
        // Decision only: a cancelled restart installs or rejects, then stops.
        const auto before=durable(o.outputRoot);
        auto decide=o; decide.cancelled=[]{return true;};
        AnchorLogs logs;
        const auto decision=roll(decide);
        EXPECT_EQ(durable(o.outputRoot),before) << "over=" << over;
        const auto& day=decision["days"][0];
        if (over) {
            EXPECT_FALSE(day.contains("anchorBoundaryMs")) << decision.dump();
            const auto reason=day.value("anchorRejection","");
            EXPECT_NE(reason.find("anchor committed overlap exceeds held bound bytes="),std::string::npos) << reason;
            EXPECT_NE(reason.find("boundBytes="+std::to_string(Bound)),std::string::npos) << reason;
            EXPECT_EQ(logs.count("Roller anchor fallback product=BTC-USD"),1u);
        } else {
            EXPECT_EQ(day.value("anchorBoundaryMs",int64_t{}),Epoch+Quarter) << decision.dump();
            EXPECT_EQ(logs.count("Roller anchor fallback"),0u);
        }
        // Then the real restart, anchor writes on, to the end of the range.
        const auto report=roll(o);
        EXPECT_EQ(report["days"][0].contains("anchorBoundaryMs"),!over) << report.dump();
        EXPECT_EQ(report["days"][0]["committedThroughMs"],o.toMs);
        auto reference=shapedOptions(root,"reference"); reference.useAnchors=false; reference.writeAnchors=false;
        roll(reference);
        parity(reference.outputRoot,o.outputRoot,"BTC-USD",o.toMs);
    }
}
// A held record is rebuilt exactly, sharing the catalog's metadata/instrument
// when equal and holding one copy otherwise.
TEST(JournalSeek, HeldRecordRebuildsEveryField) {
    QTemporaryDir tmp; const fs::path root=tmp.path().toStdString(); replayFixture(root/"raw",2*Minute);
    JournalReader reader(root/"raw","BTC-USD");
    std::deque<HeldRecord> held; std::vector<JournalRecord> originals; JournalRecord r;
    while (reader.next(r) && originals.size()<20) {
        originals.push_back(r);
        auto h=reader.hold(r);
        const auto& file=*std::find_if(reader.files().begin(),reader.files().end(),[&](const auto& f){return f.run==r.pos.run;});
        EXPECT_EQ(h.metadata.get(),file.metadata.get()) << "shared with the catalog, not copied";
        EXPECT_EQ(h.instrument.get(),file.instrument.get());
        held.push_back(std::move(h));
    }
    // Every non-shared field travels with the held record itself.
    auto odd=originals.back(); odd.gapBefore=true;
    odd.version=2; odd.venue=Venue::Kalshi; odd.record.time.steadyNs+=7; odd.record.connection=9;
    originals.push_back(odd); held.push_back(reader.hold(odd));
    ASSERT_TRUE(originals.front().gapBefore);
    JournalReader replay(reader,originals.front().pos);
    replay.putBackHeld(std::move(held));
    for (const auto& original:originals) {
        JournalRecord again; ASSERT_TRUE(replay.next(again));
        EXPECT_EQ(again.record,original.record); EXPECT_EQ(again.pos,original.pos);
        EXPECT_EQ(again.metadata,original.metadata); EXPECT_EQ(again.instrument,original.instrument);
        EXPECT_EQ(again.gapBefore,original.gapBefore); EXPECT_EQ(again.version,original.version);
        EXPECT_EQ(again.venue,original.venue);
    }
}
// HeldRecord::bytes must be a ceiling on the heap held records really retain,
// measured independently with the allocator's own accounting, for an overlap of
// many small records (where per-record overhead dominates). putBackHeld takes
// the container itself: no second set of record slots is allocated.
TEST(JournalSeek, HeldBytesAreACeilingOnRetainedHeap) {
    QTemporaryDir tmp; const fs::path root=tmp.path().toStdString();
    shapedFixture(root/"raw",0,15*Minute,5,0,0,0,0,btcMeta());
    auto reader=std::make_unique<JournalReader>(root/"raw","BTC-USD");
    auto replay=std::make_unique<JournalReader>(*reader,std::nullopt);
    {   // Warm process-wide decoder state outside the measured interval.
        JournalReader warm(*reader,std::nullopt); JournalRecord w;
        for (int i=0;i<2000 && warm.next(w);++i) {}
    }
    const auto before=sentinel::test::heapInUse();
    if (!before) GTEST_SKIP()<<"no heap accounting on this platform";
    std::deque<HeldRecord> held; uint64_t reported=HeldRecord::ContainerBytes; JournalRecord r;
    while (reader->next(r)) { held.push_back(reader->hold(std::move(r))); reported+=held.back().bytes(); }
    r=JournalRecord{}; reader.reset(); // only the held records remain from the work above
    const auto retained=int64_t(sentinel::test::heapInUse()->bytes)-int64_t(before->bytes);
    std::cout<<"HELD_HEAP records="<<held.size()<<" retained="<<retained<<" reported="<<reported<<std::endl;
    ASSERT_GT(held.size(),150'000u);
    EXPECT_LE(retained,int64_t(reported)) << "reported bytes must not understate the held heap";
    EXPECT_GE(retained,int64_t(reported)*6/10) << "the ceiling should stay close to the real heap";
    const auto allocated=newBytes.load();
    replay->putBackHeld(std::move(held));
    EXPECT_LT(newBytes.load()-allocated,4096u) << "putBackHeld must take the container, not copy its slots";
    JournalRecord first; ASSERT_TRUE(replay->next(first));
}
// A held record always shares its catalog entry's metadata: a record whose
// metadata does not serialize exactly like that entry (1.0 is not 1) is refused.
TEST(JournalSeek, HeldRecordRefusesMetadataUnlikeItsCatalogEntry) {
    QTemporaryDir tmp; const fs::path root=tmp.path().toStdString();
    auto m=meta(); m["n"]=1;
    shapedFixture(root/"raw",0,0,1000,0,0,0,0,m);
    JournalReader reader(root/"raw","BTC-USD"); JournalRecord r;
    ASSERT_TRUE(reader.next(r)); ASSERT_TRUE(reader.next(r));
    auto changed=r; changed.metadata["n"]=1.0;
    ASSERT_EQ(changed.metadata,r.metadata) << "nlohmann::json treats 1 and 1.0 as equal";
    const auto held=reader.hold(r);
    EXPECT_EQ(held.metadata.get(),reader.files().back().metadata.get());
    try { reader.hold(changed); ADD_FAILURE() << "held foreign metadata"; }
    catch (const std::runtime_error& e) {
        EXPECT_NE(std::string(e.what()).find("anchor overlap metadata origin mismatch"),std::string::npos) << e.what();
    }
}
// Validation rejects an anchor whose overlap holds a record that cannot share its
// catalog entry's metadata, exactly like other overlap damage: base fallback,
// nothing held or installed, every durable file untouched by the decision.
// "segment": an overlapping inventory, a later segment of the run claims a
// block ordinal inside the segment being read, with different metadata.
// "representation": a record's metadata differs only as 1.0 vs 1.
TEST(AnchorReplay, OverlapMetadataMismatchRejectsAnchor) {
    for (const std::string mode:{"segment","representation"}) {
        QTemporaryDir tmp; const fs::path root=tmp.path().toStdString();
        auto m=meta(); m["n"]=1;
        shapedFixture(root/"raw",0,0,1000,0,0,0,0,m);
        auto o=shapedOptions(root,"restart");
        stoppedRoll(o,Epoch+Quarter+14*Minute);
        const auto middle=Epoch+Quarter+7*Minute;
        bool changed=false; // outlives roll(): the hook below writes it
        if (mode=="segment") {
            const JournalReader inventory(root/"raw","BTC-USD");
            const auto& a=inventory.files().back();
            uint64_t ordinal=0;
            for (const auto& block:capture::scan(QString::fromStdString(a.path.string())).index)
                if (block.firstSystemNs/1000000>=middle) { ordinal=block.ordinal; break; }
            ASSERT_GT(ordinal,a.firstBlock);
            auto header=capture::readHeader(QString::fromStdString(a.path.string()));
            header["segment"]=header["segment"].get<uint64_t>()+1;
            header["first_block_ordinal"]=ordinal;
            header["product_metadata"]["n"]=2;
            const auto text=header.dump();
            std::string magic(8,'\0');
            { std::ifstream in(a.path,std::ios::binary); in.read(magic.data(),8); }
            std::string bytes=magic;
            for (const uint32_t v:{uint32_t(text.size()),sentinel::crc32(text.data(),text.size())})
                for (int i=0;i<4;++i) bytes.push_back(char(v>>(8*i)));
            bytes+=text;
            std::ofstream(a.path.parent_path()/"00.overlap.rawl2",std::ios::binary) << bytes;
            const JournalReader check(root/"raw","BTC-USD");
            ASSERT_EQ(check.files().size(),inventory.files().size()+1);
        } else {
            o.anchorOverlapReadForTest=[&](JournalReader& reader, JournalRecord& r) {
                const bool present=reader.next(r);
                if (present && !changed && r.record.time.systemNs/1000000>=middle) { r.metadata["n"]=1.0; changed=true; }
                return present;
            };
        }
        const auto before=durable(o.outputRoot);
        auto decide=o; decide.cancelled=[]{return true;};
        AnchorLogs logs;
        int restores=0; decide.onAnchorRestore=[&](const auto&,const auto&,bool,bool,int64_t){++restores;};
        if (mode=="segment") {
            // The existing fallback then refuses the damaged inventory itself:
            // the checkpoint position now resolves into the claiming segment.
            EXPECT_THROW(roll(decide),std::runtime_error);
        } else {
            const auto decision=roll(decide);
            EXPECT_FALSE(decision["days"][0].contains("anchorBoundaryMs")) << decision.dump();
        }
        EXPECT_EQ(restores,0) << mode;
        EXPECT_EQ(changed,mode=="representation") << "the 1.0 injection ran exactly in its own mode";
        EXPECT_EQ(durable(o.outputRoot),before) << mode;
        EXPECT_EQ(logs.count("Roller anchor fallback product=BTC-USD"),1u) << mode;
        EXPECT_EQ(logs.count("reason=anchor overlap metadata origin mismatch"),1u) << mode;
    }
}
// Rollback safety for the hour-records removal (review 2, item 2). A binary
// that writes no hour records leaves a hole in the hour series; an older binary
// then writes a later hour. A restart of that older binary from an older anchor
// re-offers committed minutes, rebuilds the missing earlier hour and offers it
// behind the later one. That write is skipped, not a disk error that refuses
// the checkpoint on every retry from the same anchor.
TEST(AnchorReplay, HourReplayBehindALaterHourIsSkippedNotFatal) {
    constexpr int64_t Hour=3'600'000;
    QTemporaryDir tmp; const fs::path root=tmp.path().toStdString();
    replayFixture(root/"raw",4*Hour+10*Minute);
    RollOptions full{root/"raw",root/"full","BTC-USD",Epoch,Epoch+4*Hour+10*Minute};
    full.writeAnchors=false;
    roll(full);
    auto o=full; o.outputRoot=root/"mixed"; o.writeAnchors=true;
    stoppedRoll(o,Epoch+3*Hour+10*Minute);
    // The hour series as a mixed root holds it: hour 02 only.
    const auto hours=Hmc2Store::readRange(o.outputRoot,"BTC-USD","deep",Hour,Epoch,Epoch+Day);
    ASSERT_EQ(hours.size(),3);
    ASSERT_EQ(hours[2].bucketStartMs,Epoch+2*Hour);
    fs::remove_all(o.outputRoot/"BTC-USD"/"deep-3600000");
    { Hmc2Store store(o.outputRoot); ASSERT_TRUE(store.append(hours[2])); }
    // The 01:45 anchor as the new binary writes it: no hour, no hour minutes.
    // Newer anchors are gone, so the restart restores this one.
    const auto boundary=Epoch+Hour+3*Quarter;
    bool rewritten=false;
    for (const auto& path:AnchorStore::candidates(o.outputRoot,"BTC-USD",Epoch)) {
        auto a=AnchorStore::load(path);
        if (a.boundaryMs>boundary) { fs::remove(path); continue; }
        if (a.boundaryMs!=boundary) continue;
        auto state=json::from_cbor(a.recorder.bytes.begin(),a.recorder.bytes.end()-4);
        for (auto& layer:state["symbols"]["BTC-USD"]["layers"]) {
            layer["hour"]=-1; layer["hourMinutes"]=json::array(); layer["hourWatermarkBlocked"]=false;
        }
        a.recorder.bytes=json::to_cbor(state); a.recorder.bytes.resize(a.recorder.bytes.size()+4);
        fixStateCrc(a.recorder.bytes);
        AnchorStore::write(o.outputRoot,a);
        rewritten=true;
    }
    ASSERT_TRUE(rewritten);
    o.writeAnchors=false;
    const auto skipped=Hmc2Store::skippedHourReplays();
    json report;
    try { report=roll(o); }
    catch (const std::exception& e) { FAIL()<<"resume from the 01:45 anchor failed: "<<e.what(); }
    const auto& day=report["days"][0];
    ASSERT_TRUE(day.contains("anchorBoundaryMs")) << report.dump();
    EXPECT_EQ(day["anchorBoundaryMs"],boundary);
    EXPECT_EQ(day["committedThroughMs"],o.toMs);
    json cp; { std::ifstream in(o.outputRoot/"BTC-USD"/"roller.json"); in>>cp; }
    EXPECT_EQ(cp["committedThroughMs"],o.toMs);
    EXPECT_EQ(Hmc2Store::skippedHourReplays(),skipped+1);
    // Minute files equal the uninterrupted roll byte for byte.
    const auto minutes=[](const fs::path& at) {
        auto all=files(at);
        std::erase_if(all,[](const auto& e){ return e.first.find("-60000")==std::string::npos; });
        return all;
    };
    const auto expected=minutes(full.outputRoot);
    ASSERT_EQ(expected.size(),2u);
    EXPECT_TRUE(minutes(o.outputRoot)==expected);
    const auto after=Hmc2Store::readRange(o.outputRoot,"BTC-USD","deep",Hour,Epoch,Epoch+Day);
    ASSERT_EQ(after.size(),2);
    EXPECT_EQ(after[0].bucketStartMs,Epoch+2*Hour);
    EXPECT_EQ(after[1].bucketStartMs,Epoch+3*Hour);
    EXPECT_EQ(diff(full.outputRoot,o.outputRoot,"BTC-USD","deep",Epoch+2*Hour,Epoch+4*Hour,Hour,true).at("mismatching"),0);
}
