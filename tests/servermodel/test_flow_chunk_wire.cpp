// Real request handler, history pool, admission and executor/write queue; only
// the final socket write is replaced. Synthetic roots, no listener or services.
#include "protocol/StreamSession.hpp"
#include "protocol/SentinelStreamServer.hpp"
#include "protocol/FlowChunkWire.hpp"
#include "FlowLiveTestAccess.hpp"
#include "flow/FlowCodec.hpp"
#include "flow/FlowScales.hpp"
#include "roller/Roller.hpp"
#include <boost/asio/strand.hpp>
#include "marketdata/auth/Authenticator.hpp"
#include "roller/fixtures/FlowJournal.hpp"
#include "protocol/SentinelStreamClient.hpp"
#include "protocol/ChunkClientTransport.hpp"
#include "flow/FlowChunkFetcher.hpp"
#include "flow/FlowChunkCodec.hpp"
#include <QEvent>
#include <QCoreApplication>
#include <QTemporaryDir>
#include <QScopeGuard>
#include <gtest/gtest.h>
#include <future>
using namespace std::chrono_literals;
using Json = nlohmann::json;
struct FlowChunkWireTest {
    static std::shared_ptr<Session> start(SentinelStreamServer& server, ServerDataModel& model,
                                         std::function<void(std::string,bool)> sink) {
        server.m_diskWorkers = std::make_unique<net::thread_pool>(2); server.m_running = true;
        auto session = std::make_shared<Session>(tcp::socket(net::make_strand(server.m_ioc)), server.m_sslCtx, model, &server);
        // Queue completion before the sink can wake a waiter that posts a fence.
        // The strand keeps the payload alive until this callback returns.
        session->transportForTest_ = [sink = std::move(sink)](const std::string& payload, bool binary, auto complete) {
            complete({});
            sink(payload, binary);
        };
        server.m_thread = std::thread([&server, guard = net::make_work_guard(server.m_ioc)] { server.m_ioc.run(); });
        return session;
    }
    template<class F> static void on(Session& s, F f) {
        std::promise<void> done;
        net::post(s.ws_.get_executor(), [&] { f(s); done.set_value(); });
        ASSERT_EQ(done.get_future().wait_for(5s), std::future_status::ready);
    }
    static std::shared_ptr<recording::FlowChunkService> service(SentinelStreamServer& s) { return s.m_flowChunks; }
    static void availabilityView(Session& s, std::shared_ptr<FlowSubscription> view) {
        on(s, [&](auto& v) { v.flowViews_[view->sub] = view; });
    }
    static void liveSubscribe(Session& s, uint64_t sub = 42, int64_t tf = 60'000) {
        on(s, [&](auto& v) {
            v.handleFlowSubscribe({{"sub", sub}, {"symbol", "BTC-USD"}, {"timeframe_ms", tf}});
        });
    }
    static bool hasView(Session& s, uint64_t id) {
        bool found = false;
        on(s, [&](auto& v) { found = v.flowViews_.contains(id); });
        return found;
    }
    static void expectPendingAvailability(Session& s, const std::string& id) {
        on(s, [&](auto& v) {
            const auto& state = v.flowAvailability_.at(id);
            EXPECT_TRUE(state->busy);
            EXPECT_FALSE(state->sealedHours);
        });
    }
    static void update(Session& s, const std::shared_ptr<FlowSubscription>& view) {
        s.flowUpdate(view, {0, 0, false, Json{{"type", "flow_bar"}, {"sub", view->sub}}.dump()});
    }
    static std::pair<size_t, size_t> accounting(Session& s) {
        std::pair<size_t, size_t> result;
        on(s, [&](auto& v) { result = {v.chunkJobs_, v.chunkBytes_}; });
        return result;
    }
    static void sameStrand(Session& s) {
        s.transportForTest_ = [](const auto&, bool, auto) {};
        s.onChunkReply("held");
        s.do_write("text");
        s.onChunkReply("chunk");
        std::vector<std::string> order;
        for (const auto& w : s.write_queue_) order.push_back(w.payload);
        EXPECT_EQ(order, (std::vector<std::string>{"held", "text", "chunk"}));
        s.beginClose("same-strand test");
        s.on_write_complete(net::error::operation_aborted, 0);
    }
    static std::shared_ptr<Session> mixedSession(Session& original, ServerDataModel& model,
                                               SentinelStreamServer& server) {
        auto s = std::make_shared<Session>(tcp::socket(original.ws_.get_executor()), server.m_sslCtx, model, &server);
        s->transportForTest_ = [](const auto&, bool, auto) {};
        return s;
    }
    static void transportCompletions(Session& original, ServerDataModel& model,
                                     SentinelStreamServer& server) {
        for (const bool error : {false, true}) {
            SCOPED_TRACE(error ? "error completion" : "successful completions");
            auto s = mixedSession(original, model, server);
            std::vector<std::pair<std::string, bool>> observed;
            std::function<void(beast::error_code)> complete;
            size_t flowBytes = 0;
            on(*s, [&](auto& v) {
                v.transportForTest_ = [&](const std::string& payload, bool binary, auto done) {
                    // Every producer must arrive after admission, with its front
                    // buffer and reservation still alive until completion.
                    EXPECT_EQ(&payload, &v.write_queue_.front().payload);
                    EXPECT_EQ(binary, v.write_queue_.front().binary);
                    observed.emplace_back(payload, binary);
                    complete = std::move(done);
                };
                flowBytes = mixedSetup(v, service(server));
            });
            on(*s, [&](auto& v) {
                mixedOrder(v, flowBytes);
                ASSERT_EQ(observed.size(), 1u);
                EXPECT_EQ(observed.front(), (std::pair<std::string, bool>{"held", true}));
            });
            ASSERT_TRUE(complete);
            // Park the strand, then complete from this thread. Accounting must
            // remain untouched until the strand can run the posted completion.
            std::promise<void> entered, release;
            auto ready = entered.get_future();
            auto gate = release.get_future().share();
            auto unblock = qScopeGuard([&] { release.set_value(); });
            net::post(s->ws_.get_executor(), [&] { entered.set_value(); gate.wait(); });
            ASSERT_EQ(ready.wait_for(5s), std::future_status::ready);
            auto finish = std::exchange(complete, {});
            finish(error ? beast::error_code(net::error::connection_reset) : beast::error_code{});
            counts(*s, 12, 28 + flowBytes, 93);
            EXPECT_EQ(s->write_queue_.size(), 8u);
            EXPECT_EQ(observed.size(), 1u);
            EXPECT_FALSE(s->closing_.load());
            unblock.dismiss(); release.set_value();
            on(*s, [&](auto& v) {
                if (error) {
                    EXPECT_TRUE(v.closing_.load());
                    EXPECT_TRUE(v.write_queue_.empty());
                    counts(v, 0, 0, 0);
                    EXPECT_EQ(observed.size(), 1u); // error discards every tail
                } else {
                    EXPECT_FALSE(v.closing_.load());
                    ASSERT_EQ(observed.size(), 2u);
                    counts(v, 12, 24 + flowBytes, 93);
                }
            });
            if (error) continue;
            for (size_t n = 2; n <= 8; ++n) {
                ASSERT_TRUE(complete);
                auto next = std::exchange(complete, {});
                next({});
                on(*s, [&](auto& v) {
                    EXPECT_EQ(observed.size(), std::min(n + 1, size_t{8}));
                    EXPECT_EQ(v.write_queue_.size(), 8 - n);
                });
            }
            on(*s, [&](auto& v) {
                counts(v, 0, 0, 0);
                EXPECT_FALSE(v.closing_.load());
                ASSERT_EQ(observed.size(), 8u);
                EXPECT_EQ(observed[1].first.size(), 46u); // raw-live envelopes
                EXPECT_EQ(observed[2].first.size(), 47u);
                EXPECT_TRUE(observed[1].first.starts_with("SHE1"));
                EXPECT_TRUE(observed[2].first.starts_with("SHE1"));
                EXPECT_EQ(observed[3].first, "text");
                EXPECT_EQ(observed[4].first.size(), flowBytes);
                const auto envelope = protocol::chunks::decodeEnvelope(
                    {reinterpret_cast<const uint8_t*>(observed[4].first.data()), flowBytes});
                EXPECT_EQ(envelope.requestId, 71u); // store-admitted flow chunk
                EXPECT_EQ(observed[5].first, std::string(11, 'h')); // heatmap reply
                EXPECT_EQ(observed[6].first, std::string(13, 't')); // trade-history reply
                EXPECT_EQ(observed[7].first, "old-flow");
                for (size_t n = 0; n < observed.size(); ++n)
                    EXPECT_EQ(observed[n].second, n != 3 && n != 7);
                v.beginClose("transport completion test");
            });
        }
    }
    static void counts(Session& s, size_t ordinary, size_t chunk, size_t raw) {
        EXPECT_EQ(s.pendingWriteBytes_.load(), ordinary);
        EXPECT_EQ(s.chunkBytes_, chunk);
        EXPECT_EQ(s.rawWriteSlot_->bytes(), raw);
    }
    static void rawFrame(Session& s, size_t bytes) {
        auto view = s.rawViews_.at("BTC-USD");
        recording::RawTailFrame frame{std::make_shared<const std::vector<uint8_t>>(bytes, 0), 1, 0};
        ASSERT_TRUE(view->deliver(view->view, "hmc2.near", frame));
    }
    static size_t mixedSetup(Session& s, const std::shared_ptr<recording::FlowChunkService>& service) {
        s.onChunkReply("held");
        s.do_write("text");
        auto batch = std::make_shared<Session::FlowChunkBatch>();
        batch->req = 71; batch->items.resize(1);
        auto& item = batch->items.front();
        item.key = {"coinbase:BTC-USD", "flow.rows", flow_fixture::Minute, 1, flow_fixture::Epoch};
        item.reply = service->serve(item.key, {});
        item.payload = Session::chunkEnvelope(batch->req, *item.reply.bytes);
        item.ready = item.charged = true;
        const auto bytes = item.payload.size();
        s.chunkBytes_ += bytes;
        counts(s, 4, 4 + bytes, 0); // reserved before store admission
        s.drainFlowChunks(batch, service);
        counts(s, 4, 4 + bytes, 0); // never charge a completed flow item twice
        s.onChunkReply(std::string(11, 'h'));
        counts(s, 4, 15 + bytes, 0);
        s.onTradeHistoryReply(std::string(13, 't'));
        counts(s, 4, 28 + bytes, 0);
        auto availability = std::make_shared<Session::FlowAvailabilityState>();
        availability->sealedHours = std::make_shared<const std::set<int64_t>>();
        s.flowAvailability_["coinbase:BTC-USD"] = std::move(availability);
        s.handleFlowSubscribe({{"sub", uint64_t{7}}, {"symbol", "BTC-USD"}, {"timeframe_ms", 60000}});
        s.flowUpdate(s.flowViews_.at(7), {0, 0, false, "old-flow"});
        counts(s, 12, 28 + bytes, 0);
        s.handleLiveSubscribe(protocol::chunkwire::buildLiveSubscribe({"BTC-USD", {"hmc2.near"}, 7, 0}));
        rawFrame(s, 32); rawFrame(s, 33);
        counts(s, 12, 28 + bytes, 93); // live thread reserves before either post runs
        return bytes;
    }
    static void mixedOrder(Session& s, size_t bytes) {
        ASSERT_EQ(s.write_queue_.size(), 8u);
        auto it = s.write_queue_.begin();
        EXPECT_EQ((it++)->payload, "held");
        EXPECT_EQ((it++)->payload.size(), 46u);
        EXPECT_EQ((it++)->payload.size(), 47u);
        EXPECT_EQ((it++)->payload, "text");
        EXPECT_EQ((it++)->payload.size(), bytes);
        EXPECT_EQ((it++)->payload, std::string(11, 'h'));
        EXPECT_EQ((it++)->payload, std::string(13, 't'));
        EXPECT_EQ(it->payload, "old-flow");
        counts(s, 12, 28 + bytes, 93);
    }
    static void mixedReplace(Session& s, size_t bytes) {
        s.on_write_complete({}, 0); // held chunk -> first raw frame
        counts(s, 12, 24 + bytes, 93);
        auto* inFlight = &s.write_queue_.front();
        const auto oldRaw = inFlight->rawSubscription.lock();
        const auto oldFlow = s.flowViews_.at(7);
        s.handleLiveSubscribe(protocol::chunkwire::buildLiveSubscribe({"BTC-USD", {"hmc2.near"}, 8, 0}));
        s.handleFlowSubscribe({{"sub", uint64_t{7}}, {"symbol", "BTC-USD"}, {"timeframe_ms", 300000}});
        EXPECT_FALSE(oldRaw->active.load()); EXPECT_FALSE(oldFlow->active.load());
        EXPECT_EQ(&s.write_queue_.front(), inFlight);
        s.flowUpdate(s.flowViews_.at(7), {0, 0, false, "new-flow"});
        rawFrame(s, 34);
        counts(s, 20, 24 + bytes, 141);
    }
    static void mixedDrain(Session& s, size_t bytes) {
        counts(s, 20, 24 + bytes, 141);
        s.on_write_complete({}, 0); // old in-flight raw; cancelled sibling also releases
        counts(s, 20, 24 + bytes, 48);
        EXPECT_EQ(s.write_queue_.front().rawSubscription.lock(), s.rawViews_.at("BTC-USD"));
        s.on_write_complete({}, 0);
        counts(s, 20, 24 + bytes, 0);
        EXPECT_EQ(s.write_queue_.front().payload, "text");
        s.on_write_complete({}, 0);
        counts(s, 16, 24 + bytes, 0);
        s.on_write_complete({}, 0);
        counts(s, 16, 24, 0);
        s.on_write_complete({}, 0);
        counts(s, 16, 13, 0);
        s.on_write_complete({}, 0); // cancelled old flow is dropped before new flow starts
        counts(s, 8, 0, 0);
        ASSERT_EQ(s.write_queue_.size(), 1u);
        EXPECT_EQ(s.write_queue_.front().payload, "new-flow");
        EXPECT_EQ(s.write_queue_.front().flowSubscription, s.flowViews_.at(7));
        s.on_write_complete({}, 0);
        counts(s, 0, 0, 0);
        EXPECT_TRUE(s.write_queue_.empty());
        s.beginClose("mixed complete");
    }
    static void mixedClose(Session& s, bool error) {
        if (error) s.on_write_complete(net::error::connection_reset, 0);
        else {
            s.beginClose("mixed close");
            counts(s, 0, 4, 0);
            ASSERT_EQ(s.write_queue_.size(), 1u);
            EXPECT_EQ(s.write_queue_.front().payload, "held");
            s.on_write_complete(net::error::operation_aborted, 0);
        }
        counts(s, 0, 0, 0);
        EXPECT_TRUE(s.write_queue_.empty());
        s.do_write("late text"); s.onChunkReply("late chunk"); s.onTradeHistoryReply("late trade");
        s.on_write_complete({}, 0); // late completion cannot restart delivery
        counts(s, 0, 0, 0);
        EXPECT_TRUE(s.write_queue_.empty());
    }
    static void holdAvailability(Session& s) {
        s.transportForTest_ = [](const auto&, bool, auto) {};
        s.onChunkReply("held");
    }
    static void availabilityOrder(Session& s, const std::shared_ptr<FlowSubscription>& view) {
        EXPECT_TRUE(std::atomic_load(&view->sealedHours));
        s.do_write(R"({"type":"before_live"})");
        update(s, view);
        s.onChunkReply("later chunk");
        std::vector<std::string> order;
        for (const auto& w : s.write_queue_) {
            if (w.binary) order.push_back(w.payload);
            else order.push_back(Json::parse(w.payload).at("type"));
        }
        EXPECT_EQ(order, (std::vector<std::string>{"held", "chunk_availability", "before_live", "flow_bar", "later chunk"}));
        s.beginClose("availability order");
        s.on_write_complete(net::error::operation_aborted, 0);
    }
    static void checkRefund(Session& s, const std::shared_ptr<recording::FlowChunkService>& service);
    static void sink(Session& s, std::function<void(std::string,bool)> fn) {
        on(s,[&](auto& v) { v.transportForTest_ = [sink = std::move(fn)](const std::string& payload, bool binary, auto complete) {
            complete({});
            sink(payload, binary);
        }; });
    }
    static void request(Session& s, const Json& j) { on(s, [&](auto& v) { v.handleFlowChunkRequest(j); }); }
    static void subscribe(Session& s, const Json& j) { on(s, [&](auto& v) { v.handleFlowAvailabilitySubscribe(j); }); }
    static void startAvailabilityTimer(Session& s) { on(s, [](auto& v) { v.armAvailabilityTimer(); }); }
    static void poll(Session& s, bool advance = false) {
        on(s, [&](auto& v) {
            for (auto& [id, state] : v.flowAvailability_) {
                if (advance) state->lastSent -= 1s;
                v.pushFlowAvailability(id);
            }
        });
    }
    static void budget(Session& s, size_t jobs, size_t bytes) { on(s, [&](auto& v) { v.chunkJobs_ = jobs; v.chunkBytes_ = bytes; }); }
    static void after(SentinelStreamServer& s, std::function<void(const protocol::chunks::Key&)> fn) { s.m_afterFlowChunkServeForTest = std::move(fn); }
    static bool submit(SentinelStreamServer& s, std::function<void()> fn) { return s.submitHistoryTask(SentinelStreamServer::HistoryPool::Disk, std::move(fn)); }
    static void detach(SentinelStreamServer& s) { s.m_flowChunks.reset(); }
    static void drain(SentinelStreamServer& s, Session& session) {
        const auto until = std::chrono::steady_clock::now()+5s;
        while (s.m_pendingDiskTasks.load() && std::chrono::steady_clock::now() < until) std::this_thread::yield();
        EXPECT_EQ(s.m_pendingDiskTasks.load(), 0u); on(session, [](auto&) {});
    }
    static void emptyReplies(Session& s) {
        s.transportForTest_ = [](const auto&, bool, auto) {};
        s.do_write(""); // ordinary writes have always suppressed empty payloads
        EXPECT_TRUE(s.write_queue_.empty());
        s.onChunkReply("");
        s.onTradeHistoryReply("");
        ASSERT_EQ(s.write_queue_.size(), 2u);
        for (const auto& write : s.write_queue_) {
            EXPECT_TRUE(write.payload.empty());
            EXPECT_TRUE(write.binary); EXPECT_TRUE(write.chunk);
        }
        counts(s, 0, 0, 0);
        s.on_write_complete({}, 0); s.on_write_complete({}, 0);
        EXPECT_TRUE(s.write_queue_.empty());
    }

};
void FlowChunkWireTest::checkRefund(Session& s, const std::shared_ptr<recording::FlowChunkService>& service) {
    s.transportForTest_ = [](const auto&, bool, auto) {};
    s.onChunkReply(std::string(19, 'h')); // independent accepted reservation
    auto batch = std::make_shared<Session::FlowChunkBatch>();
    batch->req = 9; batch->items.resize(2);
    auto& item = batch->items[1];
    item.key = {"coinbase:BTC-USD", "flow.rows", flow_fixture::Minute, 1, flow_fixture::Epoch};
    item.reply = service->serve(item.key, {});
    ASSERT_TRUE(item.reply.bytes);
    item.payload = Session::chunkEnvelope(batch->req, *item.reply.bytes);
    item.ready = item.charged = true;
    s.chunkBytes_ += item.payload.size();
    const auto charged = item.payload.size();
    s.drainFlowChunks(batch, service);
    EXPECT_EQ(batch->next, 0u);
    EXPECT_EQ(s.write_queue_.size(), 1u);
    EXPECT_EQ(s.chunkBytes_, 19u + charged);
    // An invalidated result cannot enter the queue. The first item is a
    // refusal, and the second has already retried, so neither starts work.
    batch->items[0].ready = true;
    batch->items[0].payload = "refusal";
    item.reply = {}; item.retried = true;
    s.drainFlowChunks(batch, service);
    EXPECT_EQ(batch->next, 2u);
    EXPECT_EQ(s.chunkBytes_, 19u);
    EXPECT_GT(s.pendingWriteBytes_.load(), 7u);
    s.beginClose("refund test");
    EXPECT_EQ(s.chunkBytes_, 19u);
    EXPECT_EQ(s.pendingWriteBytes_.load(), 0u);
    s.on_write_complete(net::error::operation_aborted, 0);
    EXPECT_EQ(s.chunkBytes_, 0u);
}

