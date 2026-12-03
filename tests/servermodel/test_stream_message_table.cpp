// Protocol characterization: exercise every client message through the dispatcher,
// without sockets, workers or provider I/O. This also runs against the if/else dispatcher.
#include "protocol/StreamSession.hpp"
#include "protocol/SentinelStreamServer.hpp"
#include <QByteArray>
#include "marketdata/rest/CoinbaseRestClient.hpp"
#include "servermodel/SessionManager.hpp"
#include "LogString.hpp"
#include "SentinelLogging.hpp"
#include "flow/FlowCodec.hpp"
#include "protocol/FlowChunkWire.hpp"
#include "protocol/TradeHistoryWire.hpp"
#include <boost/asio/strand.hpp>
#include "marketdata/auth/Authenticator.hpp"
#include <QCoreApplication>
#include <QScopeGuard>
#include <gtest/gtest.h>

using Json = nlohmann::json;

namespace {
std::vector<QString>* capturedUnknownLogs = nullptr;
void captureUnknownLog(QtMsgType, const QMessageLogContext&, const QString& text) {
    if (capturedUnknownLogs && text.contains("Unsupported stream message type:"))
        capturedUnknownLogs->push_back(text);
}
}

struct StreamMessageTableTest : testing::Test {
    int argc = 1;
    char name[24] = "stream-message-table";
    char* argv[2] = {name, nullptr};
    QCoreApplication app{argc, argv};
    ServerConfig config = [] {
        ServerConfig cfg;
        cfg.recording.enabled = false;
        cfg.rollerShadow.products = {"BTC-USD"};
        cfg.chart.timeframesMs = {1000, 60000};
        return cfg;
    }();
    ServerDataModel model{config};
    Authenticator auth{"/private/tmp/sentinel-message-table-no-credentials"};
    SentinelStreamServer server{model, auth, config, 0};
    std::vector<std::string> frames;

    void checkNonObjectsAndExceptions();
    void checkWriteCharge();
    void checkHundredUnknown();

    void poll() { server.m_ioc.restart(); server.m_ioc.poll(); }

