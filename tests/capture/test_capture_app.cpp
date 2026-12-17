#include <gtest/gtest.h>
#include "../support/TestPaths.hpp"
#include "capture/CaptureApp.hpp"
#include "capture/RawCapture.hpp"
#include "capture/CaptureSession.hpp"
#include "../marketdata/fixtures/coinbase_messages.hpp"
#include "capture/CaptureVerifier.hpp"
#include "legacy_v2_fixture.hpp"
#include "marketdata/rest/CoinbaseRestClient.hpp"
#include <QCoreApplication>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QProcess>
#include <QLocalSocket>
#include <QProcessEnvironment>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <boost/asio.hpp>
#include <boost/beast.hpp>
#include <boost/beast/ssl.hpp>
#include <openssl/pem.h>
#include <openssl/x509v3.h>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <thread>
#ifndef _WIN32
#include <csignal>
#include <unistd.h>
#include <sys/stat.h>
#endif

using namespace sentinel::capture;
namespace {
void ensureApplication() {
    static int argc = 1;
    static char name[] = "test_capture_app";
    static char* argv[] = {name, nullptr};
    if (!QCoreApplication::instance()) static QCoreApplication app(argc, argv);
}
uint16_t freePort() {
    ensureApplication();
    QTcpServer probe;
    if (!probe.listen(QHostAddress::LocalHost, 0)) return 0;
    return probe.serverPort();
}
std::string scrape(uint16_t port) {
    ensureApplication();
    QTcpSocket client;
    client.connectToHost(QHostAddress::LocalHost, port);
    if (!client.waitForConnected(3000)) return "connect failed: " + client.errorString().toStdString();
    client.write("GET /metrics HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
    QByteArray response;
    QElapsedTimer timer; timer.start();
    while (timer.elapsed() < 3000 && client.state() != QAbstractSocket::UnconnectedState) {
        client.waitForReadyRead(50);
        response += client.readAll();
    }
    response += client.readAll();
    if (!response.startsWith("HTTP/1.1 200 OK\r\n")) return "bad response: " + response.toStdString();
    return response.mid(response.indexOf("\r\n\r\n") + 3).toStdString(); // keep the leading '\n'
}
} // namespace

TEST(CaptureApplication, FloorsLargerThanThePoolRefuseToStart) {
    QTemporaryDir dir(QDir::tempPath() + "/sca-XXXXXX");
    QProcess child;
    auto environment = QProcessEnvironment::systemEnvironment();
    environment.insert("SENTINEL_LOG_DIR", dir.path() + "/logs");
    environment.insert("SENTINEL_LOG_STDERR", "1");
    child.setProcessEnvironment(environment);
    child.start(testpaths::qenv("CAPTURE_APP_FIXTURE"), {"--fanout-socket", dir.path() + "/capture.sock", "--root", dir.path() + "/raw", "--symbols", "BTC-USD,ETH-USD",
        "--queue-mib", "3", "--queue-floor-mib", "2", "--ca-bundle", testpaths::qsource("resources/certs/ca-bundle.crt")});
    ASSERT_TRUE(child.waitForFinished(10000));
    EXPECT_EQ(child.exitCode(), 1);
    EXPECT_TRUE(child.readAllStandardError().contains("--queue-floor-mib x products exceeds --queue-mib"));
    EXPECT_FALSE(QFileInfo::exists(dir.path() + "/raw/BTC-USD")); // refused before any directory or connection
}

TEST(CaptureApplication, SigtermDrainsAndSealsAfterReconnectWithRealConnectionIds) {
#ifdef _WIN32
    GTEST_SKIP() << "POSIX SIGTERM integration test";
#else
    QTemporaryDir dir(QDir::tempPath() + "/sca-XXXXXX");
    ASSERT_TRUE(dir.isValid());
    QProcess child;
    struct Cleanup {
        QProcess& child;
        ~Cleanup() { if (child.state() != QProcess::NotRunning) { child.kill(); child.waitForFinished(5000); } }
    } cleanup{child};
    auto environment = QProcessEnvironment::systemEnvironment();
    environment.insert("SENTINEL_LOG_DIR", dir.path() + "/logs");
    environment.insert("SENTINEL_LOG_FILE", "1");
    environment.insert("SENTINEL_LOG_STDERR", "0");
    child.setProcessEnvironment(environment);
    const auto metricsPort = freePort();
    ASSERT_NE(metricsPort, 0);
    child.start(testpaths::qenv("CAPTURE_APP_FIXTURE"), {"--fanout-socket", dir.path() + "/capture.sock", "--root", dir.path() + "/raw", "--symbol", "BTC-USD",
        "--ca-bundle", testpaths::qsource("resources/certs/ca-bundle.crt"), "--key-file", dir.path() + "/absent-key.json",
        "--block-ms", "60000", // SIGTERM must flush the unfinished block
        "--metrics-port", QString::number(metricsPort)});
    ASSERT_TRUE(child.waitForStarted(5000)) << child.errorString().toStdString();
    QByteArray output;
    QElapsedTimer deadline; deadline.start();
    while (!output.contains("FIXTURE_READY\n") && deadline.elapsed() < 35000 && child.state() != QProcess::NotRunning) {
        child.waitForReadyRead(100);
        output += child.readAllStandardOutput();
    }
    ASSERT_TRUE(output.contains("FIXTURE_READY\n")) << child.readAllStandardError().toStdString();
    EXPECT_FALSE(output.contains("FIXTURE_EARLY_FRAME\n"));
    // The running capture serves its own /metrics on 127.0.0.1 (slice 2 scrape target).
    const auto metrics = scrape(metricsPort);
    EXPECT_NE(metrics.find("\nsentinel_capture_feed_up{product=\"BTC-USD\"} 1\n"), std::string::npos) << metrics;
    EXPECT_NE(metrics.find("\nsentinel_capture_connection{product=\"BTC-USD\"} 2\n"), std::string::npos) << metrics;
    EXPECT_NE(metrics.find("\nsentinel_capture_feed_down_seconds{product=\"BTC-USD\"} 0\n"), std::string::npos) << metrics;
    EXPECT_NE(metrics.find("\nsentinel_capture_queue_pool_bytes 536870912\n"), std::string::npos) << metrics; // 512 MiB default
    EXPECT_NE(metrics.find("\nsentinel_capture_queue_floor_bytes 2097152\n"), std::string::npos) << metrics;
    EXPECT_NE(metrics.find("\nsentinel_capture_stored_frames_total{product=\"BTC-USD\"} "), std::string::npos) << metrics;
    // Live sequence outcomes: every connection started at its snapshot.
    EXPECT_NE(metrics.find("\nsentinel_capture_unanchored_starts_total{product=\"BTC-USD\"} 0\n"), std::string::npos) << metrics;
    EXPECT_NE(metrics.find("\nsentinel_capture_unanchored_kept_total{product=\"BTC-USD\"} 0\n"), std::string::npos) << metrics;
    EXPECT_NE(metrics.find("\nsentinel_capture_baseline_starts_total{product=\"BTC-USD\"} 0\n"), std::string::npos) << metrics;
    for (const auto* reason : {"missing", "malformed", "out_of_domain", "gap", "duplicate", "regression"})
        EXPECT_NE(metrics.find(std::string("\nsentinel_capture_sequence_rejects_total{product=\"BTC-USD\",reason=\"") + reason + "\"} 0\n"),
                  std::string::npos) << metrics;
    EXPECT_NE(metrics.find("\nprocess_resident_memory_bytes "), std::string::npos) << metrics;
    QLocalSocket fanout; fanout.connectToServer(dir.path() + "/capture.sock");
    ASSERT_TRUE(fanout.waitForConnected(3000));
    fanout.write("{\"type\":\"hello\",\"version\":1,\"product\":\"BTC-USD\"}\n");
    fanout.waitForBytesWritten(1000);
    ASSERT_TRUE(fanout.waitForReadyRead(3000));
    EXPECT_NE(scrape(metricsPort).find("sentinel_fanout_clients 1\n"), std::string::npos);
    ASSERT_EQ(::kill(static_cast<pid_t>(child.processId()), SIGTERM), 0);
    ASSERT_TRUE(child.waitForFinished(5000));
    ASSERT_EQ(child.exitStatus(), QProcess::NormalExit) << child.readAllStandardError().toStdString();
    ASSERT_EQ(child.exitCode(), 0) << child.readAllStandardError().toStdString();

    const auto report = verify(dir.path() + "/raw/BTC-USD");
    ASSERT_TRUE(report.ok) << report.json.dump(2);
    EXPECT_EQ(report.json["connections"], 2);
    EXPECT_EQ(report.json["reconnects"], 1);
    EXPECT_EQ(report.json["capture_stops"], 1);
    EXPECT_EQ(report.json["explicit_capture_gaps"], 0);
    EXPECT_EQ(report.json["snapshots"], 2);
    EXPECT_EQ(report.json["empty_connections"], 0);
    EXPECT_EQ(report.json["unanchored_starts"], 0);
    std::set<uint64_t> frameConnections;
    uint64_t currentConnection = 0;
    int stopMarkers = 0;
    QDirIterator files(dir.path() + "/raw", {"*.rawl2"}, QDir::Files, QDirIterator::Subdirectories);
    std::map<uint64_t, QString> segments;
    while (files.hasNext()) {
        const auto path = files.next();
        segments.emplace(readHeader(path).at("segment").get<uint64_t>(), path);
    }
    for (const auto& [ordinal, path] : segments) {
        const auto result = scan(path, [&](const Record& record) {
            if (record.kind == Kind::TransportUp) EXPECT_EQ(record.connection, ++currentConnection);
            if (record.kind == Kind::Frame) {
                EXPECT_EQ(record.connection, currentConnection); // up was persisted first
                frameConnections.insert(record.connection);
                const auto json = nlohmann::json::parse(record.payload);
                if (json["channel"] == "l2_data") {
                    EXPECT_TRUE(record.payload.starts_with(" \n"));
                    EXPECT_TRUE(record.payload.ends_with('\t')); // exact pre-parse text
                }
            }
            if (record.kind == Kind::CaptureStopped) {
                ++stopMarkers;
                EXPECT_EQ(record.connection, 2);
                EXPECT_EQ(nlohmann::json::parse(record.payload)["reason"], "signal=15");
            }
        });
        EXPECT_TRUE(result.indexed); EXPECT_FALSE(result.tornTail);
    }
    EXPECT_EQ(frameConnections, (std::set<uint64_t>{1, 2}));
    EXPECT_EQ(stopMarkers, 1);
    QFile log(dir.path() + "/logs/sentinel-capture-latest.log");
    ASSERT_TRUE(log.open(QIODevice::ReadOnly));
    EXPECT_TRUE(log.readAll().contains("Capture closed: reason=signal=15"));
#endif
}

TEST(CaptureApplication, SeveralCliFormsUseSevenConnectionsAndVerifyIndependentLiveRuns) {
#ifdef _WIN32
    GTEST_SKIP() << "POSIX SIGTERM integration test";
#else
    const QStringList symbols{"BTC-USD", "ETH-USD", "SOL-USD", "FARTCOIN-USD", "PEPE-USD", "DOGE-USD", "AVAX-USD"};
    QStringList repeated;
    for (const auto& symbol : symbols) repeated << "--symbol" << symbol;
    const std::vector<QStringList> forms{repeated, {"--symbols", symbols.join(',')},
        {"--symbol", "BTC-USD", "--symbols", symbols.join(',')}}; // duplicate is subscribed only once
    for (const auto& form : forms) {
        QTemporaryDir dir(QDir::tempPath() + "/sca-XXXXXX");
        QProcess child;
        struct Cleanup {
            QProcess& child;
            ~Cleanup() { if (child.state() != QProcess::NotRunning) { child.kill(); child.waitForFinished(5000); } }
        } cleanup{child};
        auto environment = QProcessEnvironment::systemEnvironment();
        environment.insert("SENTINEL_LOG_DIR", dir.path() + "/logs");
        environment.insert("SENTINEL_LOG_STDERR", "0");
        child.setProcessEnvironment(environment);
        auto args = form;
        args << "--fanout-socket" << dir.path() + "/capture.sock" << "--root" << dir.path() + "/raw" << "--ca-bundle" << testpaths::qsource("resources/certs/ca-bundle.crt")
             << "--key-file" << dir.path() + "/absent.json" << "--block-ms" << "1" << "--fsync-blocks" << "0";
        child.start(testpaths::qenv("CAPTURE_APP_FIXTURE"), args);
        ASSERT_TRUE(child.waitForStarted(5000));
        QByteArray output;
        QElapsedTimer deadline; deadline.start();
        while (!output.contains("FIXTURE_READY\n") && deadline.elapsed() < 35000 && child.state() != QProcess::NotRunning) {
            child.waitForReadyRead(100); output += child.readAllStandardOutput();
        }
        ASSERT_TRUE(output.contains("FIXTURE_READY\n")) << child.readAllStandardError().toStdString();
        EXPECT_FALSE(output.contains("FIXTURE_EARLY_FRAME\n"));
        EXPECT_EQ(output.count("FIXTURE_ENGINE\n"), 7);
        const auto lineStart = output.indexOf("FIXTURE_SENDS ") + 14;
        const auto lineEnd = output.indexOf('\n', lineStart);
        const auto sends = nlohmann::json::parse(output.mid(lineStart, lineEnd - lineStart).toStdString());
        ASSERT_EQ(sends.size(), 6); // three channels, two connection lifetimes, same transport
        std::set<std::string> expected;
        for (const auto& symbol : symbols) expected.insert(symbol.toStdString());
        std::map<std::string, int> channels;
        for (const auto& bytes : sends) {
            const auto message = nlohmann::json::parse(bytes.get<std::string>());
            EXPECT_EQ(message["type"], "subscribe");
            const auto channel = message["channel"].get<std::string>();
            ++channels[channel];
            if (channel == "heartbeats") EXPECT_FALSE(message.contains("product_ids"));
            else {
                EXPECT_EQ(message["product_ids"].size(), 1u);
                EXPECT_TRUE(expected.contains(message["product_ids"][0].get<std::string>()));
            }
        }
        EXPECT_EQ(channels, (std::map<std::string, int>{{"heartbeats", 2}, {"level2", 2}, {"market_trades", 2}}));
        // An open run is enough for live verification; a quiet product need
        // not have a sealed/indexed data block yet.
        QElapsedTimer flushDeadline; flushDeadline.start();
        const auto sevenOpen = [](const auto& report) {
            return report.ok && report.json.contains("totals") &&
                report.json["totals"]["open_runs"] == 7 && report.json["products"].size() == 7;
        };
        auto live = verify(dir.path() + "/raw");
        while (flushDeadline.elapsed() < 30000 && !sevenOpen(live)) {
            child.waitForReadyRead(100);
            live = verify(dir.path() + "/raw");
        }
        ASSERT_TRUE(sevenOpen(live))
            << "seven independent open runs were not visible within 30 s: " << live.json.dump(2);
        EXPECT_TRUE(live.ok) << live.json.dump(2);
        EXPECT_EQ(live.json["complete"], false); EXPECT_EQ(live.json["totals"]["open_runs"], 7);
        EXPECT_EQ(live.json["totals"]["incomplete_runs"], 7);
        EXPECT_EQ(live.json["totals"]["closed_runs"], 0);
        EXPECT_EQ(live.json["routing_checks_deferred"], 0);
        EXPECT_EQ(live.json["products"].size(), 7);
        QProcess liveVerifier;
        liveVerifier.setProcessEnvironment(environment);
        liveVerifier.start(testpaths::qenv("CAPTURE_APP_FIXTURE"), {"--verify", dir.path() + "/raw"});
        ASSERT_TRUE(liveVerifier.waitForFinished(10000));
        EXPECT_EQ(liveVerifier.exitCode(), 3) << liveVerifier.readAllStandardError().toStdString();
        ASSERT_EQ(::kill(static_cast<pid_t>(child.processId()), SIGTERM), 0);
        ASSERT_TRUE(child.waitForFinished(5000));
        ASSERT_EQ(child.exitCode(), 0) << child.readAllStandardError().toStdString();
        const auto report = verify(dir.path() + "/raw");
        EXPECT_TRUE(report.ok) << report.json.dump(2);
        EXPECT_EQ(report.json["totals"]["connections"], 14);
        EXPECT_EQ(report.json["totals"]["snapshots"], 14);
        EXPECT_EQ(report.json["routing_checks_deferred"], 0);
        for (const auto& product : report.json["products"]) {
            EXPECT_EQ(product["snapshots"], 2);
            EXPECT_EQ(product["sequence_gaps"], 0);
            EXPECT_EQ(product["unanchored_l2_events"], 0);
        }
        QProcess verifier;
        verifier.setProcessEnvironment(environment);
        verifier.start(testpaths::qenv("CAPTURE_APP_FIXTURE"), {"--verify", dir.path() + "/raw"});
        ASSERT_TRUE(verifier.waitForFinished(5000));
        EXPECT_EQ(verifier.exitCode(), 0);
        EXPECT_EQ(nlohmann::json::parse(verifier.readAllStandardOutput().toStdString())["totals"]["snapshots"], 14);
    }
#endif
}

TEST(CaptureApplication, UnevenReconnectsFailedAttemptAndAuditsVerifyAlongsideLegacyV2Run) {
#ifdef _WIN32
    GTEST_SKIP() << "POSIX SIGTERM integration test";
#else
    QTemporaryDir dir(QDir::tempPath() + "/sca-XXXXXX");
    QProcess child;
    struct Cleanup { QProcess& p; ~Cleanup() { if (p.state() != QProcess::NotRunning) { p.kill(); p.waitForFinished(5000); } } } cleanup{child};
    auto environment = QProcessEnvironment::systemEnvironment();
    environment.insert("SENTINEL_LOG_DIR", dir.path() + "/logs");
    environment.insert("SENTINEL_FIXTURE_UNEVEN", "1");
    child.setProcessEnvironment(environment);
    const auto root = dir.path() + "/raw";
    child.start(testpaths::qenv("CAPTURE_APP_FIXTURE"), {"--fanout-socket", dir.path() + "/capture.sock", "--root", root, "--symbols", "BTC-USD,ETH-USD",
        "--ca-bundle", testpaths::qsource("resources/certs/ca-bundle.crt"), "--key-file", dir.path() + "/absent.json"});
    ASSERT_TRUE(child.waitForStarted(5000));
    QByteArray output;
    QElapsedTimer deadline; deadline.start();
    while (!output.contains("FIXTURE_READY\n") && deadline.elapsed() < 15000 && child.state() != QProcess::NotRunning) {
        child.waitForReadyRead(100); output += child.readAllStandardOutput();
    }
    ASSERT_TRUE(output.contains("FIXTURE_READY\n")) << child.readAllStandardError().toStdString();
    ASSERT_EQ(::kill(static_cast<pid_t>(child.processId()), SIGTERM), 0);
    ASSERT_TRUE(child.waitForFinished(5000)); ASSERT_EQ(child.exitCode(), 0);
    auto verifyCli = [&] {
        QProcess verifier; verifier.setProcessEnvironment(environment);
        verifier.start(testpaths::qenv("CAPTURE_APP_FIXTURE"), {"--verify", root});
        EXPECT_TRUE(verifier.waitForFinished(5000));
        EXPECT_EQ(verifier.exitCode(), 0) << verifier.readAllStandardError().toStdString();
    };
    verifyCli(); // CLI must accept successful IDs after failed attempt 2
    const auto btc = verify(root + "/BTC-USD"), eth = verify(root + "/ETH-USD");
    ASSERT_TRUE(btc.ok) << btc.json.dump(2); ASSERT_TRUE(eth.ok) << eth.json.dump(2);
    EXPECT_EQ(btc.json["connections"], 2); EXPECT_EQ(btc.json["reconnects"], 1);
    EXPECT_EQ(eth.json["connections"], 3); EXPECT_EQ(eth.json["reconnects"], 2);
    EXPECT_EQ(btc.json["empty_connections"], 0); EXPECT_EQ(eth.json["empty_connections"], 1);
    EXPECT_EQ(eth.json["snapshots"], 2);
    EXPECT_EQ(btc.json["trades"], 2); EXPECT_EQ(eth.json["trades"], 2);
    EXPECT_EQ(btc.json["reconnect_trade_gaps"], 1); EXPECT_EQ(btc.json["reconnect_missing_trades"], 2);
    EXPECT_EQ(eth.json["reconnect_trade_gaps"], 0); EXPECT_EQ(eth.json["upstream_trade_gaps"], 0);
    verifyCli(); // actual per-product application output, failed attempt 2 between real connections
    QDirIterator v1Files(root, {"*.rawl2"}, QDir::Files, QDirIterator::Subdirectories);
    while (v1Files.hasNext()) EXPECT_EQ(readHeader(v1Files.next())["format_version"], 1);

    // Existing v2 layout with both products on one historical connection.
    std::vector<ProductCapture> products;
    for (const auto* symbol : {"BTC-USD", "ETH-USD"}) {
        WriterConfig config; config.root = root; config.symbol = symbol;
        products.push_back({config, {{"product_metadata", {{"product_id", symbol},
            {"quote_increment", "0.01"}, {"base_increment", "0.00000001"}}}}});
    }
    // Written by the test-only v2 writer: production writes v1 only.
    std::vector<Record> legacy{{Kind::CaptureStarted, Stamp::now(), 0, "{}"}, {Kind::TransportUp, Stamp::now(), 1, "{}"}};
    uint64_t sequence = 0;
    for (const auto* symbol : {"BTC-USD", "ETH-USD"}) {
        auto snapshot = fixtures::coinbaseL2Snapshot(symbol, {{100, 1}}, {{101, 2}});
        snapshot["sequence_num"] = sequence++;
        legacy.push_back({Kind::Frame, Stamp::now(), 1, snapshot.dump()});
    }
    legacy.push_back({Kind::CaptureStopped, Stamp::now(), 1, R"({"reason":"session closed"})"});
    ASSERT_NO_THROW(writeLegacyV2(std::move(products), legacy));
    const auto mixed = verify(root); EXPECT_TRUE(mixed.ok) << mixed.json.dump(2);
    EXPECT_TRUE(mixed.json["complete"]); EXPECT_EQ(mixed.json["products"].size(), 2u);
    std::set<int> versions;
    QDirIterator allFiles(root, {"*.rawl2"}, QDir::Files, QDirIterator::Subdirectories);
    while (allFiles.hasNext()) versions.insert(readHeader(allFiles.next())["format_version"].get<int>());
    EXPECT_EQ(versions, (std::set<int>{1, 2}));
    verifyCli();
#endif
}

TEST(CaptureApplication, FanoutResnapshotReachesOnlyRequestedEngine) {
#ifdef _WIN32
    GTEST_SKIP() << "Unix fanout";
#else
    QTemporaryDir dir(QDir::tempPath() + "/sca-XXXXXX");
    QProcess child;
    struct Cleanup { QProcess& p; ~Cleanup() { if (p.state() != QProcess::NotRunning) { p.kill(); p.waitForFinished(5000); } } } cleanup{child};
    auto environment = QProcessEnvironment::systemEnvironment();
    environment.insert("SENTINEL_LOG_DIR", dir.path() + "/logs");
    child.setProcessEnvironment(environment);
    const auto port = freePort();
    child.start(testpaths::qenv("CAPTURE_APP_FIXTURE"), {"--fanout-socket", dir.path()+"/capture.sock", "--root", dir.path()+"/raw",
        "--symbols", "BTC-USD,ETH-USD", "--ca-bundle", testpaths::qsource("resources/certs/ca-bundle.crt"), "--metrics-port", QString::number(port)});
    ASSERT_TRUE(child.waitForStarted(5000));
    QByteArray output; QElapsedTimer deadline; deadline.start();
    while (!output.contains("FIXTURE_READY\n") && deadline.elapsed() < 20000 && child.state()!=QProcess::NotRunning) {
        child.waitForReadyRead(50); output += child.readAllStandardOutput();
    }
    ASSERT_TRUE(output.contains("FIXTURE_READY\n")) << child.readAllStandardError().toStdString();
    QLocalSocket socket; socket.connectToServer(dir.path()+"/capture.sock"); ASSERT_TRUE(socket.waitForConnected(3000));
    socket.write("{\"type\":\"hello\",\"version\":1,\"product\":\"BTC-USD\"}\n{\"type\":\"resnapshot\",\"product\":\"BTC-USD\"}\n");
    socket.waitForBytesWritten(1000);
    deadline.restart(); std::string text;
    do { text=scrape(port); if(text.find("sentinel_capture_connection{product=\"BTC-USD\"} 3\n")!=std::string::npos) break;
        child.waitForReadyRead(50); } while(deadline.elapsed()<5000);
    EXPECT_NE(text.find("sentinel_capture_connection{product=\"BTC-USD\"} 3\n"),std::string::npos) << text;
    EXPECT_NE(text.find("sentinel_capture_connection{product=\"ETH-USD\"} 2\n"),std::string::npos) << text;
    ASSERT_EQ(::kill(static_cast<pid_t>(child.processId()),SIGTERM),0); ASSERT_TRUE(child.waitForFinished(5000)); EXPECT_EQ(child.exitCode(),0);
    bool resync=false; QDirIterator files(dir.path()+"/raw/BTC-USD",{"*.rawl2"},QDir::Files,QDirIterator::Subdirectories);
    while(files.hasNext()) scan(files.next(),[&](const Record& r){ if(r.kind==Kind::ResyncRequested) resync=true; });
    EXPECT_TRUE(resync);
#endif
}

TEST(CaptureApplication, FanoutUnavailableKeepsJournalingAndRecovers) {
#ifdef _WIN32
    GTEST_SKIP() << "Unix fanout";
#else
    QTemporaryDir dir(QDir::tempPath()+"/sca-XXXXXX");
    ASSERT_TRUE(QDir().mkdir(dir.path()+"/socket"));
    ASSERT_EQ(::chmod((dir.path()+"/socket").toStdString().c_str(),0755),0);
    QProcess child;
    struct Cleanup { QProcess& p; ~Cleanup(){if(p.state()!=QProcess::NotRunning){p.kill();p.waitForFinished(5000);}} } cleanup{child};
    auto environment=QProcessEnvironment::systemEnvironment();
    environment.insert("SENTINEL_LOG_DIR",dir.path()+"/logs"); environment.insert("SENTINEL_LOG_STDERR","1");
    child.setProcessEnvironment(environment);
    const auto port=freePort();
    child.start(testpaths::qenv("CAPTURE_APP_FIXTURE"),{"--fanout-socket",dir.path()+"/socket/capture.sock","--root",dir.path()+"/raw",
        "--symbols","BTC-USD,ETH-USD","--ca-bundle",testpaths::qsource("resources/certs/ca-bundle.crt"),"--metrics-port",QString::number(port)});
    ASSERT_TRUE(child.waitForStarted(5000));
    QByteArray output; QElapsedTimer deadline; deadline.start();
    while(!output.contains("FIXTURE_READY\n") && deadline.elapsed()<20000 && child.state()!=QProcess::NotRunning) {
        child.waitForReadyRead(50); output+=child.readAllStandardOutput();
    }
    ASSERT_TRUE(output.contains("FIXTURE_READY\n")) << child.readAllStandardError().toStdString();
    EXPECT_NE(scrape(port).find("sentinel_fanout_running 0\n"),std::string::npos);
    EXPECT_TRUE(child.readAllStandardError().contains("Capture fanout unavailable; journal continues:"));
    // Inspect completed blocks while capture is still running and the socket is down.
    for(const auto* product:{"BTC-USD","ETH-USD"}) {
        size_t frames=0; QDirIterator files(dir.path()+"/raw/"+product,{"*.rawl2"},QDir::Files,QDirIterator::Subdirectories);
        while(files.hasNext()) scan(files.next(),[&](const Record& r){if(r.kind==Kind::Frame)++frames;});
        EXPECT_GT(frames,0) << product;
    }
    ASSERT_EQ(::chmod((dir.path()+"/socket").toStdString().c_str(),0700),0);
    deadline.restart(); std::string metrics;
    do { metrics=scrape(port); if(metrics.find("sentinel_fanout_running 1\n")!=std::string::npos) break;
        child.waitForReadyRead(100); } while(deadline.elapsed()<35000 && child.state()!=QProcess::NotRunning);
    ASSERT_NE(metrics.find("sentinel_fanout_running 1\n"),std::string::npos) << metrics;
    QLocalSocket socket; socket.connectToServer(dir.path()+"/socket/capture.sock"); ASSERT_TRUE(socket.waitForConnected(3000));
    socket.write("{\"type\":\"hello\",\"version\":1,\"product\":\"BTC-USD\"}\n");socket.waitForBytesWritten(1000);
    EXPECT_TRUE(socket.waitForReadyRead(3000));
    ASSERT_EQ(::kill(static_cast<pid_t>(child.processId()),SIGTERM),0);
    ASSERT_TRUE(child.waitForFinished(5000)); EXPECT_EQ(child.exitCode(),0);
    for(const auto* product:{"BTC-USD","ETH-USD"}) {auto report=verify(dir.path()+"/raw/"+product); EXPECT_TRUE(report.ok)<<report.json.dump();}
#endif
}

namespace {
// Runs the fixture with SENTINEL_FIXTURE_OFFLINE set; the log goes to stderr.
struct OfflineCapture {
    QTemporaryDir dir{QDir::tempPath() + "/sca-XXXXXX"};
    QProcess child;
    QByteArray output, log;
    explicit OfflineCapture(const QString& mode) {
        auto environment = QProcessEnvironment::systemEnvironment();
        environment.insert("SENTINEL_LOG_DIR", dir.path() + "/logs");
        environment.insert("SENTINEL_LOG_STDERR", "1");
        environment.insert("SENTINEL_FIXTURE_OFFLINE", mode);
        child.setProcessEnvironment(environment);
        child.start(testpaths::qenv("CAPTURE_APP_FIXTURE"), {"--fanout-socket", dir.path() + "/capture.sock",
            "--root", dir.path() + "/raw", "--symbol", "BTC-USD", "--ca-bundle", testpaths::qsource("resources/certs/ca-bundle.crt")});
    }
    ~OfflineCapture() { if (child.state() != QProcess::NotRunning) { child.kill(); child.waitForFinished(5000); } }
    // Reads both streams until `text` appears in stdout or the log, or the child exits.
    bool waitFor(const QByteArray& text, int ms) {
        QElapsedTimer deadline; deadline.start();
        while (!output.contains(text) && !log.contains(text) && deadline.elapsed() < ms && child.state() != QProcess::NotRunning) {
            child.waitForReadyRead(20);
            drain();
        }
        drain();
        return output.contains(text) || log.contains(text);
    }
    void drain() { output += child.readAllStandardOutput(); log += child.readAllStandardError(); }
    // Segments and product locks left under the root.
    QStringList files() const {
        QStringList found;
        for (QDirIterator it(dir.path() + "/raw", {"*.rawl2", ".capture.lock"}, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories); it.hasNext();)
            found << it.next();
        return found;
    }
};
} // namespace

// Power cut 2026-12-15: launchd started capture before DNS was up and each exit
// cost a 30 s restart. Transient failures now wait in process on the injected
// clock (65 failures = 130 virtual seconds, no real sleep).
TEST(CaptureApplication, TransientMetadataFailuresWaitForTheNetworkThenStart) {
#ifdef _WIN32
    GTEST_SKIP() << "POSIX SIGTERM integration test";
#else
    OfflineCapture capture("65");
    ASSERT_TRUE(capture.waitFor("FIXTURE_READY\n", 35000)) << capture.log.toStdString();
    EXPECT_EQ(capture.output.count("FIXTURE_OFFLINE_SEGMENTS "), 65);
    EXPECT_EQ(capture.output.count("FIXTURE_OFFLINE_SEGMENTS 0\n"), 65) << "a segment opened before metadata";
    EXPECT_LT(capture.output.indexOf("FIXTURE_OFFLINE_SEGMENTS"), capture.output.indexOf("FIXTURE_ENGINE"));
    // One line at the first failure, then at most one a minute, then one on success.
    EXPECT_EQ(capture.log.count("Capture waiting for the network: product=BTC-USD waitedMs=0 retryMs=2000 error="), 1) << capture.log.toStdString();
    EXPECT_EQ(capture.log.count("Capture still waiting for the network: product=BTC-USD waitedMs=60000 "), 1) << capture.log.toStdString();
    EXPECT_EQ(capture.log.count("Capture still waiting for the network: product=BTC-USD waitedMs=120000 "), 1) << capture.log.toStdString();
    EXPECT_EQ(capture.log.count("waiting for the network"), 3);
    EXPECT_EQ(capture.log.count("Capture network is up: product=BTC-USD waitedMs=130000\n"), 1) << capture.log.toStdString();
    ASSERT_EQ(::kill(static_cast<pid_t>(capture.child.processId()), SIGTERM), 0);
    ASSERT_TRUE(capture.child.waitForFinished(5000));
    EXPECT_EQ(capture.child.exitCode(), 0);
    const auto report = verify(capture.dir.path() + "/raw/BTC-USD");
    EXPECT_TRUE(report.ok) << report.json.dump(2);
#endif
}

TEST(CaptureApplication, PermanentMetadataFailureStillExitsAtOnce) {
    OfflineCapture capture("permanent");
    ASSERT_TRUE(capture.child.waitForFinished(10000));
    capture.drain();
    EXPECT_EQ(capture.child.exitCode(), 1);
    EXPECT_EQ(capture.output.count("FIXTURE_OFFLINE_SEGMENTS 0\n"), 1); // one attempt, no retry
    EXPECT_TRUE(capture.log.contains("product metadata fetch failed (no connection opened): BTC-USD: HTTP 404 Not Found"))
        << capture.log.toStdString();
    EXPECT_FALSE(capture.log.contains("waiting for the network"));
    EXPECT_FALSE(capture.output.contains("FIXTURE_ENGINE"));
    EXPECT_EQ(capture.files(), QStringList());
}

// Five real REST failures (refused local port) through capture's own fetch: the
// log holds capture's throttled lines only, never one REST warning per retry.
TEST(CaptureApplication, RealRestFailuresLogOnlyCapturesThrottledWaitLines) {
#ifdef _WIN32
    GTEST_SKIP() << "POSIX SIGTERM integration test";
#else
    OfflineCapture capture("refused:5");
    ASSERT_TRUE(capture.waitFor("FIXTURE_READY\n", 35000)) << capture.log.toStdString();
    EXPECT_EQ(capture.output.count("FIXTURE_OFFLINE_SEGMENTS 0\n"), 5);
    EXPECT_EQ(capture.log.count("Capture waiting for the network: product=BTC-USD waitedMs=0 retryMs=2000 error=\"connect: "), 1)
        << capture.log.toStdString();
    EXPECT_EQ(capture.log.count("waiting for the network"), 1);
    EXPECT_EQ(capture.log.count("REST product metadata failed"), 0) << capture.log.toStdString();
    EXPECT_EQ(capture.log.count("Capture network is up: product=BTC-USD waitedMs=10000\n"), 1) << capture.log.toStdString();
    ASSERT_EQ(::kill(static_cast<pid_t>(capture.child.processId()), SIGTERM), 0);
    ASSERT_TRUE(capture.child.waitForFinished(5000));
    EXPECT_EQ(capture.child.exitCode(), 0);
#endif
}

// A fetch in flight is not interrupted, but a stop that arrived during it wins:
// the permanent failure it then returns must not turn the stop into exit 1.
TEST(CaptureApplication, StopDuringAFetchWinsOverAPermanentResult) {
    OfflineCapture capture("stop-permanent");
    ASSERT_TRUE(capture.child.waitForFinished(10000));
    capture.drain();
    EXPECT_EQ(capture.child.exitStatus(), QProcess::NormalExit);
    EXPECT_EQ(capture.child.exitCode(), 0) << capture.log.toStdString();
    EXPECT_EQ(capture.output.count("FIXTURE_OFFLINE_SEGMENTS 0\n"), 1);
    EXPECT_TRUE(capture.log.contains("Capture stopped while waiting for the network: signal=15 product=BTC-USD"))
        << capture.log.toStdString();
    EXPECT_FALSE(capture.log.contains("product metadata fetch failed"));
    EXPECT_FALSE(capture.output.contains("FIXTURE_ENGINE"));
    EXPECT_EQ(capture.files(), QStringList());
}

// The default pause runs here (real 2 s retry): SIGTERM must end it promptly.
TEST(CaptureApplication, StopDuringTheNetworkWaitExitsCleanlyWithNothingOpened) {
#ifdef _WIN32
    GTEST_SKIP() << "POSIX SIGTERM integration test";
#else
    OfflineCapture capture("forever");
    ASSERT_TRUE(capture.waitFor("Capture waiting for the network", 10000)) << capture.log.toStdString();
    QElapsedTimer stop; stop.start();
    ASSERT_EQ(::kill(static_cast<pid_t>(capture.child.processId()), SIGTERM), 0);
    ASSERT_TRUE(capture.child.waitForFinished(5000));
    const auto elapsed = stop.elapsed();
    capture.drain();
    EXPECT_EQ(capture.child.exitStatus(), QProcess::NormalExit);
    EXPECT_EQ(capture.child.exitCode(), 0) << capture.log.toStdString();
    EXPECT_LT(elapsed, 1000) << "the 2 s retry pause ignored SIGTERM";
    EXPECT_TRUE(capture.log.contains("Capture stopped while waiting for the network: signal=15 product=BTC-USD"));
    EXPECT_FALSE(capture.output.contains("FIXTURE_ENGINE"));
    EXPECT_EQ(capture.files(), QStringList());
#endif
}

namespace {
namespace net = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
using tcp = net::ip::tcp;
// Local TLS peer: one connection, one reply per request in order. Its self-signed
// certificate is the client's only CA, so only the replies (or the stalled
// handshake) decide the metadata result.
struct TlsPeer {
    using Reply = std::pair<unsigned, std::string>;
    net::io_context ioc;
    net::ssl::context tls{net::ssl::context::tls_server};
    tcp::acceptor acceptor{ioc, {net::ip::make_address("127.0.0.1"), 0}};
    std::optional<beast::ssl_stream<beast::tcp_stream>> peer;
    beast::flat_buffer buffer;
    http::request<http::string_body> request;
    std::vector<http::response<http::string_body>> responses;
    std::thread thread;
    std::string caFile, keyFile;
    // status 0 accepts TCP and never answers the TLS handshake.
    TlsPeer(const QString& directory, unsigned status, const std::string& body)
        : TlsPeer(directory, std::vector<Reply>{{status, body}}) {}
    TlsPeer(const QString& directory, const std::vector<Reply>& replies) {
        caFile = directory.toStdString() + "/ca.pem";
        keyFile = directory.toStdString() + "/key.json";
        std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(EVP_EC_gen("P-256"), EVP_PKEY_free);
        std::unique_ptr<X509, decltype(&X509_free)> cert(X509_new(), X509_free);
        std::unique_ptr<X509_NAME, decltype(&X509_NAME_free)> name(X509_NAME_new(), X509_NAME_free);
        X509_set_version(cert.get(), 2);
        ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), 1);
        X509_gmtime_adj(X509_getm_notBefore(cert.get()), -60);
        X509_gmtime_adj(X509_getm_notAfter(cert.get()), 3600);
        X509_set_pubkey(cert.get(), key.get());
        X509_NAME_add_entry_by_txt(name.get(), "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>("localhost"), -1, -1, 0);
        X509_set_subject_name(cert.get(), name.get());
        X509_set_issuer_name(cert.get(), name.get());
        X509V3_CTX context;
        X509V3_set_ctx_nodb(&context);
        X509V3_set_ctx(&context, cert.get(), cert.get(), nullptr, nullptr, 0);
        std::unique_ptr<X509_EXTENSION, decltype(&X509_EXTENSION_free)> san(
            X509V3_EXT_conf_nid(nullptr, &context, NID_subject_alt_name, "IP:127.0.0.1"), X509_EXTENSION_free);
        X509_add_ext(cert.get(), san.get(), -1);
        X509_sign(cert.get(), key.get(), EVP_sha256());
        SSL_CTX_use_certificate(tls.native_handle(), cert.get());
        SSL_CTX_use_PrivateKey(tls.native_handle(), key.get());
        std::unique_ptr<BIO, decltype(&BIO_free)> pem(BIO_new_file(caFile.c_str(), "w"), BIO_free);
        PEM_write_bio_X509(pem.get(), cert.get());
        // The same EC key doubles as a Coinbase API secret for the auth fallback case.
        std::unique_ptr<BIO, decltype(&BIO_free)> secret(BIO_new(BIO_s_mem()), BIO_free);
        PEM_write_bio_PrivateKey(secret.get(), key.get(), nullptr, nullptr, 0, nullptr, nullptr);
        char* secretText = nullptr;
        const auto secretSize = BIO_get_mem_data(secret.get(), &secretText);
        std::ofstream(keyFile) << nlohmann::json{{"key", "organizations/test/apiKeys/test"},
                                                 {"secret", std::string(secretText, size_t(secretSize))}}.dump();
        for (const auto& [status, body] : replies) {
            auto& response = responses.emplace_back(http::status(status ? status : 200), 11);
            response.body() = body;
            response.prepare_payload();
        }
        const auto stall = replies.front().first == 0;
        peer.emplace(ioc, tls);
        acceptor.async_accept(peer->next_layer().socket(), [this, stall](beast::error_code ec) {
            if (ec || stall) return;
            peer->async_handshake(net::ssl::stream_base::server, [this](beast::error_code ec) {
                if (!ec) serve(0);
            });
        });
        thread = std::thread([this] { ioc.run(); });
    }
    void serve(size_t next) {
        if (next == responses.size()) return;
        request = {};
        http::async_read(*peer, buffer, request, [this, next](beast::error_code ec, size_t) {
            if (!ec) http::async_write(*peer, responses[next], [this, next](beast::error_code ec, size_t) {
                if (!ec) serve(next + 1);
            });
        });
    }
    ~TlsPeer() { ioc.stop(); thread.join(); }
    ProductMetadataResult fetch(std::chrono::milliseconds timeout = std::chrono::seconds(2), bool credentials = false) {
        Authenticator auth(credentials ? keyFile : "/nonexistent-sentinel-test-credentials");
        return CoinbaseRestClient(auth, "127.0.0.1", std::to_string(acceptor.local_endpoint().port()), caFile, timeout)
            .fetchProductMetadata("BTC-USD");
    }
};
} // namespace

