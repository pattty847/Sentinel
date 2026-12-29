// Offline, held writes. Real flow requests determine which generated hours are
// delivered. The camera, stream, study feed and mailbox are the chart's own.
#include "TimeZoomOutFixture.hpp"
#include "chart/core/FrameAck.hpp"
#include "datasources/RemoteGridDataSource.hpp"
#include "drawing/DrawingStudies.hpp"
#include "drawing/DrawingStudyFeed.hpp"
#include "flow/FlowChunkCodec.hpp"
#include "flow/FlowCodec.hpp"
#include "mainwindow/ChartAgentPort.hpp"
#include "protocol/FlowChunkWire.hpp"
#include "protocol/SentinelStreamClientParseHelpers.hpp"
#include <QCoreApplication>
#include <QTest>
#include <algorithm>
#include <future>
#include <iostream>
#include <set>

namespace f = sentinel::flow;
namespace w = protocol::chunks;
using Client = SentinelStreamClient;
using Json = nlohmann::json;
namespace {
constexpr int64_t T=1704067200000LL, M=60000, H=60*M, edge=T+6*H;
const QString symbol="BTC-USD";
f::FlowBar trade(int64_t time,int price,int quantity=1,int64_t tf=M) {
    f::FlowBar b;
    b.startMs=time; b.timeframeMs=tf;
    b.baseScale=b.priceScale=b.quoteScale=1; b.nativeTick=1;
    if (!quantity) return b;
    b.low=b.high=b.open=b.close=b.lowRow=price;
    b.buyVol=b.baseVolume=b.delta=b.maxRowVol=quantity;
    b.quoteVolume=quantity*price;
    b.count=1;
    b.rows={{0,0,quantity,0,1}};
    return b;
}
Json wireBar(quint64 id,const f::FlowBar& b,int revision,bool closed,bool complete=true) {
    const auto data=f::encodeFlowBar(b);
    return {{"type","flow_bar"},{"schema_version",1},{"sub",id},{"symbol","BTC-USD"},
            {"timeframe_ms",b.timeframeMs},{"bucket_start_ms",b.startMs},{"revision",revision},
            {"complete",complete},{"closed",closed},{"source","live"},{"price_scale",b.priceScale},
            {"row_tick_units",1},{"encoding","FLB1/base64"},
            {"bar",QByteArray(reinterpret_cast<const char*>(data.data()),data.size()).toBase64().toStdString()}};
}

constexpr int64_t D=24*H, origin=946684800000LL, latest=origin+736*D+6*H;
constexpr int64_t old=origin+12*H+32*M+123, later=origin+14*H+54*M+321;
// Artificial prints straddle both anchors. Every 16:00 UTC hour is
// observed quiet. Whole days vary in price, volume and native scales.
constexpr std::pair<int64_t,int> weights[]={
    {origin+12*H+31*M,20000}, {origin+12*H+32*M,30000}, {origin+14*H+53*M,40000}
};
std::pair<double,double> directTotals(int64_t from,int64_t to) {
    int64_t base=0,quote=0;
    for (auto t=from;t<to;t+=M) {
        if (t%D/H==16) continue;
        const auto day=(t-origin)/D;
        auto volume=day%7+1;
        for (const auto& [at,extra]:weights) if (at==t) volume+=extra;
        base+=volume;
        quote+=volume*(84+day%37);
    }
    return {double(base),double(quote)};
}
std::vector<f::FlowBar> syntheticBars(int64_t start,int64_t step) {
    std::vector<f::FlowBar> bars;
    for (auto t=start;t<start+heatmap::chunkSpanMs(step);t+=step) {
        if (step!=D && t%D/H==16) continue;
        const auto day=(t-origin)/D;
        const auto price=int(84+day%37), scale=day%2 ? 100 : 10;
        auto volume=(step==D ? 23*60 : step/M)*(day%7+1);
        for (const auto& [at,extra]:weights) if (t<=at && at<t+step) volume+=extra;
        auto b=trade(t,price,int(volume*scale),step);
        b.baseScale=scale; b.quoteScale=day%3 ? 1 : 1000;
        b.quoteVolume=volume*price*b.quoteScale;
        bars.push_back(std::move(b));
    }
    return bars;
}
}

