#include "ProfileFixtures.hpp"
#include "datasources/ProfileDataCache.hpp"
#include "chart/feeds/ProfileFeed.hpp"
#include <gtest/gtest.h>
#include <QJsonArray>
using namespace profile_fixture;

TEST(ProfileDataCache, MoreThanEightSessionsKeepCompleteHistoryAndReuseFolds) {
    f::FlowChunkCache chunks; ProfileDataCache cache;
    std::vector<p::ProfileSpec> specs;
    for (int i = 0; i < 12; ++i) {
        specs.push_back({T + i*D, T + (i+1)*D});
        for (auto t = T + i*D; t < T + (i+1)*D; t += H) put(chunks, t);
    }
    const auto first = cache.compose(Grid, specs, chunks);
    ASSERT_EQ(first.profiles.size(), 12u);
    EXPECT_EQ(first.slabCount, 12u * 96);
    for (const auto& result : first.profiles) {
        EXPECT_TRUE(result.profile->data().coverage.isComplete());
        EXPECT_EQ(result.volume.total, 1440 * 5);
        EXPECT_EQ(result.time.total, 96);
    }
    const auto second = cache.compose(Grid, specs, chunks);
    EXPECT_EQ(first.folds, second.folds); EXPECT_EQ(first.builds, second.builds);
    EXPECT_EQ(first.profiles.front().profile.get(), second.profiles.front().profile.get());
}
TEST(ProfileDataCache, RevisionsReplaceLiveAndSealedNeverResurrectsLive) {
    f::FlowChunkCache chunks; ProfileDataCache cache;
    const std::vector<p::ProfileSpec> specs{{T, T + H}};
    for (auto t = T; t < T+H; t += M) cache.live("BTC-USD", {bar(t, 3), 9, false, false});
    auto live = cache.compose(Grid, specs, chunks);
    EXPECT_EQ(live.profiles[0].volume.total, 60 * 5);
    EXPECT_TRUE(live.profiles[0].volume.coverage.building());
    cache.live("BTC-USD", {bar(T, 4), 10, true, false});
    cache.live("BTC-USD", {bar(T, 999), 9, true, false});
    EXPECT_EQ(cache.compose(Grid, specs, chunks).profiles[0].volume.total, 60 * 5 + 1);
    // Sealed data contains the canonical admitted late trades. Replace the
    // provisional minute (do not add it); equality at the fence was excluded upstream.
    put(chunks, T, 5); cache.sourceChanged(key(T));
    const auto sealed = cache.compose(Grid, specs, chunks);
    EXPECT_EQ(sealed.profiles[0].volume.total, 60 * 7);
    EXPECT_TRUE(sealed.profiles[0].volume.coverage.isComplete());
    EXPECT_EQ(sealed.profiles[0].volume.total - live.profiles[0].volume.total, 60 * 2); // admitted late volume only
    EXPECT_NE(sealed.profiles[0].profile->data().revisions, live.profiles[0].profile->data().revisions);
    cache.live("BTC-USD", {bar(T, 999), 1000, true, false});
    EXPECT_EQ(cache.compose(Grid, specs, chunks).profiles[0].volume.total, 60 * 7);
    chunks.hide(key(T)); cache.invalidate(key(T)); cache.resetLive();
    cache.live("BTC-USD", {bar(T, 999), 1001, true, false});
    const auto hidden = cache.compose(Grid, specs, chunks);
    EXPECT_EQ(hidden.profiles[0].volume.total, 0);
    EXPECT_TRUE(hidden.profiles[0].volume.coverage.building());
    put(chunks, T, 6, 2); cache.sourceChanged(key(T));
    EXPECT_EQ(cache.compose(Grid, specs, chunks).profiles[0].volume.total, 60 * 8);
}
TEST(ProfileDataCache, MissingIsBuildingExplicitUnrecordedAndPartialAreHoles) {
    f::FlowChunkCache chunks; ProfileDataCache cache;
    put(chunks, T, 3, 1, f::chunks::Status::Unrecorded);
    put(chunks, T + H, 3, 1, f::chunks::Status::Partial);
    auto result = cache.compose(Grid, {{T, T + 3*H}}, chunks).profiles[0];
    EXPECT_EQ(result.volume.coverage, (p::Coverage{0, 60, 60, 60}));
    EXPECT_EQ(result.volume.total, 300); // preserve partial recorded volume
    const auto json = chart::ProfileFeed::resultJson(result);
    EXPECT_EQ(json["coverage"].toObject()["state"], "hole");
    EXPECT_EQ(json["volume"].toObject()["total"].toInteger(), 300);
    EXPECT_EQ(json["volume"].toObject()["valueArea"].toObject()["pocRow"].toInteger(), 5000);
}
TEST(ProfileDataCache, BudgetEvictsSealedLruButRetainsProvisionalSlabs) {
    f::FlowChunkCache chunks; ProfileDataCache cache;
    put(chunks, T); put(chunks, T + H);
    cache.compose(Grid, {{T, T + 3*H}}, chunks);
    const auto before = cache.bytes();
    cache.setBudget(before / 2);
    EXPECT_EQ(cache.bytes(), before); // selected sealed slabs cannot be evicted
    EXPECT_GE(cache.size(), 4u); // the open hour cannot be evicted
    cache.setBudget(0);
    EXPECT_EQ(cache.size(), 12u);
    EXPECT_GT(cache.bytes(), 0u);
    const auto open = cache.compose(Grid, {{T + 2*H, T + 3*H}}, chunks);
    EXPECT_EQ(open.builds, 12u); // all four provisional slabs were reused
    cache.compose(Grid, {{T + 3*H, T + 4*H}}, chunks);
    EXPECT_EQ(cache.size(), 4u); // cancelled provisional selection is discarded
    cache.cancelSelection();
    EXPECT_EQ(cache.size(), 0u);
    EXPECT_EQ(cache.bytes(), 0u);
}
TEST(ProfileDataCache, SealedPrefixIsReusedWhenOnlyOpenTailChanges) {
    f::FlowChunkCache chunks; ProfileDataCache cache;
    put(chunks, T);
    const auto a = cache.compose(Grid, {{T, T + H + 15*M}}, chunks);
    cache.live("BTC-USD", {bar(T + H), 1, false, false});
    const auto b = cache.compose(Grid, {{T, T + H + 15*M}}, chunks);
    EXPECT_EQ(b.folds, a.folds + 1); // tail fold only, not the sealed hour
    EXPECT_EQ(b.builds, a.builds + 1);
    EXPECT_EQ(b.profiles[0].volume.total, a.profiles[0].volume.total + 5);
    cache.resetLive();
    const auto reset = cache.compose(Grid, {{T, T + H + 15*M}}, chunks);
    EXPECT_EQ(reset.profiles[0].volume.total, 300);
    EXPECT_EQ(reset.profiles[0].volume.coverage.live, 15);
}
TEST(ProfileDataCache, LastDataMinuteTracksSparseLiveSealedAndEmptySessions) {
    f::FlowChunkCache chunks; ProfileDataCache cache;
    const std::vector<p::ProfileSpec> specs{{T, T + 3*H}, {T + 3*H, T + 4*H}};
    put(chunks, T);
    const auto sealed = cache.compose(Grid, specs, chunks);
    EXPECT_EQ(sealed.profiles[0].lastDataMinuteEndMs, T + H);
    EXPECT_EQ(sealed.profiles[1].lastDataMinuteEndMs, 0); // empty future Live coverage is not data
    cache.live("BTC-USD", {bar(T + H + 7*M), 1, false, false});
    cache.live("BTC-USD", {bar(T + H + 2*M), 2, false, false}); // arrival order is irrelevant
    auto empty = bar(T + H + 20*M, 0, 0); empty.count = 0; empty.rows.clear();
    cache.live("BTC-USD", {empty, 3, false, false});
    const auto live = cache.compose(Grid, specs, chunks);
    EXPECT_EQ(live.profiles[0].lastDataMinuteEndMs, T + H + 8*M); // exact minute, not period end
    cache.resetLive();
    const auto reset = cache.compose(Grid, specs, chunks);
    EXPECT_EQ(reset.profiles[0].lastDataMinuteEndMs, T + H); // retained sealed prefix supplies the edge
    chunks.setBudget(0);
    const auto warm = cache.compose(Grid, specs, chunks);
    EXPECT_EQ(warm.profiles[0].profile, reset.profiles[0].profile);
    EXPECT_EQ(warm.profiles[0].lastDataMinuteEndMs, T + H);
    EXPECT_EQ(warm.folds, reset.folds);
    cache.invalidate(key(T));
    const auto gone = cache.compose(Grid, specs, chunks);
    EXPECT_EQ(gone.profiles[0].lastDataMinuteEndMs, 0); // invalidation cannot retain a stale edge
}
TEST(ProfileDataCache, FrozenProductsAndUnknownProduct) {
    const std::vector<int64_t> ticks{1000,20,1,1,1,2,1};
    for (size_t i = 0; i < p::ProductTicks.size(); ++i) {
        const auto grid = p::productGrid(p::ProductTicks[i].symbol);
        ASSERT_TRUE(grid); EXPECT_EQ(grid->profileTick, ticks[i]);
    }
    EXPECT_FALSE(p::productGrid("UNKNOWN-USD"));
}