// The capture retries only what a later attempt can fix; the REST client decides.
TEST(CaptureMetadataClassification, NetworkAndServerFailuresAreTransientRequestAndBodyFailuresPermanent) {
    using namespace std::chrono_literals;
    QTemporaryDir dir(QDir::tempPath() + "/scm-XXXXXX");
    ASSERT_TRUE(dir.isValid());
    const auto product = nlohmann::json{{"product_id", "BTC-USD"}, {"quote_increment", "0.01"}, {"base_increment", "0.00000001"}};
    const auto expect = [&](unsigned status, const std::string& body, bool transient, const char* error) {
        TlsPeer peer(dir.path(), status, body);
        const auto result = peer.fetch(status == 0 ? 250ms : 2s);
        EXPECT_FALSE(result.ok) << status;
        EXPECT_EQ(result.transient, transient) << status << ' ' << result.error;
        EXPECT_NE(result.error.find(error), std::string::npos) << result.error;
    };
    expect(0, {}, true, "deadline");                                     // stalled TLS handshake
    expect(503, "unavailable", true, "HTTP 503");                         // server outage
    expect(404, R"({"error":"NOT_FOUND"})", false, "HTTP 404");          // unknown product
    expect(429, "slow down", false, "HTTP 429");                         // every 4xx is permanent
    expect(200, "<html>portal</html>", false, "parse error");            // malformed body
    auto other = product; other["product_id"] = "ETH-USD";
    expect(200, other.dump(), false, "product_id mismatch");             // schema-invalid
    {
        TlsPeer peer(dir.path(), 200, product.dump());
        const auto result = peer.fetch();
        EXPECT_TRUE(result.ok) << result.error;
        EXPECT_FALSE(result.transient);
    }
    Authenticator auth("/nonexistent-sentinel-test-credentials");
    net::io_context ioc;
    tcp::acceptor closed(ioc, {net::ip::make_address("127.0.0.1"), 0});
    const auto port = std::to_string(closed.local_endpoint().port());
    closed.close();
    const auto refused = CoinbaseRestClient(auth, "127.0.0.1", port, {}, 2s).fetchProductMetadata("BTC-USD");
    EXPECT_FALSE(refused.ok);
    EXPECT_TRUE(refused.transient) << refused.error;
    EXPECT_EQ(refused.error.rfind("connect: ", 0), 0u) << refused.error;
    const auto invalid = CoinbaseRestClient(auth, "127.0.0.1", "1").fetchProductMetadata("btc usd");
    EXPECT_FALSE(invalid.ok);
    EXPECT_FALSE(invalid.transient);
    {
        // An authenticated 503 whose body says 401 falls back to the public path;
        // the public answer alone decides the class, not the 503 before it.
        TlsPeer peer(dir.path(), {{503, "upstream 401"}, {200, other.dump()}});
        const auto result = peer.fetch(2s, true);
        EXPECT_EQ(peer.request.target(), "/api/v3/brokerage/market/products/BTC-USD"); // the fallback ran
        EXPECT_EQ(result.error, "product_id mismatch");
        EXPECT_FALSE(result.transient);
    }
}