    using Check = std::function<void(Session&)>;
    void message(const char* type, Json body, Check check, Check prepare = [](Session&) {}) {
        SCOPED_TRACE(type);
        frames.clear();
        auto session = std::make_shared<Session>(tcp::socket(net::make_strand(server.m_ioc)),
                                                 server.m_sslCtx, model, &server);
        session->transportForTest_ = [this](const std::string& frame, bool, auto complete) {
            complete({});
            frames.push_back(frame);
        };
        prepare(*session);
        body["type"] = type;
        session->handle_message(body.dump());
        poll();
        check(*session);
        EXPECT_FALSE(session->closing_.load());
        session->beginClose("message table fixture cleanup");
    }
    static Json unknownError(const std::string& type) {
        return {{"type", "error"}, {"context", "unknown_type"}, {"code", "unknown_type"},
                {"request_type", type}, {"message", "unsupported message type"}};
    }
    void unsupported(Json body, Json expected) {
        SCOPED_TRACE(body.dump());
        message("unsubscribe", {{"symbol", "BTC-USD"}}, [&](Session& s) {
            s.handle_message(body.dump());
            poll();
            ASSERT_EQ(frames.size(), 1u);
            EXPECT_EQ(Json::parse(frames.front()), expected); // exact fields, including req omission
            EXPECT_EQ(s.pendingWriteBytes_.load(), 0u);
            EXPECT_EQ(server.m_pendingDiskTasks.load(), 0u);
            EXPECT_EQ(server.m_pendingNetworkTasks.load(), 0u);
            s.subscriptions_.insert("BTC-USD");
            s.handle_message(R"({"type":"unsubscribe","symbol":"BTC-USD"})");
            poll();
            EXPECT_FALSE(s.subscriptions_.contains("BTC-USD"));
            EXPECT_EQ(frames.size(), 1u);
        });
    }
    void chunkRefusal(uint64_t req, const char* reason) {
        ASSERT_EQ(frames.size(), 1u);
        const auto& bytes = frames.front();
        const auto envelope = heatmap::decodeChunkEnvelope(
            {reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()});
        EXPECT_EQ(envelope.requestId, req);
        const auto& frame = envelope.chunk;
        EXPECT_EQ(frame.error, heatmap::ChunkError::Unavailable);
        EXPECT_EQ(frame.message, reason);
    }
    void checkAll() {
        server.setFeedAdmissionHandler([](const std::string&) {
            return SentinelStreamServer::FeedAdmission::Accepted;
        });
        message("subscribe", {{"symbol", "BTC-USD"}}, [&](Session& s) {
            EXPECT_TRUE(s.subscriptions_.contains("BTC-USD"));
            ASSERT_FALSE(frames.empty());
            EXPECT_EQ(Json::parse(frames.front()).at("type"), "ack");
        });
        message("candle_live_select", {{"symbol", "BTC-USD"}, {"timeframe_ms", 60000}, {"selection", 1}},
            [&](Session& s) { EXPECT_EQ(s.candleSymbol_, "BTC-USD"); EXPECT_EQ(s.candleTimeframeMs_, 60000); });
        message("flow_history_request", {{"req", 1}, {"symbol", "BTC-USD"}, {"timeframe_ms", 1000},
                {"end_time_ms", 60000}, {"limit", 1}},
            [&](Session& s) { EXPECT_TRUE(s.flowHistoryBusy_); });
        message("trade_history_request", {{"req", 2}, {"symbol", "BTC-USD"}, {"start_ms", 0}, {"end_ms", 1000}},
            [&](Session&) {
                ASSERT_EQ(frames.size(), 1u);
                const auto& bytes = frames.front();
                const auto page = protocol::tradewire::decode(
                    {reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()});
                EXPECT_EQ(page.req, 2u);
                EXPECT_EQ(page.reason, "busy"); // valid body, no history pool in this fixture
            });
        message("flow_live_subscribe", {{"sub", 3}, {"symbol", "BTC-USD"}, {"timeframe_ms", 1000}},
            [&](Session& s) { EXPECT_TRUE(s.flowViews_.contains(3)); });
        auto flow = std::make_shared<FlowSubscription>();
        flow->sub = 3;
        message("flow_live_unsubscribe", {{"sub", 3}}, [&](Session& s) {
            EXPECT_FALSE(s.flowViews_.contains(3)); EXPECT_FALSE(flow->active.load());
        }, [&](Session& s) { s.flowViews_[3] = flow; });
        message("heatmap_live_subscribe", {{"sub", 4}, {"symbol", "BTC-USD"},
                {"sources", {"hmc2.deep"}}, {"since_ms", 0}},
            [&](Session&) { chunkRefusal(4, "recording live unavailable"); });
        auto raw = std::make_shared<recording::LiveService::RawSubscription>(
            recording::RawTailView{}, recording::LiveService::RawDeliver{});
        message("heatmap_live_unsubscribe", {{"symbol", "BTC-USD"}}, [&](Session& s) {
            EXPECT_TRUE(s.rawViews_.empty()); EXPECT_FALSE(raw->active.load());
        }, [&](Session& s) { s.rawViews_["BTC-USD"] = raw; });
        message("chunk_request", {{"req", 5}, {"instrument", "coinbase:BTC-USD"}, {"channel", "flow.rows"},
                {"level_ms", 60000}, {"price_step", 1}, {"starts", {recording::kHmc2MinMs}}},
            [&](Session&) {
                ASSERT_EQ(frames.size(), 1u);
                const auto& bytes = frames.front();
                const auto envelope = protocol::chunks::decodeEnvelope(
                    {reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()});
                EXPECT_EQ(envelope.requestId, 5u);
                const auto& frame = std::get<protocol::chunks::Frame>(envelope.frame);
                EXPECT_EQ(frame.error, heatmap::ChunkError::Unavailable);
                EXPECT_EQ(frame.message, "flow chunks unavailable");
            });
        message("chunk_availability_subscribe", {{"instruments", Json::array()}}, [&](Session&) {
            ASSERT_EQ(frames.size(), 1u);
            EXPECT_EQ(Json::parse(frames.front()), (Json{{"type", "error"},
                {"context", "chunk_availability_subscribe"}, {"message", "flow chunks unavailable"}}));
        });
        message("heatmap_chunk_request", {{"req", 6}, {"symbol", "BTC-USD"}, {"source", "hmc2.deep"},
                {"level_ms", 60000}, {"starts", {recording::kHmc2MinMs}}},
            [&](Session&) { chunkRefusal(6, "recording chunks unavailable"); });
        message("tpo_history_request", {{"symbol", "BTC-USD"}, {"request_id", "page"},
                {"timeframe_ms", 1800000}, {"count", 1}}, [&](Session& s) {
            ASSERT_EQ(s.overlayHistory_.size(), 1u);
            EXPECT_EQ(s.overlayHistory_.front().requestId, "page");
            EXPECT_TRUE(s.tpoRequestCancel_.contains("page"));
        }, [](Session& s) { s.subscriptions_.insert("BTC-USD"); });
        auto cancelled = std::make_shared<std::atomic_bool>(false);
        message("tpo_history_cancel", {{"symbol", "BTC-USD"}, {"request_id", "page"}}, [&](Session& s) {
            EXPECT_TRUE(cancelled->load()); EXPECT_TRUE(s.tpoRequestCancel_.empty());
        }, [&](Session& s) { s.tpoRequestCancel_["page"] = cancelled; });
        message("candle_history_request", {{"symbol", "BTC-USD"}, {"timeframe_ms", 1000},
                {"end_time_ms", 60000}, {"limit", 1}}, [&](Session&) {
            ASSERT_EQ(frames.size(), 1u);
            EXPECT_EQ(Json::parse(frames.front()).at("type"), "candle_history_chunk");
        });
        server.m_tradingSession = std::make_unique<trading::LiveTradingSession>(
            [](const std::string&) { return 100.0; }, 0.0);
        message("trade_command", {{"action", "PLACE_ORDER"}, {"command_id", "order"}, {"symbol", "BTC-USD"},
                {"side", "BUY"}, {"order_type", "LIMIT"}, {"qty", 1.0}, {"price", 90.0}}, [&](Session&) {
            const auto snapshot = server.tradingSession().snapshot();
            ASSERT_EQ(snapshot.openOrders.size(), 1u);
            EXPECT_EQ(snapshot.openOrders.front().symbol, "BTC-USD");
        });
        server.tradingSession().registerAlgo(std::make_unique<trading::AvendellaMM>());
        message("algo_command", {{"action", "start"}, {"algo_id", "AvendellaMM"}, {"symbol", "BTC-USD"}},
            [&](Session&) { EXPECT_EQ(server.tradingSession().runningAlgos().size(), 1u); });
        message("unsubscribe", {{"symbol", "BTC-USD"}}, [&](Session& s) {
            EXPECT_FALSE(s.subscriptions_.contains("BTC-USD"));
        }, [](Session& s) { s.subscriptions_.insert("BTC-USD"); });

        // Unsupported objects get one error; malformed JSON still gets no reply.
        // Follow each input with a supported request on that same session.
        for (const auto& input : {R"({"type":"unknown_message"})", R"({})", R"({"type":)"}) {
            SCOPED_TRACE(input);
            message("unsubscribe", {{"symbol", "BTC-USD"}}, [&](Session& s) {
                frames.clear();
                s.handle_message(input);
                poll();
                if (std::string(input) == R"({"type":)") {
                    EXPECT_TRUE(frames.empty());
                } else {
                    ASSERT_EQ(frames.size(), 1u);
                    EXPECT_EQ(Json::parse(frames.front()), unknownError(
                        std::string(input) == "{}" ? "" : "unknown_message"));
                }
                frames.clear();
                EXPECT_FALSE(s.closing_.load());
                s.handle_message(R"({"type":"subscribe","symbol":"BTC-USD"})");
                poll();
                EXPECT_TRUE(s.subscriptions_.contains("BTC-USD"));
                ASSERT_FALSE(frames.empty());
                EXPECT_EQ(Json::parse(frames.front()).at("type"), "ack");
            });
        }
    }
};

