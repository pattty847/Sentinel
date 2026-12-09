#include "ProfileFixtures.hpp"
#include "datasources/ProfileStreamController.hpp"
#include "chart/feeds/ProfileFeed.hpp"
#include "chart/shell/ProfileLookSettings.hpp"
#include <QCoreApplication>
#include <QJsonArray>
#include <QEvent>
#include <gtest/gtest.h>
#include <future>
#include <QThread>
#include <atomic>
#include "chart/layers/ProfileLayer.hpp"
#include "chart/shell/LayerVisibility.hpp"
using namespace profile_fixture;
namespace {
class FakeTransport final : public w::Transport {
public:
    explicit FakeTransport(QObject* parent) : Transport(parent) {}
    quint64 next = 0;
    bool answer = true;
    size_t accountedBytes = 0;
    uint64_t epoch = 1;
    std::map<w::Key, QString> failures;
    std::vector<w::Key> requested;
    std::vector<quint64> forgotten;
    std::vector<std::pair<quint64, w::Key>> pending;
    quint64 request(const w::Key& k, std::vector<int64_t> starts, std::vector<std::optional<uint64_t>>) override {
        const auto id = ++next;
        for (const auto t : starts) {
            auto key = k; key.startMs = t; requested.push_back(key);
            if (answer) QMetaObject::invokeMethod(this, [this, id, key] {
                if (const auto failure=failures.find(key); failure!=failures.end()) {
                    emit failed({id,key,failure->second,"injected terminal failure"}); return;
                }
                auto r = reply(key,3,epoch);
                if (accountedBytes) {
                    auto copy = std::make_shared<f::chunks::FlowChunk>(f::chunks::decode(r->frame.payload, key, 60, r->frame.epoch)); copy->storageBytes = accountedBytes;
                    auto owned = std::make_shared<w::Reply>(*r); owned->body = copy; r = owned;
                }
                emit received(id, r); }, Qt::QueuedConnection);
            else pending.emplace_back(id, key);
        }
        return id;
    }
    void subscribe(const std::vector<std::string>&) override {}
    void forget(quint64 id) override { forgotten.push_back(id); }
};
}
struct ProfileStreamControllerTest : testing::Test {
    int argc = 1; char name[24] = "profile-stream"; char* argv[2]{name, nullptr};
    QCoreApplication app{argc, argv};
    FakeTransport* transport = nullptr;
    f::FlowChunkClient service{[this](QObject* parent) { return transport = new FakeTransport(parent); }};
    bool connected = true, permitted = true;
    quint64 nextSub = 100;
    std::vector<quint64> unsubscribed;
    ProfileStreamController controller{service, {
        [this](const QString&) { return permitted; }, [this] { return connected; },
        [this](const QString&) { return ++nextSub; }, [this](quint64 id) { unsubscribed.push_back(id); }}};
    void worker(std::function<void(f::FlowChunkFetcher&)> action = [](auto&) {}) {
        auto done = std::make_shared<std::promise<void>>(); auto future = done->get_future();
        service.queued([action, done](auto& fetch) { action(fetch); done->set_value(); });
        ASSERT_EQ(future.wait_for(std::chrono::seconds(20)), std::future_status::ready);
    }
    void settle() {
        for (int i = 0; i < 24; ++i) {
            QCoreApplication::processEvents(); controller.refresh(); worker();
        }
        QCoreApplication::processEvents();
    }
    void ready(int64_t from = T - D, int64_t to = T + 16*D) {
        worker([&](auto&) { transport->connected(); transport->availability(available(from, to)); });
        controller.onServerConfigReceived(); settle();
    }
    void select(int64_t from = T, int64_t to = T + 12*D) {
        controller.setViewport("BTC-USD", from, to, QTimeZone("UTC"));
    }
    quint64 calendarBuilds() const { return controller.calendarBuilds_; }
    std::vector<sentinel::profile::ProfileSpec> specs() const { return controller.specs_; }
    void forceRefresh(ProfileStreamController& c) { c.refresh(); }
    bool refreshScheduled() const { return controller.timer_.isActive(); }
    int refreshInterval() const { return controller.timer_.interval(); }
    quint64 sub() const { return controller.subscription_; }
    void live(int64_t t, int64_t amount = 3, quint64 id = 0) {
        auto batch = std::make_shared<SentinelStreamClient::FlowBatch>();
        batch->id = id ? id : sub(); batch->symbol = "BTC-USD"; batch->timeframeMs = M;
        batch->bars.push_back({bar(t, amount), 1, false, SentinelStreamClient::FlowSource::Live});
        controller.onFlowBarsReceived(batch); settle();
    }
    bool complete(size_t count) {
        const auto s = controller.snapshot();
        return s->profiles.size() == count && std::all_of(s->profiles.begin(), s->profiles.end(),
            [](const auto& r) { return r.volume.coverage.isComplete(); });
    }
};
TEST_F(ProfileStreamControllerTest, LoadsFourteenSessionsAndScrollsWithoutChangingOtherConsumers) {
    worker([&](auto& fetch) { fetch.want(1, {"coinbase:BTC-USD", "flow.rows", M, T, T+H, 0, false}); });
    select(); ready();
    // Wait for observable completion, with a generous hang limit; no timing assertion.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (!complete(14) && std::chrono::steady_clock::now() < deadline) settle();
    ASSERT_TRUE(complete(14));
    EXPECT_GT(controller.wantId(), 2u);
    EXPECT_EQ(controller.snapshot()->slabCount, 14u*96);
    worker([&](auto&) { transport->answer = false; transport->requested.clear(); });
    select(T - 6*D, T - 4*D);
    worker([&](auto&) { transport->availability(available(T - 10*D, T + 40*D)); });
    settle();
    worker([&](auto&) {
        ASSERT_FALSE(transport->requested.empty());
        for (const auto& k : transport->requested) EXPECT_LT(k.startMs, T - 3*D);
        transport->requested.clear(); transport->forgotten.clear();
    });
    select(T + 30*D, T + 31*D); settle();
    worker([&](auto& fetch) {
        EXPECT_EQ(fetch.stats().wanted, 17u); // sixteen missing hours plus consumer 1's hour
        // The shared scheduler lets its two admitted replies finish. Pending
        // stale demand is cancelled immediately; none may be requested next.
        const auto pending = std::exchange(transport->pending, {});
        ASSERT_FALSE(pending.empty());
        for (const auto& [id, key] : pending) transport->received(id, reply(key));
    });
    settle();
    worker([&](auto&) {
        ASSERT_FALSE(transport->requested.empty());
        for (const auto& k : transport->requested) EXPECT_GE(k.startMs, T + 29*D);
    });
    ASSERT_EQ(controller.snapshot()->profiles.size(), 3u);
    EXPECT_EQ(controller.snapshot()->profiles.front().profile->data().spec.t0, T + 29*D);
}
TEST_F(ProfileStreamControllerTest, ReconnectDropsProvisionalRowsAndStaleSubscriptionCannotReturn) {
    select(T, T + H); ready(T - D, T);
    const auto old = sub(); ASSERT_NE(old, 0u);
    live(T);
    ASSERT_EQ(controller.snapshot()->profiles.size(), 3u);
    EXPECT_EQ(controller.snapshot()->profiles[1].volume.total, 5);
    connected = false; controller.onDisconnected();
    worker([&](auto&) { transport->disconnected(); }); settle();
    EXPECT_EQ(sub(), 0u);
    EXPECT_EQ(controller.snapshot()->profiles[1].volume.total, 0);
    EXPECT_TRUE(controller.snapshot()->profiles[1].volume.coverage.building());
    connected = true; ready(T - D, T);
    EXPECT_NE(sub(), old); live(T, 999, old);
    EXPECT_EQ(controller.snapshot()->profiles[1].volume.total, 0);
    live(T, 5);
    EXPECT_EQ(controller.snapshot()->profiles[1].volume.total, 7);
}
TEST_F(ProfileStreamControllerTest, ReusesAvailabilityOfTheSharedServiceAndRejectsUnknownProduct) {
    worker([&](auto& fetch) {
        fetch.want(1, {"coinbase:BTC-USD", "flow.rows", M, T, T+H, 0, false});
    });
    ready(); select(T, T+H); settle();
    EXPECT_NE(sub(), 0u);
    controller.setViewport("NEW-USD", T, T+H, QTimeZone("UTC")); settle();
    EXPECT_EQ(sub(), 0u);
    EXPECT_TRUE(controller.snapshot()->error.starts_with("unknown_product"));
    EXPECT_TRUE(controller.snapshot()->profiles.empty());
}
TEST_F(ProfileStreamControllerTest, FeedReportsOnlyVisibleSessionsAndUsesCalendarUnits) {
    chart::ProfileFeed feed;
    int64_t from = T, to = T+12*D;
    feed.setPorts({[] { return QString("BTC-USD"); }, [&] { return std::pair{from,to}; }, [] { return QTimeZone("UTC"); }});
    feed.setEnabled(true); feed.setController(&controller); ready(); settle();
    EXPECT_EQ(feed.snapshot()["profiles"].toArray().size(), 12);
    feed.setUnit(SessionCalendar::Unit::Week); settle();
    EXPECT_EQ(feed.snapshot()["unit"], "week");
    EXPECT_EQ(feed.snapshot()["profiles"].toArray().size(), 2);
    feed.setUnit(SessionCalendar::Unit::Month); settle();
    EXPECT_EQ(feed.snapshot()["unit"], "month");
    EXPECT_EQ(feed.snapshot()["profiles"].toArray().size(), 1);
    EXPECT_EQ(feed.snapshot()["profiles"].toArray()[0].toObject()["title"], "Dec 2026");
    // The split: three back-to-back sessions a day, each folded over its own range and titled.
    feed.setUnit(SessionCalendar::Unit::Sessions); settle();
    EXPECT_EQ(feed.snapshot()["unit"], "sessions");
    const auto split = feed.snapshot()["profiles"].toArray();
    ASSERT_EQ(split.size(), 37) << "Asia from Nov 30 22:00 UTC through the Asia session that opens Dec 12";
    const QStringList names{"Asia", "London", "New York"};
    for (qsizetype i = 0; i < split.size(); ++i) {
        const auto p = split[i].toObject();
        EXPECT_EQ(p["title"].toString(), names[i % 3]) << i;
        if (i) EXPECT_EQ(p["startMs"].toInteger(), split[i - 1].toObject()["endMs"].toInteger()) << "back to back";
        const auto length = p["endMs"].toInteger() - p["startMs"].toInteger();
        EXPECT_EQ(p["periods"].toObject()["count"].toInteger(), length / (15 * M)) << "15-minute periods from the session start";
    }
    EXPECT_EQ(split[0].toObject()["startMs"].toInteger(), T - 2*H); // 17:00 New York
    EXPECT_EQ(split[1].toObject()["startMs"].toInteger(), T + 8*H); // 08:00 London
    EXPECT_EQ(split[2].toObject()["startMs"].toInteger(), T + 14*H + 30*M); // 09:30 New York
}
// The header's MP choices reach the feed through the look settings: 30-minute squares are a
// fold of the cached 15-minute periods (no new selection, no new request), a week session
// selects new calendar specs.
TEST_F(ProfileStreamControllerTest, FeedFollowsTheLookSettingsSessionAndSquaresNeverRefetch) {
    chart::ProfileFeed feed;
    profile_render::Presentation presentation;
    chart::ProfileLookSettings look(presentation);
    feed.setLookSettings(&look);
    int64_t from = T, to = T+12*D;
    feed.setPorts({[] { return QString("BTC-USD"); }, [&] { return std::pair{from,to}; }, [] { return QTimeZone("UTC"); }});
    feed.setEnabled(true); feed.setController(&controller); ready(); settle();
    EXPECT_EQ(feed.snapshot()["unit"], "day");
    const auto builds = calendarBuilds();
    const auto selected = specs();
    look.setSquares("30m"); feed.onFrameChanged(); settle();
    EXPECT_EQ(presentation.periodMs, 30 * M);
    EXPECT_EQ(calendarBuilds(), builds) << "squares never select new sessions";
    EXPECT_TRUE(specs() == selected) << "squares keep the feed's want: the engine folds cached periods";
    EXPECT_EQ(feed.snapshot()["unit"], "day");
    look.setSession("week"); settle();
    EXPECT_EQ(feed.snapshot()["unit"], "week");
    EXPECT_GT(calendarBuilds(), builds);
    EXPECT_FALSE(specs() == selected) << "a week session is a new selection";
    const auto profiles = feed.snapshot()["profiles"].toArray();
    ASSERT_EQ(profiles.size(), 2);
    for (const auto& p : profiles)
        EXPECT_EQ(p.toObject()["endMs"].toInteger() - p.toObject()["startMs"].toInteger(), 7*D);
}
// Honolulu (UTC-10) and Kiritimati (UTC+14) share every midnight: switching between them keeps
// the folded ranges and numbers, and renames each day.
TEST_F(ProfileStreamControllerTest, ZoneChangeWithTheSameRangesRetitlesWithoutRefolding) {
    chart::ProfileFeed feed;
    QTimeZone zone("Pacific/Honolulu");
    const int64_t from = T + 7*D + 12*H, to = T + 7*D + 13*H; // 2026-12-08 12:00 UTC
    feed.setPorts({[] { return QString("BTC-USD"); }, [&] { return std::pair{from, to}; }, [&] { return zone; }});
    feed.setEnabled(true); feed.setController(&controller); ready(); settle();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (!complete(3) && std::chrono::steady_clock::now() < deadline) settle();
    ASSERT_TRUE(complete(3)) << "every fetch folded before the zone change";
    const auto title = [&] {
        for (const auto& p : feed.snapshot()["profiles"].toArray())
            if (p.toObject()["startMs"].toInteger() <= from && from < p.toObject()["endMs"].toInteger())
                return p.toObject()["title"].toString();
        return QString();
    };
    ASSERT_EQ(title(), "Tue 8 Dec");
    const auto selected = specs();
    const auto folds = controller.snapshot()->folds;
    const auto published = controller.snapshot()->profiles;
    zone = QTimeZone("Pacific/Kiritimati"); feed.refresh(); settle();
    EXPECT_TRUE(specs() == selected) << "the same UTC ranges";
    EXPECT_EQ(title(), "Wed 9 Dec");
    EXPECT_EQ(controller.snapshot()->folds, folds) << "no refold";
    ASSERT_EQ(controller.snapshot()->profiles.size(), published.size());
    for (size_t i = 0; i < published.size(); ++i)
        EXPECT_EQ(controller.snapshot()->profiles[i].profile, published[i].profile) << "the same results";
}
TEST(ProfileCalendarSpecs, DstAndFractionalZonePadWholeSessions) {
    const auto t = QDateTime(QDate(2026, 3, 8), QTime(12,0), QTimeZone("America/New_York")).toMSecsSinceEpoch();
    const auto days = ProfileStreamController::specs(t, t+H, QTimeZone("America/New_York"), SessionCalendar::Unit::Day);
    ASSERT_EQ(days.size(), 3u);
    EXPECT_EQ(days[1].t1 - days[1].t0, 23*H);
    const auto nepal = ProfileStreamController::specs(T, T+120*D, QTimeZone("Asia/Kathmandu"), SessionCalendar::Unit::Day);
    EXPECT_EQ(nepal.size(), 123u);
    EXPECT_EQ(nepal[1].t0 % D, 18*H+15*M);
}

