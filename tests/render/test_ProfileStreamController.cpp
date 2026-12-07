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
    std::vector<w::Key> requested;
    std::vector<quint64> forgotten;
    std::vector<std::pair<quint64, w::Key>> pending;
    quint64 request(const w::Key& k, std::vector<int64_t> starts, std::vector<std::optional<uint64_t>>) override {
        const auto id = ++next;
        for (const auto t : starts) {
            auto key = k; key.startMs = t; requested.push_back(key);
            if (answer) QMetaObject::invokeMethod(this, [this, id, key] { emit received(id, reply(key)); }, Qt::QueuedConnection);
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
        EXPECT_EQ(fetch.stats().wanted, 73u); // three padded days plus consumer 1's hour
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
    feed.setController(&controller); ready(); settle();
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