TEST_F(StreamMessageTableTest, UnknownTypeWithControlsKeepsExactWireReplyAndOneLogLine) {
    // The warning has a function-local throttle; this must be the binary's first unknown type.
    std::vector<QString> logs;
    capturedUnknownLogs = &logs;
    const auto previous = qInstallMessageHandler(captureUnknownLog);
    const auto restore = qScopeGuard([&] {
        qInstallMessageHandler(previous);
        capturedUnknownLogs = nullptr;
    });
    const std::string type("odd\0\n", 5);
    const auto longType = type + std::string(70, 'x');
    unsupported({{"type", longType}}, unknownError(longType.substr(0, 64)));
    unsupported({{"type", type}}, unknownError(type));
    ASSERT_EQ(logs.size(), 1u);
    EXPECT_FALSE(logs.front().contains('\n'));
    EXPECT_TRUE(logs.front().contains("type=\"odd\\u0000\\n")) << logs.front().toStdString();
    EXPECT_TRUE(logs.front().endsWith("\"...")) << logs.front().toStdString();
}

TEST_F(StreamMessageTableTest, EveryClientMessageReachesItsHandlerAndUnknownStaysUsable) { checkAll(); }

TEST_F(StreamMessageTableTest, MissingAndNonStringTypesGetOneError) {
    unsupported(Json::object(), unknownError(""));
    for (const Json& type : {Json(nullptr), Json(false), Json(42), Json(1.5),
                             Json::array({"subscribe"}), Json{{"name", "subscribe"}}, Json("")}) {
        unsupported({{"type", type}, {"body", "must not be echoed"}}, unknownError(""));
    }
}