// This fixture never calls connectToServer. Simulate connection state and
// capture every attempted request in the client's in-memory write queue.
struct FlowDataSourceTest : testing::Test {
    int argc=1;
    char name[12]="vwap-test";
    char* argv[2]={name,nullptr};
    std::unique_ptr<QCoreApplication> app=QCoreApplication::instance() ? nullptr :
        std::make_unique<QCoreApplication>(argc,argv);
    RemoteGridDataSource source{"offline.invalid","0"};
    ZoomEnvironment env;
    chart::PublishedFrame published;
    chart::FrameAck ack;
    chart::ChartViewController view{env,env,env,published};
    ChartAgentPort port{view,published,ack,[]{}};
    chart::DrawingMailbox box;
    chart::DrawingStudyFeed feed{nullptr,box,view,[]{}};
    std::set<int64_t> summaryRequests, rowRequests;
    Client& client() { return *source.streamClient(); }
    auto& flow() { return source.m_flow; }
    quint64 subscription() { return flow().m_flowSubscription; }
    auto requestedWindow() { return flow().m_vwapWindow; }
    void resumeAfterDrop() {
        flow().m_flowTimer.stop();
        flow().startFlowLive();
    }
    void settle() {
        for (int i=0;i<10;++i) {
            QCoreApplication::processEvents();
            const auto done=std::make_shared<std::promise<void>>();
            auto future=done->get_future();
            flow().chunkService().queued([done](auto& fetch){ fetch.pump(); done->set_value(); });
            ASSERT_EQ(future.wait_for(std::chrono::seconds(10)),std::future_status::ready);
        }
        QCoreApplication::processEvents();
    }
    void connectFixture() {
        client().m_isConnected=true;
        client().m_writeInFlight=true;
        emit client().connected();
        settle();
        flow().onServerConfigReceived();
    }
    void SetUp() override {
        connectFixture();
        env.size={1200,600,1};
        view.session().setSymbol(symbol);
        view.session().timeframeMs=M;
        view.viewPtr()->setViewportSize(1200,600);
        view.viewPtr()->enableAutoScroll(false);
        view.viewPtr()->setAutoPriceScale(false);
        view.flags().reseedPrice=false;
        box.select(symbol); box.now=edge+15000;
        feed.bind(source);
    }
    void anchor(int64_t time) {
        chart::Drawing mark;
        mark.id=1; mark.tool=chart::DrawingTool::Vwap;
        mark.a={double(time),100};
        box.book->marks={mark};
        feed.reconcile();
    }
    void screen(int bars,int64_t right=edge+2*M,bool rows=false,int64_t cvd=-1) {
        view.viewPtr()->setViewport(right-bars*M,right,80,135);
        const auto camera=view.camera().rasterCameraNow();
        ASSERT_TRUE(camera.valid);
        box.camera=chart_raster::toMapping(camera);
        auto [from,to]=port.flowViewWindow();
        ASSERT_EQ(port.cvdHistoryAnchor(from,M),-1);
        source.subscribeFlowLive(symbol,M);
        source.setFlowViewport(symbol,M,from,to,cvd,rows);
        feed.reconcile(); settle();
    }
    void advertise(int64_t start=T,int64_t liveFrom=edge) {
        recording::FlowChunkStore::Snapshot a;
        a.epoch=1; a.liveFromMs=liveFrom;
        if (start<edge) a.levels[0]={{start,edge}};
        emit client().chunkAvailabilityReceived(w::parseAvailability(
            protocol::flowchunks::availability("coinbase:BTC-USD",a)));
        settle();
        ASSERT_NE(subscription(),0u);
    }
    void replaySeconds(int64_t from,int64_t right=edge+2000) {
        constexpr int64_t second=1000;
        env.tf=view.session().timeframeMs=second;
        box.now=edge+500;
        flow().m_clock=[this]{return box.now;};
        view.viewPtr()->setViewport(edge-8000,right,80,135);
        box.camera=chart_raster::toMapping(view.camera().rasterCameraNow());
        ASSERT_TRUE(box.camera.valid);
        const auto [begin,end]=port.flowViewWindow();
        source.subscribeFlowLive(symbol,second);
        source.setFlowViewport(symbol,second,begin,end,-1,false);
        anchor(from);
        settle();
        for (int pages=0;pages<18 && flow().m_flowSeconds.flight();++pages) {
            const auto page=*flow().m_flowSeconds.flight();
            EXPECT_GE(page.fromMs,from);
            EXPECT_LE(page.toMs,edge);
            EXPECT_LE(page.toMs-page.fromMs,512*second);
            auto batch=std::make_shared<Client::FlowBatch>();
            batch->id=page.id; batch->symbol=symbol; batch->timeframeMs=second;
            batch->secondHistory=true;
            batch->oldestMs=page.fromMs;
            for (auto t=page.fromMs;t<page.toMs;t+=second) {
                batch->ranges.push_back({t,t+second,Client::FlowStatus::Complete});
                if ((t-from)%(10*second)==0)
                    batch->bars.push_back({trade(t,100,1,second),1,true,Client::FlowSource::Store});
            }
            emit client().flowBarsReceived(batch);
            settle();
        }
        EXPECT_FALSE(flow().m_flowSeconds.flight());
        feed.reconcile();
    }
    void replayRamSecond(const f::FlowBar& b,uint32_t revision,bool complete=true) {
        const auto& flight=flow().m_flowSeconds.flight();
        ASSERT_TRUE(flight);
        ASSERT_EQ(flight->fromMs,b.startMs);
        ASSERT_EQ(flight->toMs,b.startMs+1000);
        auto page=std::make_shared<Client::FlowBatch>();
        page->secondHistory=true; page->symbol=symbol; page->timeframeMs=1000;
        page->id=flight->id; page->oldestMs=b.startMs;
        page->status=complete ? Client::FlowStatus::Complete : Client::FlowStatus::Partial;
        page->ranges.push_back({b.startMs,b.startMs+1000,page->status});
        // RAM history has a revision and source but no closed flag.
        page->bars.push_back({b,revision,complete,Client::FlowSource::Live});
        emit client().flowBarsReceived(page);
        settle(); feed.reconcile();
    }
    void decodeBarrier() {
        const auto done=std::make_shared<std::promise<void>>();
        auto future=done->get_future();
        net::post(*client().m_decodePool,[done]{ done->set_value(); });
        ASSERT_EQ(future.wait_for(std::chrono::seconds(10)),std::future_status::ready);
        settle();
    }
    void fill() {
        for (int i=0;i<20;++i) {
            settle();
            client().m_ioc.restart(); client().m_ioc.poll();
            auto writes=std::exchange(client().m_writeQueue,{});
            if (writes.empty()) break;
            for (const auto& data:writes) {
                const auto msg=Json::parse(data);
                if (msg.at("type")!="chunk_request") continue;
                const bool rows=msg.at("channel")=="flow.rows";
                ASSERT_EQ(msg.at("level_ms"),M);
                for (int64_t start:msg.at("starts")) {
                    ASSERT_GE(start,T); ASSERT_LT(start,edge);
                    (rows ? rowRequests : summaryRequests).insert(start);
                    std::vector<f::FlowBar> bars;
                    for (int j=0;j<60;++j) bars.push_back(trade(start+j*M,j%2 ? 110 : 100));
                    w::Frame frame;
                    frame.key={"coinbase:BTC-USD",msg.at("channel").get<std::string>(),M,rows?1u:0u,start};
                    frame.epoch=1;
                    frame.endMs=frame.committedThroughMs=start+H;
                    frame.payload=f::chunks::encode(f::chunks::fromBars(bars,M,start,60),!rows);
                    frame.contentHash=w::contentHash(frame);
                    client().handleBinaryMessage(std::make_shared<std::vector<uint8_t>>(
                        heatmap::encodeChunkEnvelope(msg.at("req").get<quint64>(),w::encode(frame))));
                }
            }
            decodeBarrier();
        }
        feed.reconcile();
    }
    void send(const Json& msg,bool reconcile=true) {
        client().handleMessage(msg.dump());
        decodeBarrier();
        if (reconcile) feed.reconcile();
    }
    void historyScreen(int64_t tf,int64_t right,int bars=8) {
        env.tf=view.session().timeframeMs=tf;
        view.viewPtr()->setViewport(right-bars*tf,right,80,135);
        box.camera=chart_raster::toMapping(view.camera().rasterCameraNow());
        ASSERT_TRUE(box.camera.valid);
        const auto [from,to]=port.flowViewWindow();
        source.subscribeFlowLive(symbol,tf);
        source.setFlowViewport(symbol,tf,from,to,latest-6*H,true);
        feed.reconcile(); settle();
    }
    void advertiseHistory() {
        recording::FlowChunkStore::Snapshot a;
        a.epoch=1; a.liveFromMs=latest;
        a.levels[0]={{origin,latest}};
        a.levels[1]={{origin,latest-6*H}};
        a.levels[2]={{origin,latest-6*H}};
        emit client().chunkAvailabilityReceived(w::parseAvailability(
            protocol::flowchunks::availability("coinbase:BTC-USD",a)));
        settle();
        ASSERT_NE(subscription(),0u);
    }
    void fillHistory(std::vector<w::Key>& requests) {
        for (int round=0;round<96;++round) {
            settle();
            client().m_ioc.restart(); client().m_ioc.poll();
            auto writes=std::exchange(client().m_writeQueue,{});
            if (writes.empty()) break;
            for (const auto& data:writes) {
                const auto msg=Json::parse(data);
                if (msg.at("type")!="chunk_request") continue;
                const auto step=msg.at("level_ms").get<int64_t>();
                const bool rows=msg.at("channel")=="flow.rows";
                ASSERT_TRUE(step==M || step==H || step==D);
                for (int64_t start:msg.at("starts")) {
                    ASSERT_GE(start,origin); ASSERT_LT(start,latest);
                    if (rows) ASSERT_GE(start,latest-D);
                    w::Frame frame;
                    frame.key={"coinbase:BTC-USD",msg.at("channel").get<std::string>(),step,rows?1u:0u,start};
                    requests.push_back(frame.key);
                    frame.epoch=1;
                    frame.endMs=frame.committedThroughMs=start+heatmap::chunkSpanMs(step);
                    frame.payload=f::chunks::encode(f::chunks::fromBars(syntheticBars(start,step),step,start,
                        uint32_t(heatmap::chunkSpanMs(step)/step)),!rows);
                    frame.contentHash=w::contentHash(frame);
                    client().handleBinaryMessage(std::make_shared<std::vector<uint8_t>>(
                        heatmap::encodeChunkEnvelope(msg.at("req").get<quint64>(),w::encode(frame))));
                }
            }
            decodeBarrier();
        }
        feed.reconcile();
    }
    const chart::StudyResult* result() {
        return box.study(box.active->front());
    }
    void expectTail(double x,double y,size_t count) {
        const auto* s=result();
        ASSERT_NE(s,nullptr);
        ASSERT_EQ(s->curve.size(),count) << s->message.toStdString();
        EXPECT_DOUBLE_EQ(s->curve.back().x(),x);
        EXPECT_NEAR(s->curve.back().y(),y,1e-10);
    }
};
TEST_F(FlowDataSourceTest, WarmZoomAndPanKeepTheTrueAnchorOutsideTheCvdWindow) {
    screen(400); anchor(T+4*M+123); advertise(); fill();
    ASSERT_NE(result(),nullptr);
    const auto wide=result()->curve;
    ASSERT_EQ(wide.size(),356u) << result()->message.toStdString();
    for (int span:{240,180,160,120,90,60,48,36,24,16,12,8,6,4,100,400}) {
        SCOPED_TRACE(span);
        screen(span); fill();
        const auto* regular=source.flowBuffer(true).series(M);
        ASSERT_TRUE(regular);
        if (span<=160) EXPECT_FALSE(regular->coverage.contains(T+4*M));
        ASSERT_TRUE(result());
        std::cout<<"zoom bars="<<span<<" regular="<<regular->bars.size()<<" points="<<result()->curve.size()
                 <<" "<<result()->message.toStdString()<<std::endl;
        EXPECT_TRUE(result()->curve==wide);
        EXPECT_TRUE(box.hit(chart::projectDrawing(box.camera,wide.back())));
    }
    screen(8,edge-2*H); fill();
    expectTail(edge-2*H-M*.5,105,236);
    EXPECT_TRUE(rowRequests.empty());
}
TEST_F(FlowDataSourceTest, ColdZoomFetchesMissingSummariesWithoutWideningRows) {
    screen(8,edge+2*M,true); anchor(T+4*M+123); advertise(); fill();
    EXPECT_TRUE(summaryRequests.contains(T));
    EXPECT_EQ(rowRequests,(std::set<int64_t>{edge-H}));
    expectTail(edge-M*.5,105,356);
    const auto* rows=source.flowBuffer().series(M);
    ASSERT_TRUE(rows);
    EXPECT_FALSE(rows->coverage.contains(T));
    ASSERT_TRUE(rows->bars.contains(edge-M));
    EXPECT_FALSE(rows->bars.at(edge-M).bar.rows.empty());
    advertise(T+H); fill();
    ASSERT_TRUE(result());
    EXPECT_TRUE(result()->curve.empty()) << "A missing hour must not become quiet";
}
TEST_F(FlowDataSourceTest, LiveTotalsReplaceOneCenteredEndpointThenWithdrawAndFinalize) {
    screen(8); anchor(edge-2*M); advertise(); fill();
    expectTail(edge-.5*M,105,2);
    send(wireBar(subscription(),trade(edge,120),1,false));
    expectTail(edge+.5*M,110,3);
    send(wireBar(subscription(),trade(edge,124,2),2,false),false);
    EXPECT_TRUE(QTest::qWaitFor([&]{
        return result() && result()->curve.size()==3 && result()->curve.back().y()==114.5;
    },2000)) << "Same-size stream replacement must reach the timer-driven feed";
    send(wireBar(subscription(),trade(edge,120),1,false));
    expectTail(edge+.5*M,114.5,3);
    send(wireBar(subscription(),trade(edge,124,2),3,false,false));
    expectTail(edge-.5*M,105,2);
    send(wireBar(subscription(),trade(edge,120),4,false));
    expectTail(edge+.5*M,110,3);
    send(wireBar(subscription(),trade(edge,0,0),5,false));
    expectTail(edge-.5*M,105,2);
    send(wireBar(subscription(),trade(edge,120),6,false));
    box.now+=M;
    feed.reconcile();
    ASSERT_TRUE(result());
    expectTail(edge+.5*M,110,3);
    EXPECT_TRUE(result()->provisional);
    EXPECT_TRUE(result()->message.contains("waiting for close"));
    send(wireBar(subscription(),trade(edge,120),6,true));
    expectTail(edge+.5*M,110,3);
    EXPECT_FALSE(result()->provisional);
    send(wireBar(subscription(),trade(edge+M,122),1,false));
    expectTail(edge+1.5*M,113,4);
    send(wireBar(subscription(),trade(edge,120),7,true,false));
    ASSERT_TRUE(result());
    EXPECT_TRUE(result()->curve.empty());
    send(wireBar(subscription(),trade(edge,116),8,true));
    expectTail(edge+1.5*M,112,4);
}
TEST_F(FlowDataSourceTest, FirstTradeInAnchorBucketIsEnoughWithoutAnyClosedBars) {
    screen(8); anchor(edge+200); advertise(); fill();
    send(wireBar(subscription(),trade(edge,121),1,false));
    expectTail(edge+.5*M,121,1);
    send(wireBar(subscription(),trade(edge,123,3),2,false));
    expectTail(edge+.5*M,123,1);
    const auto old=subscription();
    emit client().disconnected(); settle();
    EXPECT_TRUE(box.studies.empty());
    connectFixture(); screen(8); advertise(); fill();
    ASSERT_NE(subscription(),old);
    send(wireBar(old,trade(edge,130),9,false));
    ASSERT_TRUE(result()); EXPECT_TRUE(result()->curve.empty());
    send(wireBar(subscription(),trade(edge,118),1,false));
    expectTail(edge+.5*M,118,1);
    view.setTimeframe(5*M);
    EXPECT_TRUE(box.studies.empty());
}
TEST_F(FlowDataSourceTest, ClosedMidpointAndBracketingNeighborSurviveFractionalCrop) {
    screen(8,edge-2*M); anchor(edge-12*M); advertise(); fill();
    // A sub-bar crop between two closed centers, independently of the
    // camera's normal minimum span. No data after the bracket is needed.
    auto& map=box.camera;
    map.viewStartMs=edge-3.35*M; map.viewEndMs=edge-2.75*M;
    map.dataStartMs=edge-4*M; map.appendMs=M;
    map.dataMaxPrice=110; map.tickSize=.01; map.srcRect={.65,0,.60,1000};
    map.drawRect={0,0,1200,600};
    feed.reconcile();
    ASSERT_TRUE(result());
    const QPointF a(edge-3.5*M,940./9),b(edge-2.5*M,105);
    EXPECT_TRUE(chart::studyHit(*result(),map,chart::projectDrawing(map,(a+b)/2)));
    map.viewEndMs=edge-2.25*M;
    map.srcRect.setWidth(1.10);
    feed.reconcile();
    ASSERT_TRUE(result());
    EXPECT_TRUE(chart::studyHit(*result(),map,chart::projectDrawing(map,b)));
}
TEST_F(FlowDataSourceTest, RevisionsUseFullScaledTotalsAndClosedBarAtSameRevisionWins) {
    chart::Drawing d;
    d.tool=chart::DrawingTool::Vwap; d.a={double(edge-2*M),1};
    FlowSeriesBuffer buffer;
    const auto apply=[&](const f::FlowBar& b,int revision,bool closed) {
        auto message=wireBar(1,b,revision,closed);
        buffer.apply(protocol::clientparse::parseFlowLive(message),box.now);
    };
    auto value=[&]{
        chart::StudyBudget budget;
        return chart::calculateStudy(d,buffer.series(M),M,edge+2*M,box.now,budget).curve;
    };
    apply(trade(edge-2*M,100,2),1,true);
    apply(trade(edge-M,130),1,true);
    ASSERT_EQ(value().size(),2u);
    EXPECT_EQ(value().back(),QPointF(edge-.5*M,110));
    apply(trade(edge,150),1,false);
    EXPECT_EQ(value().back(),QPointF(edge+.5*M,120));
    auto scaled=trade(edge,160,20);
    scaled.baseScale=10; scaled.quoteScale=100;
    scaled.quoteVolume=32000;
    apply(scaled,2,false);
    EXPECT_EQ(value().back(),QPointF(edge+.5*M,130));
    apply(scaled,2,true);
    box.now+=M;
    ASSERT_EQ(value().size(),3u);
    EXPECT_EQ(value().back(),QPointF(edge+.5*M,130));
    apply(trade(edge,150),2,false);
    ASSERT_EQ(value().size(),3u);
    EXPECT_EQ(value().back(),QPointF(edge+.5*M,130));
}
TEST_F(FlowDataSourceTest, VwapDoesNotAdvanceCvdPrefixOrRetainUnneededSummaryHours) {
    screen(8,edge+2*M,true,edge-2*H);
    advertise(); fill();
    const auto* before=source.flowBuffer(true).series(M);
    ASSERT_TRUE(before);
    const auto anchorMs=before->anchorMs,through=before->prefixThroughMs;
    const auto delta=before->prefixDelta;
    ASSERT_EQ(anchorMs,edge-2*H);
    ASSERT_GT(delta,0);
    const auto wanted=flow().chunkService().cache().stats().wantedBytes;
    anchor(T+4*M); fill();
    expectTail(edge-.5*M,105,356);
    const auto* after=source.flowBuffer(true).series(M);
    ASSERT_TRUE(after);
    EXPECT_EQ(after->anchorMs,anchorMs);
    EXPECT_EQ(after->prefixThroughMs,through);
    EXPECT_EQ(after->prefixDelta,delta);
    EXPECT_FALSE(after->coverage.contains(T+4*M));
    EXPECT_GT(flow().chunkService().cache().stats().wantedBytes,wanted);
    box.book->marks.clear(); feed.reconcile(); settle();
    EXPECT_EQ(flow().chunkService().cache().stats().wantedBytes,wanted);
}
TEST_F(FlowDataSourceTest, ExplicitPreviewCanStartAtCenterBeforeHalfTime) {
    screen(8); anchor(edge+M/2); advertise(); fill();
    ASSERT_LT(box.now,edge+M/2);
    send(wireBar(subscription(),trade(edge,117),1,false));
    expectTail(edge+.5*M,117,1);
    const auto before=box.revision;
    feed.reconcile();
    EXPECT_EQ(box.revision,before);
    auto building=wireBar(subscription(),trade(edge,118),2,false);
    building["coverage"]="building";
    send(building);
    ASSERT_TRUE(result()); EXPECT_TRUE(result()->curve.empty());
    send(wireBar(subscription(),trade(edge,119),3,false));
    expectTail(edge+.5*M,119,1);
    const auto old=subscription();
    emit client().flowLiveDropped(old,symbol,M,edge);
    settle(); feed.reconcile();
    ASSERT_TRUE(result()); EXPECT_TRUE(result()->curve.empty());
    send(wireBar(old,trade(edge,121),4,false));
    ASSERT_TRUE(result()); EXPECT_TRUE(result()->curve.empty());
}
TEST_F(FlowDataSourceTest, EarlierInvalidatedLiveBucketWithdrawsTheWholeAnchoredCurve) {
    screen(8); anchor(edge); advertise(); fill();
    send(wireBar(subscription(),trade(edge,106),1,false));
    expectTail(edge+.5*M,106,1);
    box.now+=M;
    send(wireBar(subscription(),trade(edge,107),1,true));
    send(wireBar(subscription(),trade(edge+M,111),1,false));
    expectTail(edge+1.5*M,109,2);
    advertise(T,edge+M); fill();
    ASSERT_TRUE(result()); EXPECT_TRUE(result()->curve.empty());
    view.session().setSymbol("ETH-USD");
    view.symbolSwitched();
    EXPECT_TRUE(box.studies.empty());
    box.select("ETH-USD"); feed.reconcile();
    send(wireBar(subscription(),trade(edge+M,118),2,false));
    EXPECT_TRUE(box.studies.empty());
}
TEST_F(FlowDataSourceTest, NoPreviewForLegacyBarsUntrustedTotalsOrUnprovenQuietSlots) {
    chart::Drawing mark;
    mark.tool=chart::DrawingTool::Vwap; mark.a={double(edge-2*M),0};
    FlowSeriesBuffer buffer;
    auto legacy=wireBar(1,trade(edge,119),1,false);
    legacy.erase("closed");
    buffer.apply(protocol::clientparse::parseFlowLive(legacy),box.now);
    auto bars=*buffer.series(M);
    const auto calculate=[&](double right=edge+M) {
        chart::StudyBudget budget;
        return chart::calculateStudy(mark,&bars,M,right,box.now,budget);
    };
    bars.bars[edge-2*M]={trade(edge-2*M,100),1,true,Client::FlowSource::Store};
    bars.coverage[edge-2*M]={edge-2*M,edge,Client::FlowStatus::Complete};
    EXPECT_TRUE(calculate().curve.empty()) << "A broad run is not proof that a missing record is quiet";
    bars.coverage[edge-2*M].toMs=edge-M;
    bars.coverage[edge-M]={edge-M,edge,Client::FlowStatus::Complete};
    EXPECT_EQ(calculate().curve.size(),2u);
    const auto preview=protocol::clientparse::parseFlowLive(wireBar(1,trade(edge,120),2,false)).bars.front();
    auto& current=bars.bars[edge];
    current=preview;
    ASSERT_EQ(calculate().curve.size(),3u);
    current.bar.baseScale=0;
    EXPECT_EQ(calculate().curve.size(),2u);
    current=preview; current.bar.quoteScale=-1;
    EXPECT_EQ(calculate().curve.size(),2u);
    current=preview; current.bar.priceScale=0;
    EXPECT_EQ(calculate().curve.size(),2u);
    current=preview; current.bar.baseVolume=0;
    EXPECT_EQ(calculate().curve.size(),2u);
    current=preview; current.source=Client::FlowSource::Store;
    EXPECT_EQ(calculate().curve.size(),2u);
    current=preview;
    for (auto state:{Client::FlowStatus::Partial,Client::FlowStatus::Building,Client::FlowStatus::Refused,
                     Client::FlowStatus::Unrecorded,Client::FlowStatus::Live}) {
        bars.coverage[edge].status=state;
        EXPECT_EQ(calculate().curve.size(),2u);
    }
    EXPECT_EQ(calculate(edge).curve.size(),2u);
    bars.coverage[edge-M].status=Client::FlowStatus::Partial;
    EXPECT_EQ(calculate(edge-M).curve.size(),1u) << "A later gap cannot invalidate the preceding visible bar";
    EXPECT_TRUE(calculate().curve.empty());
}

