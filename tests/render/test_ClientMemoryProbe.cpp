#include "datasources/RemoteGridDataSource.hpp"
#include "ProfileFixtures.hpp"
#include <QCoreApplication>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QThread>
#include <gtest/gtest.h>
#include <atomic>
#include <future>
#include <mutex>

using namespace profile_fixture;
namespace {
std::mutex logMutex;
QString guiMemoryLine, profileMemoryLine;
size_t guiLines = 0, profileLines = 0;
QThread* loggingThread = nullptr;
void capture(QtMsgType, const QMessageLogContext&, const QString& message) {
    if (!message.startsWith("[client.mem]")) return;
    std::lock_guard lock(logMutex);
    if (message.contains("candles series=")) { guiMemoryLine = message; ++guiLines; }
    if (message.contains("profiles slabBytes=")) { profileMemoryLine = message; ++profileLines; }
    loggingThread = QThread::currentThread();
}
size_t field(const QString& line, const QString& section, const QString& name) {
    const auto body = " | " + line.section("[client.mem] ", 1, 1);
    const auto text = body.section(" | " + section + " ", 1, 1).section(" | ", 0, 0);
    const auto match = QRegularExpression("(?:^| )" + name + "=(\\d+)(?: |$)").match(text);
    EXPECT_TRUE(match.hasMatch()) << section.toStdString() << '.' << name.toStdString()
                                 << " missing from: " << line.toStdString();
    return match.captured(1).toULongLong();
}
void fill(FlowSeriesBuffer& buffer, bool summary) {
    f::FlowViewSnapshot view;
    auto b = bar(T);
    b.rows.reserve(summary ? 23 : 37);
    b.notable.reserve(summary ? 11 : 7);
    if (summary) b.rows.clear(); // retained capacity must count even with no rows
    view.buckets[T] = {f::chunks::Status::Complete, f::FlowViewBar{std::move(b), 1, true, true}};
    buffer.replace("BTC-USD", M, std::move(view));
}
void checkFlow(const QString& line, const QString& section, const FlowSeriesBuffer& buffer) {
    const auto* series = buffer.series(M);
    ASSERT_NE(series, nullptr);
    size_t rows = 0, notables = 0;
    for (const auto& [time, record] : series->bars) {
        rows += record.bar.rows.capacity() * sizeof(f::Row);
        notables += record.bar.notable.capacity() * sizeof(f::Notable);
    }
    const auto nodes = series->bars.size() * (sizeof(decltype(series->bars)::value_type) +
        FlowSeriesBuffer::kMapNodeOverheadBytes) + series->coverage.size() *
        (sizeof(decltype(series->coverage)::value_type) + FlowSeriesBuffer::kMapNodeOverheadBytes);
    EXPECT_GE(field(line, section, "approxRowBytes"), rows);
    EXPECT_GE(field(line, section, "approxNotableBytes"), notables);
    EXPECT_GE(field(line, section, "approxNodeBytes"), nodes);
    EXPECT_GE(field(line, section, "approxTotalBytes"), rows + notables + nodes);
}
struct ProfileBytes {
    size_t slab = 0, folded = 0, prefix = 0, periods = 0, rows = 0, notables = 0;
};
size_t arrays(const p::ProfileData& data) {
    return sizeof(int64_t) * (data.timeCount.capacity() + data.buy.capacity() + data.sell.capacity()) +
        sizeof(std::optional<p::RowRange>) * data.firstHour.capacity() +
        sizeof(p::SlabRevision) * data.revisions.capacity();
}
void checkProfile(const QString& line, const ProfileBytes& known) {
    EXPECT_GE(field(line, "profiles", "slabBytes"), known.slab);
    EXPECT_EQ(field(line, "profiles", "slabBudget"), 1u);
    EXPECT_GE(field(line, "profiles", "foldedBytes"), known.folded);
    EXPECT_GE(field(line, "profiles", "prefixBytes"), known.prefix);
    EXPECT_GE(field(line, "profiles", "periodBytes"), known.periods);
    EXPECT_GE(field(line, "profiles", "liveRowBytes"), known.rows);
    EXPECT_GE(field(line, "profiles", "liveNotableBytes"), known.notables);
    EXPECT_GE(field(line, "profiles", "approxTotalBytes"),
              known.slab + known.folded + known.prefix + known.periods + known.rows + known.notables);
}
// Count actual service queue deliveries, including the test's own barrier. This
// observes probe-off scheduling without adding a production counter or clock wait.
class WorkerCalls final : public QObject {
public:
    WorkerCalls(QObject* parent, std::atomic<size_t>& calls) : QObject(parent), calls_(calls) {
        parent->installEventFilter(this);
    }
    bool eventFilter(QObject*, QEvent* event) override {
        if (event->type() == QEvent::MetaCall) ++calls_;
        return false;
    }
private:
    std::atomic<size_t>& calls_;
};
}

