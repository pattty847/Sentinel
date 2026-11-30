#include "CandleWireFixture.hpp"
#include "CandleWireMeasurement.hpp"
#include "roller/fixtures/FlowJournal.hpp"
#include <QSocketNotifier>
#include <QTimer>
#include <filesystem>
#include <random>

namespace {
constexpr int forbidden[] = {8080, 8090, 8091, 17100, 17190};
bool safePort(int p) {
    return p == 0 || (p > 1024 && p < 65536 &&
        std::find(std::begin(forbidden), std::end(forbidden), p) == std::end(forbidden));
}
void output(Json j) { std::cout << j.dump() << std::endl; }

int controlled(QCoreApplication &app) {
    const auto args = app.arguments();
    auto arg = [&](const QString &key) {
        const int i = args.indexOf(key);
        if (i < 0 || i + 1 >= args.size()) throw std::invalid_argument("missing " + key.toStdString());
        return args.at(i + 1);
    };
    const auto root = std::filesystem::canonical(arg("--scratch-root").toStdString());
    if (!std::filesystem::is_directory(root) ||
        !root.filename().string().starts_with("sentinel-stream-scenario-") ||
        root.string().find("/data/") != std::string::npos)
        throw std::invalid_argument("unsafe scratch root");
    bool ok = false;
    const int port = arg("--port").toInt(&ok);
    if (!ok || !safePort(port)) throw std::invalid_argument("refused port");
    const int rest = arg("--rest-port").toInt(&ok);
    if (!ok || !safePort(rest) || rest == port) throw std::invalid_argument("refused REST port");
    QString reuse;
    if (args.contains("--reuse-cert")) {
        reuse = arg("--reuse-cert");
        const auto path = std::filesystem::canonical(reuse.toStdString());
        if (path != root && path.string().find(root.string() + "/") != 0)
            throw std::invalid_argument("certificate outside scratch root");
    }
    CandleFixture fixture(true, static_cast<unsigned short>(port), {300000}, reuse,
                          QString::fromStdString(root.string()), static_cast<unsigned short>(rest));
    fixture.dir.setAutoRemove(false);
    const auto home = std::filesystem::path(fixture.dir.path().toStdString());
    for (const auto *name : {"journal", "stores", "fallback", "rollups", "hmc", "flow",
                             "flow-chunks", "roller", "logs"})
        std::filesystem::create_directory(home / name);
    {
        flow_fixture::Journal journal(home / "journal");
        journal.snapshot(0);
        journal.trades(1000, {flow_fixture::trade(1000, "seed", 100000)});
        journal.heartbeat(flow_fixture::Hour + flow_fixture::Minute);
        journal.close();
    }
    recording::FlowStore::Options options;
    options.root = home / "flow";
    options.journalRoot = home / "journal";
    options.hmc2Root = home / "hmc";
    options.symbols = {"BTC-USD"};
    options.nowMs = [] { return flow_fixture::Epoch + 2 * flow_fixture::Hour; };
    options.hourThrough = [](const std::string &) { return flow_fixture::Epoch + flow_fixture::Hour; };
    std::atomic_bool hold{false};
    std::atomic_bool historyEntered{false};
    options.afterRecordForTest = [&](std::stop_token stop) {
        if (hold.load()) historyEntered.store(true);
        while (hold.load() && !stop.stop_requested()) std::this_thread::sleep_for(1ms);
    };
    recording::FlowStore store(std::move(options));
    store.runPass();
    fixture.model->attachFlowStore(&store);
    if (!fixture.server->start()) throw std::runtime_error("listener start failed");
    output({{"ready", true}, {"port", fixture.port()}, {"rest_port", rest},
            {"cert", fixture.config.tls.certFile}, {"root", home.string()}});
    QTimer flood;
    int floodRemaining = 0;
    int64_t floodTime = flow_fixture::Epoch + 100'000;
    std::vector<std::shared_ptr<Session>> observedSessions;
    QObject::connect(&flood, &QTimer::timeout, &app, [&] {
        for (int i = 0; i < 8 && floodRemaining > 0; ++i, --floodRemaining) {
            tradeAt(*fixture.model, floodTime, "BTC-USD", 100000 + floodRemaining % 3, 0.1);
            floodTime += 100;
        }
        if (!floodRemaining) flood.stop();
    });
    QSocketNotifier input(fileno(stdin), QSocketNotifier::Read, &app);
    QObject::connect(&input, &QSocketNotifier::activated, &app, [&](auto) {
        std::string line;
        if (!std::getline(std::cin, line)) { app.quit(); return; }
        try {
            const auto request = Json::parse(line);
            const auto command = request.at("command").get<std::string>();
            Json reply{{"command", command}, {"ok", true}};
            if (command == "trade") {
                const int count = request.value("count", 1);
                if (count < 0 || count > 100000) throw std::invalid_argument("trade count");
                const int64_t start = request.value("start_ms", flow_fixture::Epoch + 80'000);
                for (int i = 0; i < count; ++i)
                    tradeAt(*fixture.model, start + i * 100, "BTC-USD", 100000 + i % 3, 0.1);
                reply["count"] = count;
            } else if (command == "book") {
                fixture.model->onLiveOrderBookInitialized("BTC-USD", {{99999, 2}}, {{100001, 2}},
                    request.value("at_ms", flow_fixture::Epoch + 80'000));
            } else if (command == "watermark") {
                fixture.model->onFeedWatermark("BTC-USD", request.at("at_ms").get<int64_t>());
            } else if (command == "history_hold") {
                hold.store(request.at("enabled").get<bool>());
                if (hold.load()) historyEntered.store(false);
            } else if (command == "fence") {
                if (!fixture.fence() || !fixture.fence()) throw std::runtime_error("I/O fence timed out");
            } else if (command == "flood") {
                floodRemaining = request.value("count", 100000);
                if (floodRemaining < 1 || floodRemaining > 200000)
                    throw std::invalid_argument("flood count");
                flood.start(1);
            } else if (command == "flood_stop") {
                flood.stop();
                floodRemaining = 0;
            } else if (command == "stop") {
                fixture.server->stop();
            } else if (command == "start") {
                if (!fixture.server->start()) throw std::runtime_error("listener restart failed");
                reply["port"] = fixture.port();
            } else if (command == "status") {
                Json sessions = Json::array();
                const auto current = RecordingServerStopTest::sessions(*fixture.server);
                for (const auto &session : current) {
                    if (std::find(observedSessions.begin(), observedSessions.end(), session) == observedSessions.end())
                        observedSessions.push_back(session);
                    sessions.push_back({{"closing", RecordingServerStopTest::closing(*session)},
                        {"close_posted", RecordingServerStopTest::closePosted(*session)},
                        {"pending_bytes", RecordingServerStopTest::pendingWriteBytes(*session)},
                        {"peak_bytes", RecordingServerStopTest::peakWriteBytes(*session)},
                        {"peak_events", RecordingServerStopTest::peakModelEvents(*session)}});
                }
                reply["sessions"] = sessions;
                reply["observed_peak_bytes"] = [&] {
                    size_t peak = 0;
                    for (const auto &session : observedSessions)
                        peak = std::max(peak, RecordingServerStopTest::peakWriteBytes(*session));
                    return peak;
                }();
                reply["flood_remaining"] = floodRemaining;
                reply["history_entered"] = historyEntered.load();
                reply["trade_history_busy"] = RecordingServerStopTest::tradeHistoryBusy(*fixture.server);
                reply["flow_replay_busy"] = RecordingServerStopTest::flowReplayBusy(*fixture.server);
            } else if (command == "quit") {
                app.quit();
            } else {
                throw std::invalid_argument("unknown command");
            }
            output(std::move(reply));
        } catch (const std::exception &e) {
            output({{"ok", false}, {"error", e.what()}});
        }
    });
    const int result = app.exec();
    fixture.server->stop();
    fixture.model->attachFlowStore(nullptr);
    return result;
}
}

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    try {
        if (app.arguments().contains("--self-test")) {
            for (const auto p : forbidden)
                if (safePort(p)) throw std::runtime_error("live port accepted");
            if (!safePort(0) || !safePort(18088))
                throw std::runtime_error("fixture port rejected");
            output({{"isolation_guards", "PASS"}});
            return 0;
        }
        if (app.arguments().contains("--measure"))
            return candle_measurement::run(app, !app.arguments().contains("--without-100"));
        if (app.arguments().contains("--controlled")) return controlled(app);
        CandleFixture fixture(true);
        fixture.start();
        output({{"port", fixture.port()}, {"cert", fixture.config.tls.certFile}});
        std::mt19937 random(42);
        double price = 65000;
        int64_t tick = 0;
        const int64_t epoch = QDateTime::currentMSecsSinceEpoch();
        QTimer timer;
        timer.setTimerType(Qt::PreciseTimer);
        QObject::connect(&timer, &QTimer::timeout, &app, [&] {
            const int64_t now = epoch + tick * 50;
            if (tick % 300 < 260) {
                price += (static_cast<int>(random() % 3) - 1) * .25;
                tradeAt(*fixture.model, now, "BTC-USD", price, .01);
            }
            if (tick % 20 == 0) fixture.model->onFeedWatermark("BTC-USD", now);
            ++tick;
        });
        timer.start(50);
        return app.exec();
    } catch (const std::exception &e) {
        std::cerr << "candle fixture failed: " << e.what() << '\n';
        return 1;
    }
}