TEST_F(FlowDataSourceTest, SecondsUseTheBoundedReplayAndHoldOnlyObservedQuietSlots) {
    replaySeconds(edge-1800*1000);
    expectTail(edge-500,100,1800);
    send(wireBar(subscription(),trade(edge,121,1,1000),1,false));
    expectTail(edge+500,18121./181,1801);
    send(wireBar(subscription(),trade(edge,121,1,1000),2,false,false));
    expectTail(edge-500,100,1800);
    const auto* history=source.flowBuffer(true).series(1000);
    ASSERT_TRUE(history);
    EXPECT_LE(history->coverage.size(),FlowSeriesBuffer::kMaxBuckets);
}

TEST_F(FlowDataSourceTest, RetryCannotResurrectTheOldLivePointWhileAReplacementIsQueued) {
    screen(8); anchor(T+4*M); advertise(); fill();
    send(wireBar(subscription(),trade(edge,120),1,false));
    ASSERT_TRUE(result()); ASSERT_TRUE(result()->provisional);
    const auto old=subscription();
    flow().onFlowLiveDropped(old,symbol,M);
    feed.reconcile();
    ASSERT_TRUE(result()); EXPECT_TRUE(result()->curve.empty());
    resumeAfterDrop();
    ASSERT_NE(subscription(),old);
    feed.reconcile(); // GUI can poll before the worker resets its live map
    ASSERT_TRUE(result()); EXPECT_FALSE(result()->provisional);
    settle(); feed.reconcile();
    expectTail(edge-.5*M,105,356);
    send(wireBar(subscription(),trade(edge,111),1,false));
    expectTail(edge+.5*M,(356.*105+111)/357,357);
}