TEST_F(StreamMessageTableTest, UnknownTypeIsTruncatedAtUtf8Boundary) {
    unsupported({{"type", std::string(64, 'a')}}, unknownError(std::string(64, 'a')));
    unsupported({{"type", std::string(100, 'a')}}, unknownError(std::string(64, 'a')));
    for (const std::string character : {"é", "€", "😀"}) {
        for (size_t prefix = 60; prefix <= 65; ++prefix) {
            const auto type = std::string(prefix, 'a') + character + "tail";
            const auto expected = prefix + character.size() <= 64
                ? type.substr(0, 64) : std::string(std::min(prefix, size_t{64}), 'a');
            unsupported({{"type", type}}, unknownError(expected));
        }
    }
}

TEST_F(StreamMessageTableTest, UnknownTypeEchoesOnlyUnsignedRequestIds) {
    for (const Json& body : {Json{{"type", "unknown_message"}}, Json::object(), Json{{"type", false}}}) {
        for (const uint64_t req : {uint64_t{0}, uint64_t{42}, std::numeric_limits<uint64_t>::max()}) {
            auto request = body;
            request["req"] = req;
            auto expected = unknownError(body.value("type", Json()) == "unknown_message" ? "unknown_message" : "");
            expected["req"] = req;
            unsupported(request, expected);
        }
        for (const Json& req : {Json(-1), Json("42"), Json(42.0), Json(nullptr), Json(true),
                                Json::array(), Json::object()}) {
            auto request = body;
            request["req"] = req;
            unsupported(request, unknownError(body.value("type", Json()) == "unknown_message" ? "unknown_message" : ""));
        }
        unsupported(body, unknownError(body.value("type", Json()) == "unknown_message" ? "unknown_message" : ""));
    }
}

