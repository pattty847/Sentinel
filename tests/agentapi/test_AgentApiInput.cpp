#include "mainwindow/AgentApiInput.hpp"
#include "mainwindow/GuiApiServer.h"
#include <QGuiApplication>
#include <QJsonDocument>
#include <QEventLoop>
#include <QTcpSocket>
#include <QTimer>
#include <QWheelEvent>
#include <QMouseEvent>
#include <QQuickItem>
#include <gtest/gtest.h>
#include <optional>

namespace {
struct TimeGutter : QQuickItem {
    explicit TimeGutter(QQuickView& view) : QQuickItem(view.contentItem()) {
        setObjectName("timeAxisText"); setPosition({0, 450}); setSize({600, 30});
    }
};
struct Events : QObject {
    int wheels = 0, presses = 0, moves = 0, releases = 0;
    QPointF position, releasePosition;
    Qt::KeyboardModifiers modifiers;
    int delta = 0;
    bool eventFilter(QObject *, QEvent *e) override {
        if (e->type() == QEvent::Wheel) {
            auto *w = static_cast<QWheelEvent *>(e);
            ++wheels; position = w->position(); modifiers = w->modifiers(); delta = w->angleDelta().y();
            return true;
        }
        if (e->type() == QEvent::MouseButtonPress) { ++presses; return true; }
        if (e->type() == QEvent::MouseMove) { ++moves; return true; }
        if (e->type() == QEvent::MouseButtonRelease) {
            ++releases; releasePosition = static_cast<QMouseEvent *>(e)->position(); return true;
        }
        return false;
    }
};
TEST(AgentApiInput, HttpHandlerDeliversOneWheelToTheViewAndReturnsAnOperation) {
    QQuickView view;
    view.resize(640, 480);
    Events events;
    view.installEventFilter(&events);
    AgentApi::InputDispatcher dispatcher;
    AgentApi::StateSnapshot state;
    state.meta.symbol = "BTC-USD";
    quint64 revision = 0;
    GuiApiServer server(nullptr, &view, [&] { return state; }, [] { return AgentApi::ViewportSnapshot{}; },
        [](const auto &) { return std::optional<AgentApi::CandleSnapshot>{}; },
        [](int) { return AgentApi::BookSnapshot{}; }, [](qint64, int) { return AgentApi::TradesSnapshot{}; },
        [](const auto &, auto complete) { complete(heatmap::WallsSnapshot{}); },
        [&](const QString &kind, const AgentApi::ControlBody &body) {
            EXPECT_EQ(kind, "input");
            return dispatcher.apply(&view, {0, 0, 600, 450}, body.input);
        }, [] { return std::pair<quint64, quint64>{0, 0}; }, [&](quint64 r) { revision = r; });
    ASSERT_TRUE(server.start(0, "."));
    QTcpSocket socket;
    QEventLoop loop;
    QTimer timeout;
    timeout.setSingleShot(true);
    QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
    QObject::connect(&socket, &QTcpSocket::disconnected, &loop, &QEventLoop::quit);
    QObject::connect(&socket, &QTcpSocket::connected, &socket, [&] {
        const QByteArray body = R"({"kind":"wheel","target":"priceAxis","x":10,"y":25,"deltaY":120,"modifiers":["shift"]})";
        socket.write("POST /api/v1/input HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/json\r\nContent-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body);
    });
    socket.connectToHost("127.0.0.1", server.port());
    timeout.start(3000);
    loop.exec();
    const auto reply = socket.readAll();
    ASSERT_TRUE(reply.startsWith("HTTP/1.1 200")) << reply.toStdString();
    const auto json = QJsonDocument::fromJson(reply.mid(reply.indexOf("\r\n\r\n") + 4)).object();
    EXPECT_EQ(json["data"].toObject()["operationId"], "o1");
    EXPECT_EQ(json["data"].toObject()["status"], "applied");
    EXPECT_EQ(revision, 1);
    EXPECT_EQ(events.wheels, 1);
    EXPECT_EQ(events.position, QPointF(610, 25));
    EXPECT_EQ(events.delta, 120);
    EXPECT_TRUE(events.modifiers.testFlag(Qt::ShiftModifier));
}
TEST(AgentApiInput, BoundsAndDragSequenceAreValidatedBeforeSending) {
    QQuickView view;
    view.resize(640, 480);
    Events events;
    view.installEventFilter(&events);
    AgentApi::InputDispatcher dispatcher;
    TimeGutter gutter(view);
    AgentApi::InputCommand c{"wheel", "chart", 600, 10, 120, {}};
    EXPECT_EQ(dispatcher.apply(&view, {0, 0, 600, 450}, c).status, 422);
    EXPECT_EQ(events.wheels, 0);
    c = {"dragMove", "timeAxis", 100, 10, 0, {}};
    EXPECT_EQ(dispatcher.apply(&view, {0, 0, 600, 450}, c).status, 409);
    c.kind = "dragStart";
    EXPECT_EQ(dispatcher.apply(&view, {0, 0, 600, 450}, c).status, 200);
    EXPECT_EQ(dispatcher.apply(&view, {0, 0, 600, 450}, c).status, 409);
    c.kind = "dragMove";
    EXPECT_EQ(dispatcher.apply(&view, {0, 0, 600, 450}, c).status, 200);
    c.kind = "dragEnd";
    EXPECT_EQ(dispatcher.apply(&view, {0, 0, 600, 450}, c).status, 200);
    EXPECT_EQ(events.presses, 1); EXPECT_EQ(events.moves, 1); EXPECT_EQ(events.releases, 1);
    c.kind = "click";
    EXPECT_EQ(dispatcher.apply(&view, {0, 0, 600, 450}, c).status, 200);
    EXPECT_EQ(events.presses, 2); EXPECT_EQ(events.releases, 2);
}
// an agent that dies mid-drag never leaves the button down.
TEST(AgentApiInput, AnAbandonedDragIsReleasedAfterTheTimeout) {
    QQuickView view;
    view.resize(640, 480);
    Events events;
    view.installEventFilter(&events);
    AgentApi::InputDispatcher dispatcher;
    dispatcher.setDragTimeoutMs(50);
    TimeGutter gutter(view);
    AgentApi::InputCommand c{"dragStart", "timeAxis", 100, 10, 0, {}};
    ASSERT_EQ(dispatcher.apply(&view, {0, 0, 600, 450}, c).status, 200);
    c = {"dragMove", "timeAxis", 120, 12, 0, {}};
    ASSERT_EQ(dispatcher.apply(&view, {0, 0, 600, 450}, c).status, 200);
    EXPECT_TRUE(dispatcher.dragActive());
    QEventLoop loop;
    QTimer::singleShot(30, &loop, &QEventLoop::quit);
    loop.exec();
    EXPECT_EQ(events.releases, 0) << "a move restarts the timeout";
    QTimer::singleShot(150, &loop, &QEventLoop::quit);
    loop.exec();
    EXPECT_EQ(events.releases, 1) << "released once";
    EXPECT_EQ(events.releasePosition, QPointF(120, 462)) << "where the drag last was (time axis below the chart)";
    EXPECT_FALSE(dispatcher.dragActive());
    c.kind = "dragEnd";
    EXPECT_EQ(dispatcher.apply(&view, {0, 0, 600, 450}, c).status, 409) << "the drag is over";
    c = {"dragStart", "chart", 10, 10, 0, {}};
    EXPECT_EQ(dispatcher.apply(&view, {0, 0, 600, 450}, c).status, 200) << "a new drag can start";
    c.kind = "dragEnd";
    EXPECT_EQ(dispatcher.apply(&view, {0, 0, 600, 450}, c).status, 200);
    EXPECT_EQ(events.releases, 2);
}
TEST(AgentApiInput, PaneTargetsAndBottomTimeGutterUseTheirActualRegions) {
    QQuickView view; view.resize(640, 600);
    Events events; view.installEventFilter(&events);
    AgentApi::InputDispatcher dispatcher;
    QQuickItem host(view.contentItem()); host.setPosition({0, 20});
    QQuickItem cvd(&host), footer(&host), volume(&host), time(&host), strip(&host);
    strip.setObjectName("headerStrip"); strip.setPosition({0, -20}); strip.setSize({640, 41}); // the header strip
    cvd.setObjectName("cvdPane"); cvd.setPosition({0, 457}); cvd.setSize({640, 80});
    footer.setObjectName("flowFooterPane"); footer.setPosition({0, 336}); footer.setSize({640, 55});
    volume.setObjectName("volumePane"); volume.setPosition({0, 392}); volume.setSize({600, 64});
    time.setObjectName("timeAxisText"); time.setPosition({0, 537}); time.setSize({600, 43});
    for (const auto& [target, item] : {std::pair{"cvd", &cvd}, {"footer", &footer}, {"volume", &volume},
                                       {"timeAxis", &time}, {"header", &strip}}) {
        SCOPED_TRACE(target);
        AgentApi::InputCommand c{"wheel", target, 11, 25, 120, {}};
        ASSERT_EQ(dispatcher.apply(&view, {0, 20, 600, 400}, c).status, 200);
        EXPECT_EQ(events.position, item->mapToScene({11, 25}));
        const auto wheels = events.wheels;
        c.y = item->height();
        EXPECT_EQ(dispatcher.apply(&view, {0, 20, 600, 400}, c).status, 422);
        EXPECT_EQ(events.wheels, wheels);
        c.y = 5; item->setVisible(false);
        EXPECT_EQ(dispatcher.apply(&view, {0, 20, 600, 400}, c).status, 503);
        EXPECT_EQ(events.wheels, wheels);
        item->setVisible(true); item->setY(item->y() - 60);
        ASSERT_EQ(dispatcher.apply(&view, {0, 20, 600, 340}, c).status, 200);
        EXPECT_EQ(events.position, item->mapToScene({11, 5}));
    }
}
TEST(AgentApiWallsRoute, GpuReturns200ValidatesPeriodAndKeepsSelectionEpoch409) {
    AgentApi::StateSnapshot state; state.meta.symbol = "BTC-USD"; state.meta.selectionEpoch = 1;
    bool changeSelection = false;
    auto wallError = heatmap::WallError::None;
    double expectedTick = 5;
    int scans = 0;
    QObject context;
    GuiApiServer server(nullptr, nullptr, [&] { return state; }, [] { return AgentApi::ViewportSnapshot{}; },
        [](const auto&) { return std::optional<AgentApi::CandleSnapshot>{}; },
        [](int) { return AgentApi::BookSnapshot{}; }, [](qint64, int) { return AgentApi::TradesSnapshot{}; },
        [&](const heatmap::WallQuery& q, auto complete) {
            ++scans;
            EXPECT_EQ(q.startMs, 100); EXPECT_EQ(q.endMs, 200); EXPECT_EQ(q.tick, expectedTick);
            QMetaObject::invokeMethod(&context, [&, complete = std::move(complete)] {
                if (changeSelection) ++state.meta.selectionEpoch;
                heatmap::WallsSnapshot result; result.bandTick = 5;
                result.recordedColumns = 1; result.rangeStartMs = 100; result.rangeEndMs = 200;
                result.error = wallError;
                if (wallError != heatmap::WallError::None) result.status = 422;
                complete(result);
            }, Qt::QueuedConnection);
        }, [](const QString&, const AgentApi::ControlBody&) { return AgentApi::ControlApply{}; },
        [] { return std::pair<quint64, quint64>{0, 0}; }, [](quint64) {});
    ASSERT_TRUE(server.start(0, "."));
    auto get = [&](QByteArray query) {
        QTcpSocket socket; QEventLoop loop; QTimer timeout; timeout.setSingleShot(true);
        QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
        QObject::connect(&socket, &QTcpSocket::disconnected, &loop, &QEventLoop::quit);
        QObject::connect(&socket, &QTcpSocket::connected, &socket, [&] {
            socket.write("GET /api/v1/heatmap/walls?" + query + " HTTP/1.1\r\nHost: localhost\r\n\r\n");
        });
        socket.connectToHost("127.0.0.1", server.port()); timeout.start(3000); loop.exec();
        return socket.readAll();
    };
    const auto ok = get("from_ms=100&to_ms=200&tick=5");
    EXPECT_TRUE(ok.startsWith("HTTP/1.1 200")) << ok.toStdString();
    EXPECT_TRUE(ok.contains("\"tick\":5"));
    EXPECT_EQ(scans, 1);
    for (const auto* bad : {"from_ms=100", "from_ms=200&to_ms=100", "tick=0", "tick=nan"}) {
        const auto rejected = get(bad);
        EXPECT_TRUE(rejected.startsWith("HTTP/1.1 422")) << rejected.toStdString();
    }
    EXPECT_EQ(scans, 1);
    wallError = heatmap::WallError::BadTick; expectedTick = 1.234;
    const auto badTick = get("from_ms=100&to_ms=200&tick=1.234");
    EXPECT_TRUE(badTick.startsWith("HTTP/1.1 422"));
    EXPECT_TRUE(badTick.contains("bad_tick"));
    EXPECT_FALSE(badTick.contains("scan_limit"));
    wallError = heatmap::WallError::ScanLimit; expectedTick = 5;
    const auto limited = get("from_ms=100&to_ms=200&tick=5");
    EXPECT_TRUE(limited.startsWith("HTTP/1.1 422"));
    EXPECT_TRUE(limited.contains("scan_limit"));
    wallError = heatmap::WallError::None;
    changeSelection = true;
    const auto changed = get("from_ms=100&to_ms=200&tick=5");
    EXPECT_TRUE(changed.startsWith("HTTP/1.1 409")) << changed.toStdString();
    EXPECT_TRUE(changed.contains("selection_changed"));
}
// The scan answers later. Its envelope describes the answer, not the request.
TEST(AgentApiWallsRoute, TheEnvelopeIsReadWhenTheAnswerIsSent) {
    AgentApi::StateSnapshot state;
    std::function<void(heatmap::WallsSnapshot)> pending;
    GuiApiServer server(nullptr, nullptr, [&] { return state; }, [] { return AgentApi::ViewportSnapshot{}; },
        [](const auto&) { return std::optional<AgentApi::CandleSnapshot>{}; },
        [](int) { return AgentApi::BookSnapshot{}; }, [](qint64, int) { return AgentApi::TradesSnapshot{}; },
        [&](const heatmap::WallQuery&, auto complete) { pending = std::move(complete); },
        [](const QString&, const AgentApi::ControlBody&) { return AgentApi::ControlApply{}; },
        [] { return std::pair<quint64, quint64>{0, 0}; }, [](quint64) {});
    ASSERT_TRUE(server.start(0, ".")); // an ephemeral loopback port of this process
    struct Reply { QByteArray head; QJsonObject body; };
    const auto get = [&](heatmap::RestingState book, const std::function<void()>& meanwhile) {
        state.meta = {"session", "BTC-USD", 7, 1000, false, "unknown", false};
        pending = nullptr;
        QTcpSocket socket; QEventLoop loop; QTimer timeout; timeout.setSingleShot(true);
        QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
        QObject::connect(&socket, &QTcpSocket::disconnected, &loop, &QEventLoop::quit);
        QObject::connect(&socket, &QTcpSocket::connected, &socket, [&] {
            socket.write("GET /api/v1/heatmap/walls HTTP/1.1\r\nHost: localhost\r\n\r\n");
        });
        QTimer scan;
        QObject::connect(&scan, &QTimer::timeout, &socket, [&] {
            if (!pending) return;
            scan.stop();
            EXPECT_EQ(socket.bytesAvailable(), 0) << "answered before the scan ended";
            state.meta.observedAtMs = 1800;
            meanwhile();
            heatmap::WallsSnapshot out; out.recordedColumns = 2;
            out.resting.emplace().state = book;
            out.resting->unknownRows = book != heatmap::RestingState::Known;
            pending(out);
        });
        scan.start(20);
        socket.connectToHost("127.0.0.1", server.port()); timeout.start(3000); loop.exec();
        const auto all = socket.readAll(); const auto split = all.indexOf("\r\n\r\n");
        return Reply{all.left(split), QJsonDocument::fromJson(all.mid(split + 4)).object()};
    };
    const auto normal = get(heatmap::RestingState::Known, [] {});
    EXPECT_TRUE(normal.head.startsWith("HTTP/1.1 200"));
    auto meta = normal.body["meta"].toObject();
    EXPECT_EQ(meta["observedAtMs"].toDouble(), 1800);
    EXPECT_FALSE(meta["stale"].toBool()); EXPECT_EQ(meta["coverage"], "complete");
    EXPECT_EQ(meta["selectionEpoch"], "7"); EXPECT_EQ(meta["symbol"], "BTC-USD");

    const auto dropped = get(heatmap::RestingState::NoBook, [&] { state.meta.stale = true; });
    EXPECT_TRUE(dropped.head.startsWith("HTTP/1.1 200"));
    meta = dropped.body["meta"].toObject();
    EXPECT_TRUE(meta["stale"].toBool()) << "no book and a fresh connection contradict each other";
    EXPECT_EQ(meta["observedAtMs"].toDouble(), 1800); EXPECT_EQ(meta["coverage"], "partial");
    EXPECT_EQ(dropped.body["data"].toObject()["resting"].toObject()["reason"], "no_book");

    // The guard still compares with the epoch of the request, also for the connection's own edge.
    for (const bool disconnect : {false, true}) {
        const auto moved = get(heatmap::RestingState::NoBook, [&] {
            ++state.meta.selectionEpoch;
            if (disconnect) state.meta.stale = true; else state.meta.symbol = "ETH-USD";
        });
        EXPECT_TRUE(moved.head.startsWith("HTTP/1.1 409")) << moved.head.toStdString();
        EXPECT_FALSE(moved.body["ok"].toBool()); EXPECT_FALSE(moved.body.contains("data"));
        EXPECT_EQ(moved.body["error"].toObject()["code"], "selection_changed");
    }
}

// Either list cut by the limit marks the reply, through one server and with nothing left over.
TEST(AgentApiWallsRoute, ALostRowOfEitherListMarksTheReplyTruncated) {
    AgentApi::StateSnapshot state;
    state.meta = {"session", "BTC-USD", 7, 1000, false, "unknown", true}; // a provider's own flag is not the answer's
    heatmap::WallsSnapshot answer;
    std::optional<int> limit;
    GuiApiServer server(nullptr, nullptr, [&] { return state; }, [] { return AgentApi::ViewportSnapshot{}; },
        [](const auto&) { return std::optional<AgentApi::CandleSnapshot>{}; },
        [](int) { return AgentApi::BookSnapshot{}; }, [](qint64, int) { return AgentApi::TradesSnapshot{}; },
        [&](const heatmap::WallQuery& q, auto complete) { limit = q.limit; complete(answer); },
        [](const QString&, const AgentApi::ControlBody&) { return AgentApi::ControlApply{}; },
        [] { return std::pair<quint64, quint64>{0, 0}; }, [](quint64) {});
    ASSERT_TRUE(server.start(0, "."));
    const auto get = [&](const QByteArray& query) {
        QTcpSocket socket; QEventLoop loop; QTimer timeout; timeout.setSingleShot(true);
        QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
        QObject::connect(&socket, &QTcpSocket::disconnected, &loop, &QEventLoop::quit);
        QObject::connect(&socket, &QTcpSocket::connected, &socket, [&] {
            socket.write("GET /api/v1/heatmap/walls" + query + " HTTP/1.1\r\nHost: localhost\r\n\r\n");
        });
        socket.connectToHost("127.0.0.1", server.port()); timeout.start(3000); loop.exec();
        const auto all = socket.readAll();
        return QJsonDocument::fromJson(all.mid(all.indexOf("\r\n\r\n") + 4)).object();
    };
    struct Case { bool walls, resting, book; };
    for (const auto& c : {Case{true, true, true}, {false, false, true}, {true, false, true}, {false, false, false},
                          {false, true, true}, {true, false, false}, {false, false, true}}) {
        answer = {}; answer.recordedColumns = 1; answer.wallsTruncated = c.walls;
        if (c.book) {
            auto& r = answer.resting.emplace();
            r.state = heatmap::RestingState::Known; r.unknownRows = false; r.truncated = c.resting;
        }
        const auto reply = get("");
        EXPECT_EQ(limit, 20);
        EXPECT_EQ(reply["meta"].toObject()["truncated"].toBool(), c.walls || c.resting) << c.walls << c.resting << c.book;
        EXPECT_EQ(reply["meta"].toObject()["coverage"], "complete") << "a cut answer is not a gap in the data";
    }
    answer = {}; answer.recordedColumns = 1; answer.resting.emplace(); // no book
    const auto unknown = get("?limit=100");
    EXPECT_EQ(limit, 100);
    EXPECT_FALSE(unknown["meta"].toObject()["truncated"].toBool());
    EXPECT_EQ(unknown["meta"].toObject()["coverage"], "partial");
    EXPECT_TRUE(unknown["data"].toObject()["resting"].toObject()["levels"].isNull());
}
}
int main(int argc, char **argv) {
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QGuiApplication app(argc, argv);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
