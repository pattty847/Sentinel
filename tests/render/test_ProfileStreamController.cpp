#include "ProfileFixtures.hpp"
#include "datasources/ProfileStreamController.hpp"
#include "chart/feeds/ProfileFeed.hpp"
#include <QCoreApplication>
#include <QJsonArray>
#include <gtest/gtest.h>
#include <future>
using namespace profile_fixture;
namespace {
class FakeTransport final : public w::Transport {
public:
    explicit FakeTransport(QObject* parent) : Transport(parent) {}
    quint64 next = 0;
    bool answer = true;
    size_t accountedBytes = 0;
    std::vector<w::Key> requested;
    std::vector<quint64> forgotten;
    std::vector<std::pair<quint64, w::Key>> pending;
    quint64 request(const w::Key& k, std::vector<int64_t> starts, std::vector<std::optional<uint64_t>>) override {
        const auto id = ++next;
        for (const auto t : starts) {
            auto key = k; key.startMs = t; requested.push_back(key);
            if (answer) QMetaObject::invokeMethod(this, [this, id, key] { auto r = reply(key);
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
    void forceRefresh(ProfileStreamController& c) { c.refresh(); }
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
        EXPECT_EQ(fetch.stats().wanted, 3u); // two missing hours plus consumer 1's hour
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
        transport->accountedBytes = ChunkBytes; service.cache().setBudget(12ull<<20);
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
        EXPECT_LE(*peakWants, 3u); EXPECT_LE(*peakPinned, 12ull<<20); EXPECT_LE(service.cache().stats().bytes, 12ull<<20);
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
