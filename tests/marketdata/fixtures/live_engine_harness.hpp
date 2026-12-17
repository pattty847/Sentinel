#pragma once
// One live engine (MarketDataFeeds, manual pump, FakeWsTransport) driven by a
// recorded record stream, for comparing live sequence decisions with journal
// replay on the same frames. No sockets, no clocks outside the injected one.
#include "marketdata/MarketDataFeeds.hpp"
#include "capture/RawCapture.hpp"
#include "fake_ws_transport.hpp"
#include "../../support/TestPaths.hpp"
#include <string>
#include <vector>

namespace fixtures {
class LiveEngineHarness {
public:
    using Engine = MarketDataCoreEngine;
    using Continuity = Engine::Continuity;
    using Reason = Continuity::Reason;
    // One decision letter per judged frame, as in test_sequence_continuity.cpp:
    // A accept, B baseline, U unanchored baseline; m x o g d r rejects.
    static char rejectCode(Reason r) {
        switch (r) {
        case Reason::Missing: return 'm';
        case Reason::Malformed: return 'x';
        case Reason::OutOfDomain: return 'o';
        case Reason::Gap: return 'g';
        case Reason::Duplicate: return 'd';
        case Reason::Regression: return 'r';
        case Reason::ReceiptGap: return 'G';
        case Reason::None: break;
        }
        return '?';
    }

    explicit LiveEngineHarness(std::string product) : product_(std::move(product)) {
        using namespace std::chrono_literals;
        MarketDataFeeds::Options options;
        options.manualPump = true;
        options.clock = [this] { return now_; };
        options.jitter = [] { return 0ms; };
        options.limiter = std::make_shared<FeedConnectLimiter>();
        options.reconnect = {100ms, 800ms, 10ms, 20s, 100ms};
        scenario_ = std::make_shared<WsScenario>();
        // A close the engine requests completes only at the stream's next
        // transport-down: frames in between are read while closing.
        scenario_->closeDelay = std::chrono::hours(24);
        scenario_->onAttempt = [](FakeWsTransport& t, int) { t.up(); };
        options.transportFactory = [this](const std::string&, auto& io, auto&) {
            auto transport = std::make_unique<FakeWsTransport>(io, scenario_);
            transport_ = transport.get();
            return transport;
        };
        ServerMdcConfig config;
        config.sslCaBundle = testpaths::source("resources/certs/ca-bundle.crt");
        feeds_ = std::make_unique<MarketDataFeeds>(auth_, config, options);
        feeds_->onLiveOrderBookInitialized([this](auto&&...) { trace += 'S'; valid = true; ++snapshots; });
        feeds_->onLiveOrderBookLevelUpdates([this](auto&&...) { trace += 'U'; ++updates; });
        feeds_->onTrade([this](auto&&...) { trace += 'T'; ++trades; });
        feeds_->onLiveOrderBookInvalidated([this](auto&&...) { valid = false; });
        feeds_->onConnectionStatus([this](const auto&, bool isUp) { up = isUp; });
        feeds_->onSequence([this](const auto&, Engine::SequenceEvent event, Reason reason) {
            using E = Engine::SequenceEvent;
            if (event == E::Reject) { frameCode_ = rejectCode(reason); trace += '!'; ++rejects; }
            else if (event == E::UnanchoredStart) { frameCode_ = 'U'; ++unanchored; }
            else if (event == E::UnanchoredKept) ++kept;
            else if (event == E::BaselineStart) { frameCode_ = 'B'; ++baselines; }
        });
        feeds_->add(product_);
        feeds_->start();
        feeds_->poll();
    }
    ~LiveEngineHarness() {
        if (closing()) { transport_->down(); feeds_->poll(); }
        scenario_->closeDelay = std::chrono::milliseconds(0);
        feeds_->stop();
    }
    LiveEngineHarness(const LiveEngineHarness&) = delete;
    LiveEngineHarness& operator=(const LiveEngineHarness&) = delete;

    void advance(int64_t us) { now_ += us; feeds_->poll(); }
    // Engine-initiated closes (sequence or other recovery reconnects).
    int closes() const { return scenario_->closes; }
    int attempts() const { return int(scenario_->attempts.size()); }
    // The engine asked for a close that has not completed (transport still up).
    bool closing() const { return up && closes() > closesAtUp_; }
    void requestResnapshot() { feeds_->requestResnapshot(product_); feeds_->poll(); }
    // Feeds one frame (open, closing, or after the transport-down: the engine
    // reads whatever the socket delivered); returns its decision letter, or 0
    // when the engine did not judge it.
    char frame(const std::string& payload) {
        const auto before = stats().sequenceFrames;
        frameCode_ = 'A';
        transport_->frame(payload);
        feeds_->poll();
        return stats().sequenceFrames != before ? frameCode_ : 0;
    }
    // A transport-up record: the first one is the engine's initial connection;
    // a later one waits for the engine's own reconnect.
    void transportUp(uint64_t) {
        if (ups_ > 0) {
            trace += '/';
            if (up) { transport_->down(); feeds_->poll(); }
            for (int i = 0; i < 20 && !up; ++i) advance(1'000'000);
        }
        ++ups_;
        closesAtUp_ = closes();
    }
    // A recorded transport-down ends the connection (and completes a pending close).
    void transportDown() {
        if (up) { transport_->down(); feeds_->poll(); }
    }
    // Feeds a recorded stream, one letter per judged frame.
    std::string feed(const std::vector<sentinel::capture::Record>& records) {
        std::string codes;
        for (const auto& r : records) {
            using K = sentinel::capture::Kind;
            if (r.kind == K::TransportUp) transportUp(r.connection);
            else if (r.kind == K::TransportDown || r.kind == K::CaptureStopped) transportDown();
            else if (r.kind == K::Frame) { if (const auto c = frame(r.payload)) codes += c; }
        }
        return codes;
    }
    Engine::Stats stats() { return feeds_->stats().at(0); }

    std::string trace;
    bool valid = false, up = false;
    int snapshots = 0, updates = 0, trades = 0, rejects = 0, unanchored = 0, kept = 0, baselines = 0;

private:
    std::string product_;
    Authenticator auth_{"/nonexistent-sentinel-test-credentials"};
    int64_t now_ = 1'000'000;
    std::shared_ptr<WsScenario> scenario_;
    FakeWsTransport* transport_ = nullptr;
    std::unique_ptr<MarketDataFeeds> feeds_;
    char frameCode_ = 'A';
    int ups_ = 0, closesAtUp_ = 0;
};
} // namespace fixtures