TEST_F(FlowDataSourceTest, OversizedAndFutureAnchorsCannotStarveABoundedDrawing) {
    screen(8);
    constexpr auto span=int64_t(FlowSeriesBuffer::kMaxBuckets)*M;
    anchor(edge-span-M);
    auto& marks=box.book->marks;
    auto future=marks.front(); future.id=2; future.a.setX(edge+M);
    auto near=marks.front(); near.id=3; near.a.setX(edge-4*M);
    marks.push_back(future); marks.push_back(near);
    feed.reconcile(); advertise(); fill();
    EXPECT_EQ(requestedWindow().first,edge-4*M);
    EXPECT_EQ(requestedWindow().second,edge+M);
    const auto* limited=box.study(marks.front());
    ASSERT_TRUE(limited); EXPECT_TRUE(limited->message.contains("limit"));
    const auto* ineligible=box.study(marks[1]);
    ASSERT_TRUE(ineligible); EXPECT_TRUE(ineligible->message.contains("future"));
    const auto* ok=box.study(marks.back());
    ASSERT_TRUE(ok); ASSERT_EQ(ok->curve.size(),4u);
    EXPECT_EQ(ok->curve.back(),QPointF(edge-.5*M,105));
    EXPECT_EQ(summaryRequests,(std::set<int64_t>{edge-H}));
    EXPECT_TRUE(rowRequests.empty());
}