void StreamMessageTableTest::checkNonObjectsAndExceptions() {
    for (const auto* input : {R"({"type":)", "[]", "[1,2]", "42", "1.5", R"("subscribe")", "null", "true",
                              R"({"type":"unsubscribe","symbol":42})"}) {
        SCOPED_TRACE(input);
        message("unsubscribe", {{"symbol", "BTC-USD"}}, [&](Session& s) {
            s.handle_message(input);
            poll();
            EXPECT_TRUE(frames.empty());
            EXPECT_FALSE(s.closing_.load());
            // Check that dispatch still works after the parse/value/handler exception.
            s.handle_message(R"({"type":"unknown_message"})");
            poll();
            ASSERT_EQ(frames.size(), 1u);
            EXPECT_EQ(Json::parse(frames.front()), unknownError("unknown_message"));
            s.subscriptions_.insert("BTC-USD");
            s.handle_message(R"({"type":"unsubscribe","symbol":"BTC-USD"})");
            poll();
            EXPECT_FALSE(s.subscriptions_.contains("BTC-USD"));
            EXPECT_EQ(frames.size(), 1u);
        });
    }
}

void StreamMessageTableTest::checkWriteCharge() {
    message("unsubscribe", {{"symbol", "BTC-USD"}}, [&](Session& s) {
        std::function<void(beast::error_code)> completion;
        s.transportForTest_ = [&](const std::string& frame, bool binary, auto complete) {
            EXPECT_FALSE(binary);
            frames.push_back(frame);
            completion = std::move(complete);
        };
        s.handle_message(R"({"type":"unknown_message","req":17})");
        auto expected = unknownError("unknown_message");
        expected["req"] = uint64_t{17};
        EXPECT_EQ(s.pendingWriteBytes_.load(), expected.dump().size()); // charged before dispatch
        poll();
        ASSERT_EQ(frames.size(), 1u);
        EXPECT_EQ(Json::parse(frames.front()), expected);
        EXPECT_EQ(s.pendingWriteBytes_.load(), frames.front().size());
        ASSERT_EQ(s.write_queue_.size(), 1u);
        EXPECT_FALSE(s.write_queue_.front().chunk);
        EXPECT_FALSE(s.write_queue_.front().rawLive);
        ASSERT_TRUE(completion);
        completion({});
        poll();
        EXPECT_EQ(s.pendingWriteBytes_.load(), 0u);
        EXPECT_TRUE(s.write_queue_.empty());
    });
}

void StreamMessageTableTest::checkHundredUnknown() {
    message("unsubscribe", {{"symbol", "BTC-USD"}}, [&](Session& s) {
        for (uint64_t req = 0; req < 100; ++req)
            s.handle_message(Json{{"type", "unknown_message"}, {"req", req}}.dump());
        poll();
        ASSERT_EQ(frames.size(), 100u);
        for (uint64_t req = 0; req < 100; ++req) {
            auto expected = unknownError("unknown_message");
            expected["req"] = req;
            EXPECT_EQ(Json::parse(frames[req]), expected);
        }
        EXPECT_EQ(s.pendingWriteBytes_.load(), 0u);
        EXPECT_EQ(server.m_pendingDiskTasks.load(), 0u);
        EXPECT_EQ(server.m_pendingNetworkTasks.load(), 0u);
        s.subscriptions_.insert("BTC-USD");
        s.handle_message(R"({"type":"unsubscribe","symbol":"BTC-USD"})");
        poll();
        EXPECT_FALSE(s.subscriptions_.contains("BTC-USD"));
        EXPECT_EQ(frames.size(), 100u);
    });
}

TEST_F(StreamMessageTableTest, MalformedNonObjectsAndThrowingHandlersKeepTheirNoReplyBehavior) { checkNonObjectsAndExceptions(); }

TEST_F(StreamMessageTableTest, UnknownReplyChargesOrdinaryBytesUntilCompletion) { checkWriteCharge(); }

TEST_F(StreamMessageTableTest, HundredUnknownMessagesGetHundredRepliesAndKeepSessionUsable) { checkHundredUnknown(); }