TEST_F(ProfileStreamControllerTest, DetachingFeedReleasesOnlyItsOwnWantAndLiveSubscription) {
    worker([&](auto& fetch) { fetch.want(1, {"coinbase:BTC-USD", "flow.rows", M, T, T+H, 0, false}); });
    select(T, T+H); ready();
    ASSERT_NE(sub(), 0u); const auto old = sub();
    controller.unsubscribe("ETH-USD"); EXPECT_EQ(sub(), old);
    controller.clearSelection(); settle();
    EXPECT_EQ(sub(), 0u); EXPECT_EQ(unsubscribed.back(), old);
    worker([&](auto& fetch) { EXPECT_EQ(fetch.stats().wanted, 1u); });
    EXPECT_TRUE(controller.snapshot()->profiles.empty());
}

TEST_F(ProfileStreamControllerTest, FeedIsDisabledUntilAConsumerEnablesIt) {
    qunsetenv("SENTINEL_PROFILE_DATA");
    chart::ProfileFeed feed;
    feed.setPorts({[] { return QString("BTC-USD"); }, [] { return std::pair{T,T+160*D}; }, [] { return QTimeZone("UTC"); }});
    feed.setController(&controller); ready(); feed.onFrameChanged(); settle();
    EXPECT_EQ(feed.snapshot()["status"], "disabled"); EXPECT_EQ(sub(), 0u);
    worker([&](auto& fetch) { EXPECT_EQ(fetch.stats().wanted, 0u); EXPECT_TRUE(transport->requested.empty()); });
    feed.setEnabled(true); settle(); EXPECT_NE(sub(), 0u);
    feed.setEnabled(false); settle(); EXPECT_EQ(sub(), 0u);
    EXPECT_EQ(feed.snapshot()["status"], "disabled");
    worker([&](auto& fetch) { EXPECT_EQ(fetch.stats().wanted, 0u); });
}
TEST_F(ProfileStreamControllerTest, PanWithinEdgeSessionsReusesCalendarAndSelectionKeepsPublishedSnapshot) {
    select(T+H, T+12*D-H); ready();
    const auto before = calendarBuilds();
    for (int n=1; n<1000; ++n) select(T+H+n, T+12*D-H+n);
    EXPECT_EQ(calendarBuilds(), before);
    const auto published = controller.snapshot(); ASSERT_FALSE(published->profiles.empty());
    select(T+D, T+13*D);
    EXPECT_EQ(controller.snapshot(), published); // keep the last immutable publication until replacement
    EXPECT_EQ(calendarBuilds(), before+1);
}
TEST_F(ProfileStreamControllerTest, EnabledFarZoomBoundsPinnedBytesAndKeepsFootprintAndSelectedSlabs) {
    constexpr size_t ChunkBytes = 4ull<<20; // force cache pressure with small deterministic bodies
    auto peakPinned = std::make_shared<size_t>(0), peakWants = std::make_shared<size_t>(0);
    worker([&](auto& fetch) {
        transport->accountedBytes = ChunkBytes; service.cache().setBudget(68ull<<20);
        fetch.want(1, {"coinbase:BTC-USD", "flow.rows", M, T, T+H, 0, false});
        QObject::connect(&fetch, &f::FlowChunkFetcher::chunkStored, &fetch, [peakPinned, peakWants, chunks = &service.cache(), fetcher = &fetch](const auto&) {
            *peakPinned = std::max(*peakPinned, chunks->stats().wantedBytes);
            *peakWants = std::max(*peakWants, fetcher->stats().wanted);
        }, Qt::DirectConnection);
    });
    chart::ProfileFeed feed; int64_t from = T-148*D, to = T+12*D;
    feed.setPorts({[] { return QString("BTC-USD"); }, [&] { return std::pair{from,to}; }, [] { return QTimeZone("UTC"); }});
    feed.setEnabled(true); feed.setController(&controller);
    worker([&](auto&) { transport->connected(); transport->availability(available(T,T+12*D,T+12*D)); });
    controller.onServerConfigReceived();
    auto recorded = [&] {
        const auto s = controller.snapshot();
        return std::count_if(s->profiles.begin(),s->profiles.end(),[](const auto& r){return r.volume.coverage.isComplete();});
    };
    const auto deadline = std::chrono::steady_clock::now()+std::chrono::seconds(30);
    while (recorded()!=12 && std::chrono::steady_clock::now()<deadline) settle();
    ASSERT_EQ(recorded(),12);
    const auto loaded = controller.snapshot();
    worker([&](auto& fetch) {
        EXPECT_LE(*peakWants, 17u); EXPECT_LE(*peakPinned, 68ull<<20); EXPECT_LE(service.cache().stats().bytes, 68ull<<20);
        EXPECT_EQ(service.cache().stats().wantedBytes, ChunkBytes);
        EXPECT_EQ(fetch.stats().wanted,1u); EXPECT_TRUE(service.cache().read(key(T)));
        EXPECT_FALSE(service.cache().inspect(key(T+6*D))); // slabs outlive actual eviction
    });
    from = T-838*D; feed.refresh(); settle(); // 850 visible sessions, plus padding
    const auto zoom = controller.snapshot(); ASSERT_EQ(zoom->profiles.size(),852u);
    EXPECT_LE(zoom->slabBytes,64ull<<20); EXPECT_EQ(zoom->builds,loaded->builds);
    EXPECT_EQ(zoom->profiles.front().volume.coverage.unrecorded,1440);
    EXPECT_FALSE(zoom->profiles.front().volume.coverage.building());
    const auto stored = zoom->profiles[839].profile;
    EXPECT_TRUE(stored->data().coverage.isComplete());
    live(T+12*D);
    const auto updated = controller.snapshot();
    EXPECT_LE(updated->builds,zoom->builds+4); // only the live hour, never the selected recorded days
    EXPECT_EQ(updated->profiles[839].profile, stored);
    worker([&](auto&) { EXPECT_TRUE(service.cache().read(key(T))); });
}
TEST_F(ProfileStreamControllerTest, DestructionAbandonsQueuedWorkWithoutWaitingForWorker) {
    auto extra = std::make_unique<ProfileStreamController>(service, ProfileStreamController::Hooks{
        [](const QString&){return true;}, []{return false;}, [](const QString&){return 0u;}, [](quint64){}});
    std::promise<void> started, destroyed;
    auto departed = destroyed.get_future().share(); std::atomic<bool> timedOut{false};
    service.queued([&](auto&) {
        started.set_value();
        // Generous deadlock escape only: old synchronous destruction cannot
        // notify this worker, so it reaches the timeout and fails the assertion.
        timedOut = departed.wait_for(std::chrono::seconds(20)) != std::future_status::ready;
    });
    ASSERT_EQ(started.get_future().wait_for(std::chrono::seconds(30)),std::future_status::ready);
    extra->setViewport("BTC-USD",T-838*D,T+12*D,QTimeZone("UTC")); forceRefresh(*extra);
    extra.reset(); destroyed.set_value(); worker(); QCoreApplication::processEvents();
    EXPECT_FALSE(timedOut);
}