TEST_F(FlowDataSourceTest, DelayedMinuteCloseKeepsBothCentersAndRepricesTheActivePoint) {
    screen(8,edge+3*M); anchor(edge-M); advertise(); fill();
    box.now=edge+M-250;
    send(wireBar(subscription(),trade(edge,120,2),0,false));
    expectTail(edge+.5*M,350./3,2);
    // The frame clock changes before the next coalesced study poll.
    box.now=edge+M+50;
    expectTail(edge+.5*M,350./3,2);
    feed.reconcile();
    expectTail(edge+.5*M,350./3,2);
    ASSERT_TRUE(result()); EXPECT_TRUE(result()->provisional);
    box.now=edge+M+400;
    send(wireBar(subscription(),trade(edge+M,130),0,false));
    expectTail(edge+1.5*M,120,3);
    // Accepted trades before seal can keep the same revision.
    send(wireBar(subscription(),trade(edge,124,2),0,false));
    expectTail(edge+1.5*M,122,3);
    send(wireBar(subscription(),trade(edge+M,125,2),0,false));
    expectTail(edge+1.5*M,608./5,3);
    box.now=edge+M+1250;
    send(wireBar(subscription(),trade(edge,124,2),0,true));
    expectTail(edge+1.5*M,608./5,3);
    send(wireBar(subscription(),trade(edge,120,2),0,false));
    expectTail(edge+1.5*M,608./5,3);
    send(wireBar(subscription(),trade(edge,0,0),1,true,false));
    ASSERT_TRUE(result()); EXPECT_TRUE(result()->curve.empty());
    send(wireBar(subscription(),trade(edge,118,2),2,true));
    expectTail(edge+1.5*M,596./5,3);
}

