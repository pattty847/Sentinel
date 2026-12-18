// Snapshot fallback below a mid-hour commit floor. The recorder writes no hour
// records: its hour mark is the floored minute mark, so no fallback can skip or
// truncate an hour. Minutes after the fallback equal an uninterrupted roll of
// the same journal, and no deep-3600000 series appears.
#include "roller/Roller.hpp"
#include "../support/TestPaths.hpp"
#include "../support/SequencedWriter.hpp"
#include "capture/RawCapture.hpp"
#include "Crc32.hpp"
#include <gtest/gtest.h>
#include <QTemporaryDir>
#include <fstream>

using namespace sentinel;
using namespace sentinel::roller;
using nlohmann::json;
namespace fs = std::filesystem;
namespace {
constexpr int64_t Epoch = 1'798'761'600'000; // 2027-01-01 UTC
constexpr int64_t Minute = 60'000, Hour = 60 * Minute;
json metadata() {
    return {{"product_metadata",{{"product_id","BTC-USD"},{"quote_increment","0.01"},{"base_increment","0.00000001"}}}};
}
capture::Record record(int64_t ms, capture::Kind kind, std::string payload) {
    return {kind,{(Epoch+ms)*1'000'000,(ms+1)*1'000'000},1,std::move(payload)};
}
std::string snapshot() {
    return json({{"channel","l2_data"},{"events",json::array({{{"type","snapshot"},{"product_id","BTC-USD"},
        {"updates",json::array({{{"side","bid"},{"price_level","99999.99"},{"new_quantity","2"}},
                               {{"side","offer"},{"price_level","100000.01"},{"new_quantity","3"}}})}}})}}).dump();
}
std::string update(int64_t i) {
    return json({{"channel","l2_data"},{"events",json::array({{{"type","update"},{"product_id","BTC-USD"},
        {"updates",json::array({{{"side","bid"},{"price_level","99999.99"},{"new_quantity",std::to_string(2+i%7)}}})}}})}}).dump();
}
std::string contents(const fs::path& path) { std::ifstream in(path,std::ios::binary); return {std::istreambuf_iterator<char>(in),{}}; }
std::map<std::string,std::string> files(const fs::path& root) {
    std::map<std::string,std::string> out;
    for(const auto& e:fs::recursive_directory_iterator(root))
        if(e.path().extension()==".hmc2") out[fs::relative(e.path(),root).string()]=contents(e.path());
    return out;
}
bool noHourSeries(const fs::path& output) { return !fs::exists(output/"BTC-USD"/"deep-3600000"); }
struct Journal {
    int64_t snapshotMs = 0;       // the only snapshot before the floor
    int64_t invalidateMs = -1;    // book invalidated here and unobserved until resnapshotMs
    int64_t resnapshotMs = 130 * Minute;
    int64_t endMs = 152 * Minute;
    bool blockPerRecord = false;  // lets a test damage exactly one record
};
// Records every 10 s: updates every 30 s while observed, heartbeats otherwise.
void writeJournal(const fs::path& raw, const Journal& j) {
    capture::WriterConfig c; c.root=QString::fromStdString(raw.string()); c.fsyncBlocks=0;
    testsupport::SequencedWriter w(c,metadata());
    const auto append=[&](capture::Record r){w.append(std::move(r)); if(j.blockPerRecord) w.flush();};
    append(record(j.snapshotMs,capture::Kind::TransportUp,"{}"));
    append(record(j.snapshotMs,capture::Kind::Frame,snapshot()));
    for(int64_t t=j.snapshotMs+10'000;t<=j.endMs;t+=10'000) {
        const bool unobserved=j.invalidateMs>=0 && t>=j.invalidateMs && t<j.resnapshotMs;
        if(t==j.invalidateMs) append(record(t,capture::Kind::BookInvalidated,"{\"product\":\"BTC-USD\"}"));
        else if(j.invalidateMs>=0 && t==j.resnapshotMs) append(record(t,capture::Kind::Frame,snapshot()));
        else append(record(t,capture::Kind::Frame,!unobserved&&t%30'000==0?update(t/10'000):"{\"channel\":\"heartbeats\"}"));
    }
    w.close();
}
// The first roll stops just after `floor`+10 s so its final fence commits through
// `floor`. Every anchor with a pending minute is poisoned (refused on import, as in
// Roller.ProvisionalAnchorStateIsRefusedAndRollFallsBack); every other anchor is
// deleted as lost. The resumed roll therefore replays from the journal snapshot.
RollOptions interruptedRoll(const fs::path& raw, const fs::path& out, int64_t floor, int64_t to, int* poisoned=nullptr) {
    RollOptions o{raw,out,"BTC-USD",Epoch,Epoch+to};
    o.anchorFailuresFatal=true;
    o.nextRecord=[stop=Epoch+floor+10'000](JournalReader& r,JournalRecord& j){
        return r.next(j) && j.record.time.systemNs/1'000'000<=stop;
    };
    o.anchorExportForTest=[poisoned](recording::BookRecorder& rec) {
        auto state=rec.exportState();
        auto j=json::from_cbor(state.begin(),state.end()-4);
        auto& pending=j.at("symbols").at("BTC-USD").at("pending");
        if(pending.empty()) return state;
        for(auto& r:pending) r.at("flags")=r.at("flags").get<uint32_t>()|recording::kProvisional;
        if(poisoned) ++*poisoned;
        state=json::to_cbor(j);
        const auto crc=sentinel::crc32(state.data(),state.size());
        for(int i=0;i<4;++i) state.push_back(uint8_t(crc>>(8*i)));
        return state;
    };
    const auto first=roll(o);
    EXPECT_EQ(first["days"][0]["committedThroughMs"],Epoch+floor);
    char name[16]; std::snprintf(name,sizeof name,"%02d%02d.anchor",int(floor/Hour),int(floor%Hour/Minute));
    const auto anchors=out/"BTC-USD"/"anchors"/"2027-01-01";
    EXPECT_TRUE(fs::exists(anchors/name));
    for(const auto& e:fs::directory_iterator(anchors)) if(e.path().filename()!=name) fs::remove(e.path());
    o.nextRecord={}; o.anchorExportForTest={};
    return o;
}
void expectFallback(const json& report) {
    const auto& day=report.at("days")[0];
    EXPECT_EQ(day.value("anchorRejection",""),"BookRecorder state: provisional record in state");
    EXPECT_FALSE(day.contains("anchorBoundaryMs")); // snapshot fallback, no anchor restored
}
// Checks, at every checkpoint fence of a roll, that the deep hour mark is the
// floored minute mark and that the recorder has no disk error.
struct FenceWatch {
    recording::BookRecorder* live=nullptr;
    int fences=0, mismatches=0;
    uint64_t diskErrors=0;
    void attach(RollOptions& o) {
        o.onRecorder=[this](recording::BookRecorder* r,const JournalFeed*,int64_t){live=r;};
        o.afterFenceForTest=[this]{
            if(!live) return;
            ++fences;
            const auto deep=live->watermarks("BTC-USD","deep");
            if(deep.hourThroughMs!=deep.minuteThroughMs/Hour*Hour) ++mismatches;
            diskErrors=std::max(diskErrors,live->stats().diskErrors);
        };
    }
};
// File bytes before the resume are a byte-for-byte prefix of the bytes after it.
void expectPrefixUnchanged(const std::map<std::string,std::string>& before, const std::map<std::string,std::string>& after) {
    ASSERT_FALSE(before.empty());
    for(const auto& [name,bytes]:before) {
        ASSERT_TRUE(after.contains(name)) << name;
        EXPECT_EQ(after.at(name).substr(0,bytes.size()),bytes) << name;
    }
}
} // namespace