TEST_F(ProfileStreamControllerTest, NoMinuteSlabsBeforeFirstAvailability) {
    select(T-838*D,T+12*D); settle();
    EXPECT_TRUE(controller.snapshot()->profiles.empty());
    EXPECT_EQ(controller.snapshot()->slabCount,0u);
    worker([&](auto& fetch) { EXPECT_EQ(fetch.stats().wanted,0u); });
}
TEST_F(ProfileStreamControllerTest, RevisionAndHiddenSignalsInvalidateEvictedSourceHours) {
    select(T,T+H); ready(T-D,T+2*D);
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(30);
    while(!complete(3) && std::chrono::steady_clock::now()<deadline) settle();
    ASSERT_TRUE(complete(3));
    worker([&](auto&) { service.cache().setBudget(0); transport->answer=false; });
    for (bool hidden : {false,true}) {
        const auto before=controller.snapshot();
        worker([&](auto& fetch) {
            ASSERT_FALSE(service.cache().inspect(key(T)));
            if(hidden) fetch.chunkHidden(key(T)); else fetch.chunkRevised(key(T));
        });
        settle();
        EXPECT_TRUE(controller.snapshot()->profiles[1].volume.coverage.building());
        EXPECT_GT(controller.snapshot()->builds,before->builds);
        worker([&](auto&) {
            const auto pending=std::exchange(transport->pending,{});
            ASSERT_EQ(pending.size(),1u); EXPECT_EQ(pending[0].second,key(T));
            transport->received(pending[0].first,reply(key(T),5));
        });
        settle(); EXPECT_TRUE(complete(3));
        EXPECT_EQ(controller.snapshot()->profiles[1].volume.total,1440*5+120);
    }
}