TEST_F(FlowDataSourceTest, SeveralOpenSecondsSurviveRolloverAndOverlappingRamHistory) {
    replaySeconds(edge-60000,edge+4000); anchor(edge);
    send(wireBar(subscription(),trade(edge,120,1,1000),0,false));
    expectTail(edge+500,120,1);
    box.now=edge+1200;
    feed.reconcile(); settle();
    send(wireBar(subscription(),trade(edge+1000,130,1,1000),0,false));
    expectTail(edge+1500,125,2);
    replayRamSecond(trade(edge,119,1,1000),0);
    expectTail(edge+1500,125,2);
    box.now=edge+2200;
    feed.reconcile(); settle();
    send(wireBar(subscription(),trade(edge+2000,110,1,1000),0,false));
    expectTail(edge+2500,120,3);
    send(wireBar(subscription(),trade(edge+1000,128,2,1000),1,false));
    replayRamSecond(trade(edge+1000,130,1,1000),0,false);
    expectTail(edge+2500,486./4,3);
    send(wireBar(subscription(),trade(edge+1000,128,2,1000),1,true));
    send(wireBar(subscription(),trade(edge+2000,0,0,1000),1,false,false));
    expectTail(edge+1500,376./3,2);
    ASSERT_TRUE(result()); EXPECT_TRUE(result()->provisional);
    send(wireBar(subscription(),trade(edge,122,1,1000),0,true));
    expectTail(edge+1500,126,2);
    ASSERT_TRUE(result()); EXPECT_FALSE(result()->provisional);
}

TEST_F(FlowDataSourceTest, RamHistoryBeforeLiveCannotSuppressOpenOrFinalizeWithoutAClose) {
    replaySeconds(edge-60000); anchor(edge);
    box.now=edge+1100;
    feed.reconcile(); settle();
    replayRamSecond(trade(edge,119,1,1000),0);
    send(wireBar(subscription(),trade(edge,121,1,1000),0,false));
    expectTail(edge+500,121,1);
    ASSERT_TRUE(result()); EXPECT_TRUE(result()->provisional);
    auto legacy=wireBar(subscription(),trade(edge,118,1,1000),0,true);
    legacy.erase("closed");
    send(legacy);
    expectTail(edge+500,121,1);
    ASSERT_TRUE(result()); EXPECT_TRUE(result()->provisional);
    send(wireBar(subscription(),trade(edge,124,1,1000),0,true));
    expectTail(edge+500,124,1);
    ASSERT_TRUE(result()); EXPECT_FALSE(result()->provisional);
}