// The book is invalidated exactly at the 01:15 checkpoint and not observed
// again until 02:10, so no minute of 01:00 is committed after the floor.
TEST(FallbackMinutes, AnchorFallbackBelowCommitFloorMatchesAnUninterruptedRoll) {
    QTemporaryDir temp(testpaths::qenv("ROLLER_TEST_ROOT", "/fallback-minutes-XXXXXX"));ASSERT_TRUE(temp.isValid());
    const fs::path root=temp.path().toStdString();
    writeJournal(root/"raw",{.invalidateMs=75*Minute});
    RollOptions clean{root/"raw",root/"clean","BTC-USD",Epoch,Epoch+150*Minute}; clean.writeAnchors=false;
    ASSERT_EQ(roll(clean)["days"][0]["committedThroughMs"],Epoch+150*Minute);
    EXPECT_TRUE(noHourSeries(clean.outputRoot));

    int poisoned=0;
    auto o=interruptedRoll(root/"raw",root/"out",75*Minute,150*Minute,&poisoned);
    EXPECT_EQ(poisoned,5); // 00:15, 00:30, 00:45, 01:00, 01:15
    ASSERT_EQ(recording::Hmc2Store::readRange(o.outputRoot,"BTC-USD","deep",Minute,Epoch+Hour,Epoch+2*Hour).size(),15u);
    EXPECT_TRUE(noHourSeries(o.outputRoot));

    FenceWatch watch; watch.attach(o);
    const auto resumed=roll(o);
    expectFallback(resumed);
    EXPECT_EQ(resumed["days"][0]["committedThroughMs"],Epoch+150*Minute);
    EXPECT_GT(watch.fences,0);
    EXPECT_EQ(watch.mismatches,0);
    EXPECT_EQ(watch.diskErrors,0u);
    EXPECT_TRUE(noHourSeries(o.outputRoot));
    EXPECT_EQ(files(o.outputRoot),files(clean.outputRoot));
}