TEST(ProfileDataCache, DifferentTicksAndOffGridLatticesReuseIndependentSlabs) {
    f::FlowChunkCache chunks; ProfileDataCache cache; put(chunks, T); put(chunks, T+H);
    const auto first = cache.compose(Grid, {{T, T+H}}, chunks);
    auto other = Grid; other.profileTick = 2000;
    EXPECT_EQ(cache.compose(other, {{T, T+H}}, chunks).profiles[0].volume.valueArea->poc, 2500);
    EXPECT_EQ(cache.compose(Grid, {{T+M, T+H+M}}, chunks).profiles[0].volume.total, 300);
    const auto back = cache.compose(Grid, {{T, T+H}}, chunks);
    EXPECT_EQ(back.builds, 12u);
    EXPECT_EQ(back.profiles[0].volume, first.profiles[0].volume);
}

TEST(ProfileDataCache, SealedIdentitySurvivesChunkEvictionButNotEpochRevisionOrHide) {
    f::FlowChunkCache chunks; ProfileDataCache cache;
    const std::vector<p::ProfileSpec> specs{{T, T+H}};
    auto a = available(T, T+2*H); cache.availability(a); put(chunks, T);
    const auto sealed = cache.compose(Grid, specs, chunks);
    chunks.setBudget(0); ASSERT_FALSE(chunks.inspect(key(T)));
    auto warm = cache.compose(Grid, specs, chunks);
    EXPECT_EQ(warm.profiles[0].profile, sealed.profiles[0].profile);
    EXPECT_EQ(warm.builds, sealed.builds); EXPECT_TRUE(cache.pendingHours().empty());
    cache.invalidate(key(T)); // chunkRevised / chunkHidden also invalidate absent bodies
    auto missing = cache.compose(Grid, specs, chunks);
    EXPECT_TRUE(missing.profiles[0].volume.coverage.building());
    EXPECT_EQ(cache.pendingHours(), std::vector<int64_t>{T});
    chunks.setBudget(1<<20); put(chunks, T, 5); cache.sourceChanged(key(T));
    EXPECT_EQ(cache.compose(Grid, specs, chunks).profiles[0].volume.total, 420);
    chunks.setBudget(0);
    cache.availability(available(T, T+2*H, T, 2));
    EXPECT_TRUE(cache.compose(Grid, specs, chunks).profiles[0].volume.coverage.building());
    chunks.setBudget(1<<20); put(chunks, T, 6, 2); cache.sourceChanged(key(T));
    EXPECT_EQ(cache.compose(Grid, specs, chunks).profiles[0].volume.total, 480);
    chunks.hide(key(T)); cache.invalidate(key(T));
    EXPECT_TRUE(cache.compose(Grid, specs, chunks).profiles[0].volume.coverage.building());
    chunks.setBudget(0);
    EXPECT_TRUE(cache.compose(Grid, specs, chunks).profiles[0].volume.coverage.building());
    cache.availability(available(T+H, T+2*H, T+2*H, 2));
    EXPECT_EQ(cache.compose(Grid, specs, chunks).profiles[0].volume.coverage.unrecorded, 60);
}
TEST(ProfileDataCache, AbandonedCompositionStopsBetweenSlabs) {
    f::FlowChunkCache chunks; ProfileDataCache cache;
    int checks = 0;
    EXPECT_THROW(cache.compose(Grid, {{T,T+120*D}}, chunks, [&] { return ++checks > 10; }), ProfileCompositionCancelled);
    EXPECT_LE(cache.size(), 10u);
}