struct FlowChunkClientTest {
    static void receive(SentinelStreamClient& c, const std::string& bytes, bool binary) {
        if (binary) c.handleBinaryMessage(std::make_shared<std::vector<uint8_t>>(bytes.begin(),bytes.end()));
        else c.handleMessage(bytes);
    }
    static std::vector<Json> writes(SentinelStreamClient& c, bool subscription = false) {
        c.m_ioc.restart(); c.m_ioc.poll();
        if (subscription) c.resendChunkSubscription();
        std::vector<Json> out;
        for (const auto& s : c.m_writeQueue) out.push_back(Json::parse(s));
        c.m_writeQueue.clear(); return out;
    }
};
namespace {
using namespace flow_fixture;
namespace fs = std::filesystem;
namespace wire = protocol::chunks;
constexpr int64_t Day = 24 * Hour;
const std::string Id = "coinbase:BTC-USD";
class FlowChunkWire : public testing::Test {
protected:
    int argc = 1; char name[20] = "flow-chunk-wire"; char* argv[2] = {name, nullptr};
    QCoreApplication app{argc, argv}; QTemporaryDir dir;
    fs::path base = dir.path().toStdString(), raw = base/"raw", hmc = base/"hmc";
    ServerConfig config;
    std::unique_ptr<ServerDataModel> model;
    std::unique_ptr<Authenticator> auth;
    std::unique_ptr<recording::FlowStore> source;
    std::unique_ptr<recording::FlowChunkStore> store;
    std::unique_ptr<SentinelStreamServer> server;
    std::shared_ptr<Session> session;
    std::mutex mutex; std::condition_variable cv;
    std::vector<wire::Envelope> binary;
    std::vector<Json> text;
    std::thread::id readThread;
    std::function<void()> beforeEpochWrite;
    virtual int64_t fixtureThrough() const { return Epoch+Day; }
    virtual bool fillDays() const { return false; }
    void SetUp() override {
        fs::create_directories(raw); fs::create_directories(hmc);
        Journal j(raw); j.snapshot(-Minute); j.trades(1000, {trade(100,"1",100000)}); j.heartbeat(Hour+15000);
        if (fillDays()) for (int64_t h=1; Epoch+h*Hour<fixtureThrough(); ++h) {
            if (h % 24 == 0) j.snapshot(h*Hour+16000);
            j.trades(h*Hour+20000, {trade(h*Hour+100, std::to_string(h+1), 100000+h)});
            j.heartbeat((h+1)*Hour+15000);
        }
        j.close();
        recording::FlowStore::Options o; o.root=base/"fld"; o.hmc2Root=hmc; o.journalRoot=raw;
        o.hourThrough=[this](const std::string&) { return fixtureThrough(); };
        o.symbols={"BTC-USD"}; o.lowerPriority=false; o.nowMs=[this] { return fixtureThrough()+(fillDays()?Hour:0); };
        source=std::make_unique<recording::FlowStore>(o);
        recording::FlowChunkStore::Options c; c.root=base/"flc"; c.lowerPriority=false; c.rules.sealWindowMs=15000;
        c.afterSectionReadForTest=[&] { readThread=std::this_thread::get_id(); };
        c.beforeEpochWriteForTest=[&] { if (beforeEpochWrite) beforeEpochWrite(); };
        store=std::make_unique<recording::FlowChunkStore>(*source,c); ASSERT_EQ(store->runPass().failed,0u);
        config.recording.enabled=false; config.rollerShadow.enabled=false;
        model=std::make_unique<ServerDataModel>(config); auth=std::make_unique<Authenticator>((base/"no-credentials").string());
        server=std::make_unique<SentinelStreamServer>(*model,*auth,config,0); server->attachFlowChunks(*store);
        session=FlowChunkWireTest::start(*server,*model,[&](std::string payload,bool isBinary) {
            std::lock_guard lock(mutex);
            if (isBinary) binary.push_back(wire::decodeEnvelope({reinterpret_cast<const uint8_t*>(payload.data()),payload.size()}));
            else text.push_back(Json::parse(payload));
            cv.notify_all();
        });
    }
    void TearDown() override { if(session) session->stop(); if(server) server->stop(); session.reset(); }
    Json request(uint64_t req, std::vector<int64_t> starts={Epoch}) {
        return {{"req",req},{"instrument",Id},{"channel","flow.rows"},{"level_ms",Minute},{"price_step",1},{"starts",starts}};
    }
    bool waitLiveReady(uint64_t sub) {
        const auto until = std::chrono::steady_clock::now() + 5s;
        do {
            QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
            FlowChunkWireTest::on(*session, [](auto&) {});
            std::lock_guard lock(mutex);
            if (std::any_of(text.begin(), text.end(), [&](const auto& frame) {
                return frame.value("type", "") == "flow_live_ready" && frame.value("sub", uint64_t{0}) == sub;
            })) return true;
        } while (std::chrono::steady_clock::now() < until);
        return false;
    }
    bool wait(size_t n, bool json=false) {
        std::unique_lock lock(mutex); return cv.wait_for(lock,5s,[&] { return (json?text.size():binary.size())>=n; });
    }
    void checkRepublishRetry(bool addRightWitness);
};
TEST_F(FlowChunkWire, EmptyChunkAndTradeRepliesPreserveFrames) {
    FlowChunkWireTest::on(*session, [](auto& s) { FlowChunkWireTest::emptyReplies(s); });
}
TEST_F(FlowChunkWire, SameStrandTextPrecedesLaterChunk) {
    FlowChunkWireTest::on(*session, [](auto& s) { FlowChunkWireTest::sameStrand(s); });
}
TEST_F(FlowChunkWire, MixedAdmissionBalancesEveryCompletionReplacementErrorAndClose) {
    auto liveConfig = config;
    liveConfig.recording.enabled = true; liveConfig.recording.source = "roller";
    liveConfig.rollerShadow.enabled = true; liveConfig.rollerShadow.outputRoot = (base/"live").string();
    ServerDataModel liveModel(liveConfig);
    ASSERT_NE(liveModel.recordingLive(), nullptr);
    for (int mode = 0; mode != 3; ++mode) {
        SCOPED_TRACE(mode);
        auto mixed = FlowChunkWireTest::mixedSession(*session, liveModel, *server);
        size_t bytes = 0;
        FlowChunkWireTest::on(*mixed, [&](auto& s) { bytes = FlowChunkWireTest::mixedSetup(s, FlowChunkWireTest::service(*server)); });
        FlowChunkWireTest::on(*mixed, [&](auto& s) { FlowChunkWireTest::mixedOrder(s, bytes); });
        if (mode == 0) {
            FlowChunkWireTest::on(*mixed, [&](auto& s) { FlowChunkWireTest::mixedReplace(s, bytes); });
            FlowChunkWireTest::on(*mixed, [&](auto& s) { FlowChunkWireTest::mixedDrain(s, bytes); });
        } else FlowChunkWireTest::on(*mixed, [&](auto& s) { FlowChunkWireTest::mixedClose(s, mode == 1); });
    }
}
TEST_F(FlowChunkWire, OneTransportObservesEveryWriteKindAndOwnsCompletion) {
    auto liveConfig = config;
    liveConfig.recording.enabled = true; liveConfig.recording.source = "roller";
    liveConfig.rollerShadow.enabled = true; liveConfig.rollerShadow.outputRoot = (base/"transport-live").string();
    ServerDataModel liveModel(liveConfig);
    ASSERT_NE(liveModel.recordingLive(), nullptr);
    FlowChunkWireTest::transportCompletions(*session, liveModel, *server);
}
TEST_F(FlowChunkWire, HeldAvailabilityPrecedesLiveAndLaterChunk) {
    auto view = std::make_shared<FlowSubscription>();
    view->sub = 42; view->symbol = "BTC-USD"; view->timeframeMs = Minute;
    view->sealedHours = std::make_shared<const std::set<int64_t>>();
    FlowChunkWireTest::availabilityView(*session, view);
    FlowChunkWireTest::on(*session, [](auto& s) { FlowChunkWireTest::holdAvailability(s); });
    FlowChunkWireTest::subscribe(*session, {{"instruments", {Id}}});
    FlowChunkWireTest::drain(*server, *session);
    FlowChunkWireTest::on(*session, [&](auto& s) { FlowChunkWireTest::availabilityOrder(s, view); });
}
TEST_F(FlowChunkWire, OrderedRepliesIncludeBudgetRefusalsAndRunOffExecutor) {
    std::promise<void> entered, release; auto gate=release.get_future().share();
    std::atomic<bool> once=false;
    FlowChunkWireTest::after(*server,[&](const auto& key) { if (key.startMs==Epoch && !once.exchange(true)) { entered.set_value(); gate.wait(); } });
    auto cleanup=qScopeGuard([&] { release.set_value(); FlowChunkWireTest::drain(*server,*session); });
    std::vector<int64_t> starts; for (int n=0;n<7;++n) starts.push_back(Epoch+n*Hour);
    FlowChunkWireTest::request(*session,request(7,starts));
    ASSERT_EQ(entered.get_future().wait_for(5s),std::future_status::ready);
    { std::lock_guard lock(mutex); EXPECT_TRUE(binary.empty()); }
    // A separately refused request does not wait behind another request's worker.
    FlowChunkWireTest::budget(*session,4,0); FlowChunkWireTest::request(*session,request(8));
    ASSERT_TRUE(wait(1)); EXPECT_EQ(binary[0].requestId,8u);
    EXPECT_EQ(std::get<wire::Frame>(binary[0].frame).error,wire::Error::Busy);
    cleanup.dismiss(); release.set_value(); ASSERT_TRUE(wait(8));
    for(size_t n=0;n<7;++n) {
        const auto& f=std::get<wire::Frame>(binary[n+1].frame);
        EXPECT_EQ(binary[n+1].requestId,7u); EXPECT_EQ(f.key.startMs,starts[n]);
        if(n>=4) EXPECT_EQ(f.error,wire::Error::Busy);
    }
    FlowChunkWireTest::on(*session,[&](auto&) { EXPECT_NE(std::this_thread::get_id(),readThread); });
    EXPECT_NE(std::this_thread::get_id(),readThread);
}
TEST_F(FlowChunkWire, AfterServeHookRunsOnceWhenServeThrows) {
    auto service = FlowChunkWireTest::service(*server);
    // Escape the service's std::exception handler using its existing encode seam.
    service->beforeEncodeForTest = [](auto&) { throw 42; };
    int afterCalls = 0;
    FlowChunkWireTest::after(*server, [&](const auto&) { ++afterCalls; });
    FlowChunkWireTest::request(*session, request(76));
    FlowChunkWireTest::drain(*server, *session);
    EXPECT_EQ(afterCalls, 1);
    EXPECT_EQ(FlowChunkWireTest::accounting(*session).first, 0u);
    std::lock_guard lock(mutex);
    ASSERT_EQ(binary.size(), 1u);
    EXPECT_EQ(std::get<wire::Frame>(binary.front().frame).error, wire::Error::BuildFailed);
}
TEST_F(FlowChunkWire, ThrowingWorkerSettlesJobsAndRepliesBuildFailed) {
    FlowChunkWireTest::after(*server, [](const auto&) { throw std::runtime_error("after serve failed"); });
    FlowChunkWireTest::request(*session, request(77));
    FlowChunkWireTest::drain(*server, *session);
    EXPECT_EQ(FlowChunkWireTest::accounting(*session).first, 0u);
    {
        std::lock_guard lock(mutex);
        ASSERT_EQ(binary.size(), 1u);
        EXPECT_EQ(binary.front().requestId, 77u);
        EXPECT_EQ(std::get<wire::Frame>(binary.front().frame).error, wire::Error::BuildFailed);
    }
    FlowChunkWireTest::after(*server, {});
    FlowChunkWireTest::request(*session, request(78));
    ASSERT_TRUE(wait(2));
    EXPECT_EQ(std::get<wire::Frame>(binary.back().frame).kind, wire::Kind::Chunk);
}
TEST_F(FlowChunkWire, ByteAndGlobalHistoryBudgetsRefuseExplicitly) {
    FlowChunkWireTest::budget(*session,0,32u*1024u*1024u);
    FlowChunkWireTest::request(*session,request(1)); ASSERT_TRUE(wait(1));
    EXPECT_EQ(std::get<wire::Frame>(binary[0].frame).error,wire::Error::Busy);
    FlowChunkWireTest::budget(*session,0,0);
    std::promise<void> release; auto gate=release.get_future().share();
    auto cleanup=qScopeGuard([&] { release.set_value(); FlowChunkWireTest::drain(*server,*session); });
    for(int n=0;n<8;++n) ASSERT_TRUE(FlowChunkWireTest::submit(*server,[gate] { gate.wait(); }));
    FlowChunkWireTest::request(*session,request(2)); ASSERT_TRUE(wait(2));
    EXPECT_EQ(std::get<wire::Frame>(binary[1].frame).error,wire::Error::Busy);
}
TEST_F(FlowChunkWire, EpochChangeAfterHistoryBuildRetriesCurrentReply) {
    std::promise<void> entered, release; auto gate=release.get_future().share(); std::atomic<bool> once=false;
    FlowChunkWireTest::after(*server,[&](const auto&) { if(!once.exchange(true)) { entered.set_value(); gate.wait(); } });
    auto cleanup=qScopeGuard([&] { release.set_value(); FlowChunkWireTest::drain(*server,*session); });
    FlowChunkWireTest::request(*session,request(1)); ASSERT_EQ(entered.get_future().wait_for(5s),std::future_status::ready);
    const auto victim=source->archive("BTC-USD").catalog->files().front().path;
    fs::last_write_time(victim,fs::last_write_time(victim)+2s); ASSERT_EQ(store->runPass().failed,0u);
    cleanup.dismiss(); release.set_value(); FlowChunkWireTest::drain(*server,*session);
    ASSERT_TRUE(wait(1));
    EXPECT_EQ(binary[0].requestId, 1u);
    EXPECT_EQ(std::get<wire::Frame>(binary[0].frame).kind, wire::Kind::Chunk);
    EXPECT_EQ(std::get<wire::Frame>(binary[0].frame).epoch, store->epoch(Id));
    FlowChunkWireTest::request(*session,request(2)); ASSERT_TRUE(wait(2)); EXPECT_EQ(binary[1].requestId,2u);
}
void FlowChunkWire::checkRepublishRetry(bool addRightWitness) {
    std::promise<void> entered, release; auto gate=release.get_future().share(); std::atomic<bool> once=false;
    FlowChunkWireTest::after(*server,[&](const auto&) { if(!once.exchange(true)) { entered.set_value(); gate.wait(); } });
    auto cleanup=qScopeGuard([&] { release.set_value(); FlowChunkWireTest::drain(*server,*session); });
    const auto epoch=store->epoch(Id);
    const auto original=store->stamp(Id,Minute,Epoch);
    ASSERT_TRUE(original);
    FlowChunkWireTest::request(*session,request(1));
    ASSERT_EQ(entered.get_future().wait_for(5s),std::future_status::ready);
    Journal later(raw); later.snapshot(Hour+20000);
    // An empty sealed hour republishes the day without revising prior coverage.
    // A trade here also proves the earlier hour's previously open right edge.
    if (addRightWitness) later.trades(Hour+21000,{trade(Hour+100,"2",100001)});
    later.heartbeat(2*Hour+15000); later.close();
    ASSERT_EQ(store->runPass().failed,0u);
    const auto current=store->stamp(Id,Minute,Epoch);
    ASSERT_TRUE(current);
    ASSERT_NE(current,original);
    ASSERT_EQ(store->epoch(Id)!=epoch,addRightWitness);
    readThread={}; // Identical bytes in the same epoch must still be re-read.
    cleanup.dismiss(); release.set_value(); ASSERT_TRUE(wait(1));
    EXPECT_NE(readThread,std::thread::id{});
    EXPECT_EQ(binary[0].requestId,1u);
    EXPECT_EQ(std::get<wire::Frame>(binary[0].frame).kind,wire::Kind::Chunk);
    EXPECT_EQ(std::get<wire::Frame>(binary[0].frame).epoch,store->epoch(Id));
}
TEST_F(FlowChunkWire, SameEpochRepublishAfterHistoryBuildRetriesCurrentReply) {
    checkRepublishRetry(false);
}
TEST_F(FlowChunkWire, NewRightWitnessAfterHistoryBuildRetriesAtChangedEpoch) {
    checkRepublishRetry(true);
}
TEST_F(FlowChunkWire, FencedInFlightStartReceivesUnavailable) {
    std::promise<void> served, releaseServe, fenced, releaseFence;
    auto serveGate=releaseServe.get_future().share(), fenceGate=releaseFence.get_future().share();
    std::atomic<bool> once=false, fenceOnce=false, serveOpen=false, fenceOpen=false;
    FlowChunkWireTest::after(*server,[&](const auto&) { if(!once.exchange(true)) { served.set_value(); serveGate.wait(); } });
    beforeEpochWrite=[&] { if(!fenceOnce.exchange(true)) { fenced.set_value(); fenceGate.wait(); } };
    std::thread transition;
    auto cleanup=qScopeGuard([&] {
        if(!serveOpen.exchange(true)) releaseServe.set_value();
        if(!fenceOpen.exchange(true)) releaseFence.set_value();
        if(transition.joinable()) transition.join();
        FlowChunkWireTest::drain(*server,*session);
    });
    FlowChunkWireTest::request(*session,request(1));
    ASSERT_EQ(served.get_future().wait_for(5s),std::future_status::ready);
    const auto victim=raw/"BTC-USD"/"2027"/"01"/"01"/"00.rawl2";
    fs::last_write_time(victim,fs::last_write_time(victim)+2s);
    transition=std::thread([&] { store->runPass(); });
    ASSERT_EQ(fenced.get_future().wait_for(5s),std::future_status::ready);
    if(!serveOpen.exchange(true)) releaseServe.set_value();
    ASSERT_TRUE(wait(1));
    EXPECT_EQ(binary[0].requestId,1u);
    EXPECT_EQ(std::get<wire::Frame>(binary[0].frame).error,wire::Error::Unavailable);
}
// Plan section 6: availability is enqueued before sealed-hour adoption or later live frames.
TEST_F(FlowChunkWire, AvailabilityPrecedesSealAdoptionAndLiveFrame) {
    auto view = std::make_shared<FlowSubscription>();
    view->sub = 42; view->symbol = "BTC-USD"; view->timeframeMs = Minute;
    view->sealedHours = std::make_shared<const std::set<int64_t>>();
    std::vector<std::string> order;
    FlowChunkWireTest::availabilityView(*session, view);
    FlowChunkWireTest::sink(*session, [&](std::string payload, bool binaryFrame) {
        EXPECT_FALSE(binaryFrame);
        const auto type = Json::parse(payload).at("type").get<std::string>();
        order.push_back(type);
        if (type == "chunk_availability") {
            const auto notice = Json::parse(payload);
            EXPECT_EQ(notice.at("wire_version"), 2);
            EXPECT_EQ(notice.at("channels").at("flow.rows").value("unrecorded_before_ms", Json()), Epoch-Day);
            // The final-write hook executes inline, before the notice's completion.
            ASSERT_TRUE(std::atomic_load(&view->sealedHours));
            EXPECT_TRUE(std::atomic_load(&view->sealedHours)->empty());
            FlowChunkWireTest::update(*session, view);
        }
    });
    FlowChunkWireTest::subscribe(*session, {{"instruments", {Id}}});
    FlowChunkWireTest::drain(*server, *session);
    FlowChunkWireTest::on(*session, [&](auto&) {
        EXPECT_EQ(order, (std::vector<std::string>{"chunk_availability", "flow_bar"}));
        const auto sealed = std::atomic_load(&view->sealedHours);
        ASSERT_TRUE(sealed);
        EXPECT_TRUE(sealed->contains(Epoch));
    });
}

TEST_F(FlowChunkWire, SourceOnlyRepairPublishesEarlierProofWithoutChunkIndexChange) {
    FlowChunkWireTest::subscribe(*session, {{"instruments", {Id}}});
    FlowChunkWireTest::drain(*server, *session); ASSERT_TRUE(wait(1, true));
    const auto before = store->snapshot(Id); ASSERT_TRUE(before);
    { Journal repaired(raw); repaired.snapshot(-2*Day+3*Hour); repaired.close(); }
    source->archive("BTC-USD");
    const auto after = store->snapshot(Id); ASSERT_TRUE(after);
    EXPECT_EQ(after->serial, before->serial); EXPECT_EQ(after->epoch, before->epoch);
    FlowChunkWireTest::poll(*session, true);
    FlowChunkWireTest::drain(*server, *session); ASSERT_TRUE(wait(2, true));
    std::lock_guard lock(mutex);
    const auto first = protocol::chunks::parseAvailability(text[0]);
    const auto repaired = protocol::chunks::parseAvailability(text[1]);
    EXPECT_EQ(first.channels.at("flow.rows").unrecordedBeforeMs, Epoch-Day);
    EXPECT_EQ(repaired.channels.at("flow.rows").unrecordedBeforeMs, Epoch-2*Day);
    EXPECT_EQ(repaired.channels.at("flow.summary").unrecordedBeforeMs, Epoch-2*Day);
}

TEST_F(FlowChunkWire, CoarseSubscribeRequiresAdoptedAvailability) {
    FlowChunkWireTest::liveSubscribe(*session);
    FlowChunkWireTest::on(*session, [](auto&) {});
    EXPECT_FALSE(FlowChunkWireTest::hasView(*session, 42));
    std::lock_guard lock(mutex);
    ASSERT_EQ(text.size(), 1u);
    EXPECT_EQ(text.front(), (Json{{"type", "error"}, {"context", "flow_live_subscribe"},
        {"sub", 42}, {"symbol", "BTC-USD"}, {"message", "flow availability not ready"}}));
}

TEST_F(FlowChunkWire, AvailabilityRetryReplaysUnchangedMinuteFrame) {
    FlowLiveTestAccess::stopTimer(*model);
    const Json metadata{{"product_id", "BTC-USD"}, {"quote_increment", "0.01"},
                        {"base_increment", "0.00000001"}};
    const auto grid = sentinel::roller::deriveGrid(metadata, 100000);
    model->onFlowGrid("BTC-USD", Epoch, grid, metadata);
    const auto when = Epoch + Hour + 1000;
    model->onTrade(Trade{std::chrono::system_clock::time_point(std::chrono::milliseconds(when)),
                        "BTC-USD", "live", AggressorSide::Buy, 100000, 1});
    FlowLiveTestAccess::tick(*model);
    FlowChunkWireTest::liveSubscribe(*session);
    EXPECT_FALSE(FlowChunkWireTest::hasView(*session, 42));
    FlowChunkWireTest::subscribe(*session, {{"instruments", {Id}}});
    FlowChunkWireTest::drain(*server, *session);
    FlowChunkWireTest::liveSubscribe(*session);
    ASSERT_TRUE(FlowChunkWireTest::hasView(*session, 42));
    ASSERT_TRUE(waitLiveReady(42));
    std::lock_guard lock(mutex);
    // Keep checking the accepted frame even in a fail-without run where the
    // early request was wrongly admitted and produced no refusal.
    const size_t first = !text.empty() && text.front().value("type", "") == "error" ? 1 : 0;
    EXPECT_EQ(first, 1u);
    ASSERT_EQ(text.size(), first + 3);
    if (first) EXPECT_EQ(text[0].at("message"), "flow availability not ready");
    EXPECT_EQ(text[first].at("type"), "chunk_availability");
    const auto& frame = text[first + 1];
    EXPECT_EQ(frame.at("type"), "flow_bar");
    EXPECT_EQ(frame.at("sub"), 42);
    EXPECT_EQ(frame.at("bucket_start_ms"), Epoch + Hour);
    EXPECT_EQ(frame.at("timeframe_ms"), Minute);
    EXPECT_EQ(frame.at("revision"), 0);
    EXPECT_FALSE(frame.at("complete").get<bool>());
    EXPECT_FALSE(frame.at("closed").get<bool>());
    const auto scales = sentinel::flow::flowScales(grid, metadata);
    sentinel::flow::FlowBarBuilder expected(Minute, scales.nativeTick, scales.priceScale,
                                          scales.baseScale, scales.quoteScale);
    ASSERT_EQ(expected.add({"live", when, 100000, 1, sentinel::flow::Side::Buy}),
              sentinel::flow::FlowBarBuilder::AddResult::Accepted);
    const auto encoded = sentinel::flow::encodeFlowBar(expected.bars().front());
    const auto expectedBytes = QByteArray(reinterpret_cast<const char*>(encoded.data()),
                                         encoded.size()).toBase64().toStdString();
    EXPECT_EQ(frame.at("bar"), expectedBytes);
    EXPECT_EQ(text[first + 2].at("buckets"), 1);
    std::cout << "post_availability_flb1_matches=" << (frame.at("bar") == expectedBytes) << '\n';
}

TEST_F(FlowChunkWire, ReplacedAvailabilityPendingPushRefusesCoarseUntilRetry) {
    FlowChunkWireTest::subscribe(*session, {{"instruments", {Id}}});
    FlowChunkWireTest::drain(*server, *session);
    ASSERT_TRUE(wait(1, true));
    // Occupy both disk workers, so the new state's first push stays pending.
    std::promise<void> release, firstEntered, secondEntered;
    const auto gate = release.get_future().share();
    auto cleanup = qScopeGuard([&] { release.set_value(); FlowChunkWireTest::drain(*server, *session); });
    ASSERT_TRUE(FlowChunkWireTest::submit(*server, [&] { firstEntered.set_value(); gate.wait(); }));
    ASSERT_TRUE(FlowChunkWireTest::submit(*server, [&] { secondEntered.set_value(); gate.wait(); }));
    ASSERT_EQ(firstEntered.get_future().wait_for(5s), std::future_status::ready);
    ASSERT_EQ(secondEntered.get_future().wait_for(5s), std::future_status::ready);
    FlowChunkWireTest::subscribe(*session, {{"instruments", Json::array()}});
    FlowChunkWireTest::subscribe(*session, {{"instruments", {Id}}});
    FlowChunkWireTest::expectPendingAvailability(*session, Id);
    FlowChunkWireTest::liveSubscribe(*session);
    EXPECT_FALSE(FlowChunkWireTest::hasView(*session, 42));
    // One-second flow remains independent of availability.
    FlowChunkWireTest::liveSubscribe(*session, 43, 1000);
    EXPECT_TRUE(FlowChunkWireTest::hasView(*session, 43));
    {
        std::lock_guard lock(mutex);
        ASSERT_EQ(text.size(), 2u);
        EXPECT_EQ(text.back().at("context"), "flow_live_subscribe");
        EXPECT_EQ(text.back().at("sub"), 42);
        EXPECT_EQ(text.back().at("message"), "flow availability not ready");
    }
    cleanup.dismiss(); release.set_value();
    FlowChunkWireTest::drain(*server, *session);
    ASSERT_TRUE(wait(3, true));
    FlowChunkWireTest::liveSubscribe(*session);
    EXPECT_TRUE(FlowChunkWireTest::hasView(*session, 42));
    ASSERT_TRUE(waitLiveReady(42));
    std::lock_guard lock(mutex);
    EXPECT_EQ(text[2].at("type"), "chunk_availability");
    EXPECT_EQ(text[3].at("type"), "flow_live_ready");
    EXPECT_EQ(text[3].at("sub"), 42);
}

// Plan section 6 ownership: worker results consume chunk bytes before ordered queue admission.
TEST_F(FlowChunkWire, CompletedLaterItemIsChargedWhileFirstWorkerIsHeld) {
    std::promise<void> entered, release;
    auto gate = release.get_future().share();
    FlowChunkWireTest::after(*server, [&](const auto& key) {
        if (key.startMs == Epoch) { entered.set_value(); gate.wait(); }
    });
    auto cleanup = qScopeGuard([&] { release.set_value(); FlowChunkWireTest::drain(*server, *session); });
    FlowChunkWireTest::request(*session, request(31, {Epoch, Epoch + Hour}));
    ASSERT_EQ(entered.get_future().wait_for(5s), std::future_status::ready);
    std::pair<size_t, size_t> counts;
    const auto until = std::chrono::steady_clock::now() + 5s;
    do {
        counts = FlowChunkWireTest::accounting(*session);
        if (counts.first == 1) break;
        std::this_thread::yield();
    } while (std::chrono::steady_clock::now() < until);
    ASSERT_EQ(counts.first, 1u);
    EXPECT_GT(counts.second, 0u);
    { std::lock_guard lock(mutex); EXPECT_TRUE(binary.empty()); }
    cleanup.dismiss(); release.set_value();
    FlowChunkWireTest::drain(*server, *session);
    ASSERT_TRUE(wait(2));
    EXPECT_EQ(FlowChunkWireTest::accounting(*session), (std::pair<size_t, size_t>{0, 0}));
}

// Plan section 6 ownership: later completed flow items are charged while waiting;
// failed admission refunds only their charge, before a retry/refusal.
TEST_F(FlowChunkWire, FailedAdmissionRefundsOnlyItsOwnReservation) {
    FlowChunkWireTest::on(*session, [&](auto& s) {
        FlowChunkWireTest::checkRefund(s, FlowChunkWireTest::service(*server));
    });
}

TEST_F(FlowChunkWire, SubscribeWithoutFlowStoreReturnsError) {
    FlowChunkWireTest::on(*session,[&](auto&) { FlowChunkWireTest::detach(*server); });
    FlowChunkWireTest::subscribe(*session,{{"instruments",{Id}}}); ASSERT_TRUE(wait(1,true));
    EXPECT_EQ(text[0]["context"],"chunk_availability_subscribe");
    EXPECT_EQ(text[0]["type"],"error");
}
TEST_F(FlowChunkWire, AvailabilitySubscribeNewSealEpochAndCoalescing) {
    source->setLiveRetentionFloor("BTC-USD",Epoch-6*Hour);
    FlowChunkWireTest::subscribe(*session,{{"instruments",{Id}}}); ASSERT_TRUE(wait(1,true));
    EXPECT_EQ(text[0]["type"],"chunk_availability"); EXPECT_EQ(text[0]["live_from_ms"],Epoch-6*Hour);
    const auto initialEpoch=text[0]["channels"]["flow.rows"]["epoch"];
    Journal later(raw); later.snapshot(Hour+20000); later.trades(Hour+21000,{trade(Hour+100,"2",100001)});
    later.heartbeat(2*Hour+15000); later.close(); ASSERT_EQ(store->runPass().failed,0u);
    for(int n=0;n<10;++n) FlowChunkWireTest::poll(*session);
    FlowChunkWireTest::drain(*server,*session); EXPECT_EQ(text.size(),1u);
    FlowChunkWireTest::poll(*session,true); ASSERT_TRUE(wait(2,true));
    const auto runs=text[1]["channels"]["flow.rows"]["levels"][0]["sealed"];
    EXPECT_TRUE(std::any_of(runs.begin(),runs.end(),[](const auto& r) { return r[0]<=Epoch && r[1]>=Epoch+2*Hour; }));
    const auto victim=source->archive("BTC-USD").catalog->files().front().path;
    fs::last_write_time(victim,fs::last_write_time(victim)+2s); ASSERT_EQ(store->runPass().failed,0u);
    FlowChunkWireTest::poll(*session,true); ASSERT_TRUE(wait(3,true));
    EXPECT_NE(text[2]["channels"]["flow.rows"]["epoch"],initialEpoch);
    FlowChunkWireTest::poll(*session,true); FlowChunkWireTest::drain(*server,*session); EXPECT_EQ(text.size(),3u);
    FlowChunkWireTest::subscribe(*session,{{"instruments",Json::array()}});
    FlowChunkWireTest::poll(*session,true); FlowChunkWireTest::drain(*server,*session); EXPECT_EQ(text.size(),3u);
}
}

