#include "datasources/RemoteGridDataSource.hpp"
#include "ProfileFixtures.hpp"
#include <QCoreApplication>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QThread>
#include <gtest/gtest.h>
#include <mutex>

using namespace profile_fixture;
namespace {
std::mutex logMutex;
QString memoryLine;
QThread* loggingThread = nullptr;
void capture(QtMsgType, const QMessageLogContext&, const QString& message) {
    if (!message.startsWith("[client.mem]")) return;
    std::lock_guard lock(logMutex);
    memoryLine = message;
    loggingThread = QThread::currentThread();
}
size_t field(const QString& line, const QString& section, const QString& name) {
    const auto text = line.section(" | " + section + " ", 1, 1).section(" | ", 0, 0);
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
    RemoteGridDataSource source("127.0.0.1", "1");
    FlowDataSourceTest::seed(source);
    const auto timers = source.findChildren<QTimer*>(Qt::FindDirectChildrenOnly);
    if (mode == "off") {
        EXPECT_TRUE(timers.empty()); // no client.mem timer exists, even with populated buffers
        QCoreApplication::processEvents();
        std::lock_guard lock(logMutex);
        EXPECT_TRUE(memoryLine.isEmpty());
        return;
    }
    ASSERT_EQ(timers.size(), 1);
    auto* timer = timers.front();
    EXPECT_TRUE(timer->isActive());
    EXPECT_EQ(timer->interval(), 5000);
    ASSERT_TRUE(QMetaObject::invokeMethod(timer, "timeout", Qt::DirectConnection));
    {
        std::lock_guard lock(logMutex);
        EXPECT_EQ(loggingThread, app.thread());
        checkFlow(memoryLine, "flow", source.flowBuffer());
        checkFlow(memoryLine, "flowSummary", source.flowBuffer(true));
    }
    FlowDataSourceTest::clearSummary(source);
    ASSERT_EQ(&source.flowBuffer(), &source.flowBuffer(true));
    ASSERT_TRUE(QMetaObject::invokeMethod(timer, "timeout", Qt::DirectConnection));
    std::lock_guard lock(logMutex);
    EXPECT_EQ(field(memoryLine, "flowSummary", "approxTotalBytes"), 0u);
}