TEST(ProfileDataCache, OnlyChangedHoursRevalidateSlabsAndRefoldTheirSessions) {
    f::FlowChunkCache chunks; ProfileDataCache cache;
    std::vector<p::ProfileSpec> specs;
    for (int i = 0; i < 120; ++i) specs.push_back({T+i*D, T+(i+1)*D});
    cache.availability(available(T,T+120*D));
    const auto first = cache.compose(Grid,specs,chunks);
    EXPECT_EQ(first.revalidations,120u*96);
    const auto same = cache.compose(Grid,specs,chunks);
    EXPECT_EQ(same.revalidations,first.revalidations);
    put(chunks,T+60*D); cache.sourceChanged(key(T+60*D));
    const auto arrived = cache.compose(Grid,specs,chunks);
    EXPECT_EQ(arrived.revalidations,first.revalidations+4);
    EXPECT_EQ(arrived.builds,first.builds+4);
    EXPECT_GT(arrived.profiles[60].volume.total,0);
    EXPECT_EQ(arrived.profiles[59].profile,first.profiles[59].profile);
    cache.live("BTC-USD",{bar(T+119*D),1,false,false});
    const auto live = cache.compose(Grid,specs,chunks);
    EXPECT_EQ(live.revalidations,arrived.revalidations+4);
    EXPECT_GT(live.profiles[119].volume.total,0);
    EXPECT_EQ(live.profiles[60].profile,arrived.profiles[60].profile);
}
TEST(ProfileDataCache, InvalidationsFollowOnlyTheSelectedInstrument) {
    ProfileDataCache cache; cache.follow("BTC-USD");
    cache.invalidate(key(T)); EXPECT_EQ(cache.invalidationCount(),1u);
    for (int i=0;i<100;++i) {
        auto foreign=key(T+i*H); foreign.instrument="coinbase:EXOTIC-"+std::to_string(i);
        cache.invalidate(foreign);
    }
    EXPECT_EQ(cache.invalidationCount(),1u);
    cache.follow("ETH-USD"); EXPECT_EQ(cache.invalidationCount(),0u);
    cache.invalidate(key(T)); EXPECT_EQ(cache.invalidationCount(),0u);
    cache.cancelSelection(); EXPECT_EQ(cache.invalidationCount(),0u);
}
TEST(ProfileDataCache, PendingSkipsBlockedHoursAndRemembersFailuresUntilReseal) {
    f::FlowChunkCache chunks; ProfileDataCache cache;
    cache.availability(available(T,T+D)); cache.compose(Grid,{{T,T+D}},chunks);
    auto pending=cache.pendingHours(16,[&](int64_t hour){return hour==T+23*H;});
    ASSERT_EQ(pending.size(),16u); EXPECT_EQ(pending.back(),T+22*H);
    cache.failed(key(T+22*H));
    for(int i=0;i<100;++i) {
        cache.compose(Grid,{{T,T+D}},chunks);
        pending=cache.pendingHours(16,[&](int64_t hour){return hour==T+23*H;});
        ASSERT_EQ(pending.size(),16u); EXPECT_EQ(pending.back(),T+21*H);
    }
    cache.availability(available(T,T+D)); // identical availability is not permission to retry
    EXPECT_EQ(cache.pendingHours(16,[](int64_t hour){return hour==T+23*H;}).back(),T+21*H);
    cache.availability(available(T,T+D,T,2));
    EXPECT_EQ(cache.pendingHours(16,[](int64_t hour){return hour==T+23*H;}).back(),T+22*H);
    cache.failed(key(T+22*H)); cache.resetFailures();
    EXPECT_EQ(cache.pendingHours(16,[](int64_t hour){return hour==T+23*H;}).back(),T+22*H);
}
namespace {
// Occupied fixed-tick rows of each 15-minute period, from folding that period's
// own slab built directly from the same minute bars.
std::vector<std::vector<p::RowRange>> foldedPeriods(const std::vector<f::FlowBar>& bars, p::MinuteState state) {
    std::vector<std::vector<p::RowRange>> out;
    for (size_t first = 0; first < bars.size(); first += 15) {
        std::vector<p::MinuteInput> minutes;
        for (size_t m = first; m < first + 15; ++m) minutes.push_back({bars[m].startMs, state, &bars[m]});
        const auto slab = p::buildSlab({Grid, bars[first].startMs, 15 * M}, minutes, 1);
        const p::Slab* borrowed[] = {&slab};
        const auto folded = p::fold(Grid, {bars[first].startMs, bars[first].startMs + 15 * M}, borrowed);
        const auto& d = folded.data();
        std::vector<p::RowRange> runs;
        for (size_t i = 0; i < d.timeCount.size(); ++i) {
            if (!d.timeCount[i]) continue;
            const auto row = d.extent->lowRow + int64_t(i);
            if (!runs.empty() && runs.back().highRow + 1 == row) runs.back().highRow = row;
            else runs.push_back({row, row});
        }
        out.push_back(runs);
    }
    return out;
}
std::vector<std::vector<p::RowRange>> carried(const ProfileResult& r) {
    std::vector<std::vector<p::RowRange>> out;
    if (!r.periods) return out;
    for (const auto& period : *r.periods) out.push_back(period.rows);
    return out;
}
}
TEST(ProfileDataCache, PeriodOccupancyEqualsDirectFoldAndFollowsSealedReplacement) {
    f::FlowChunkCache chunks; ProfileDataCache cache;
    const std::vector<p::ProfileSpec> specs{{T, T + H}};
    std::vector<f::FlowBar> live;
    for (auto t = T; t < T + H; t += M) {
        const auto minute = (t - T) / M;
        live.push_back(bar(t, 3, 2, 50000 + (minute * 3 % 7) * 10 + (minute / 15) * 40));
        cache.live("BTC-USD", {live.back(), 1, false, false});
    }
    const auto building = cache.compose(Grid, specs, chunks).profiles[0];
    ASSERT_TRUE(building.periods);
    ASSERT_EQ(building.periods->size(), 4u);
    EXPECT_EQ(carried(building), foldedPeriods(live, p::MinuteState::Live));
    for (size_t i = 0; i < 4; ++i) {
        EXPECT_EQ((*building.periods)[i].startMs, T + int64_t(i) * 15 * M);
        EXPECT_EQ((*building.periods)[i].lengthMs, 15 * M);
    }
    // Period occupancy re-adds to the profile's own Time counts, row for row.
    const auto& d = building.profile->data();
    std::vector<int64_t> counts(d.timeCount.size());
    for (const auto& period : *building.periods)
        for (const auto& run : period.rows)
            for (auto row = run.lowRow; row <= run.highRow; ++row) ++counts[size_t(row - d.extent->lowRow)];
    EXPECT_EQ(counts, d.timeCount);

    put(chunks, T); cache.sourceChanged(key(T)); // sealed replaces every live minute at one row
    const auto sealed = cache.compose(Grid, specs, chunks).profiles[0];
    std::vector<f::FlowBar> recorded;
    for (auto t = T; t < T + H; t += M) recorded.push_back(bar(t));
    EXPECT_EQ(carried(sealed), foldedPeriods(recorded, p::MinuteState::Complete));
    EXPECT_NE(carried(sealed), carried(building));
    const auto json = chart::ProfileFeed::resultJson(sealed)["periods"].toObject();
    EXPECT_EQ(json["count"].toInt(), 4); EXPECT_EQ(json["traded"].toInt(), 4);
    EXPECT_EQ(json["occupiedRows"].toInt(), 4); // one row per period after sealing
    EXPECT_EQ(carried(building), foldedPeriods(live, p::MinuteState::Live)); // published snapshots stay immutable
}
TEST(ProfileDataCache, SessionsGetIndependentNakedLevelsOverLaterSlabs) {
    // Asia trades $50,005, London $50,105, New York $50,205 except one hour back at $50,005; the
    // next session trades $50,105. Each price is its $10 row's centre, where the POC is drawn. Each session's POC is scanned on its own over later slabs.
    f::FlowChunkCache chunks; ProfileDataCache cache; cache.setLevels(true);
    for (auto t = T; t < T + 8*H; t += H) put(chunks, t, 3, 1, f::chunks::Status::Complete, 50005);
    for (auto t = T + 8*H; t < T + 14*H; t += H) put(chunks, t, 3, 1, f::chunks::Status::Complete, 50105);
    for (auto t = T + 14*H; t < T + 22*H; t += H)
        put(chunks, t, 3, 1, f::chunks::Status::Complete, t == T + 17*H ? 50005 : 50205);
    for (auto t = T + 22*H; t < T + 24*H; t += H) put(chunks, t, 3, 1, f::chunks::Status::Complete, 50105);
    const std::vector<p::ProfileSpec> specs{{T, T + 8*H}, {T + 8*H, T + 14*H}, {T + 14*H, T + 22*H}, {T + 22*H, T + 24*H}};
    const auto out = cache.compose(Grid, specs, chunks).profiles;
    ASSERT_EQ(out.size(), 4u);
    using E = p::LevelEnd;
    const auto R = [](int64_t row, int64_t from, int64_t to, E end) {
        return p::LevelRun{row, p::levelPrice2(p::Level::Poc, row, Grid.profileTick), from, to, end};
    };
    EXPECT_EQ(out[0].nakedTime.poc, (R(5000, T + 8*H, T + 17*H, E::Touched)));
    EXPECT_EQ(out[1].nakedTime.poc, (R(5010, T + 14*H, T + 22*H, E::Touched)));
    EXPECT_EQ(out[2].nakedTime.poc, (R(5020, T + 22*H, T + 24*H, E::Open)));
    EXPECT_EQ(out[0].nakedVolume.poc, out[0].nakedTime.poc); // one price per session: both measures agree
    const auto json = chart::ProfileFeed::resultJson(out[1])["naked"].toObject()["time"].toObject()["poc"].toObject();
    EXPECT_EQ(json["end"].toString(), "touched");
    EXPECT_EQ(json["toMs"].toInteger(), T + 22*H);
    EXPECT_EQ(json["price2"].toInteger(), 2 * 5'010'500) << "the London POC at $50,105 (row 5010's centre)";

    // A later hour that is not loaded yet sits between: Asia's line stops there, unresolved,
    // and is not called naked; London's own scan starts after it and is unaffected.
    f::FlowChunkCache gap; ProfileDataCache gapCache; gapCache.setLevels(true);
    gapCache.setClock([] { return T + 16*H - M; }); // the third session is still running
    for (auto t = T; t < T + 14*H; t += H)
        if (t != T + 10*H) put(gap, t, 3, 1, f::chunks::Status::Complete, t < T + 8*H ? 50005 : 50105);
    put(gap, T + 14*H, 3, 1, f::chunks::Status::Complete, 50005);
    const auto held = gapCache.compose(Grid, {{T, T + 8*H}, {T + 8*H, T + 14*H}, {T + 14*H, T + 16*H}}, gap).profiles;
    EXPECT_EQ(held[0].nakedTime.poc, (R(5000, T + 8*H, T + 10*H, E::Unresolved)));
    EXPECT_EQ(held[1].nakedTime.poc, (R(5010, T + 14*H, T + 15*H, E::Open))) << "open up to the live edge";
    EXPECT_FALSE(held[2].nakedTime.poc) << "the session the wall clock is still in has no levels";
}
TEST(ProfileDataCache, NakedLevelsScanOnlyWhileOnAndOnlyForFinishedSessions) {
    f::FlowChunkCache chunks; ProfileDataCache cache;
    put(chunks, T, 3, 1, f::chunks::Status::Complete, 50005); // the second hour is live only
    const std::vector<p::ProfileSpec> specs{{T, T + H}, {T + H, T + 2*H}};
    auto off = cache.compose(Grid, specs, chunks);
    EXPECT_EQ(off.levelScans, 0u) << "Naked off: no scan";
    EXPECT_FALSE(off.profiles[0].nakedTime.poc);
    cache.setLevels(true);
    cache.setClock([] { return T + 2*H - M; }); // inside the second session's last minute
    // A live trade in that last minute: the data's edge reaches the session's end, the clock does not.
    cache.live("BTC-USD", {bar(T + 2*H - M, 3, 2, 50005), 1, false, false});
    auto on = cache.compose(Grid, specs, chunks);
    EXPECT_EQ(on.levelScans, 2u) << "the first session only, both measures";
    EXPECT_TRUE(on.profiles[0].nakedTime.poc);
    EXPECT_FALSE(on.profiles[1].nakedTime.poc) << "unfinished: no levels in its final minute";
    cache.setClock([] { return T + 2*H; });
    EXPECT_TRUE(cache.compose(Grid, specs, chunks).profiles[1].nakedTime.poc) << "finished at its end";
}