namespace {
class FlowChunkEndToEnd : public FlowChunkWire {
    int64_t fixtureThrough() const override {
        return heatmap::chunkStartOf(heatmap::kDayMs,Epoch)+16*heatmap::kDayMs;
    }
    bool fillDays() const override { return true; }
};
TEST_F(FlowChunkEndToEnd, ClientFetcherDecodesBothChannelsAtEveryStoredLevel) {
    namespace fc = sentinel::flow;
    namespace codec = sentinel::flow::chunks;
    SentinelStreamClient client("127.0.0.1","1");
    protocol::chunks::ClientTransport transport(client);
    fc::FlowChunkCache cache;
    fc::FlowChunkFetcher fetch(cache,transport);
    FlowChunkWireTest::sink(*session,[&](std::string bytes,bool binary) { FlowChunkClientTest::receive(client,bytes,binary); });
    // The no-socket fixture bypasses handshake, which normally arms this timer.
    // Replacements inside the one-second coalescing window need its retry.
    FlowChunkWireTest::startAvailabilityTimer(*session);
    auto cleanup=qScopeGuard([&] { FlowChunkWireTest::drain(*server,*session);
        FlowChunkWireTest::sink(*session,[](auto,bool) {}); });
    client.connected();
    for (int turn=0;turn<10;++turn) QCoreApplication::sendPostedEvents(nullptr,QEvent::MetaCall);
    // Fetch each channel independently, so a cached rows body cannot mask a
    // missing summary wire path. Several sealed days/hours come from RAWL2.
    for (const auto* channel : {"flow.summary","flow.rows"}) for (auto level : heatmap::kChunkLevels) {
        fetch.hostChanged();
        const auto start=heatmap::chunkStartOf(level,Epoch);
        ASSERT_TRUE(fetch.want(1,{Id,channel,level,start,start+heatmap::chunkSpanMs(level),0}));
        const auto until=std::chrono::steady_clock::now()+10s;
        bool subscription=true;
        bool complete=false;
        const protocol::chunks::Key wanted{Id,channel,level,std::string_view(channel)=="flow.rows"?1u:0u,start};
        do {
            for (int turn=0;turn<10;++turn) QCoreApplication::sendPostedEvents(nullptr,QEvent::MetaCall);
            for (const auto& j : FlowChunkClientTest::writes(client,subscription)) {
                if (j.at("type")=="chunk_request") FlowChunkWireTest::request(*session,j);
                else FlowChunkWireTest::subscribe(*session,j);
            }
            subscription=false;
            QCoreApplication::processEvents();
            for (int turn=0;turn<10;++turn) QCoreApplication::sendPostedEvents(nullptr,QEvent::MetaCall);
            if (const auto snapshot=fetch.availability(Id)) {
                const auto plan=fc::planFlowChunks({Id,channel,level,start,start+heatmap::chunkSpanMs(level),0},*snapshot,fc::flowChunkEstimate);
                complete=!plan.empty() && std::all_of(plan.begin(),plan.end(),[&](const auto& item) { return bool(cache.read(item.key)); });
            }
            std::this_thread::yield();
        } while ((!complete || fetch.stats().inFlightChunks) && std::chrono::steady_clock::now()<until);
        ASSERT_TRUE(cache.read(wanted)) << channel << " level=" << level;
        // Check every delivered chunk, including padding, against store bytes.
        const auto snapshot=fetch.availability(Id); ASSERT_TRUE(snapshot);
        const auto plan=fc::planFlowChunks({Id,channel,level,start,start+heatmap::chunkSpanMs(level),0},*snapshot,fc::flowChunkEstimate);
        ASSERT_FALSE(plan.empty());
        for (const auto& item : plan) {
            const auto held=cache.read(item.key); ASSERT_TRUE(held) << item.key.channel << " level=" << item.key.levelMs << " start=" << item.key.startMs;
            auto payload=store->read(Id,item.key.levelMs,item.key.startMs); ASSERT_TRUE(payload);
            auto storedKey=item.key;
            storedKey.priceStep=storedKey.channel=="flow.rows" ? uint64_t(1)<<payload->stepExponent : 0;
            const auto bytes=std::span(payload->bytes).first(storedKey.channel=="flow.rows" ? payload->bytes.size() : payload->summaryLength);
            auto expected=codec::decode(bytes,storedKey,uint16_t(heatmap::chunkSpanMs(storedKey.levelMs)/storedKey.levelMs),payload->epoch);
            EXPECT_EQ(codec::toData(*held),codec::toData(expected)); EXPECT_EQ(held->epoch,expected.epoch);
        }
        fetch.release(1);
    }
    EXPECT_EQ(client.chunkRejectedCount(),0u);
}
}