// Same outage, but after the committed prefix exists the journal block just
// before 01:00 is damaged: replay invalidates there, so it produces no minute
// at all in the 01:00 hour. The baseline and the prefix are built before the
// damage, as the committed history was.
TEST(FallbackMinutes, AnchorFallbackWithNoReplayedMinuteInTheFloorHourKeepsThePrefix) {
    QTemporaryDir temp(testpaths::qenv("ROLLER_TEST_ROOT", "/fallback-minutes-damaged-XXXXXX"));ASSERT_TRUE(temp.isValid());
    const fs::path root=temp.path().toStdString();
    writeJournal(root/"raw",{.invalidateMs=75*Minute,.blockPerRecord=true});
    RollOptions clean{root/"raw",root/"clean","BTC-USD",Epoch,Epoch+150*Minute}; clean.writeAnchors=false;
    ASSERT_EQ(roll(clean)["days"][0]["committedThroughMs"],Epoch+150*Minute);
    auto o=interruptedRoll(root/"raw",root/"out",75*Minute,150*Minute);
    const auto prefix=files(o.outputRoot);

    // Damage the last block of the 00:00 segment (the 00:59:50 record).
    const auto segment=root/"raw"/"BTC-USD"/"2027"/"01"/"01"/"00.rawl2";
    const auto scan=capture::scan(QString::fromStdString(segment.string()));
    ASSERT_FALSE(scan.index.empty());
    const auto& block=scan.index.back();
    ASSERT_EQ(block.firstSystemNs/1'000'000,Epoch+60*Minute-10'000);
    auto bytes=contents(segment);
    bytes[block.offset+40]^=1; // wrong raw CRC under a correctly checksummed header
    const auto crc=sentinel::crc32(reinterpret_cast<const uint8_t*>(bytes.data()+block.offset),44);
    for(int i=0;i<4;++i) bytes[block.offset+44+i]=char(crc>>(8*i));
    { std::ofstream out(segment,std::ios::binary|std::ios::trunc); out<<bytes; }

    bool gap=false;
    o.onApplied=[&](const JournalRecord& r){gap=gap||r.gapBefore;};
    FenceWatch watch; watch.attach(o);
    const auto resumed=roll(o);
    expectFallback(resumed);
    EXPECT_TRUE(gap); // replay crossed the damaged block and invalidated the book
    EXPECT_EQ(resumed["days"][0]["committedThroughMs"],Epoch+150*Minute); // past 02:00
    EXPECT_EQ(watch.mismatches,0);
    EXPECT_EQ(watch.diskErrors,0u);
    EXPECT_TRUE(noHourSeries(o.outputRoot));
    expectPrefixUnchanged(prefix,files(o.outputRoot));
    // The suffix from the 02:10 snapshot on equals the baseline's.
    for(const auto* layer:{"near","deep"}) {
        const auto suffix=diff(clean.outputRoot,o.outputRoot,"BTC-USD",layer,Epoch+130*Minute,Epoch+150*Minute,Minute,true);
        EXPECT_EQ(suffix.at("mismatching"),0) << layer;
        EXPECT_EQ(suffix.at("matching"),20) << layer;
    }
}

// A mid-hour range start in an empty output root writes no minute before
// `from`: replayed warm-up minutes stay out of the output.
TEST(FallbackMinutes, MidHourFromInEmptyRootWritesNoMinuteBeforeFrom) {
    QTemporaryDir temp(testpaths::qenv("ROLLER_TEST_ROOT", "/fallback-minutes-from-XXXXXX"));ASSERT_TRUE(temp.isValid());
    const fs::path root=temp.path().toStdString();
    writeJournal(root/"raw",{.endMs=92*Minute});
    RollOptions o{root/"raw",root/"out","BTC-USD",Epoch+30*Minute,Epoch+90*Minute};
    ASSERT_EQ(roll(o)["days"][0]["committedThroughMs"],Epoch+90*Minute);
    for(const auto* layer:{"near","deep"}) {
        const auto minutes=recording::Hmc2Store::readRange(o.outputRoot,"BTC-USD",layer,Minute,Epoch,Epoch+2*Hour);
        ASSERT_EQ(minutes.size(),60u) << layer;
        EXPECT_EQ(minutes.front().bucketStartMs,Epoch+30*Minute) << layer;
    }
    EXPECT_TRUE(noHourSeries(o.outputRoot));
}

// A fallback to a late floor (04:15) replays the whole day before it and
// still writes minutes byte-equal to an uninterrupted roll.
TEST(FallbackMinutes, AnchorFallbackToALateFloorMatchesAnUninterruptedRoll) {
    QTemporaryDir temp(testpaths::qenv("ROLLER_TEST_ROOT", "/fallback-minutes-late-XXXXXX"));ASSERT_TRUE(temp.isValid());
    const fs::path root=temp.path().toStdString();
    writeJournal(root/"raw",{.endMs=5*Hour+2*Minute});
    RollOptions clean{root/"raw",root/"clean","BTC-USD",Epoch,Epoch+5*Hour}; clean.writeAnchors=false;
    ASSERT_EQ(roll(clean)["days"][0]["committedThroughMs"],Epoch+5*Hour);
    auto o=interruptedRoll(root/"raw",root/"out",4*Hour+15*Minute,5*Hour);
    FenceWatch watch; watch.attach(o);
    const auto resumed=roll(o);
    expectFallback(resumed);
    EXPECT_EQ(watch.mismatches,0);
    EXPECT_EQ(watch.diskErrors,0u);
    EXPECT_TRUE(noHourSeries(o.outputRoot));
    EXPECT_EQ(files(o.outputRoot),files(clean.outputRoot));
}

// Late first snapshot: the checkpoint is at 01:15 and, once the block holding
// the day's only earlier snapshot is lost, the fallback's first snapshot is at
// 03:10. A lost snapshot is lost input, so this claims no equality with an
// uninterrupted roll: no disk error, the committed prefix is unchanged, the
// checkpoint advances, and the hour mark is the floored minute mark.
TEST(FallbackMinutes, LateFirstSnapshotAdvancesWithoutTouchingThePrefix) {
    QTemporaryDir temp(testpaths::qenv("ROLLER_TEST_ROOT", "/fallback-minutes-late-snapshot-XXXXXX"));ASSERT_TRUE(temp.isValid());
    const fs::path root=temp.path().toStdString();
    writeJournal(root/"raw",{.invalidateMs=75*Minute,.resnapshotMs=190*Minute,.endMs=197*Minute,.blockPerRecord=true});
    auto o=interruptedRoll(root/"raw",root/"out",75*Minute,195*Minute);
    const auto prefix=files(o.outputRoot);

    // Lose the 00:00 snapshot block.
    const auto segment=root/"raw"/"BTC-USD"/"2027"/"01"/"01"/"00.rawl2";
    const auto scan=capture::scan(QString::fromStdString(segment.string()));
    ASSERT_GE(scan.index.size(),2u);
    const auto& block=scan.index[1];
    ASSERT_EQ(block.firstSystemNs/1'000'000,Epoch);
    auto bytes=contents(segment);
    bytes[block.offset+40]^=1;
    const auto crc=sentinel::crc32(reinterpret_cast<const uint8_t*>(bytes.data()+block.offset),44);
    for(int i=0;i<4;++i) bytes[block.offset+44+i]=char(crc>>(8*i));
    { std::ofstream out(segment,std::ios::binary|std::ios::trunc); out<<bytes; }

    FenceWatch watch; watch.attach(o);
    const auto resumed=roll(o);
    expectFallback(resumed);
    EXPECT_EQ(resumed["days"][0]["committedThroughMs"],Epoch+195*Minute);
    EXPECT_GT(watch.fences,0);
    EXPECT_EQ(watch.mismatches,0);
    EXPECT_EQ(watch.diskErrors,0u);
    EXPECT_TRUE(noHourSeries(o.outputRoot));
    expectPrefixUnchanged(prefix,files(o.outputRoot));
    const auto after=recording::Hmc2Store::readRange(o.outputRoot,"BTC-USD","deep",Minute,Epoch+75*Minute,Epoch+195*Minute);
    ASSERT_FALSE(after.empty());
    EXPECT_GE(after.front().bucketStartMs,Epoch+190*Minute); // nothing observed before the late snapshot
}