TEST_F(ProfileStreamControllerTest, TerminalAndUnavailableHoursDoNotStallOlderHistoryOrRetryFootprint) {
    const auto footprint=key(T-5*D);
    const auto newest=T+2*D-H;
    worker([&](auto& fetch) {
        transport->failures[footprint]="build_failed";
        // A whole background batch is blocked, including an unavailable newest
        // hour and a permanently failed next-newest hour.
        for(int i=0;i<16;++i) transport->failures[key(newest-i*H)] = i%2 ? "build_failed" : "unavailable";
        fetch.want(1,{footprint.instrument,"flow.rows",M,footprint.startMs,footprint.startMs+H,0,false});
        fetch.want(2,{footprint.instrument,"flow.rows",M,newest-H,newest+H,0,false});
    });
    ready(T-5*D,T+2*D);
    worker([&](auto& fetch) { EXPECT_TRUE(fetch.blocked(footprint)); });
    select(T,T+H);
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(30);
    while (std::chrono::steady_clock::now()<deadline) {
        settle();
        const auto s=controller.snapshot();
        if(s->profiles.size()==3 && s->profiles.front().volume.coverage.isComplete()) break;
    }
    ASSERT_EQ(controller.snapshot()->profiles.size(),3u);
    EXPECT_TRUE(controller.snapshot()->profiles.front().volume.coverage.isComplete());
    EXPECT_TRUE(controller.snapshot()->profiles.back().volume.coverage.building());
    for(int i=0;i<5;++i) settle(); // 120 further composes with unchanged terminal failures
    worker([&](auto& fetch) {
        for(const auto& [key,code]:transport->failures)
            EXPECT_EQ(std::count(transport->requested.begin(),transport->requested.end(),key),1) << key.startMs;
        EXPECT_TRUE(fetch.blocked(footprint));
        EXPECT_EQ(fetch.stats().wanted,3u); // only existing consumers retain their failed demands
    });
    // A new store epoch can recover the failed profile hours without a pan.
    worker([&](auto&) { transport->failures.clear(); transport->epoch=2; transport->availability(available(T-5*D,T+2*D,T,2)); });
    settle();
    worker([&](auto&) { EXPECT_GT(std::count(transport->requested.begin(),transport->requested.end(),key(newest)),1); });
}
TEST_F(ProfileStreamControllerTest, FailedRepliesWakeTheDebouncedComposerWithoutALiveBatch) {
    worker([&](auto&) { transport->answer=false; });
    select(T,T+H); ready(T,T+H);
    ASSERT_FALSE(refreshScheduled());
    worker([&](auto&) {
        ASSERT_EQ(transport->pending.size(),1u);
        const auto [id,k]=transport->pending.front();
        transport->failed({id,k,"build_failed","permanent"});
    });
    // Drain queued signals without delivering timer events: a failure must
    // schedule composition, but must not bypass the 50 ms arrival debounce.
    for(int i=0;i<12;++i) { worker(); QCoreApplication::sendPostedEvents(nullptr,QEvent::MetaCall); }
    EXPECT_TRUE(refreshScheduled()); EXPECT_EQ(refreshInterval(),50);
    settle();
    worker([&](auto& fetch) { EXPECT_EQ(fetch.stats().wanted,0u); EXPECT_EQ(transport->requested.size(),1u); });
}
TEST_F(ProfileStreamControllerTest, StoredRepliesBatchSixteenHoursAndRevalidateOnlyThoseSources) {
    worker([&](auto&) { transport->answer=false; });
    select(T,T+120*D); ready(T-D,T+121*D);
    ASSERT_FALSE(refreshScheduled());
    const auto before=controller.snapshot();
    worker([&](auto& fetch) {
        EXPECT_EQ(fetch.stats().wanted,16u);
        ASSERT_FALSE(transport->pending.empty());
        const auto [id,k]=transport->pending.front();
        transport->received(id,reply(k));
    });
    for(int i=0;i<12;++i) { worker(); QCoreApplication::sendPostedEvents(nullptr,QEvent::MetaCall); }
    EXPECT_TRUE(refreshScheduled()); EXPECT_EQ(refreshInterval(),50);
    EXPECT_EQ(controller.snapshot(),before); // no publication before the debounce
    forceRefresh(controller); worker(); QCoreApplication::sendPostedEvents(nullptr,QEvent::MetaCall);
    EXPECT_EQ(controller.snapshot()->revalidations,before->revalidations+4);
    EXPECT_EQ(controller.snapshot()->builds,before->builds+4);
}

