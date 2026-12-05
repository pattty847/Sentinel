// Compile the private Session implementation here to exercise its actual queue
// and close path without exposing transport internals in a production header.
#include "protocol/StreamSession.hpp"
#include "protocol/SentinelStreamServer.hpp"
#include "protocol/ChunkWire.hpp"
#include <QHostAddress>
#include <QNetworkInterface>
#include <QAbstractSocket>
#include <boost/asio/strand.hpp>
#include "marketdata/auth/Authenticator.hpp"
#include "ConfigLoader.hpp"
#include <QCoreApplication>
#include <QDateTime>
#include <QThread>
#include <QTemporaryDir>
#include <QDir>
#include <QFile>
#include <gtest/gtest.h>
#include <future>
#include <mutex>
#include <optional>
#include <boost/asio/read.hpp>
#include <openssl/pem.h>

// Drive the actual stop path without starting sockets or needing TLS credentials.
struct RecordingServerStopTest {
    static std::optional<tcp::endpoint> endpoint(SentinelStreamServer& server) {
        if (!server.m_running) return std::nullopt;
        auto result = std::make_shared<std::promise<tcp::endpoint>>();
        net::post(server.m_ioc, [&server, result] {
            beast::error_code ec;
            const auto endpoint = server.m_acceptor->local_endpoint(ec);
            if (ec) result->set_exception(std::make_exception_ptr(boost::system::system_error(ec)));
            else result->set_value(endpoint);
        });
        auto ready = result->get_future();
        if (ready.wait_for(std::chrono::seconds(3)) != std::future_status::ready) return std::nullopt;
        return ready.get();
    }
    static bool listening(SentinelStreamServer& server) {
        if (!server.m_running) return false;
        auto result = std::make_shared<std::promise<bool>>();
        net::post(server.m_ioc, [&server, result] { result->set_value(server.m_acceptor && server.m_acceptor->is_open()); });
        auto ready = result->get_future();
        return ready.wait_for(std::chrono::seconds(3)) == std::future_status::ready && ready.get();
    }
    // 0 when the listener is closed or the I/O thread does not answer; never hangs.
    static unsigned short port(SentinelStreamServer& server) {
        auto result = std::make_shared<std::promise<unsigned short>>();
        net::post(server.m_ioc, [&server, result] {
            beast::error_code ec;
            const auto endpoint = server.m_acceptor ? server.m_acceptor->local_endpoint(ec) : tcp::endpoint{};
            result->set_value(ec ? 0 : endpoint.port());
        });
        auto ready = result->get_future();
        return ready.wait_for(std::chrono::seconds(3)) == std::future_status::ready ? ready.get() : 0;
    }
    static size_t sessionCount(SentinelStreamServer& server) {
        std::lock_guard lock(server.m_sessionsMutex);
        return server.m_sessions.size();
    }
    // A raw TCP client reaches registerSession(), i.e. the server really accepted it.
    static bool accepts(SentinelStreamServer& server, unsigned short port) {
        net::io_context ioc;
        tcp::socket socket(ioc);
        beast::error_code ec;
        socket.connect({net::ip::make_address("127.0.0.1"), port}, ec);
        if (ec) return false;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (sessionCount(server) == 0 && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        const bool accepted = sessionCount(server) > 0;
        socket.set_option(net::socket_base::linger(true, 0), ec); // no TIME_WAIT left behind
        socket.close(ec);
        return accepted;
    }
    // Wait until stop() has stopped the I/O context (its last step before the join).
    static bool waitIoStopped(SentinelStreamServer& server) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!server.m_ioc.stopped() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return server.m_ioc.stopped();
    }
    static net::io_context& ioContext(SentinelStreamServer& server) { return server.m_ioc; }
    // async_accept calls during `window`. Both counts are taken on the I/O thread (the
    // second by an asio timer), so test-thread scheduling cannot stretch the window.
    // nullopt when the I/O thread does not answer or the timer is cancelled.
    static std::optional<int64_t> acceptAttemptsDuring(SentinelStreamServer& server,
                                                       std::chrono::milliseconds window) {
        auto result = std::make_shared<std::promise<int64_t>>();
        auto ready = result->get_future();
        net::post(server.m_ioc, [&server, result, window] {
            const auto before = static_cast<int64_t>(server.m_acceptAttempts);
            auto timer = std::make_shared<net::steady_timer>(server.m_ioc, window);
            timer->async_wait([&server, result, timer, before](beast::error_code ec) {
                result->set_value(ec ? -1 : static_cast<int64_t>(server.m_acceptAttempts) - before);
            });
        });
        if (ready.wait_for(window + std::chrono::seconds(3)) != std::future_status::ready) return std::nullopt;
        try {
            const auto attempts = ready.get();
            return attempts < 0 ? std::nullopt : std::optional<int64_t>{attempts};
        } catch (const std::future_error&) {
            return std::nullopt; // handler destroyed without running
        }
    }
    // Runs on the I/O thread after an accept passed its running check, before admission.
    static void beforeSessionAdmit(SentinelStreamServer& server, std::function<void()> hook) {
        server.m_beforeSessionAdmitForTest = std::move(hook);
    }
    // Close the current listener on the I/O thread, as an external accept failure would.
    static bool closeListener(SentinelStreamServer& server) {
        auto result = std::make_shared<std::promise<void>>();
        net::post(server.m_ioc, [&server, result] {
            beast::error_code ignored;
            server.m_acceptor->close(ignored);
            result->set_value();
        });
        return result->get_future().wait_for(std::chrono::seconds(3)) == std::future_status::ready;
    }
    static void checkRawLiveSlotRelease(ServerDataModel& model) {
        net::io_context ioc;
        ssl::context tls(ssl::context::tls_server);
        auto session = std::make_shared<Session>(tcp::socket(ioc), tls, model, nullptr);
        // Hold the transport at its in-flight write so deliveries stay queued.
        session->write_queue_.push_back({"in-flight", false});
        session->write_queue_.push_back({"ordinary", false});
        session->pendingWriteBytes_ = 17;
        session->handleLiveSubscribe(protocol::chunkwire::buildLiveSubscribe(
            {"BTC-USD", {"hmc2.near"}, 1, 0}));
        ASSERT_EQ(session->rawViews_.size(), 1u);
        auto subscription = session->rawViews_.at("BTC-USD");
        auto budget = session->rawWriteSlot_;
        // The transport treats the encoded body as opaque; only its size matters.
        recording::RawTailFrame frame{std::make_shared<const std::vector<uint8_t>>(32, 0), 1, 0};
        ASSERT_TRUE(subscription->deliver(subscription->view, "hmc2.near", frame));
        ASSERT_TRUE(subscription->deliver(subscription->view, "hmc2.near", frame));
        ioc.poll();
        ASSERT_EQ(session->write_queue_.size(), 4u);
        EXPECT_TRUE(std::next(session->write_queue_.begin())->rawLive);
        EXPECT_FALSE(session->write_queue_.back().rawLive);
        EXPECT_EQ(budget->bytes(), 2 * (frame.bytes->size() + 14));

        session->beginClose("raw live slot release test");
        EXPECT_FALSE(subscription->active.load());
        EXPECT_TRUE(session->rawViews_.empty());
        ASSERT_EQ(session->write_queue_.size(), 1u);
        EXPECT_EQ(session->write_queue_.front().payload, "in-flight");
        EXPECT_EQ(budget->bytes(), 0u);
        const bool reusable = budget->tryAcquire(recording::kRawLiveByteBudget);
        EXPECT_TRUE(reusable);
        if (reusable) budget->release(recording::kRawLiveByteBudget);
    }
    // Section 6: distinct reservations, completion/close ownership, raw priority/FIFO.
    static void checkMixedWrites(ServerDataModel& model) {
        for (const bool closeTail : {false, true}) {
            net::io_context ioc;
            ssl::context tls(ssl::context::tls_server);
            auto s = std::make_shared<Session>(tcp::socket(ioc), tls, model, nullptr);
            net::post(ioc, [&] {
                s->transportForTest_ = [](const auto&, bool, auto) {};
                s->do_write("front");
                s->do_write("ordinary");
                s->onChunkReply(std::string(11, 'h'));
                s->onTradeHistoryReply(std::string(13, 't'));
                s->handleLiveSubscribe(protocol::chunkwire::buildLiveSubscribe(
                    {"BTC-USD", {"hmc2.near"}, 7, 0}));
                ASSERT_EQ(s->rawViews_.size(), 1u);
                auto raw = s->rawViews_.at("BTC-USD");
                for (const auto size : {32u, 33u}) {
                    recording::RawTailFrame frame{std::make_shared<const std::vector<uint8_t>>(size, 0), 1, 0};
                    ASSERT_TRUE(raw->deliver(raw->view, "hmc2.near", frame));
                }
                // Raw reserves before posting; ordinary/chunk counters do not change.
                EXPECT_EQ(s->rawWriteSlot_->bytes(), 93u);
                EXPECT_EQ(s->pendingWriteBytes_.load(), 13u);
                EXPECT_EQ(s->chunkBytes_, 24u);
            });
            ioc.poll();
            ASSERT_EQ(s->write_queue_.size(), 6u);
            auto it = s->write_queue_.begin();
            EXPECT_EQ((it++)->payload, "front"); // raw must never replace Beast's buffer
            EXPECT_EQ((it++)->payload.size(), 46u);
            EXPECT_EQ((it++)->payload.size(), 47u); // raw siblings retain delivery order
            EXPECT_EQ((it++)->payload, "ordinary");
            EXPECT_EQ((it++)->payload, std::string(11, 'h'));
            EXPECT_EQ(it->payload, std::string(13, 't'));
            if (closeTail) {
                s->beginClose("mixed tail");
                s->beginClose("idempotent close");
                ASSERT_EQ(s->write_queue_.size(), 1u);
                EXPECT_EQ(s->write_queue_.front().payload, "front");
                EXPECT_EQ(s->pendingWriteBytes_.load(), 5u);
                EXPECT_EQ(s->chunkBytes_, 0u);
                EXPECT_EQ(s->rawWriteSlot_->bytes(), 0u);
                s->on_write_complete(net::error::operation_aborted, 0);
                s->onChunkReply("late chunk");
                s->onTradeHistoryReply("late trade");
                s->do_write("late ordinary");
            } else {
                s->on_write_complete({}, 5);
                EXPECT_EQ(s->pendingWriteBytes_.load(), 8u);
                EXPECT_EQ(s->rawWriteSlot_->bytes(), 93u);
                s->on_write_complete({}, 46);
                EXPECT_EQ(s->rawWriteSlot_->bytes(), 47u);
                s->on_write_complete({}, 47);
                EXPECT_EQ(s->rawWriteSlot_->bytes(), 0u);
                s->on_write_complete({}, 8);
                EXPECT_EQ(s->pendingWriteBytes_.load(), 0u);
                EXPECT_EQ(s->chunkBytes_, 24u);
                s->on_write_complete({}, 11);
                EXPECT_EQ(s->chunkBytes_, 13u); // detects double release despite saturating subtraction
                s->on_write_complete(net::error::connection_reset, 0);
            }
            EXPECT_TRUE(s->write_queue_.empty());
            EXPECT_EQ(s->pendingWriteBytes_.load(), 0u);
            EXPECT_EQ(s->chunkBytes_, 0u);
            EXPECT_EQ(s->rawWriteSlot_->bytes(), 0u);
        }
    }
    // Section 6: queued raw writes keep their original view even when the same ID is reused.
    static void checkRawReplacement(ServerDataModel& model) {
        net::io_context ioc;
        ssl::context tls(ssl::context::tls_server);
        auto s = std::make_shared<Session>(tcp::socket(ioc), tls, model, nullptr);
        s->transportForTest_ = [](const auto&, bool, auto) {};
        const auto request = protocol::chunkwire::buildLiveSubscribe({"BTC-USD", {"hmc2.near"}, 7, 0});
        s->handleLiveSubscribe(request);
        auto old = s->rawViews_.at("BTC-USD");
        recording::RawTailFrame frame{std::make_shared<const std::vector<uint8_t>>(32, 0), 1, 0};
        ASSERT_TRUE(old->deliver(old->view, "hmc2.near", frame));
        ASSERT_TRUE(old->deliver(old->view, "hmc2.near", frame));
        ioc.poll();
        ASSERT_EQ(s->write_queue_.size(), 2u);
        const auto* front = s->write_queue_.front().payload.data();
        s->handleLiveSubscribe(request);
        auto current = s->rawViews_.at("BTC-USD");
        ASSERT_NE(old, current);
        EXPECT_FALSE(old->active.load());
        ASSERT_TRUE(current->deliver(current->view, "hmc2.near", frame));
        ioc.restart(); ioc.poll();
        ASSERT_EQ(s->write_queue_.size(), 3u);
        EXPECT_EQ(s->write_queue_.front().payload.data(), front);
        EXPECT_EQ(s->rawWriteSlot_->bytes(), 138u);
        s->on_write_complete({}, 46);
        ASSERT_EQ(s->write_queue_.size(), 1u);
        EXPECT_EQ(s->write_queue_.front().rawSubscription.lock(), current);
        EXPECT_EQ(s->rawWriteSlot_->bytes(), 46u);
        s->beginClose("raw replacement");
        EXPECT_EQ(s->rawWriteSlot_->bytes(), 46u); // in-flight storage survives close
        s->on_write_complete(net::error::operation_aborted, 0);
        EXPECT_EQ(s->rawWriteSlot_->bytes(), 0u);
    }
    // Section 6: off-executor admission is bounded before posted work can drain.
    static void checkAdmissionLimits(ServerDataModel& model) {
        net::io_context ioc;
        ssl::context tls(ssl::context::tls_server);
        auto bytes = std::make_shared<Session>(tcp::socket(ioc), tls, model, nullptr);
        bytes->transportForTest_ = [](const auto&, bool, auto) {};
        constexpr size_t limit = 16u * 1024u * 1024u;
        bytes->do_write(std::string(limit, 'x'));
        EXPECT_EQ(bytes->pendingWriteBytes_.load(), limit);
        EXPECT_EQ(bytes->peakWriteBytes_.load(), limit);
        EXPECT_FALSE(bytes->closePosted_.load());
        bytes->do_write("x");
        EXPECT_EQ(bytes->pendingWriteBytes_.load(), limit);
        EXPECT_TRUE(bytes->closePosted_.load());
        ioc.poll();
        EXPECT_TRUE(bytes->closing_.load());
        bytes->on_write_complete(net::error::operation_aborted, 0);
        EXPECT_EQ(bytes->pendingWriteBytes_.load(), 0u);

        auto events = std::make_shared<Session>(tcp::socket(ioc), tls, model, nullptr);
        for (size_t n = 0; n < 2048; ++n) events->postModelEvent([](auto&) {});
        EXPECT_EQ(events->pendingModelEvents_.load(), 2048u);
        EXPECT_EQ(events->peakModelEvents_.load(), 2048u);
        EXPECT_FALSE(events->closePosted_.load());
        events->postModelEvent([](auto&) { ADD_FAILURE() << "2049th model event admitted"; });
        EXPECT_EQ(events->pendingModelEvents_.load(), 2048u);
        EXPECT_TRUE(events->closePosted_.load());
        ioc.restart(); ioc.poll();
        EXPECT_EQ(events->pendingModelEvents_.load(), 0u);
        EXPECT_TRUE(events->closing_.load());

        // A model-thread error reserves before dispatch. Close is already ahead
        // of its insertion on the strand, so the dispatched write must refund.
        auto error = std::make_shared<Session>(tcp::socket(net::make_strand(ioc)), tls, model, nullptr);
        std::function<void(std::string)> publishError;
        net::post(error->ws_.get_executor(), [&] {
            // Obtain the model-error callback from an admitted coarse view.
            auto availability = std::make_shared<Session::FlowAvailabilityState>();
            availability->sealedHours = std::make_shared<const std::set<int64_t>>();
            error->flowAvailability_["coinbase:BTC-USD"] = std::move(availability);
            error->handleFlowSubscribe({{"sub", uint64_t{7}}, {"symbol", "BTC-USD"}, {"timeframe_ms", 60000}});
            ASSERT_TRUE(error->flowViews_.contains(7));
            publishError = error->flowViews_.at(7)->publishError;
        });
        ioc.restart(); ioc.run();
        ASSERT_TRUE(publishError);
        const std::string payload = "model error";
        net::post(error->ws_.get_executor(), [error, reserved = payload.size()] {
            error->beginClose("close before dispatched error");
            EXPECT_TRUE(error->write_queue_.empty());
            EXPECT_EQ(error->pendingWriteBytes_.load(), reserved);
        });
        publishError(payload); // off-strand, on the model/test thread
        EXPECT_FALSE(error->closing_.load());
        EXPECT_TRUE(error->write_queue_.empty());
        EXPECT_EQ(error->pendingWriteBytes_.load(), payload.size());
        ioc.restart(); ioc.run();
        EXPECT_TRUE(error->closing_.load());
        EXPECT_TRUE(error->write_queue_.empty());
        EXPECT_EQ(error->pendingWriteBytes_.load(), 0u);
    }
    // Section 5/M8: domain cancels reach pagination; a cancelled TPO job has no reply.
    static void checkOverlayCancels(SentinelStreamServer& server, ServerDataModel& model) {
        server.m_running = true;
        server.m_networkWorkers = std::make_unique<net::thread_pool>(2);
        net::io_context ioc;
        ssl::context tls(ssl::context::tls_server);
        auto s = std::make_shared<Session>(tcp::socket(ioc), tls, model, &server);
        s->subscriptions_.insert("BTC-USD");
        s->transportForTest_ = [](const auto&, bool, auto) {};
        const nlohmann::json request{{"symbol", "BTC-USD"}, {"timeframe_ms", 60000},
            {"count", 96}, {"end_time", 1791158400000LL}, {"request_id", "old"}};
        s->requestOverlayHistory(request);
        const auto stopped = s->overlayStopRequested("BTC-USD", s->tpoRequestFlag("old"));
        const auto selectionStopped = s->overlayStopRequested("BTC-USD");
        EXPECT_FALSE(stopped());
        auto q = s->overlayHistory_.front();
        q.nowMs = 1791244800000LL;
        int fetches = 0;
        auto fetch = [&](auto, auto, auto, auto) {
            ++fetches;
            s->cancelOverlayHistory({{"request_id", "old"}});
            CandleFetchResult result; result.ok = true; result.candles.push_back({}); return result;
        };
        auto result = trade_overlay::fetchTpoCandles(q, 0, fetch, stopped);
        EXPECT_EQ(fetches, 1);
        EXPECT_FALSE(result.ok);
        EXPECT_TRUE(result.candles.empty());
        EXPECT_TRUE(stopped());
        EXPECT_FALSE(selectionStopped());
        auto next = request; next["request_id"] = "next";
        s->requestOverlayHistory(next);
        auto selected = next; selected["request_id"] = "selected"; selected["timeframe_ms"] = 300000;
        fetches = 0;
        result = trade_overlay::fetchTpoCandles(q, 0, [&](auto, auto, auto, auto) {
            ++fetches; s->requestOverlayHistory(selected);
            CandleFetchResult page; page.ok = true; page.candles.push_back({}); return page;
        }, selectionStopped);
        EXPECT_EQ(fetches, 1);
        EXPECT_FALSE(result.ok);
        EXPECT_TRUE(result.candles.empty());
        EXPECT_TRUE(selectionStopped());
        EXPECT_FALSE(s->overlayStopRequested("BTC-USD")());

        // Occupy both workers so cancellation is guaranteed before this job begins.
        std::promise<void> release, first, second;
        auto gate = release.get_future().share();
        EXPECT_TRUE(server.submitHistoryTask(SentinelStreamServer::HistoryPool::Network, [&] { first.set_value(); gate.wait(); }));
        EXPECT_TRUE(server.submitHistoryTask(SentinelStreamServer::HistoryPool::Network, [&] { second.set_value(); gate.wait(); }));
        EXPECT_EQ(first.get_future().wait_for(std::chrono::seconds(10)), std::future_status::ready);
        EXPECT_EQ(second.get_future().wait_for(std::chrono::seconds(10)), std::future_status::ready);
        s->overlayHistory_.clear();
        auto cancelled = selected; cancelled["request_id"] = "cancelled";
        s->requestOverlayHistory(cancelled);
        s->overlayHistoryTurn_ = true;
        s->pumpOverlays();
        EXPECT_TRUE(s->overlayBusy_);
        s->cancelOverlayHistory({{"request_id", "cancelled"}});
        release.set_value();
        server.m_networkWorkers->join();
        ioc.poll();
        EXPECT_FALSE(s->overlayBusy_);
        EXPECT_TRUE(s->write_queue_.empty());
        EXPECT_EQ(s->pendingWriteBytes_.load(), 0u);
        s->beginClose("overlay cancellation complete");
        server.stop();
    }
    static void checkOffloadPhases(SentinelStreamServer& server, ServerDataModel& model,
                                   bool close, bool expire, bool throws) {
        server.m_running = true;
        server.m_networkWorkers = std::make_unique<net::thread_pool>(1);
        net::io_context ioc;
        ssl::context tls(ssl::context::tls_server);
        auto session = std::make_shared<Session>(tcp::socket(ioc), tls, model, &server);
        std::promise<void> releaseGate;
        auto gate = releaseGate.get_future().share();
        ASSERT_TRUE(server.submitHistoryTask(SentinelStreamServer::HistoryPool::Network, [gate] { gate.wait(); }));
        int worked = 0, released = 0, settled = 0, delivered = 0;
        std::thread::id worker;
        const auto strandThread = std::this_thread::get_id();
        ASSERT_TRUE(session->offload(SentinelStreamServer::HistoryPool::Network, [&](std::stop_token stop) {
            worker = std::this_thread::get_id();
            EXPECT_NE(worker, strandThread);
            EXPECT_FALSE(stop.stop_requested());
            ++worked;
            if (throws) throw std::runtime_error("offload failure");
            return 42;
        }, [&] {
            EXPECT_NE(std::this_thread::get_id(), strandThread);
            if (!close) EXPECT_EQ(std::this_thread::get_id(), worker);
            EXPECT_EQ(worked, close ? 0 : 1); ++released;
        }, [&](Session& self) {
            EXPECT_EQ(std::this_thread::get_id(), strandThread);
            EXPECT_EQ(self.closing_.load(), close);
            EXPECT_EQ(released, 1); ++settled;
        }, [&](Session&, std::optional<int> value, std::string error) {
            EXPECT_EQ(std::this_thread::get_id(), strandThread);
            EXPECT_EQ(settled, 1); ++delivered;
            if (throws) { EXPECT_FALSE(value); EXPECT_EQ(error, "offload failure"); }
            else { ASSERT_TRUE(value); EXPECT_EQ(*value, 42); EXPECT_TRUE(error.empty()); }
        }));
        if (close) session->beginClose("offload test");
        if (expire) session.reset();
        releaseGate.set_value();
        server.m_networkWorkers->join();
        EXPECT_EQ(worked, close ? 0 : 1);
        EXPECT_EQ(released, 1);
        EXPECT_EQ(settled, 0); EXPECT_EQ(delivered, 0); // completion needs the strand
        ioc.poll();
        EXPECT_EQ(settled, expire ? 0 : 1);
        EXPECT_EQ(delivered, close || expire ? 0 : 1);
        server.stop();
    }
    static void checkClosedOverlaySettles(SentinelStreamServer& server, ServerDataModel& model) {
        server.m_running = true;
        server.m_diskWorkers = std::make_unique<net::thread_pool>(1);
        net::io_context ioc;
        ssl::context tls(ssl::context::tls_server);
        auto session = std::make_shared<Session>(tcp::socket(ioc), tls, model, &server);
        session->subscriptions_.insert("BTC-USD");
        std::promise<void> release;
        auto gate = release.get_future().share();
        ASSERT_TRUE(server.submitHistoryTask(SentinelStreamServer::HistoryPool::Disk, [gate] { gate.wait(); }));
        session->pumpOverlays();
        EXPECT_TRUE(session->overlayBusy_);
        session->beginClose("overlay worker pending");
        release.set_value();
        server.m_diskWorkers->join();
        ioc.poll();
        EXPECT_FALSE(session->overlayBusy_);
        EXPECT_TRUE(session->write_queue_.empty());
        server.stop();
    }
    static void checkIndependentOverlays(SentinelStreamServer& server, ServerDataModel& model, double expectedVolume = 2) {
        server.m_running = true;
        server.m_diskWorkers = std::make_unique<net::thread_pool>(2);
        net::io_context ioc;
        ssl::context tls(ssl::context::tls_server);
        auto session = std::make_shared<Session>(tcp::socket(ioc), tls, model, &server);
        session->subscriptions_.insert("BTC-USD");
        session->overlayState("BTC-USD");
        session->write_queue_.push_back({"in-flight", false});
        session->pendingWriteBytes_ = 9;
        session->pumpOverlays();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        std::set<std::string> types;
        bool tpoHasTrade = false;
        double profileVolume = 0;
        while (std::chrono::steady_clock::now() < deadline) {
            ioc.restart(); ioc.poll();
            for (const auto& write : session->write_queue_) {
                if (write.payload == "in-flight") continue;
                const auto message = nlohmann::json::parse(write.payload);
                const auto type = message.value("type", "");
                types.insert(type);
                if (type == "volume_profile_slice") profileVolume = message.value("total_volume", 0.0);
                if (type == "tpo_slice") {
                    const auto letters = QByteArray::fromBase64(QByteArray::fromStdString(message.at("letters")));
                    tpoHasTrade |= std::any_of(letters.begin(), letters.end(), [](char c) { return c != 0; });
                }
            }
            if (types.contains("tpo_slice") &&
                types.contains("volume_profile_slice")) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        EXPECT_EQ(types, (std::set<std::string>{"tpo_slice", "volume_profile_slice"}));
        EXPECT_TRUE(types.contains("tpo_slice"));
        EXPECT_TRUE(types.contains("volume_profile_slice"));
        EXPECT_FALSE(types.contains("heatmap_slice"));
        EXPECT_TRUE(tpoHasTrade);
        EXPECT_DOUBLE_EQ(profileVolume, expectedVolume);
        session->beginClose("overlay independence test");
        server.stop();
        ioc.restart(); ioc.poll();
    }
    static void checkLiveOverlayFailure(SentinelStreamServer& server, ServerDataModel& model, bool queueFull) {
        server.m_running = true;
        server.m_diskWorkers = std::make_unique<net::thread_pool>(2);
        net::io_context ioc;
        ssl::context tls(ssl::context::tls_server);
        auto session = std::make_shared<Session>(tcp::socket(ioc), tls, model, &server);
        session->subscriptions_.insert("BTC-USD");
        auto& state = session->overlayState("BTC-USD");
        state.request.grid.tick = 0; // Force a worker failure without sockets or REST.
        session->write_queue_.push_back({"in-flight", false});
        session->pendingWriteBytes_ = 9;
        const auto pump = [&](bool refuse) {
            if (refuse) server.m_pendingDiskTasks = 8;
            session->pumpOverlays();
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
            while (session->overlayBusy_ && std::chrono::steady_clock::now() < deadline) {
                ioc.restart(); ioc.poll();
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            EXPECT_FALSE(session->overlayBusy_);
            // Immediate refusals also post their write onto the session executor.
            ioc.restart(); ioc.poll();
            if (refuse) server.m_pendingDiskTasks = 0;
        };
        const auto errors = [&] {
            std::vector<nlohmann::json> result;
            for (const auto& write : session->write_queue_) {
                if (write.payload == "in-flight") continue;
                auto message = nlohmann::json::parse(write.payload);
                if (message["type"] == "error") result.push_back(std::move(message));
            }
            return result;
        };
        for (int i = 0; i < 3; ++i) pump(queueFull);
        EXPECT_EQ(errors().size(), 1);
        if (errors().size() == 1) {
            const auto message = errors().front();
            EXPECT_EQ(message["context"], "trade_overlay");
            EXPECT_EQ(message["symbol"], "BTC-USD");
            EXPECT_FALSE(message.contains("request_id"));
            EXPECT_EQ(message["message"], queueFull ? "overlay worker queue full" : "overlay grid unavailable or invalid");
        }
        EXPECT_EQ(state.request.previousMs, 0);
        // A different failure reports immediately, then also deduplicates.
        for (int i = 0; i < 3; ++i) pump(!queueFull);
        EXPECT_EQ(errors().size(), 2);
        // A successful publish rearms the same error, for both failure paths.
        state.request.grid = {32, 1, 120};
        pump(false);
        EXPECT_GT(state.request.previousMs, 0);
        EXPECT_TRUE(state.lastLiveError.empty());
        EXPECT_EQ(errors().size(), 2);
        state.request.grid.tick = 0;
        for (int i = 0; i < 3; ++i) pump(!queueFull);
        EXPECT_EQ(errors().size(), 3);
        session->beginClose("live overlay error test");
        server.stop();
        ioc.restart(); ioc.poll();
    }
    static void checkOverlayBounds(SentinelStreamServer& server, ServerDataModel& model) {
        server.m_running = true;
        server.m_diskWorkers = std::make_unique<net::thread_pool>(2);
        std::promise<void> release, entered1, entered2;
        auto gate = release.get_future().share();
        EXPECT_TRUE(server.submitHistoryTask(SentinelStreamServer::HistoryPool::Disk, [&] { entered1.set_value(); gate.wait(); }));
        EXPECT_TRUE(server.submitHistoryTask(SentinelStreamServer::HistoryPool::Disk, [&] { entered2.set_value(); gate.wait(); }));
        EXPECT_EQ(entered1.get_future().wait_for(std::chrono::seconds(2)), std::future_status::ready);
        EXPECT_EQ(entered2.get_future().wait_for(std::chrono::seconds(2)), std::future_status::ready);
        net::io_context ioc;
        ssl::context ctx(ssl::context::tls_server);
        auto session = std::make_shared<Session>(tcp::socket(ioc), ctx, model, &server);
        session->subscriptions_.insert("BTC-USD");
        session->overlayState("BTC-USD").request.grid.maxPrice = 120000;
        const auto oldSelectionStopped = session->overlayStopRequested("BTC-USD");
        EXPECT_FALSE(oldSelectionStopped());
        session->requestOverlayHistory({{"symbol", "BTC-USD"}, {"timeframe_ms", 300000}, {"count", 2}, {"request_id", "selection"}});
        EXPECT_TRUE(oldSelectionStopped());
        const auto currentSelectionStopped = session->overlayStopRequested("BTC-USD");
        EXPECT_FALSE(currentSelectionStopped());
        server.m_running = false;
        EXPECT_TRUE(currentSelectionStopped()); // shutdown is visible before executor drain
        server.m_running = true;
        session->overlayHistory_.clear();
        session->write_queue_.push_back({"in-flight", false});
        session->pendingWriteBytes_ = 9;
        session->pumpOverlays();
        EXPECT_TRUE(session->overlayBusy_);
        EXPECT_EQ(server.m_pendingDiskTasks.load(), 3);
        // A stalled worker never accumulates forming refreshes.
        for (int i = 0; i < 100; ++i) session->pumpOverlays();
        EXPECT_EQ(server.m_pendingDiskTasks.load(), 3);
        nlohmann::json request = {{"symbol", "BTC-USD"}, {"timeframe_ms", 60000}, {"count", 2}};
        for (int i = 0; i < 9; ++i) {
            request["request_id"] = "bounded-" + std::to_string(i);
            session->requestOverlayHistory(request);
        }
        EXPECT_EQ(session->overlayHistory_.size(), 8);
        for (int i = 0; i < 5; ++i) EXPECT_TRUE(server.submitHistoryTask(SentinelStreamServer::HistoryPool::Disk, [] {}));
        EXPECT_FALSE(server.submitHistoryTask(SentinelStreamServer::HistoryPool::Disk, [] {})); // disk admission cap is eight
        session->armOverlayTimer();
        session->beginClose("overlay cancellation test");
        EXPECT_TRUE(currentSelectionStopped());
        EXPECT_TRUE(session->overlayHistory_.empty());
        release.set_value();
        server.m_diskWorkers->join(); // force the queued completion to race with the closed session
        server.stop(); // joins scans/builds before owner/model destruction
        ioc.run(); // late completion and cancelled timer must not publish
        EXPECT_EQ(session->write_queue_.size(), 1);
    }
    static void checkCandlePages(ServerDataModel& model) {
        ServerConfig config;
        Authenticator auth("/nonexistent-candle-credentials");
        SentinelStreamServer server(model, auth, config, 0);
        net::io_context ioc;
        ssl::context ctx(ssl::context::tls_server);
        auto session = std::make_shared<Session>(tcp::socket(ioc), ctx, model, &server);
        // Hold a fake write in flight so posted replies stay inspectable without a socket.
        session->write_queue_.push_back({"in-flight", false});
        session->pendingWriteBytes_ = 9;
        const auto fetch = [&](const char *symbol, int endSec, int limit) {
            nlohmann::json request = {{"type", "candle_history_request"},
                                      {"symbol", symbol},
                                      {"timeframe_ms", 1000},
                                      {"end_time_ms", endSec * 1000LL},
                                      {"limit", limit}};
            session->handle_message(request.dump());
            ioc.restart();
            ioc.poll();
            return nlohmann::json::parse(session->write_queue_.back().payload);
        };
        // Client walks backward with oldestStart - 1; the server end remains inclusive.
        for (const auto [endSec, expectedCount] : {std::pair{1000, 350}, {650, 350}, {300, 300}, {1, 1}}) {
            const auto reply = fetch("BTC-USD", endSec, 350);
            ASSERT_EQ(reply.at("type"), "candle_history_chunk");
            EXPECT_EQ(reply.at("end_time_ms"), endSec * 1000LL);
            const auto& candles = reply.at("candles");
            ASSERT_EQ(candles.size(), expectedCount);
            EXPECT_EQ(candles.back().at("time_start_ms"), endSec * 1000LL);
            for (size_t i = 1; i < candles.size(); ++i)
                EXPECT_EQ(candles[i].at("time_start_ms").get<int64_t>(),
                          candles[i - 1].at("time_start_ms").get<int64_t>() + 1000);
        }
        const auto sparse = fetch("ETH-USD", 20, 2);
        const auto& candles = sparse.at("candles");
        ASSERT_EQ(candles.size(), 2);
        // Journal time carries quiet buckets forward before the next trade.
        EXPECT_EQ(candles[0].at("time_start_ms"), 19'000);
        EXPECT_EQ(candles[1].at("time_start_ms"), 20'000);
        EXPECT_EQ(sparse.at("start_time_ms"), 18000); // metadata, not a sparse-bar lower bound
        EXPECT_TRUE(fetch("UNKNOWN-USD", 20, 2).at("candles").empty());
        session->beginClose("candle paging test");
    }
    // Longer than the 3 s wait for the ClientHello below, so the fetch is
    // still blocked in TLS when stop() runs.
    static constexpr auto kStalledFetchDeadline = std::chrono::seconds(5);
    static bool blockDisk(SentinelStreamServer& server, std::promise<void>& entered,
                          std::shared_future<void> gate) {
        return server.submitHistoryTask(SentinelStreamServer::HistoryPool::Disk,
            [&entered, gate] { entered.set_value(); gate.wait(); });
    }
    static bool stopping(SentinelStreamServer& server) { return !server.m_running.load(); }
    static std::weak_ptr<Session> startCandleFetch(SentinelStreamServer& server, ServerDataModel& model,
                                                  Authenticator& auth, unsigned short port) {
        server.m_restClient = std::make_unique<CoinbaseRestClient>(auth, "127.0.0.1", std::to_string(port),
                                                                 "", kStalledFetchDeadline);
        server.m_networkWorkers = std::make_unique<net::thread_pool>(2);
        server.m_diskWorkers = std::make_unique<net::thread_pool>(2);
        startExecutor(server);
        std::promise<std::weak_ptr<Session>> created;
        auto future = created.get_future();
        net::post(server.m_ioc, [&] {
            auto session = std::make_shared<Session>(tcp::socket(server.m_ioc), server.m_sslCtx, model, &server);
            server.registerSession(session);
            session->handle_message(
                R"({"type":"candle_history_request","symbol":"BTC-USD","timeframe_ms":60000,"end_time_ms":172860000,"limit":1})");
            created.set_value(session);
        });
        return future.get();
    }
    static boost::asio::io_context& startExecutor(SentinelStreamServer& server) {
        server.m_running = true;
        server.m_thread = std::thread([&server, guard = boost::asio::make_work_guard(server.m_ioc)] {
            server.m_ioc.run();
        });
        return server.m_ioc;
    }
};
// An ephemeral self-signed fixture avoids external openssl commands/certs.
bool writeSelfSignedCert(const std::string& certFile, const std::string& keyFile) {
    std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> ctx(
        EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr), EVP_PKEY_CTX_free);
    if (!ctx) return false;
    if (EVP_PKEY_keygen_init(ctx.get()) <= 0) return false;
    if (EVP_PKEY_CTX_set_rsa_keygen_bits(ctx.get(), 2048) <= 0) return false;
    EVP_PKEY* rawKey = nullptr;
    if (EVP_PKEY_keygen(ctx.get(), &rawKey) <= 0) return false;
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(rawKey, EVP_PKEY_free);
    std::unique_ptr<X509, decltype(&X509_free)> cert(X509_new(), X509_free);
    if (!cert) return false;
    X509_set_version(cert.get(), 2);
    ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), 1);
    X509_gmtime_adj(X509_getm_notBefore(cert.get()), 0);
    X509_gmtime_adj(X509_getm_notAfter(cert.get()), 3600);
    X509_set_pubkey(cert.get(), key.get());
    // OpenSSL 4 returns a const subject name, so build the name separately.
    std::unique_ptr<X509_NAME, decltype(&X509_NAME_free)> subject(X509_NAME_new(), X509_NAME_free);
    if (!subject) return false;
    X509_NAME_add_entry_by_txt(subject.get(), "CN", MBSTRING_ASC,
                               reinterpret_cast<const unsigned char*>("localhost"), -1, -1, 0);
    X509_set_subject_name(cert.get(), subject.get());
    X509_set_issuer_name(cert.get(), subject.get());
    if (X509_sign(cert.get(), key.get(), EVP_sha256()) <= 0) return false;
    {
        std::unique_ptr<BIO, decltype(&BIO_free)> pemKey(BIO_new_file(keyFile.c_str(), "w"), BIO_free);
        std::unique_ptr<BIO, decltype(&BIO_free)> pemCert(BIO_new_file(certFile.c_str(), "w"), BIO_free);
        if (!pemKey || !pemCert) return false;
        if (PEM_write_bio_PrivateKey(pemKey.get(), key.get(), nullptr, nullptr, 0, nullptr, nullptr) != 1) return false;
        if (PEM_write_bio_X509(pemCert.get(), cert.get()) != 1) return false;
    }
    return true;
}

TEST(RecordingServerStop, SessionPrioritizesRawLiveAndReleasesSlotOnBeginClose) {
    int argc = 1;
    char name[] = "raw-live-close";
    char* argv[] = {name, nullptr};
    QCoreApplication app(argc, argv);
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    ServerConfig config;
    config.recording.enabled = true;
    config.recording.source = "roller";
    config.rollerShadow.enabled = true;
    config.rollerShadow.outputRoot = dir.path().toStdString();
    ServerDataModel model(config);
    ASSERT_NE(model.recordingLive(), nullptr);
    RecordingServerStopTest::checkRawLiveSlotRelease(model);
}

// Plan section 6: raw priority/FIFO and separate ordinary, chunk and raw ownership.
TEST(RecordingServerStop, MixedWritesKeepFrontAndReleaseEachReservationOnce) {
    int argc = 1; char name[] = "mixed-writes"; char* argv[] = {name, nullptr};
    QCoreApplication app(argc, argv);
    QTemporaryDir dir;
    ServerConfig config;
    config.recording.enabled = true; config.recording.source = "roller";
    config.rollerShadow.enabled = true; config.rollerShadow.outputRoot = dir.path().toStdString();
    ServerDataModel model(config);
    ASSERT_NE(model.recordingLive(), nullptr);
    RecordingServerStopTest::checkMixedWrites(model);
    RecordingServerStopTest::checkRawReplacement(model);
}

// Plan section 6: exactly 16 MiB ordinary bytes / 2048 events admitted before close.
TEST(RecordingServerStop, AdmissionLimitsHoldBeforeExecutorDrain) {
    int argc = 1; char name[] = "admission-limits"; char* argv[] = {name, nullptr};
    QCoreApplication app(argc, argv);
    ServerConfig config; config.recording.enabled = false; config.rollerShadow.enabled = false;
    ServerDataModel model(config);
    RecordingServerStopTest::checkAdmissionLimits(model);
}

// Plan section 5: per-request and per-selection cancellation survive worker consolidation.
TEST(TradeOverlayServer, DomainCancellationStopsPagingAndCancelledJobHasNoReply) {
    int argc = 1; char name[] = "overlay-cancel"; char* argv[] = {name, nullptr};
    QCoreApplication app(argc, argv);
    ServerConfig config; config.recording.enabled = false; config.rollerShadow.enabled = false;
    ServerDataModel model(config);
    Authenticator auth("/nonexistent-overlay-credentials");
    SentinelStreamServer server(model, auth, config, 0);
    RecordingServerStopTest::checkOverlayCancels(server, model);
}

TEST(StreamOffload, PhasesKeepThreadLifetimeAndExceptionContract) {
    int argc = 1; char name[] = "offload-phases"; char* argv[] = {name, nullptr};
    QCoreApplication app(argc, argv);
    ServerConfig config;
    ServerDataModel model(config);
    Authenticator auth("/private/tmp/sentinel-offload-no-credentials");
    for (const bool close : {false, true})
        for (const bool expire : {false, true})
            for (const bool throws : {false, true}) {
                SCOPED_TRACE(::testing::Message() << "close=" << close << " expire=" << expire << " throws=" << throws);
                SentinelStreamServer server(model, auth, config, 0);
                RecordingServerStopTest::checkOffloadPhases(server, model, close, expire, throws);
            }
}

TEST(TradeOverlayServer, ClosedSessionStillSettlesWorkerBookkeeping) {
    int argc = 1; char name[] = "overlay-settle"; char* argv[] = {name, nullptr};
    QCoreApplication app(argc, argv);
    ServerConfig config;
    ServerDataModel model(config);
    Authenticator auth("/private/tmp/sentinel-overlay-no-credentials");
    SentinelStreamServer server(model, auth, config, 0);
    RecordingServerStopTest::checkClosedOverlaySettles(server, model);
}

TEST(RecordingServerStop, ActiveDeliveryIsJoinedBeforeDelayedExecutorDrain) {
    int argc = 1;
    char name[] = "recording-stop";
    char* argv[] = {name, nullptr};
    QCoreApplication app(argc, argv);
    QTemporaryDir dir;
    ServerConfig config;
    config.recording.enabled = true;
    config.recording.source = "roller";
    config.rollerShadow.enabled = true;
    config.rollerShadow.outputRoot = dir.path().toStdString();
    ServerDataModel model(config);
    ASSERT_NE(model.recordingLive(), nullptr);
    Authenticator auth(dir.path().toStdString() + "/no-credentials");
    SentinelStreamServer server(model, auth, config, 0);
    auto& executor = RecordingServerStopTest::startExecutor(server);
    std::promise<void> executorEntered, executorRelease, deliveryEntered, deliveryRelease;
    auto releaseExecutor = executorRelease.get_future().share();
    auto releaseDelivery = deliveryRelease.get_future().share();
    boost::asio::post(executor, [&] { executorEntered.set_value(); releaseExecutor.wait(); });
    ASSERT_EQ(executorEntered.get_future().wait_for(std::chrono::seconds(3)), std::future_status::ready);
    recording::RawTailView view{"BTC-USD", {"hmc2.near"}, 1, 0};
    std::atomic_bool postedWhileAlive{false};
    auto subscription = model.recordingLive()->subscribeRaw(view, [&](const auto&, const auto&, const auto&) {
        deliveryEntered.set_value();
        releaseDelivery.wait();
        postedWhileAlive = !executor.stopped();
        boost::asio::post(executor, [] {});
        return true;
    });
    auto record = std::make_shared<recording::Hmc2Record>();
    record->header.symbol = "BTC-USD"; record->header.layer = "near";
    record->bucketStartMs = record->committedThroughMs = recording::kHmc2MinMs;
    record->observedMs = 1000; record->flags = recording::kProvisional;
    record->bidRowLo = record->askRowLo = 90; record->bidRowHi = record->askRowHi = 110;
    model.recordingLive()->publish(record);
    auto entered = deliveryEntered.get_future();
    EXPECT_EQ(entered.wait_for(std::chrono::seconds(3)), std::future_status::ready);
    auto stopped = std::async(std::launch::async, [&] { server.stop(); });
    EXPECT_EQ(stopped.wait_for(std::chrono::milliseconds(100)), std::future_status::timeout);
    EXPECT_FALSE(executor.stopped());
    EXPECT_FALSE(subscription->active.load());
    deliveryRelease.set_value();
    // Keep the executor blocked beyond the old two-second drain timeout. Live
    // is joined and cannot post again while the server is waiting to join I/O.
    EXPECT_EQ(stopped.wait_for(std::chrono::milliseconds(2200)), std::future_status::timeout);
    EXPECT_TRUE(postedWhileAlive.load());
    EXPECT_FALSE(model.recordingLive()->subscribeRaw(view, [](const auto&, const auto&, const auto&) { return true; }));
    executorRelease.set_value();
    EXPECT_EQ(stopped.wait_for(std::chrono::seconds(3)), std::future_status::ready);
}


TEST(RecordingServerStop, PrimarySourceCannotCreateARecorderOrLiveService) {
    int argc = 1;
    char name[] = "removed-primary";
    char* argv[] = {name, nullptr};
    QCoreApplication app(argc, argv);
    QTemporaryDir dir;
    ServerConfig config;
    config.recording.enabled = true;
    config.recording.source = "primary";
    config.recording.dir = dir.filePath("must-not-exist").toStdString();
    ServerDataModel model(config);
    EXPECT_FALSE(model.recordingAvailable());
    EXPECT_EQ(model.recordingLive(), nullptr);
    EXPECT_FALSE(std::filesystem::exists(config.recording.dir));
}

TEST(RecordingServerStop, ActualServerStartStopStartRestoresLiveDelivery) {
    int argc = 1;
    char name[] = "recording-restart";
    char* argv[] = {name, nullptr};
    QCoreApplication app(argc, argv);
    QTemporaryDir dir;
    ServerConfig config;
    config.recording.enabled = true;
    config.recording.source = "roller";
    config.rollerShadow.enabled = true;
    config.rollerShadow.outputRoot = dir.path().toStdString();
    config.tls.certFile = dir.path().toStdString() + "/cert.pem";
    config.tls.keyFile = dir.path().toStdString() + "/key.pem";
    ASSERT_TRUE(writeSelfSignedCert(config.tls.certFile, config.tls.keyFile));
    ServerDataModel model(config);
    Authenticator auth(dir.path().toStdString() + "/no-credentials");
    SentinelStreamServer server(model, auth, config, 0);
    for (int cycle = 0; cycle < 2; ++cycle) {
        server.start();
        EXPECT_TRUE(RecordingServerStopTest::listening(server));
        std::promise<uint64_t> delivered;
        auto sub = model.recordingLive()->subscribeRaw({"BTC-USD", {"hmc2.near"}, 1, 0},
            [&](const auto&, const auto&, const recording::RawTailFrame& frame) {
                delivered.set_value(heatmap::decodeChunk(*frame.bytes).columns.columns.back().observedMs);
                return true;
            });
        ASSERT_TRUE(sub);
        auto record = std::make_shared<recording::Hmc2Record>();
        record->header.symbol = "BTC-USD"; record->header.layer = "near";
        record->bucketStartMs = record->committedThroughMs = recording::kHmc2MinMs;
        record->observedMs = 1000;
        record->flags = recording::kProvisional;
        record->bidRowLo = record->askRowLo = 90; record->bidRowHi = record->askRowHi = 110;
        model.recordingLive()->publish(record);
        auto result = delivered.get_future();
        ASSERT_EQ(result.wait_for(std::chrono::seconds(3)), std::future_status::ready);
        EXPECT_EQ(result.get(), 1000);
        server.stop();
        EXPECT_FALSE(sub->active.load());
    }
}

TEST(TradeOverlayServer, BoundedWorkersHistoryAndCloseDiscardLatePublication) {
    int argc = 1; char name[] = "overlay-queue"; char* argv[] = {name, nullptr};
    QCoreApplication app(argc, argv);
    ServerConfig config; config.recording.enabled = false;
    ServerDataModel model(config);
    QTemporaryDir dir;
    Authenticator auth(dir.path().toStdString() + "/no-credentials");
    SentinelStreamServer server(model, auth, config, 0);
    RecordingServerStopTest::checkOverlayBounds(server, model);
}

TEST(RecordingServerStop, StalledCandleFetchIsJoinedBeforeServerDestruction) {
    int argc = 1; char name[] = "candle-stop"; char* argv[] = {name, nullptr};
    QCoreApplication app(argc, argv);
    QTemporaryDir directory; ASSERT_TRUE(directory.isValid());
    struct RestoreDirectory { QString path = QDir::currentPath(); ~RestoreDirectory() { QDir::setCurrent(path); } } restore;
    ASSERT_TRUE(QDir::setCurrent(directory.path()));
    ServerConfig config; config.recording.enabled = false;
    config.chart.timeframesMs = {60000};
    ServerDataModel model(config);
    Authenticator auth(directory.path().toStdString() + "/no-key");
    net::io_context listener;
    tcp::acceptor acceptor(listener, {net::ip::make_address("127.0.0.1"), 0});
    tcp::socket peer(listener);
    std::array<char, 65536> buffer{};
    std::promise<unsigned char> clientHello;
    std::promise<void> closed;
    auto helloFuture = clientHello.get_future(); auto closedFuture = closed.get_future();
    acceptor.async_accept(peer, [&](beast::error_code ec) {
        if (ec) return;
        peer.async_read_some(net::buffer(buffer), [&](beast::error_code ec, size_t size) {
            clientHello.set_value(!ec && size > 0 ? static_cast<unsigned char>(buffer[0]) : 0);
            if (ec) { closed.set_value(); return; }
            // ClientHello arrived, but never answer it. The following read only
            // observes closure after the stalled TLS request's deadline.
            net::async_read(peer, net::buffer(buffer), [&](beast::error_code ec, size_t) {
                if (ec) closed.set_value();
            });
        });
    });
    std::thread listenerThread([&] { listener.run(); });
    struct Join { net::io_context& ioc; std::thread& thread; ~Join() { ioc.stop(); thread.join(); } } join{listener, listenerThread};
    auto server = std::make_unique<SentinelStreamServer>(model, auth, config, 0);
    auto session = RecordingServerStopTest::startCandleFetch(*server, model, auth, acceptor.local_endpoint().port());
    ASSERT_EQ(helloFuture.wait_for(std::chrono::seconds(3)), std::future_status::ready);
    ASSERT_EQ(helloFuture.get(), 0x16); // TLS handshake record, not just TCP accept
    std::promise<void> diskEntered, releaseDisk;
    ASSERT_TRUE(RecordingServerStopTest::blockDisk(*server, diskEntered, releaseDisk.get_future().share()));
    EXPECT_EQ(diskEntered.get_future().wait_for(std::chrono::seconds(3)), std::future_status::ready);
    const auto start = std::chrono::steady_clock::now();
    auto stopped = std::async(std::launch::async, [&] { server->stop(); });
    while (!RecordingServerStopTest::stopping(*server) &&
           std::chrono::steady_clock::now() - start < std::chrono::seconds(3)) std::this_thread::yield();
    EXPECT_TRUE(RecordingServerStopTest::stopping(*server));
    EXPECT_EQ(stopped.wait_for(std::chrono::seconds(0)), std::future_status::timeout);
    releaseDisk.set_value();
    EXPECT_EQ(stopped.wait_for(RecordingServerStopTest::kStalledFetchDeadline + std::chrono::seconds(2)),
              std::future_status::ready);
    stopped.get();
    EXPECT_TRUE(session.expired()); // no detached fetch retains a session/executor
    server.reset();
    EXPECT_LT(std::chrono::steady_clock::now() - start,
              RecordingServerStopTest::kStalledFetchDeadline + std::chrono::seconds(2));
    EXPECT_EQ(closedFuture.wait_for(std::chrono::milliseconds(500)), std::future_status::ready);
}

TEST(CandleHistoryPaging, OneSecondPagesReachOlderRetainedBars) {
    int argc = 1;
    char name[] = "candle-pages";
    char* argv[] = {name, nullptr};
    QCoreApplication app(argc, argv);
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    struct RestoreDirectory { QString path = QDir::currentPath(); ~RestoreDirectory() { QDir::setCurrent(path); } } restore;
    ASSERT_TRUE(QDir::setCurrent(directory.path()));
    ServerConfig config;
    config.recording.enabled = false;
    config.chart.timeframesMs = {1000, 60000};
    config.rollerShadow.products = {"BTC-USD", "ETH-USD"};
    ServerDataModel model(config);
    for (int second = 1; second <= 1001; ++second) {
        Trade trade{};
        trade.product_id = "BTC-USD";
        trade.timestamp = std::chrono::system_clock::time_point(std::chrono::seconds(second));
        trade.price = 100;
        trade.size = 1;
        model.onTrade(trade);
    }
    for (const int second : {1, 10, 20, 30}) {
        Trade trade{};
        trade.product_id = "ETH-USD";
        trade.timestamp = std::chrono::system_clock::time_point(std::chrono::seconds(second));
        trade.price = 100;
        trade.size = 1;
        model.onTrade(trade);
    }
    RecordingServerStopTest::checkCandlePages(model);
}

namespace {
struct ServerFixture {
    QTemporaryDir dir;
    ServerConfig config;
    std::unique_ptr<ServerDataModel> model;
    std::unique_ptr<Authenticator> auth;
    std::unique_ptr<SentinelStreamServer> server;
    bool init(int port = 0) {
        config.recording.enabled = false;
        config.tls.certFile = dir.path().toStdString() + "/cert.pem";
        config.tls.keyFile = dir.path().toStdString() + "/key.pem";
        if (!dir.isValid() || !writeSelfSignedCert(config.tls.certFile, config.tls.keyFile)) return false;
        model = std::make_unique<ServerDataModel>(config);
        auth = std::make_unique<Authenticator>(dir.path().toStdString() + "/no-credentials");
        server = std::make_unique<SentinelStreamServer>(*model, *auth, config, port);
        return true;
    }
};
} // namespace

TEST(StreamServerBind, DefaultIsLoopback) {
    int argc = 1; char name[] = "bind-default"; char* argv[] = {name, nullptr};
    QCoreApplication app(argc, argv);
    ServerFixture fixture;
    ASSERT_TRUE(fixture.init());
    fixture.server->start();
    const auto endpoint = RecordingServerStopTest::endpoint(*fixture.server);
    ASSERT_TRUE(endpoint.has_value());
    EXPECT_EQ(endpoint->address(), net::ip::make_address("127.0.0.1"));
    EXPECT_NE(endpoint->port(), 0);
    EXPECT_TRUE(RecordingServerStopTest::accepts(*fixture.server, endpoint->port()));
}

TEST(StreamServerBind, ExplicitIpv6AndWildcardAddressesAreHonoured) {
    int argc = 1; char name[] = "bind-explicit"; char* argv[] = {name, nullptr};
    QCoreApplication app(argc, argv);
    for (const auto* address : {"::1", "0.0.0.0", "::"}) {
        SCOPED_TRACE(address);
        ServerFixture fixture;
        fixture.config.bindAddress = address;
        ASSERT_TRUE(fixture.init());
        testing::internal::CaptureStderr();
        EXPECT_NO_THROW(fixture.server->start());
        const auto endpoint = RecordingServerStopTest::endpoint(*fixture.server);
        fixture.server->stop();
        const auto log = testing::internal::GetCapturedStderr();
        ASSERT_TRUE(endpoint.has_value());
        EXPECT_EQ(endpoint->address(), net::ip::make_address(address));
        EXPECT_NE(endpoint->port(), 0);
        EXPECT_NE(log.find(std::string("SentinelStreamServer listening: address=") + address), std::string::npos);
        if (endpoint->address().is_unspecified()) {
            EXPECT_NE(log.find("listening on all interfaces without client auth"), std::string::npos);
        } else {
            EXPECT_EQ(log.find("listening on all interfaces without client auth"), std::string::npos);
        }
    }
}

TEST(StreamServerBind, InvalidOrUnassignedAddressFailsStartup) {
    int argc = 1; char name[] = "bind-invalid"; char* argv[] = {name, nullptr};
    QCoreApplication app(argc, argv);
    ASSERT_FALSE(QNetworkInterface::allAddresses().contains(QHostAddress("192.0.2.1")));
    for (const auto* address : {"not-an-address", "localhost", "", "192.0.2.1"}) {
        SCOPED_TRACE(address);
        ServerFixture fixture;
        fixture.config.bindAddress = address;
        ASSERT_TRUE(fixture.init());
        EXPECT_THROW(SentinelStreamServer::validateBindAddress(fixture.config), std::exception);
        EXPECT_THROW(fixture.server->start(), std::exception);
        EXPECT_FALSE(RecordingServerStopTest::listening(*fixture.server));
    }
}

TEST(StreamServerBind, NativeAcceptedIpv6ZoneIdsAreHonoured) {
    int argc = 1; char name[] = "bind-zone"; char* argv[] = {name, nullptr};
    QCoreApplication app(argc, argv);
    int exercised = 0;
    for (const auto& interface : QNetworkInterface::allInterfaces()) {
        if (!interface.flags().testFlag(QNetworkInterface::IsUp)) continue;
        for (const auto& entry : interface.addressEntries()) {
            auto ip = entry.ip();
            if (ip.protocol() != QAbstractSocket::IPv6Protocol) continue;
            ip.setScopeId({});
            for (const auto& zone : {interface.name(), QString::number(interface.index())}) {
                const auto text = (ip.toString() + "%" + zone).toStdString();
                beast::error_code ec;
                const auto address = net::ip::make_address(text, ec);
                if (ec) continue;
                net::io_context ioc;
                tcp::acceptor probe(ioc);
                probe.open(tcp::v6(), ec);
                if (ec) continue;
                probe.bind({address, 0}, ec);
                if (ec) continue; // only require addresses this OS accepts
                SCOPED_TRACE(text);
                ServerFixture fixture;
                fixture.config.bindAddress = text;
                ASSERT_TRUE(fixture.init());
                EXPECT_EQ(SentinelStreamServer::validateBindAddress(fixture.config), address);
                ASSERT_TRUE(fixture.server->start());
                const auto bound = RecordingServerStopTest::endpoint(*fixture.server);
                ASSERT_TRUE(bound.has_value());
                EXPECT_EQ(bound->address().to_v6().to_bytes(), address.to_v6().to_bytes());
                ++exercised;
            }
        }
    }
    ASSERT_GT(exercised, 0) << "no scoped IPv6 address on an up interface accepted by native bind";
}

TEST(StreamServerBind, DownInterfaceAddressIsRejected) {
    int argc = 1; char name[] = "bind-down"; char* argv[] = {name, nullptr};
    QCoreApplication app(argc, argv);
    const auto upAddresses = QNetworkInterface::allAddresses();
    for (const auto& interface : QNetworkInterface::allInterfaces()) {
        if (interface.flags().testFlag(QNetworkInterface::IsUp)) continue;
        for (const auto& entry : interface.addressEntries()) {
            auto ip = entry.ip();
            ip.setScopeId({});
            const bool alsoOnUpInterface = std::any_of(upAddresses.begin(), upAddresses.end(),
                                                        [&ip](auto up) {
                                                            up.setScopeId({});
                                                            return up == ip;
                                                        });
            if (alsoOnUpInterface) continue;
            const auto text = ip.toString().toStdString();
            beast::error_code ec;
            const auto address = net::ip::make_address(text, ec);
            if (ec || address.is_unspecified()) continue;
            SCOPED_TRACE(interface.name().toStdString() + ": " + text);
            ServerConfig config;
            config.bindAddress = text;
            try {
                (void)SentinelStreamServer::validateBindAddress(config);
                FAIL() << "address on a down interface was accepted";
            } catch (const std::runtime_error& ex) {
                EXPECT_STREQ(ex.what(), "server.bind_address is not assigned to a local interface");
            }
            return;
        }
    }
    GTEST_SKIP() << "no parseable address unique to a down interface on this host";
}

TEST(StreamServerStartFailure, OccupiedPortReturnsFalseAndCanRetry) {
    int argc = 1; char name[] = "bind-occupied"; char* argv[] = {name, nullptr};
    QCoreApplication app(argc, argv);
    net::io_context ioc;
    tcp::acceptor blocker(ioc, {net::ip::make_address("127.0.0.1"), 0});
    const auto port = blocker.local_endpoint().port();
    ServerFixture fixture;
    ASSERT_TRUE(fixture.init(port));
    EXPECT_FALSE(fixture.server->start());
    EXPECT_FALSE(RecordingServerStopTest::listening(*fixture.server));
    auto before = std::chrono::steady_clock::now();
    fixture.server->stop();
    EXPECT_LT(std::chrono::steady_clock::now() - before, std::chrono::seconds(1));
    ServerFixture failedDestructor;
    ASSERT_TRUE(failedDestructor.init(port));
    EXPECT_FALSE(failedDestructor.server->start());
    before = std::chrono::steady_clock::now();
    failedDestructor.server.reset();
    EXPECT_LT(std::chrono::steady_clock::now() - before, std::chrono::seconds(1));
    blocker.close();
    ASSERT_TRUE(fixture.server->start());
    EXPECT_TRUE(RecordingServerStopTest::listening(*fixture.server));
    EXPECT_EQ(RecordingServerStopTest::port(*fixture.server), port);
}

TEST(StreamServerStartFailure, MissingTlsFilesReturnFalseAndCanRetry) {
    int argc = 1; char name[] = "bind-no-tls"; char* argv[] = {name, nullptr};
    QCoreApplication app(argc, argv);
    for (const bool missingKey : {false, true}) {
        SCOPED_TRACE(missingKey ? "key" : "cert");
        ServerFixture fixture;
        ASSERT_TRUE(fixture.init());
        const auto path = missingKey ? fixture.config.tls.keyFile : fixture.config.tls.certFile;
        std::filesystem::rename(path, path + ".saved");
        EXPECT_FALSE(fixture.server->start());
        EXPECT_FALSE(RecordingServerStopTest::listening(*fixture.server));
        auto before = std::chrono::steady_clock::now();
        fixture.server->stop();
        EXPECT_LT(std::chrono::steady_clock::now() - before, std::chrono::seconds(1));
        auto failed = std::make_unique<SentinelStreamServer>(*fixture.model, *fixture.auth, fixture.config, 0);
        EXPECT_FALSE(failed->start());
        before = std::chrono::steady_clock::now();
        failed.reset();
        EXPECT_LT(std::chrono::steady_clock::now() - before, std::chrono::seconds(1));
        std::filesystem::rename(path + ".saved", path);
        ASSERT_TRUE(fixture.server->start());
        EXPECT_TRUE(RecordingServerStopTest::listening(*fixture.server));
        EXPECT_NE(RecordingServerStopTest::port(*fixture.server), 0);
    }
}

// FM-154/FM-202: stop() queues the acceptor close on the I/O thread and then stops
// the I/O context. If that thread is busy, the close (and the aborted accept) stay
// queued and run after the next start(): the old close then closes the new listener
// and the accept loop spins on "Bad file descriptor".
TEST(RecordingServerStop, StaleStopWorkCannotCloseTheNextListener) {
    int argc = 1; char name[] = "stale-acceptor"; char* argv[] = {name, nullptr};
    QCoreApplication app(argc, argv);
    ServerFixture fixture;
    ASSERT_TRUE(fixture.init());
    auto& server = *fixture.server;
    for (int cycle = 0; cycle < 3; ++cycle) {
        server.start();
        ASSERT_TRUE(RecordingServerStopTest::listening(server)) << "cycle " << cycle;
        const auto port = RecordingServerStopTest::port(server);
        ASSERT_NE(port, 0) << "cycle " << cycle;
        EXPECT_TRUE(RecordingServerStopTest::accepts(server, port)) << "cycle " << cycle;
        const auto drained = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (RecordingServerStopTest::sessionCount(server) != 0 && std::chrono::steady_clock::now() < drained)
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        // Hold the I/O thread so stop() stops the context before its close can run.
        std::promise<void> entered, release;
        auto gate = release.get_future().share();
        net::post(RecordingServerStopTest::ioContext(server), [&entered, gate] { entered.set_value(); gate.wait(); });
        ASSERT_EQ(entered.get_future().wait_for(std::chrono::seconds(3)), std::future_status::ready);
        auto stopped = std::async(std::launch::async, [&] { server.stop(); });
        const bool ioStopped = RecordingServerStopTest::waitIoStopped(server);
        release.set_value();
        ASSERT_TRUE(ioStopped);
        ASSERT_EQ(stopped.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    }
    server.start();
    EXPECT_TRUE(RecordingServerStopTest::listening(server)) << "stale shutdown work closed the new listener";
    const auto port = RecordingServerStopTest::port(server);
    ASSERT_NE(port, 0);
    EXPECT_TRUE(RecordingServerStopTest::accepts(server, port));
    server.stop();
}

// The same lifecycle without forcing the order: back-to-back start/stop while
// background clients keep connecting, so stop() races accepted sessions on the
// I/O thread. Every start must listen and accept.
TEST(RecordingServerStop, StartStopLoopUnderClientChurnKeepsAccepting) {
    int argc = 1; char name[] = "acceptor-churn"; char* argv[] = {name, nullptr};
    QCoreApplication app(argc, argv);
    ServerFixture fixture;
    ASSERT_TRUE(fixture.init());
    auto& server = *fixture.server;
    std::atomic<unsigned short> target{0};
    std::atomic<bool> done{false};
    std::vector<std::thread> clients;
    struct JoinClients {
        std::atomic<bool>& done; std::vector<std::thread>& threads;
        ~JoinClients() { done = true; for (auto& t : threads) t.join(); }
    } joinClients{done, clients};
    for (int i = 0; i < 3; ++i) {
        clients.emplace_back([&] {
            net::io_context ioc;
            while (!done) {
                const auto port = target.load();
                if (port == 0) { std::this_thread::sleep_for(std::chrono::microseconds(200)); continue; }
                tcp::socket socket(ioc);
                beast::error_code ec;
                socket.connect({net::ip::make_address("127.0.0.1"), port}, ec);
                // Reset instead of FIN: thousands of TIME_WAIT sockets would exhaust the
                // ephemeral ports and fail the next start() with EADDRNOTAVAIL.
                if (!ec) socket.set_option(net::socket_base::linger(true, 0), ec);
                socket.close(ec);
                std::this_thread::sleep_for(std::chrono::microseconds(500));
            }
        });
    }
    for (int cycle = 0; cycle < 40; ++cycle) {
        server.start();
        ASSERT_TRUE(RecordingServerStopTest::listening(server)) << "cycle " << cycle;
        const auto port = RecordingServerStopTest::port(server);
        ASSERT_NE(port, 0) << "cycle " << cycle;
        target = port;
        EXPECT_TRUE(RecordingServerStopTest::accepts(server, port)) << "cycle " << cycle;
        server.stop(); // clients keep connecting while the server stops
    }
}

// An accept that fails at once (here: a closed listener, which returns EBADF) must
// not retry in a tight loop on the I/O thread. Before the backoff, this loop made
// tens of thousands of attempts per second and logged one error per attempt.
TEST(RecordingServerStop, FailingAcceptBacksOffInsteadOfSpinning) {
    int argc = 1; char name[] = "accept-backoff"; char* argv[] = {name, nullptr};
    QCoreApplication app(argc, argv);
    ServerFixture fixture;
    ASSERT_TRUE(fixture.init());
    auto& server = *fixture.server;
    server.start();
    ASSERT_TRUE(RecordingServerStopTest::listening(server));
    ASSERT_TRUE(RecordingServerStopTest::closeListener(server));
    const auto sampled = RecordingServerStopTest::acceptAttemptsDuring(server, std::chrono::milliseconds(600));
    ASSERT_TRUE(sampled.has_value()) << "the I/O thread did not report accept attempts";
    const auto attempts = *sampled;
    // Backoff schedule: one immediate retry, then waits of 10, 20, 40, 80, 160, 320 ms,
    // so at most 7 attempts fit in 600 ms of I/O-thread time (8 only after 1270 ms).
    // Load only delays the timers.
    EXPECT_LE(attempts, 8) << attempts << " accept attempts in 600 ms on a closed listener";
    EXPECT_FALSE(RecordingServerStopTest::listening(server));
    const auto start = std::chrono::steady_clock::now();
    server.stop(); // the pending retry wait must not delay shutdown
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(1));
    server.start(); // a closed listener does not poison the next start
    EXPECT_TRUE(RecordingServerStopTest::listening(server));
    const auto port = RecordingServerStopTest::port(server);
    ASSERT_NE(port, 0);
    EXPECT_TRUE(RecordingServerStopTest::accepts(server, port));
    server.stop();
}

// Review r1: an accept completion passed the running check, then stop() took its
// session snapshot before the completion registered the session. Nobody stopped that
// session; its socket and queued handshake survived into the next start().
TEST(RecordingServerStop, AcceptRacingStopLeavesNoSessionBehind) {
    int argc = 1; char name[] = "accept-vs-stop"; char* argv[] = {name, nullptr};
    QCoreApplication app(argc, argv);
    ServerFixture fixture;
    ASSERT_TRUE(fixture.init());
    auto& server = *fixture.server;
    // The hook owns its state: a late accept during teardown must not touch locals of
    // this test that an early ASSERT already destroyed.
    struct HookState {
        std::promise<void> entered, release;
        std::shared_future<void> gate = release.get_future().share();
        std::atomic<bool> armed{true};
        std::once_flag opened;
        void open() { std::call_once(opened, [this] { release.set_value(); }); }
    };
    auto hook = std::make_shared<HookState>();
    auto enteredFuture = hook->entered.get_future();
    // Destroyed before the fixture: every exit path opens the gate before the server's
    // destructor joins the I/O thread.
    struct OpenGate { std::shared_ptr<HookState> state; ~OpenGate() { state->open(); } } openGate{hook};
    RecordingServerStopTest::beforeSessionAdmit(server, [hook] {
        if (!hook->armed.exchange(false)) return;
        hook->entered.set_value();
        hook->gate.wait();
    });
    server.start();
    const auto port = RecordingServerStopTest::port(server);
    ASSERT_NE(port, 0);
    net::io_context ioc;
    tcp::socket client(ioc); // stays connected and idle, so its session cannot end by itself
    beast::error_code ec;
    client.connect({net::ip::make_address("127.0.0.1"), port}, ec);
    ASSERT_FALSE(ec) << ec.message();
    ASSERT_EQ(enteredFuture.wait_for(std::chrono::seconds(3)), std::future_status::ready);
    // stop() snapshots sessions and stops the I/O context while the completion is parked.
    auto stopped = std::async(std::launch::async, [&] { server.stop(); });
    const bool ioStopped = RecordingServerStopTest::waitIoStopped(server);
    hook->open(); // before any ASSERT: the stop() future's destructor waits for the join
    ASSERT_TRUE(ioStopped);
    ASSERT_EQ(stopped.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    EXPECT_EQ(RecordingServerStopTest::sessionCount(server), 0u) << "a session admitted after the shutdown snapshot survived stop()";
    // The refused session closed its socket: the idle client sees EOF or a reset.
    client.non_blocking(true, ec);
    char byte = 0;
    const auto readDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    do {
        client.read_some(net::buffer(&byte, 1), ec);
        if (ec == net::error::would_block) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    } while (ec == net::error::would_block && std::chrono::steady_clock::now() < readDeadline);
    EXPECT_TRUE(ec == net::error::eof || ec == net::error::connection_reset) << ec.message();
    server.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    EXPECT_EQ(RecordingServerStopTest::sessionCount(server), 0u) << "an old session resumed on restart";
    const auto restarted = RecordingServerStopTest::port(server);
    ASSERT_NE(restarted, 0);
    EXPECT_TRUE(RecordingServerStopTest::accepts(server, restarted));
    client.close(ec);
    server.stop();
}

// Private retained-tape invariant, shared with the trade-overlay test fixture.
struct TradeOverlayModelTest {
    static void seedBusy(ServerDataModel& model, int64_t now) {
        std::lock_guard lock(model.m_tradeMutex);
        auto& tape = model.m_recentTrades["BTC-USD"];
        for (size_t i = 0; i <= trade_overlay::kMaxTrades; ++i)
            tape.push_back({now - 1, 100, 2, AggressorSide::Buy});
    }
    static int64_t retention(const ServerDataModel& model) { return model.m_tradeRetentionMs; }
};

TEST(ServerChartConfig, NeutralKeysKeepDefaultsNormalizationAndRetention) {
    int argc = 1;
    char name[] = "chart-config";
    char* argv[] = {name, nullptr};
    QCoreApplication app(argc, argv);
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const ServerConfig defaults;
    EXPECT_EQ(defaults.chart.timeframesMs,
              (std::vector<int64_t>{1000, 60000, 300000, 900000, 3600000, 14400000, 86400000}));
    EXPECT_EQ(defaults.chart.defaultTimeframeMs, 0);
    EXPECT_EQ(defaults.tradeOverlays.retentionColumns, 5120);
    for (bool wrapped : {false, true}) {
        QFile file(dir.filePath("config.yaml"));
        ASSERT_TRUE(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const QByteArray prefix = wrapped ? "  " : "";
        if (wrapped) file.write("server:\n");
        for (const auto& line : QByteArray("chart:\n  timeframes_ms: [2000, -1, 1000, 2000, 0]\n"
                "  default_timeframe_ms: 3000\ntrade_overlays:\n  retention_columns: 2048\n"
                "  grid_width: [ignored, removed]\n  grid_height: 17\n  footprint_timeframe_ms: [ignored, removed]\nrecording:\n  enabled: false\n").split('\n')) {
            if (!line.isEmpty()) file.write(prefix + line + '\n');
        }
        file.close();
        ServerConfig config;
        ASSERT_TRUE(ConfigLoader::loadServerConfig(file.fileName().toStdString(), &config));
        EXPECT_EQ(config.chart.timeframesMs, (std::vector<int64_t>{1000, 2000}));
        EXPECT_EQ(config.chart.defaultTimeframeMs, 3000);
        EXPECT_EQ(config.tradeOverlays.retentionColumns, 2048);
        EXPECT_EQ(config.tradeOverlays.gridHeight, 17);
        ServerDataModel model(config);
        EXPECT_EQ(TradeOverlayModelTest::retention(model), 2 * 3000 * 2048);
        config.chart.defaultTimeframeMs = 0;
        config.tradeOverlays.retentionColumns = 1;
        ServerDataModel minimumColumns(config);
        EXPECT_EQ(TradeOverlayModelTest::retention(minimumColumns), 2 * 2000 * 1024);
        config.chart.timeframesMs = {86400000};
        ServerDataModel maximumWindow(config);
        EXPECT_EQ(TradeOverlayModelTest::retention(maximumWindow), 86400000);
    }
}

TEST(ServerChartConfig, WireUsesNeutralFieldsAndRetainsCapabilityFilter) {
    ServerConfig config;
    config.chart.timeframesMs = {1000, 60000, 300000, 3600000, 5400000, 7200000};
    config.chart.defaultTimeframeMs = 60000;
    config.tradeOverlays.retentionColumns = 8192;
    const auto wire = buildServerConfigPayload(config, true);
    // Pin the complete config message: only these keys and values cross the wire.
    EXPECT_EQ(wire.dump(), (nlohmann::json{
        {"type", "server_config"}, {"schema_version", protocol::SentinelProtocol::kServerConfigSchemaVersion},
        {"trade_overlays", {{"retention_columns", 8192},
                            {"grid_height", config.tradeOverlays.gridHeight},
                            {"tick_size", config.tradeOverlays.tickSize}}},
        {"chart", {{"timeframes_ms", config.chart.timeframesMs},
                   {"served_timeframes_ms", {1000, 60000, 300000, 3600000, 5400000, 7200000}},
                   {"default_timeframe_ms", 60000}}},
        {"orderbook", {{"tick_size", config.orderbook.tickSize},
                       {"band_pct", config.orderbook.bandPct}}},
        {"candles", {{"update_bps_fast", config.candles.bpsFast},
                     {"update_tick_mult_fast", config.candles.tickMultFast},
                     {"update_silence_ms_fast", config.candles.silenceMsFast},
                     {"update_volume_fast", config.candles.volumeFast},
                     {"update_tick_size", config.candles.tickSize},
                     {"update_coalesce_ms", config.candles.coalesceMs}}},
        {"default_symbols", config.defaultSymbols},
        {"recording", {{"available", true}, {"layers", {"near", "deep"}},
                       {"timeframes_ms", {60000, 300000, 3600000, 7200000}},
                       {"size_floor", config.recording.sizeFloor},
                       {"codes_per_octave", config.recording.codesPerOctave}}}
    }).dump());
    EXPECT_EQ(wire.at("schema_version"), 2);
    EXPECT_FALSE(wire.contains("heatmap"));
    EXPECT_FALSE(wire.contains("timeframes_ms"));
    EXPECT_EQ(wire.at("chart").at("timeframes_ms"), config.chart.timeframesMs);
    EXPECT_EQ(wire.at("chart").at("default_timeframe_ms"), 60000);
    EXPECT_EQ(wire.at("chart").at("served_timeframes_ms"),
              (std::vector<int64_t>{1000, 60000, 300000, 3600000, 5400000, 7200000}));
    EXPECT_EQ(wire.at("trade_overlays"), (nlohmann::json{
        {"retention_columns", 8192},
        {"grid_height", config.tradeOverlays.gridHeight}, {"tick_size", config.tradeOverlays.tickSize}}));
    const auto& capability = wire.at("recording");
    EXPECT_TRUE(capability.at("available"));
    EXPECT_EQ(capability.at("layers"), (std::vector<std::string>{"near", "deep"}));
    EXPECT_EQ(capability.at("timeframes_ms"), (std::vector<int64_t>{60000, 300000, 3600000, 7200000}));
    EXPECT_EQ(capability.at("size_floor"), config.recording.sizeFloor);
    EXPECT_EQ(capability.at("codes_per_octave"), config.recording.codesPerOctave);
    config.chart.defaultTimeframeMs = 0;
    const auto fallback = buildServerConfigPayload(config, false);
    EXPECT_FALSE(fallback.at("chart").contains("default_timeframe_ms"));
    EXPECT_EQ(fallback.at("chart").at("served_timeframes_ms"), wire.at("chart").at("served_timeframes_ms"));
    EXPECT_FALSE(fallback.at("recording").at("available"));
}

// The served list is every configured timeframe the candle handlers answer: 100 ms and 1 s
// from RAM, minute multiples from REST. The default timeframe does not narrow it, so the
// production default 60000 still offers the sub-minute RAM timeframes.
TEST(ServerChartConfig, ServedTimeframesAreEveryConfiguredTimeframeTheServerAnswers) {
    ServerConfig config;
    config.chart.timeframesMs = {100, 1000, 60000, 300000, 900000, 3600000, 14400000, 86400000};
    for (const int64_t defaultTf : {int64_t(60000), int64_t(1000), int64_t(0)}) {
        config.chart.defaultTimeframeMs = defaultTf;
        EXPECT_EQ(buildServerConfigPayload(config, true).at("chart").at("served_timeframes_ms"),
                  config.chart.timeframesMs) << "default=" << defaultTf;
    }
    // Configured values no candle handler answers are not advertised.
    config.chart.timeframesMs = {100, 250, 1000, 1500, 2000, 60000, 90000, 120000};
    config.chart.defaultTimeframeMs = 60000;
    EXPECT_EQ(buildServerConfigPayload(config, true).at("chart").at("served_timeframes_ms"),
              (std::vector<int64_t>{100, 1000, 60000, 120000}));
}

TEST(TradeOverlayServer, RetainedTradesPublishOnlyTpoAndVolumeProfile) {
    int argc = 1;
    char name[] = "independent-overlays";
    char* argv[] = {name, nullptr};
    QCoreApplication app(argc, argv);
    ServerConfig config;
    config.recording.enabled = false;
    config.tradeOverlays.gridHeight = 32;
    config.tradeOverlays.tickSize = 1;
    struct ClockModel : ServerDataModel {
        using ServerDataModel::ServerDataModel;
        int64_t exchangeNowMs() const override { return recording::kHmc2MinMs + 61000; }
    } model(config);
    EXPECT_EQ(model.metaObject()->indexOfSignal("heatmapSliceReady(HeatmapSlice)"), -1);
    Trade trade{};
    trade.product_id = "BTC-USD";
    trade.price = 100;
    trade.size = 2;
    trade.side = AggressorSide::Buy;
    trade.timestamp = std::chrono::system_clock::time_point(std::chrono::milliseconds(model.exchangeNowMs() - 1000));
    model.onTrade(trade);
    QTemporaryDir dir;
    Authenticator auth(dir.path().toStdString() + "/no-credentials");
    SentinelStreamServer server(model, auth, config, 0);
    RecordingServerStopTest::checkIndependentOverlays(server, model);
}

TEST(TradeOverlayServer, LiveFailuresReachClientQueue) {
    int argc = 1;
    char name[] = "live-overlay-errors";
    char* argv[] = {name, nullptr};
    QCoreApplication app(argc, argv);
    ServerConfig config;
    config.recording.enabled = false;
    ServerDataModel model(config);
    QTemporaryDir dir;
    Authenticator auth(dir.path().toStdString() + "/no-credentials");
    for (bool queueFull : {false, true}) {
        SentinelStreamServer server(model, auth, config, 0);
        RecordingServerStopTest::checkLiveOverlayFailure(server, model, queueFull);
    }
}

TEST(TradeOverlayServer, BusySessionPublishesFullVolumeThroughWorkerAndClientQueue) {
    int argc = 1;
    char name[] = "busy-live-overlay";
    char* argv[] = {name, nullptr};
    QCoreApplication app(argc, argv);
    ServerConfig config;
    config.recording.enabled = false;
    config.tradeOverlays.gridHeight = 32;
    config.tradeOverlays.tickSize = 1;
    struct ClockModel : ServerDataModel {
        using ServerDataModel::ServerDataModel;
        int64_t exchangeNowMs() const override { return recording::kHmc2MinMs + 61000; }
    } model(config);
    TradeOverlayModelTest::seedBusy(model, model.exchangeNowMs());
    QTemporaryDir dir;
    Authenticator auth(dir.path().toStdString() + "/no-credentials");
    SentinelStreamServer server(model, auth, config, 0);
    RecordingServerStopTest::checkIndependentOverlays(server, model, 2 * (trade_overlay::kMaxTrades + 1));
}
