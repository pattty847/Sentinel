#include "CandleWireFixture.hpp"
#include <iostream>
#include "CandleWireMeasurement.hpp"
#include "roller/fixtures/FlowJournal.hpp"
#include "roller/Grid.hpp"
#include "servermodel/FlowChunkStore.hpp"
#include "servermodel/Hmc2Store.hpp"
#include <QSocketNotifier>
#include <QTimer>
#include <filesystem>
#include <fstream>
#include <random>

namespace {
constexpr int forbidden[] = {8080, 8090, 8091, 17100, 17190};
bool safePort(int p) {
    return p == 0 || (p > 1024 && p < 65536 &&
        std::find(std::begin(forbidden), std::end(forbidden), p) == std::end(forbidden));
}
void output(Json j) { std::cout << j.dump() << std::endl; }
bool contained(const std::filesystem::path &root, const std::filesystem::path &path) {
    return path == root || path.string().starts_with(root.string() + "/");
}
// The reused certificate directory and each file read from it resolve inside
// the scratch root; a symlinked file is refused even when its target is inside.
void checkReusedTls(const std::filesystem::path &root, const std::filesystem::path &dir) {
    if (!contained(root, std::filesystem::canonical(dir)))
        throw std::invalid_argument("certificate outside scratch root");
    for (const auto *name : {"fixture.crt", "fixture.key"}) {
        const auto file = dir / name;
        if (std::filesystem::is_symlink(file) || !std::filesystem::is_regular_file(file) ||
            !contained(root, std::filesystem::canonical(file)))
            throw std::invalid_argument(std::string("unsafe reused certificate file: ") + name);
    }
}
// HMC2 minute in the year-2000 window (long sealed against the wall clock).
recording::Hmc2Record minuteRecord(int minute, const std::string &layer, uint32_t observed = 60000) {
    recording::Hmc2Record r;
    r.header = {"BTC-USD", layer, 60000, 100., 100, {}, 1};
    r.bucketStartMs = recording::kHmc2MinMs + int64_t(minute) * 60000;
    r.observedMs = observed;
    r.flags = observed < 60000 ? recording::kPartial : 0;
    r.bidRowLo = r.askRowLo = 100;
    r.bidRowHi = r.askRowHi = 105;
    r.entries = {{101, false, recording::encodeSize(2. + minute / 100.), 0, observed},
                 {104, true, recording::encodeSize(3. + minute / 100.), 0, observed}};
    return r;
}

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
        checkReusedTls(root, reuse.toStdString());
    }
    CandleFixture fixture(true, static_cast<unsigned short>(port), {300000}, reuse,
                          QString::fromStdString(root.string()), static_cast<unsigned short>(rest),
                          [](const std::filesystem::path &recording) {
                              recording::Hmc2Store store(recording);
                              for (int minute = 0; minute < 3; ++minute)
                                  for (const auto *layer : {"deep", "near"}) store.append(minuteRecord(minute, layer));
                          });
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
    // Sealed flow chunks over the same synthetic journal (production store).
    recording::FlowChunkStore::Options chunkOptions;
    chunkOptions.root = home / "flow-chunks";
    chunkOptions.lowerPriority = false;
    chunkOptions.rules.sealWindowMs = 15000;
    recording::FlowChunkStore chunks(store, chunkOptions);
    if (chunks.runPass().failed) throw std::runtime_error("flow chunk pass failed");
    fixture.server->attachFlowChunks(chunks);
    const Json metadata{{"product_id", "BTC-USD"}, {"quote_increment", "0.01"},
                        {"base_increment", "0.00000001"}};
    fixture.model->onFlowGrid("BTC-USD", flow_fixture::Epoch,
                              sentinel::roller::deriveGrid(metadata, 100000), metadata);
    if (!fixture.server->start()) throw std::runtime_error("listener start failed");
    output({{"ready", true}, {"port", fixture.port()}, {"rest_port", rest},
            {"cert", fixture.config.tls.certFile}, {"root", home.string()}});
    QTimer flood;
    int floodRemaining = 0;
    int64_t floodTime = flow_fixture::Epoch + 100'000, floodStep = 100;
    bool floodWatermark = false; // advance the feed clock too, so flow views publish
    std::vector<std::shared_ptr<Session>> observedSessions;
    QObject::connect(&flood, &QTimer::timeout, &app, [&] {
        for (int i = 0; i < 8 && floodRemaining > 0; ++i, --floodRemaining) {
            tradeAt(*fixture.model, floodTime, "BTC-USD", 100000 + floodRemaining % 3, 0.1);
            floodTime += floodStep;
        }
        if (floodWatermark) fixture.model->onFeedWatermark("BTC-USD", floodTime);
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
                const double price = request.value("price", 100000.0);
                for (int i = 0; i < count; ++i)
                    tradeAt(*fixture.model, start + i * 100, "BTC-USD", price + i % 3, 0.1);
                // In the same event-loop turn: no flow tick can split trades and watermark.
                if (request.contains("watermark_ms"))
                    fixture.model->onFeedWatermark("BTC-USD", request.at("watermark_ms").get<int64_t>());
                reply["count"] = count;
            } else if (command == "raw_publish") {
                if (!fixture.model->recordingLive()) throw std::runtime_error("recording live unavailable");
                auto record = minuteRecord(request.at("minute").get<int>(), request.value("layer", std::string("near")),
                                           request.value("observed_ms", 1000u));
                record.flags |= recording::kProvisional;
                record.committedThroughMs = record.bucketStartMs;
                if (!fixture.model->recordingLive()->publish(std::make_shared<recording::Hmc2Record>(record)))
                    throw std::runtime_error("raw publish refused");
            } else if (command == "queue") {
                const auto session = RecordingServerStopTest::byPeerPort(*fixture.server, request.at("peer_port").get<int>());
                if (!session) throw std::invalid_argument("no session for peer_port");
                reply["queue"] = RecordingServerStopTest::queue(*session);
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
                floodTime = request.value("start_ms", floodTime);
                floodStep = request.value("step_ms", int64_t{100});
                floodWatermark = request.value("watermark", false);
                if (floodStep < 1 || floodStep > 60'000) throw std::invalid_argument("flood step");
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
                    sessions.push_back({{"peer", RecordingServerStopTest::peer(*session)},
                        {"closing", RecordingServerStopTest::closing(*session)},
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
    fixture.server->stop(); // joins chunk workers before the stores go out of scope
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
            QTemporaryDir outside, scratch;
            const std::filesystem::path root = std::filesystem::canonical(scratch.path().toStdString());
            const std::filesystem::path elsewhere = std::filesystem::canonical(outside.path().toStdString());
            const auto tls = root / "tls";
            std::filesystem::create_directory(tls);
            std::ofstream(tls / "fixture.crt") << "crt";
            std::ofstream(elsewhere / "secret.key") << "key";
            auto refused = [&] {
                try { checkReusedTls(root, tls); } catch (const std::invalid_argument &) { return true; }
                return false;
            };
            std::filesystem::create_symlink(elsewhere / "secret.key", tls / "fixture.key");
            if (!refused()) throw std::runtime_error("symlinked key outside scratch accepted");
            std::filesystem::remove(tls / "fixture.key");
            std::ofstream(root / "inside.key") << "key";
            std::filesystem::create_symlink(root / "inside.key", tls / "fixture.key");
            if (!refused()) throw std::runtime_error("symlinked key accepted");
            std::filesystem::remove(tls / "fixture.key");
            std::ofstream(tls / "fixture.key") << "key";
            if (refused()) throw std::runtime_error("regular reused certificate refused");
            try { checkReusedTls(root, elsewhere); throw std::runtime_error("outside directory accepted"); }
            catch (const std::invalid_argument &) {}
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