namespace {
int restFailureWarnings = 0;
void countRestWarnings(QtMsgType, const QMessageLogContext&, const QString& message) {
    if (message.contains("REST product metadata failed")) ++restFailureWarnings;
}
} // namespace

// Capture's retry logs its own throttled lines, so its fetch keeps the REST
// client's per-failure warning off; every other caller still gets it.
TEST(CaptureMetadataClassification, CaptureFetchLeavesRetryDiagnosticsToCaptureOtherCallersStillWarn) {
    using namespace std::chrono_literals;
    Authenticator auth("/nonexistent-sentinel-test-credentials");
    net::io_context ioc;
    tcp::acceptor closed(ioc, {net::ip::make_address("127.0.0.1"), 0});
    CoinbaseRestClient rest(auth, "127.0.0.1", std::to_string(closed.local_endpoint().port()), {}, 2s);
    closed.close();
    restFailureWarnings = 0;
    const auto previous = qInstallMessageHandler(countRestWarnings);
    const auto quiet = fetchCaptureMetadata(rest, "BTC-USD");
    const int quietWarnings = restFailureWarnings;
    const auto loud = rest.fetchProductMetadata("BTC-USD");
    qInstallMessageHandler(previous);
    EXPECT_TRUE(quiet.transient) << quiet.error;
    EXPECT_EQ(quiet.error, loud.error); // the caller still gets the full error text
    EXPECT_EQ(quietWarnings, 0);
    EXPECT_EQ(restFailureWarnings, 1);
}