// Use the adapter/flow owner's existing fixture access to seed the same buffers
// its real timer samples. No connection is started and no socket is used.
struct FlowDataSourceTest {
    static void seed(RemoteGridDataSource& source) {
        fill(source.m_flow.m_flowBuffer, false);
        fill(source.m_flow.m_flowSummary, true);
    }
    static void clearSummary(RemoteGridDataSource& source) { source.m_flow.m_flowSummary.clear(); }
};

struct ProfileStreamControllerTest {
    static std::future<void> hold(ProfileStreamController& controller, std::shared_future<void> release) {
        auto started = std::make_shared<std::promise<void>>();
        auto ready = started->get_future();
        controller.service_.queued([started, release](auto&) { started->set_value(); release.wait(); });
        return ready;
    }
    static bool memoryPending(const ProfileStreamController& controller) { return controller.memoryPending_; }
    static void worker(ProfileStreamController& controller,
                       std::function<void(ProfileDataCache&, f::FlowChunkCache&, QObject*)> action = {}) {
        auto done = std::make_shared<std::promise<void>>();
        auto finished = done->get_future();
        controller.service_.queued([work = controller.work_, cache = &controller.service_.cache(),
                                   action = std::move(action), done](auto& fetch) {
            EXPECT_EQ(QThread::currentThread(), fetch.thread());
            if (action) action(*work, *cache, fetch.parent());
            done->set_value();
        });
        ASSERT_EQ(finished.wait_for(std::chrono::seconds(20)), std::future_status::ready);
    }
    static ProfileBytes seed(ProfileStreamController& controller, std::atomic<size_t>& calls) {
        ProfileBytes known;
        worker(controller, [&](auto& work, auto& chunks, QObject* context) {
            put(chunks, T);
            // Save the known sealed prefix's capacities before extending the
            // session with a live tail. The cache builds the same four-slab prefix.
            const auto sealed = work.compose(Grid, {{T, T + H}}, chunks);
            known.prefix = arrays(sealed.profiles.front().profile->data());
            for (auto time : {T + H, T + 3*H}) {
                auto live = bar(time);
                live.rows.reserve(127); live.notable.reserve(19);
                known.rows += live.rows.capacity() * sizeof(f::Row);
                known.notables += live.notable.capacity() * sizeof(f::Notable);
                work.live("BTC-USD", {std::move(live), 1, false, false});
            }
            const auto composed = work.compose(Grid, {{T, T + H + 15*M}}, chunks);
            for (const auto& result : composed.profiles) {
                known.folded += arrays(result.profile->data());
                known.periods += result.periods->capacity() * sizeof(ProfilePeriod);
                for (const auto& period : *result.periods)
                    known.periods += period.rows.capacity() * sizeof(p::RowRange);
            }
            work.setBudget(1); // selected slabs survive well above the budget
            known.slab = work.bytes();
            EXPECT_GT(known.slab, 1u);
            new WorkerCalls(context, calls);
        });
        return known;
    }
    static void seal(ProfileStreamController& controller) {
        worker(controller, [](auto& work, auto& chunks, QObject*) {
            put(chunks, T + H); work.sourceChanged(key(T + H));
            work.compose(Grid, {{T, T + H + 15*M}}, chunks);
        });
    }
    static void clear(ProfileStreamController& controller) {
        worker(controller, [](auto& work, auto&, QObject*) { work.clear(); });
    }
};

