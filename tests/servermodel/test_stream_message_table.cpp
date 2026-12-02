// Protocol characterization: exercise every client message through the dispatcher,
// without sockets, workers or provider I/O. This also runs against the if/else dispatcher.
#include "protocol/SentinelStreamServer.cpp"
#include <QCoreApplication>
#include <gtest/gtest.h>

using Json = nlohmann::json;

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

    void poll() { server.m_ioc.restart(); server.m_ioc.poll(); }

    using Check = std::function<void(Session&)>;
    void message(const char* type, Json body, Check check, Check prepare = [](Session&) {}) {
        SCOPED_TRACE(type);
        frames.clear();
        auto session = std::make_shared<Session>(tcp::socket(net::make_strand(server.m_ioc)),
                                                 server.m_sslCtx, model, &server);
        session->transportForTest_ = [this](const std::string& frame, bool, auto complete) {
            frames.push_back(frame);
            complete({});
        };
        prepare(*session);
        body["type"] = type;
        session->handle_message(body.dump());
        poll();
        check(*session);
        EXPECT_FALSE(session->closing_.load());
        session->beginClose("message table fixture cleanup");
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

        // Silence must not close or poison the session: follow each input with a
        // supported request on that same session, including malformed JSON.
        for (const auto& input : {R"({"type":"unknown_message"})", R"({})", R"({"type":)"}) {
            SCOPED_TRACE(input);
            message("unsubscribe", {{"symbol", "BTC-USD"}}, [&](Session& s) {
                frames.clear();
                s.handle_message(input);
                EXPECT_TRUE(frames.empty());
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

TEST_F(StreamMessageTableTest, EveryClientMessageReachesItsHandlerAndUnknownStaysUsable) { checkAll(); }