TEST_F(FlowDataSourceTest, OnlyCompleteEmptyClosedBucketsCarryAcrossTheBoundary) {
    screen(8,edge+3*M); anchor(edge-M); advertise(); fill();
    box.now=edge+M+200;
    send(wireBar(subscription(),trade(edge,0,0),0,false));
    send(wireBar(subscription(),trade(edge+M,120),0,false));
    ASSERT_TRUE(result()); EXPECT_TRUE(result()->curve.empty());
    send(wireBar(subscription(),trade(edge,0,0),0,true));
    expectTail(edge+1.5*M,115,3);
    auto malformed=trade(edge,0,0);
    malformed.quoteVolume=10;
    send(wireBar(subscription(),malformed,1,true));
    ASSERT_TRUE(result()); EXPECT_TRUE(result()->curve.empty());
    send(wireBar(subscription(),trade(edge,0,0),2,true));
    expectTail(edge+1.5*M,115,3);
    send(wireBar(subscription(),trade(edge,0,0),3,true,false));
    ASSERT_TRUE(result()); EXPECT_TRUE(result()->curve.empty());
}

TEST_F(FlowDataSourceTest, SecondRetryAndGenerationChangeCannotRestoreOldEndpoints) {
    replaySeconds(edge-60000); anchor(edge);
    const auto old=subscription();
    send(wireBar(old,trade(edge,120,1,1000),3,false));
    expectTail(edge+500,120,1);
    flow().onFlowLiveDropped(old,symbol,1000);
    feed.reconcile();
    ASSERT_TRUE(result()); EXPECT_TRUE(result()->curve.empty());
    resumeAfterDrop(); settle();
    ASSERT_NE(subscription(),old);
    send(wireBar(old,trade(edge,122,1,1000),4,false));
    ASSERT_TRUE(result()); EXPECT_TRUE(result()->curve.empty());
    send(wireBar(subscription(),trade(edge,118,1,1000),0,false));
    expectTail(edge+500,118,1);
    send({{"type","flow_second_revision"},{"sub",subscription()},{"symbol","BTC-USD"},
          {"timeframe_ms",1000},{"second_revision",7}});
    ASSERT_TRUE(result()); EXPECT_TRUE(result()->curve.empty());
    auto current=wireBar(subscription(),trade(edge,121,1,1000),1,false);
    current["second_revision"]=6;
    send(current);
    ASSERT_TRUE(result()); EXPECT_TRUE(result()->curve.empty());
    current["second_revision"]=7;
    send(current);
    expectTail(edge+500,121,1);
}

TEST_F(FlowDataSourceTest, SecondRetryAcceptsTheFirstLiveFrameBeforeTheViewportTimer) {
    replaySeconds(edge-60000); anchor(edge);
    const auto old=subscription();
    send(wireBar(old,trade(edge,123,1,1000),2,false));
    flow().onFlowLiveDropped(old,symbol,1000);
    resumeAfterDrop();
    ASSERT_NE(subscription(),old);
    // The subscription now exists but the zero-interval view timer has not fired.
    auto fresh=protocol::clientparse::parseFlowLive(wireBar(subscription(),trade(edge,117,1,1000),0,false));
    flow().onFlowBarsReceived(std::make_shared<Client::FlowBatch>(std::move(fresh)));
    feed.reconcile();
    expectTail(edge+500,117,1);
    settle(); feed.reconcile();
    expectTail(edge+500,117,1);
}

TEST_F(FlowDataSourceTest, NewerRamCorrectionChangesTotalsButDoesNotClaimAClose) {
    replaySeconds(edge-60000); anchor(edge);
    send(wireBar(subscription(),trade(edge,120,1,1000),0,false));
    box.now=edge+1100;
    feed.reconcile(); settle();
    replayRamSecond(trade(edge,122,1,1000),1);
    expectTail(edge+500,122,1);
    ASSERT_TRUE(result()); EXPECT_TRUE(result()->provisional);
    send(wireBar(subscription(),trade(edge,120,1,1000),0,true));
    expectTail(edge+500,122,1);
    ASSERT_TRUE(result()); EXPECT_TRUE(result()->provisional);
    send(wireBar(subscription(),trade(edge,124,1,1000),1,true));
    expectTail(edge+500,124,1);
    ASSERT_TRUE(result()); EXPECT_FALSE(result()->provisional);
}

TEST_F(FlowDataSourceTest, PendingSecondsCannotBridgeAGapOrAnUnconfirmedEmptyRecord) {
    replaySeconds(edge-60000,edge+4000); anchor(edge);
    send(wireBar(subscription(),trade(edge,120,1,1000),0,false));
    box.now=edge+2200;
    send(wireBar(subscription(),trade(edge+2000,126,1,1000),0,false));
    ASSERT_TRUE(result()); EXPECT_TRUE(result()->curve.empty());
    const auto empty=trade(edge+1000,0,0,1000);
    send(wireBar(subscription(),empty,0,false));
    ASSERT_TRUE(result()); EXPECT_TRUE(result()->curve.empty());
    send(wireBar(subscription(),empty,0,true));
    expectTail(edge+2500,123,3);
    ASSERT_TRUE(result()); EXPECT_TRUE(result()->provisional);
    send(wireBar(subscription(),empty,1,true,false));
    ASSERT_TRUE(result()); EXPECT_TRUE(result()->curve.empty());
    send(wireBar(subscription(),trade(edge+1000,114,2,1000),2,true));
    expectTail(edge+2500,474./4,3);
}

TEST_F(FlowDataSourceTest, FullHistoryHasPriorityAtThePerDrawingAndPublicationCaps) {
    constexpr auto count=FlowSeriesBuffer::kMaxBuckets;
    constexpr auto from=edge-int64_t(count)*M;
    FlowSeriesBuffer::Series bars;
    for (auto t=from;t<=edge;t+=M) bars.coverage[t]={t,t+M,Client::FlowStatus::Complete};
    bars.bars[from]={trade(from,100),1,true,Client::FlowSource::Store};
    bars.bars[from+M]={trade(from+M,110),1,true,Client::FlowSource::Store};
    bars.bars[edge]=protocol::clientparse::parseFlowLive(wireBar(1,trade(edge,120),0,false)).bars.front();
    chart::StudyBudget budget;
    chart::Drawing d;
    d.tool=chart::DrawingTool::Vwap;
    auto run=[&](int64_t start) {
        d.a={double(start),100};
        return chart::calculateStudy(d,&bars,M,edge+M,box.now,budget);
    };
    const auto full=run(from);
    ASSERT_EQ(full.curve.size(),count);
    EXPECT_EQ(full.curve.back(),QPointF(edge-.5*M,105));
    EXPECT_FALSE(full.provisional);
    const auto live=run(from+M);
    ASSERT_EQ(live.curve.size(),count);
    EXPECT_EQ(live.curve.back(),QPointF(edge+.5*M,115));
    EXPECT_TRUE(live.provisional);
    EXPECT_EQ(budget.buckets,0u);
    EXPECT_TRUE(run(edge).message.contains("budget"));
}