TEST(ClientMemoryProbe, ReportsRetainedCapacitiesAndDoesNothingWhenDisabled) {
    int argc = 1;
    char name[] = "client-memory-probe";
    char* argv[]{name, nullptr};
    QCoreApplication app(argc, argv);
    const auto mode = qEnvironmentVariable("SENTINEL_CLIENT_MEM_TEST_CHILD");
    if (mode.isEmpty()) {
        // Probe enablement is cached for the process. Exercise both real startup
        // paths in fresh processes instead of changing the environment in place.
        for (const auto& childMode : {QString("off"), QString("on")}) {
            QProcess child;
            auto env = QProcessEnvironment::systemEnvironment();
            env.insert("SENTINEL_CLIENT_MEM_TEST_CHILD", childMode);
            env.insert("SENTINEL_PROBES", childMode == "on" ? "client.mem" : "");
            env.insert("QT_LOGGING_RULES", "sentinel.probe.debug=true");
            child.setProcessEnvironment(env);
            child.setProcessChannelMode(QProcess::MergedChannels);
            child.start(QCoreApplication::applicationFilePath(),
                {"--gtest_filter=ClientMemoryProbe.ReportsRetainedCapacitiesAndDoesNothingWhenDisabled"});
            ASSERT_TRUE(child.waitForFinished(60000)) << child.errorString().toStdString();
            EXPECT_EQ(child.exitStatus(), QProcess::NormalExit);
            EXPECT_EQ(child.exitCode(), 0) << child.readAll().toStdString();
        }
        return;
    }

    const auto previous = qInstallMessageHandler(capture);
    const auto restore = qScopeGuard([&] { qInstallMessageHandler(previous); });
    std::atomic<size_t> workerCalls{0}; // outlives the source and its worker event filter
    RemoteGridDataSource source("127.0.0.1", "1");
    const auto timers = source.findChildren<QTimer*>(Qt::FindDirectChildrenOnly);
    for (auto* timer : timers) {
        EXPECT_TRUE(timer->isActive());
        EXPECT_EQ(timer->interval(), 5000);
        timer->stop(); // deliver explicit ticks below, independent of host pauses
    }
    FlowDataSourceTest::seed(source);
    const auto known = ProfileStreamControllerTest::seed(source.profiles(), workerCalls);
    QCoreApplication::processEvents();
    ProfileStreamControllerTest::worker(source.profiles());
    workerCalls = 0;
    if (mode == "off") {
        EXPECT_TRUE(timers.empty()); // no client.mem timer exists, even with populated buffers
        source.profiles().sampleMemory(); // direct calls must also be inert, independently of the timer guard
        QCoreApplication::processEvents();
        ProfileStreamControllerTest::worker(source.profiles());
        EXPECT_EQ(workerCalls.load(), 1u); // only our barrier, no memory sample on the worker
        EXPECT_FALSE(ProfileStreamControllerTest::memoryPending(source.profiles()));
        std::lock_guard lock(logMutex);
        EXPECT_TRUE(guiMemoryLine.isEmpty());
        EXPECT_TRUE(profileMemoryLine.isEmpty());
        return;
    }
    ASSERT_EQ(timers.size(), 1);
    auto* timer = timers.front();
    {
        std::promise<void> release;
        const auto unblock = qScopeGuard([&] { release.set_value(); });
        auto ready = ProfileStreamControllerTest::hold(source.profiles(), release.get_future().share());
        ASSERT_EQ(ready.wait_for(std::chrono::seconds(20)), std::future_status::ready);
        workerCalls = 0; // exclude startup, seeding and the worker hold itself
        for (size_t tick = 1; tick <= 2; ++tick) {
            ASSERT_TRUE(QMetaObject::invokeMethod(timer, "timeout", Qt::DirectConnection));
            EXPECT_TRUE(ProfileStreamControllerTest::memoryPending(source.profiles()));
            std::lock_guard lock(logMutex);
            EXPECT_EQ(guiLines, tick) << "a pending worker sample must not suppress GUI memory figures";
            EXPECT_EQ(profileLines, 0u); // the worker cannot answer until released
            EXPECT_EQ(loggingThread, app.thread());
            EXPECT_TRUE(guiMemoryLine.contains("candles series="));
            EXPECT_TRUE(guiMemoryLine.contains(" | books count="));
            checkFlow(guiMemoryLine, "flow", source.flowBuffer());
            checkFlow(guiMemoryLine, "flowSummary", source.flowBuffer(true));
        }
    }
    ProfileStreamControllerTest::worker(source.profiles());
    EXPECT_EQ(workerCalls.load(), 2u); // one sample plus our barrier
    QCoreApplication::processEvents();
    {
        std::lock_guard lock(logMutex);
        EXPECT_EQ(loggingThread, app.thread());
        EXPECT_EQ(guiLines, 2u); // the reply logs only the sampled profile figures
        EXPECT_EQ(profileLines, 1u);
        checkProfile(profileMemoryLine, known);
    }
    FlowDataSourceTest::clearSummary(source);
    ASSERT_EQ(&source.flowBuffer(), &source.flowBuffer(true));
    ProfileStreamControllerTest::seal(source.profiles());
    ASSERT_TRUE(QMetaObject::invokeMethod(timer, "timeout", Qt::DirectConnection));
    ProfileStreamControllerTest::worker(source.profiles());
    QCoreApplication::processEvents();
    {
        std::lock_guard lock(logMutex);
        EXPECT_EQ(field(guiMemoryLine, "flowSummary", "approxTotalBytes"), 0u);
        EXPECT_GT(field(profileMemoryLine, "profiles", "foldedBytes"), 0u);
        EXPECT_EQ(field(profileMemoryLine, "profiles", "prefixBytes"), 0u); // sealed result aliases its prefix
    }
    ProfileStreamControllerTest::clear(source.profiles());
    ASSERT_TRUE(QMetaObject::invokeMethod(timer, "timeout", Qt::DirectConnection));
    ProfileStreamControllerTest::worker(source.profiles());
    QCoreApplication::processEvents();
    {
        std::lock_guard lock(logMutex);
        EXPECT_EQ(field(profileMemoryLine, "profiles", "approxTotalBytes"), 0u); // fresh worker state, no stale snapshot
    }
}