#include "chart/layers/ProfileLayer.hpp"
#include "chart/shell/ProfileLookSettings.hpp"
#include "chart/shell/LayerVisibility.hpp"
TEST_F(ProfileStreamControllerTest, LayerMeasureSwitchNeverFetchesOrFolds) {
    chart::ProfileFeed feed;
    chart::ProfileLayer layer;
    chart::ProfileLookSettings look(layer.presentation());
    chart::LayerVisibility visibility;
    feed.setLookSettings(&look);
    feed.setPorts({[] { return QStringLiteral("BTC-USD"); }, [] { return std::pair{T, T + D}; }, [] { return QTimeZone::utc(); }});
    feed.setController(&controller);
    layer.bind(feed, visibility);
    ready(T - D, T + 2 * D);
    EXPECT_FALSE(feed.enabled());
    visibility.setProfilesEnabled(true);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (!complete(3) && std::chrono::steady_clock::now() < deadline) settle();
    ASSERT_TRUE(complete(3));
    const auto before = controller.snapshot();
    size_t requests = 0; worker([&](auto&) { requests = transport->requested.size(); });
    feed.setMeasure("volume"); settle();
    EXPECT_EQ(layer.presentation().measure, p::Measure::Volume);
    EXPECT_EQ(controller.snapshot()->folds, before->folds);
    EXPECT_EQ(controller.snapshot()->builds, before->builds);
    worker([&](auto&) { EXPECT_EQ(transport->requested.size(), requests); });
    visibility.setProfilesEnabled(false);
    EXPECT_FALSE(feed.enabled()); EXPECT_EQ(sub(), 0u); EXPECT_FALSE(feed.data());
}
TEST_F(ProfileStreamControllerTest, SessionEndOnAnIdleChartPublishesItsNakedLevels) {
    // One clock for the layer and the worker. The day [T, T+D) is still running; then the
    // clock passes its end with no trade, no viewport change and no manual compose.
    auto now = std::make_shared<std::atomic<int64_t>>(T + D / 2);
    const auto clock = [now] { return now->load(); };
    chart::ProfileFeed feed;
    chart::ProfileLayer layer;
    layer.presentation().clock = clock;
    controller.setClock(clock);
    chart::ProfileLookSettings look(layer.presentation());
    chart::LayerVisibility visibility;
    feed.setLookSettings(&look);
    feed.setPorts({[] { return QStringLiteral("BTC-USD"); }, [] { return std::pair{T, T + D}; }, [] { return QTimeZone::utc(); }});
    feed.setController(&controller);
    layer.bind(feed, visibility);
    look.setNaked("poc");
    ready(T - D, T + 2 * D);
    visibility.setProfilesEnabled(true);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (!complete(3) && std::chrono::steady_clock::now() < deadline) settle();
    ASSERT_TRUE(complete(3));
    const auto day = [&]() -> const ProfileResult* {
        for (const auto& r : controller.snapshot()->profiles)
            if (r.profile->data().spec.t0 == T) return &r;
        return nullptr;
    };
    ASSERT_TRUE(day());
    EXPECT_FALSE(day()->nakedTime.poc) << "running: no levels yet";
    EXPECT_TRUE(controller.snapshot()->profiles.front().nakedTime.poc) << "the finished day before has its line";
    // The boundary timer, armed 30 ms before the day's end, fires after the clock passed it.
    now->store(T + D - 30);
    layer.armLiveBoundary(feed.data());
    ASSERT_TRUE(layer.liveBoundaryArmed());
    now->store(T + D + 1);
    const auto published = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (!(day() && day()->nakedTime.poc) && std::chrono::steady_clock::now() < published) {
        QCoreApplication::processEvents(); worker(); QThread::msleep(5); // no refresh() here
    }
    ASSERT_TRUE(day());
    EXPECT_TRUE(day()->nakedTime.poc) << "the finished day's levels are published at its end";
}