TEST_F(FlowDataSourceTest, TwoYearsOfSummariesSeedTwoZoomedLinesAndKeepLiveCorrectionsIndependentOfCvd) {
    for (const auto tf : {M,15*M}) {
        SCOPED_TRACE(tf);
        box.now=latest+12000;
        historyScreen(tf,latest+2*tf);
        advertiseHistory();
        std::vector<w::Key> requests;
        fillHistory(requests);
        const auto* original=source.flowBuffer(true).series(tf);
        ASSERT_TRUE(original);
        const auto cvd=original->prefixDelta;
        const auto through=original->prefixThroughMs;
        ASSERT_GT(cvd,0);
        requests.clear();
        anchor(old);
        auto other=box.book->marks.front();
        other.id=2; other.a.setX(later);
        box.book->marks.push_back(other);
        feed.reconcile();
        fillHistory(requests);
        EXPECT_LT(requests.size(),64u);
        if (tf==M) EXPECT_GE(requests.size(),46u);
        for (const auto& key:requests) EXPECT_EQ(key.channel,"flow.summary");
        ASSERT_TRUE(source.vwapBuffer());
        const auto* series=source.vwapBuffer()->series(tf);
        ASSERT_TRUE(series);
        EXPECT_LE(series->coverage.size(),10u);
        for (const auto& [t,b]:series->bars) EXPECT_TRUE(b.bar.rows.empty());
        const auto* after=source.flowBuffer(true).series(tf);
        ASSERT_TRUE(after);
        EXPECT_EQ(after->anchorMs,latest-6*H);
        EXPECT_EQ(after->prefixThroughMs,through);
        EXPECT_DOUBLE_EQ(after->prefixDelta,cvd);
        for (const auto& d:box.book->marks) {
            const auto* line=box.study(d);
            ASSERT_TRUE(line);
            ASSERT_FALSE(line->curve.empty()) << line->message.toStdString();
            EXPECT_LT(line->curve.front().x(),box.camera.viewStartMs);
            EXPECT_DOUBLE_EQ(line->curve.back().x(),latest-.5*tf);
            for (const auto point:{line->curve.front(),line->curve.back()}) {
                const auto [base,quote]=directTotals(int64_t(d.a.x())/tf*tf,int64_t(point.x()+.5*tf));
                EXPECT_NEAR(point.y(),quote/base,1e-11);
            }
        }
        const auto beforePan=result()->curve;
        historyScreen(tf,latest-3*tf); fillHistory(requests);
        ASSERT_TRUE(result()); ASSERT_FALSE(result()->curve.empty());
        const auto pan=result()->curve.back();
        const auto common=std::find_if(beforePan.begin(),beforePan.end(),[&](auto p){return p.x()==pan.x();});
        ASSERT_NE(common,beforePan.end());
        EXPECT_NEAR(common->y(),pan.y(),1e-11);
        historyScreen(tf,latest+2*tf); fillHistory(requests);
        requests.clear();
        const auto [base,quote]=directTotals(old/tf*tf,latest);
        send(wireBar(subscription(),trade(latest,123,125,tf),1,false));
        ASSERT_TRUE(result()); ASSERT_TRUE(result()->provisional);
        EXPECT_NEAR(result()->curve.back().y(),(quote+123*125)/(base+125),1e-11);
        send(wireBar(subscription(),trade(latest,116,750,tf),2,false));
        ASSERT_TRUE(result()); ASSERT_TRUE(result()->provisional);
        EXPECT_NEAR(result()->curve.back().y(),(quote+116*750)/(base+750),1e-11);
        box.now+=tf;
        feed.reconcile();
        send(wireBar(subscription(),trade(latest,112,750,tf),3,true));
        fillHistory(requests);
        EXPECT_TRUE(requests.empty());
        ASSERT_TRUE(result()); ASSERT_FALSE(result()->curve.empty());
        EXPECT_FALSE(result()->provisional);
        EXPECT_DOUBLE_EQ(result()->curve.back().x(),latest+.5*tf);
        EXPECT_NEAR(result()->curve.back().y(),(quote+112*750)/(base+750),1e-11);
        box.book->marks.clear(); feed.reconcile(); settle();
        EXPECT_EQ(requestedWindow().second,0);
        EXPECT_TRUE(box.studies.empty());
    }
}

TEST_F(FlowDataSourceTest, NarrowViewInsideUnsealedHourKeepsEarlierLiveMinutesAndTheExactLimitPreview) {
    box.now=latest+50*M+10000;
    historyScreen(M,latest+52*M);
    advertiseHistory();
    for (int minute=0;minute<50;++minute) {
        const auto bar=trade(latest+minute*M,104,10);
        flow().onFlowBarsReceived(std::make_shared<Client::FlowBatch>(
            protocol::clientparse::parseFlowLive(wireBar(subscription(),bar,1,true))));
    }
    anchor(old);
    std::vector<w::Key> requests;
    fillHistory(requests);
    const auto now=latest+50*M;
    send(wireBar(subscription(),trade(now,126,100),1,false));
    const auto check=[&](int64_t start,int correction) {
        const auto [base,quote]=directTotals(start/M*M,latest);
        ASSERT_TRUE(result()); ASSERT_FALSE(result()->curve.empty()) << result()->message.toStdString();
        EXPECT_TRUE(result()->provisional);
        EXPECT_DOUBLE_EQ(result()->curve.back().x(),now+M*.5);
        EXPECT_NEAR(result()->curve.back().y(),(quote+500*104+100*126+correction)/(base+600),1e-11);
    };
    check(old,0);
    // Offscreen, but inside this hour and therefore present only in replay.
    send(wireBar(subscription(),trade(latest+M,119,10),2,true));
    check(old,150);
    const auto atCap=now-int64_t(FlowSeriesBuffer::kMaxBuckets)*M;
    anchor(atCap);
    fillHistory(requests);
    check(atCap,150);
}