#include "flow/FlowChunkView.hpp"
namespace {
// Migration oracle only: exercise the server's still-supported FHE1 encoder;
// there is deliberately no FHE1 parser or request path in the production client.
TEST_F(FlowChunkEndToEnd, ComposedViewsMatchFhe1PagesFromTheSameSyntheticArchive) {
    namespace fc = sentinel::flow;
    namespace codec = fc::chunks;
    ASSERT_EQ(source->runPass().failed, 0u);
    const auto inventory = store->snapshot(Id); ASSERT_TRUE(inventory);
    const auto a = wire::parseAvailability(protocol::flowchunks::availability(Id, *inventory));
    ServerDataModel::FlowHistorySnapshot snapshot; snapshot.store = source.get();
    for (const auto tf : {Minute, 5*Minute, Hour, 4*Hour, Day}) {
        const auto end = Epoch + (tf == Minute ? 6*Hour : Day);
        const auto page = flow_history::build({1, "BTC-USD", tf, Epoch, end}, snapshot);
        ASSERT_TRUE(page.starts_with("FHE1"));
        size_t offset = 4;
        const auto length = [&]() {
            if (offset + 4 > page.size()) throw std::runtime_error("short oracle page");
            uint32_t n = 0;
            for (unsigned i=0; i<4; ++i) n |= uint32_t(uint8_t(page[offset++])) << (8*i);
            if (n > page.size()-offset) throw std::runtime_error("short oracle payload");
            return n;
        };
        const auto headerSize = length();
        const auto header = Json::parse(page.substr(offset, headerSize)); offset += headerSize;
        std::map<int64_t, fc::FlowBar> expected;
        for (const auto& meta : header.at("bars")) {
            const auto n = length();
            auto bar = fc::decodeFlowBar({reinterpret_cast<const uint8_t*>(page.data()+offset), n});
            offset += n; bar.notable.clear(); expected.emplace(bar.startMs, std::move(bar));
        }
        ASSERT_EQ(offset, page.size()); ASSERT_FALSE(expected.empty());
        for (const auto* channel : {"flow.rows", "flow.summary"}) {
            fc::FlowChunkCache cache; fc::FlowChunkView composer;
            const fc::FlowChunkWant want{Id, channel, tf, Epoch, end, 0};
            for (const auto& item : fc::planFlowChunks(want, a, fc::flowChunkEstimate, 0)) {
                const auto payload = store->read(Id, item.key.levelMs, item.key.startMs); ASSERT_TRUE(payload);
                auto k = item.key; k.priceStep = k.channel == "flow.rows" ? uint64_t(1) << payload->stepExponent : 0;
                auto bytes = std::span(payload->bytes).first(k.channel == "flow.rows" ? payload->bytes.size() : payload->summaryLength);
                auto body = std::make_shared<const codec::FlowChunk>(codec::decode(bytes, k,
                    uint16_t(heatmap::chunkSpanMs(k.levelMs)/k.levelMs), payload->epoch));
                cache.put(item.key, body, payload->epoch, 1);
            }
            const auto view = composer.compose(cache, want, a);
            size_t count = 0;
            for (const auto& [time, bucket] : view.buckets) if (bucket.value) {
                ++count; ASSERT_TRUE(expected.contains(time)); auto before = expected.at(time);
                if (std::string_view(channel) == "flow.summary") { before.rows.clear(); before.maxRowVol = 0; }
                EXPECT_EQ(bucket.value->bar, before) << "tf=" << tf << " channel=" << channel << " time=" << time;
            }
            EXPECT_EQ(count, expected.size());
        }
    }
}
}
