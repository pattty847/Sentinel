#include "chart/core/ChartViewController.hpp"
#include "chart/core/PublishedFrame.hpp"
#include <gtest/gtest.h>
#include <sstream>

namespace {
struct Environment final : chart::IChartEnvironment, chart::ITickOracle, chart::IHeatmapViewSink {
    chart::SurfaceFacts size{800, 400, 1};
    bool present = true, shown = true;
    bool visible() const override { return shown; }
    double mid = 100;
    int64_t live = 100000;
    chart::SpanLimits spanLimits{};
    std::function<void(const char*)> effect = [](const char*) {};
    bool attached() const override { return present; }
    chart::SurfaceFacts surface() const override { return size; }
    double tick = 1;
    double drawnTick() const override { return tick; }
    double priceScale() const override { return 1; }
    bool manualTick() const override { return true; }
    bool hasCurrentResolution() const override { return true; }
    bool priceScaleCurrent() const override { return true; }
    chart::SpanLimits limits() const override { return spanLimits; }
    int64_t liveAnchorMs() const override { return live; }
    int64_t liveOpenEndMs() const override { return live; }
    int64_t oldestAvailableMs() const override { return 10000; }
    double recentMidPrice() const override { return mid; }
    std::optional<heatmap::gpu::ViewWindow> restView() const override { return std::nullopt; }
    int64_t predictTickUnits(const heatmap::gpu::ViewWindow&) const override { return 1; }
    bool buildsTick(int64_t, const heatmap::gpu::ViewWindow&) const override { return true; }
    int64_t autoTickState() const override { return 1; }
    heatmap::AutoTickParams autoTickParams() const override { return {1, .1}; }
    bool setAutoPriceTick(std::optional<int64_t>) override { effect("autoTick"); return true; }
    void setView(const heatmap::gpu::ViewWindow&, bool) override { effect("sink"); }
};
struct CommandsTest : testing::Test {
    Environment env;
    chart::PublishedFrame published;
    chart::ChartViewController c{env, env, env, published};
    GridViewState& v = *c.viewPtr();
    chart::ViewCommands& cmd = c.commands();
    using Request = chart::ViewportRequest;
    std::ostringstream trace;
    std::string events;
    void SetUp() override {
        c.session().timeframeMs = 1000;
        c.session().lastTradeMs = 99999;
        v.setViewportSize(800, 400);
        v.setAutoPriceScale(false);
        v.setViewport(0, 100000, 50, 150);
        v.enableAutoScroll(false);
        v.setRasterAnchor(.25, .75);
        c.zoomGlide().setClock([] { return 0; });
        auto effect = [this](const char* name) { events += std::string(name) + ','; };
        QObject::connect(&cmd, &chart::ViewCommands::updateRequested, &c, [effect] { effect("update"); });
        QObject::connect(&cmd, &chart::ViewCommands::liveRenderTick, &c, [effect] { effect("live"); });
        QObject::connect(&cmd, &chart::ViewCommands::heatmapTickSizeChanged, &c, [effect] { effect("tick"); });
        QObject::connect(&cmd, &chart::ViewCommands::viewportChanged, &c, [effect] { effect("viewport"); });
        env.effect = effect;
        c.priceFitter().setRequestUpdate([effect] { effect("update"); });
        QObject::connect(&v, &GridViewState::viewportChanged, &c, [this, effect] { effect("viewport"); cmd.onViewportChanged(); });
        QObject::connect(&cmd, &chart::ViewCommands::autoPriceScaleChanged, &c, [effect] { effect("auto"); });
        QObject::connect(&v, &GridViewState::autoPriceScaleChanged, &cmd, &chart::ViewCommands::onAutoPriceScaleChanged);
        QObject::connect(&v, &GridViewState::autoPriceScaleChanged, &cmd, &chart::ViewCommands::clearAutoPriceTick);
        QObject::connect(&v, &GridViewState::autoScrollEnabledChanged, &c, [effect] { effect("follow"); });
        QObject::connect(&v, &GridViewState::panVisualOffsetChanged, &c, [effect] { effect("pan"); });
        QObject::connect(&v, &GridViewState::priceInteracted, &c, [this, effect] { effect("price"); c.priceCarry().priceInteracted(); });
        QObject::connect(&c.livePlacement(), &chart::LivePlacement::liveRenderTick, &c, [effect] { effect("live"); });
        QObject::connect(&c.livePlacement(), &chart::LivePlacement::updateRequested, &c, [effect] { effect("update"); });
        QObject::connect(&c.zoomGlide(), &chart::ZoomGlide::updateRequested, &c, [effect] { effect("glide-update"); });
        v.setPriceFit([this](qint64 start, qint64 end, double& lo, double& hi) { return c.priceFitter().autoPriceFit(start,end,lo,hi); });
        v.setPanShift([this](QPointF p, qint64& time, double& price) { return c.camera().panShift(p,time,price); });
    }
    void snapshot() { cmd.onHeatmapSnapshot(); c.priceFitter().refitAutoPrice(); }
    void live() {
        cmd.onHeatmapLive();
        cmd.refitAfterHeatmapLive();
    }
    // Fixed old-shell checkpoints: time/price bounds (hex floats), anchors, version,
    // auto/follow/placement/carry/gesture flags, drag offset, then ordered effects.
    void snap() {
        trace << v.getVisibleTimeStart() << ':' << v.getVisibleTimeEnd() << ':' << std::hexfloat
              << v.getMinPrice() << ':' << v.getMaxPrice() << ':' << v.rasterAnchor().fracX << ':' << v.rasterAnchor().fracY
              << ':' << v.getViewportVersion() << ':' << v.autoPriceScale() << v.isAutoScrollEnabled()
              << c.flags().priceKnown << c.flags().reseedPrice << c.flags().pristine << c.flags().selfViewport
              << bool(c.priceFitter().priceCarry()) << c.glide().gesture << v.isDragging()
              << ':' << v.getPanVisualOffset().x() << ':' << v.getPanVisualOffset().y() << ':' << events << '|';
        events.clear();
    }
    void pin(const char* expected) {
        EXPECT_EQ(trace.str(), expected);
    }
};
TEST_F(CommandsTest, SetViewport) {
    c.glide().gesture = true;
    c.flags().reseedPrice = true;
    c.priceFitter().priceCarry() = {2, .5};
    v.setAutoPriceScale(true); v.enableAutoScroll(true); events.clear();
    cmd.setViewport(1000, 101000, 60, 160); snap();
    cmd.setViewport(1000, 101000, 60, 160); snap();
    v.setMaxSpans(50000, 50); events.clear();
    cmd.setViewport(-10000, 190000, 10, 210); snap();
    cmd.setViewport(10, 5, 200, 100); snap(); // preserve the existing invalid-bound behavior
    pin(
        "1000:101000:0x1.ep+5:0x1.4p+7:0x1p-1:0x1p-1:3:001000000:0x0p+0:0x0p+0:auto,autoTick,update,follow,viewport,update,sink,update,sink,|"
        "1000:101000:0x1.ep+5:0x1.4p+7:0x1p-1:0x1p-1:3:001000000:0x0p+0:0x0p+0:update,sink,|"
        "65000:115000:0x1.ep+5:0x1.4p+7:0x1p-1:0x1p-1:5:001000000:0x0p+0:0x0p+0:viewport,update,sink,update,sink,|"
        "10:5:0x1.9p+7:0x1.9p+6:0x1p-1:0x1p-1:6:001000000:0x0p+0:0x0p+0:viewport,update,sink,update,sink,|"
    );
}
TEST_F(CommandsTest, RequestFlags) {
    for (int bits = 0; bits < 16; ++bits) {
        Request r; r.autoScale = bool(bits & 1); r.followLive = bool(bits & 2);
        if (bits & 4) { r.priceMin = 50; r.priceMax = 150; }
        if (bits & 8) { r.startMs = 0; r.endMs = 100000; }
        EXPECT_TRUE(cmd.applyViewportRequest(r).isEmpty()); snap();
    }
    pin(
        "0:100000:0x1.9p+5:0x1.2cp+7:0x1p-2:0x1.8p-1:2:000000000:0x0p+0:0x0p+0:sink,update,|"
        "0:100000:0x1.9p+5:0x1.2cp+7:0x1p-2:0x1.8p-1:2:101000000:0x0p+0:0x0p+0:auto,autoTick,update,sink,update,|"
        "8000:108000:0x1.9p+5:0x1.2cp+7:0x1p+0:0x1.8p-1:3:011000000:0x0p+0:0x0p+0:auto,autoTick,update,follow,viewport,update,sink,sink,live,update,|"
        "8000:108000:0x1.9p+5:0x1.2cp+7:0x1p+0:0x1.8p-1:3:111000000:0x0p+0:0x0p+0:auto,autoTick,update,sink,live,update,|"
        "8000:108000:0x1.9p+5:0x1.2cp+7:0x1p+0:0x1.8p-1:3:001000000:0x0p+0:0x0p+0:auto,autoTick,update,follow,sink,update,|"
        "8000:108000:0x1.9p+5:0x1.2cp+7:0x1p+0:0x1.8p-1:3:001000000:0x0p+0:0x0p+0:sink,update,|"
        "8000:108000:0x1.9p+5:0x1.2cp+7:0x1p+0:0x1.8p-1:3:001000000:0x0p+0:0x0p+0:sink,update,|"
        "8000:108000:0x1.9p+5:0x1.2cp+7:0x1p+0:0x1.8p-1:3:001000000:0x0p+0:0x0p+0:sink,update,|"
        "0:100000:0x1.9p+5:0x1.2cp+7:0x1p-1:0x1.8p-1:4:001000000:0x0p+0:0x0p+0:viewport,update,sink,sink,update,|"
        "0:100000:0x1.9p+5:0x1.2cp+7:0x1p-1:0x1.8p-1:4:101000000:0x0p+0:0x0p+0:auto,autoTick,update,sink,update,|"
        "0:100000:0x1.9p+5:0x1.2cp+7:0x1p-1:0x1.8p-1:4:001000000:0x0p+0:0x0p+0:auto,autoTick,update,sink,update,|"
        "0:100000:0x1.9p+5:0x1.2cp+7:0x1p-1:0x1.8p-1:4:101000000:0x0p+0:0x0p+0:auto,autoTick,update,sink,update,|"
        "0:100000:0x1.9p+5:0x1.2cp+7:0x1p-1:0x1.8p-1:4:001000000:0x0p+0:0x0p+0:auto,autoTick,update,sink,update,|"
        "0:100000:0x1.9p+5:0x1.2cp+7:0x1p-1:0x1.8p-1:4:001000000:0x0p+0:0x0p+0:sink,update,|"
        "0:100000:0x1.9p+5:0x1.2cp+7:0x1p-1:0x1.8p-1:4:001000000:0x0p+0:0x0p+0:sink,update,|"
        "0:100000:0x1.9p+5:0x1.2cp+7:0x1p-1:0x1.8p-1:4:001000000:0x0p+0:0x0p+0:sink,update,|"
    );
}
// Lock to mid and the auto price scale are exclusive through the request flags.
TEST_F(CommandsTest, LockMidRequestAndAutoScaleExcludeEachOther) {
    v.setAutoPriceScale(true);
    Request lockOn;
    lockOn.lockMid = true;
    EXPECT_TRUE(c.applyViewportRequest(lockOn).isEmpty());
    EXPECT_TRUE(c.midLock().enabled());
    EXPECT_FALSE(v.autoPriceScale());
    EXPECT_TRUE(c.snapshot().lockMid);
    Request autoOn;
    autoOn.autoScale = true;
    EXPECT_TRUE(c.applyViewportRequest(autoOn).isEmpty());
    EXPECT_TRUE(v.autoPriceScale());
    EXPECT_FALSE(c.midLock().enabled());
    EXPECT_FALSE(c.snapshot().lockMid);
    c.applyViewportRequest(lockOn);
    Request lockOff;
    lockOff.lockMid = false;
    c.applyViewportRequest(lockOff);
    EXPECT_FALSE(c.midLock().enabled());
    EXPECT_FALSE(v.autoPriceScale()) << "turning the lock off leaves the auto price scale off";
}

TEST_F(CommandsTest, RequestWindows) {
    Request r; r.startMs = 1000; EXPECT_TRUE(cmd.applyViewportRequest(r).isEmpty()); snap();
    r = {}; r.endMs = 95000; r.priceMin = 75; EXPECT_TRUE(cmd.applyViewportRequest(r).isEmpty()); snap();
    r = {}; r.priceMax = 200; r.autoScale = true; EXPECT_TRUE(cmd.applyViewportRequest(r).isEmpty()); snap();
    r = {}; r.followLive = true; EXPECT_TRUE(cmd.applyViewportRequest(r).isEmpty()); snap();
    env.live = 0; c.session().lastTradeMs = 0; EXPECT_TRUE(cmd.applyViewportRequest(r).isEmpty()); snap();
    env.mid = 0; r.autoScale = true; EXPECT_TRUE(cmd.applyViewportRequest(r).isEmpty()); snap();
    pin(
        "1000:100000:0x1.9p+5:0x1.2cp+7:0x1p-1:0x1.8p-1:3:000000000:0x0p+0:0x0p+0:viewport,update,sink,sink,update,|"
        "1000:95000:0x1.2cp+6:0x1.2cp+7:0x1p-1:0x1p-1:4:000000000:0x0p+0:0x0p+0:viewport,update,sink,sink,update,|"
        "1000:95000:0x1.ep+5:0x1.18p+7:0x1p-1:0x1p-1:5:101000000:0x0p+0:0x0p+0:auto,autoTick,update,viewport,update,sink,sink,update,|"
        "13520:107520:0x1.ep+5:0x1.18p+7:0x1p+0:0x1p-1:6:111000000:0x0p+0:0x0p+0:follow,autoTick,update,viewport,update,sink,sink,live,update,|"
        "13520:107520:0x1.ep+5:0x1.18p+7:0x1p+0:0x1p-1:6:111000000:0x0p+0:0x0p+0:autoTick,update,sink,live,update,|"
        "13520:107520:0x1.ep+5:0x1.18p+7:0x1p+0:0x1p-1:6:111000000:0x0p+0:0x0p+0:autoTick,update,sink,live,update,|"
    );
}
TEST_F(CommandsTest, RequestFits) {
    for (const char* fit : {"time", "price", "both", "default", "unknown"}) {
        Request r; r.fit = fit; EXPECT_TRUE(cmd.applyViewportRequest(r).isEmpty()); snap();
    }
    env.live = 0; c.session().lastTradeMs = 0; Request r; r.fit = "time";
    EXPECT_EQ(cmd.applyViewportRequest(r), "fit_unavailable"); snap();
    pin(
        "9999:107826:0x1.9p+5:0x1.2cp+7:0x1p+0:0x1.8p-1:3:000000000:0x0p+0:0x0p+0:viewport,update,sink,sink,update,|"
        "9999:107826:0x1.9p+5:0x1.2cp+7:0x1p+0:0x1p-1:3:101000000:0x0p+0:0x0p+0:auto,autoTick,update,sink,update,|"
        "9999:107826:0x1.9p+5:0x1.2cp+7:0x1p+0:0x1p-1:3:101000000:0x0p+0:0x0p+0:autoTick,update,sink,update,|"
        "8000:108000:0x1.9p+5:0x1.2cp+7:0x1p+0:0x1p-1:4:111010000:0x0p+0:0x0p+0:follow,autoTick,update,viewport,update,sink,sink,live,update,|"
        "9999:107826:0x1.9p+5:0x1.2cp+7:0x1p+0:0x1p-1:5:111000000:0x0p+0:0x0p+0:autoTick,update,viewport,update,sink,sink,update,|"
        "9999:107826:0x1.9p+5:0x1.2cp+7:0x1p+0:0x1p-1:5:111000000:0x0p+0:0x0p+0:|"
    );
}
TEST_F(CommandsTest, FitView) {
    EXPECT_FALSE(cmd.fitView(false,false)); snap();
    EXPECT_TRUE(cmd.fitView(true,false)); snap();
    EXPECT_TRUE(cmd.fitView(false,true)); snap();
    EXPECT_TRUE(cmd.fitView(true,true)); snap();
    env.live = 0; c.session().lastTradeMs = 0; EXPECT_FALSE(cmd.fitView(true,true)); snap();
    env.live = 100000; c.session().lastTradeMs = 99999; env.mid = 0; EXPECT_FALSE(cmd.fitView(true,true)); snap();
    v.handlePanStart({0,0}); EXPECT_FALSE(cmd.fitView(false,true)); snap();
    pin(
        "0:100000:0x1.9p+5:0x1.2cp+7:0x1p-2:0x1.8p-1:2:000000000:0x0p+0:0x0p+0:|"
        "9999:107826:0x1.9p+5:0x1.2cp+7:0x1p+0:0x1.8p-1:3:000000000:0x0p+0:0x0p+0:viewport,update,sink,sink,update,|"
        "9999:107826:0x1.9p+5:0x1.2cp+7:0x1p+0:0x1p-1:3:101000000:0x0p+0:0x0p+0:auto,autoTick,update,sink,update,|"
        "9999:107826:0x1.9p+5:0x1.2cp+7:0x1p+0:0x1p-1:3:101000000:0x0p+0:0x0p+0:autoTick,update,sink,update,|"
        "9999:107826:0x1.9p+5:0x1.2cp+7:0x1p+0:0x1p-1:3:101000000:0x0p+0:0x0p+0:|"
        "9999:107826:0x1.9p+5:0x1.2cp+7:0x1p+0:0x1p-1:3:101000000:0x0p+0:0x0p+0:|"
        "9999:107826:0x1.9p+5:0x1.2cp+7:0x1p+0:0x1p-1:3:101000001:0x0p+0:0x0p+0:|"
    );
}
TEST_F(CommandsTest, ResetView) {
    env.live = 0; c.session().lastTradeMs = 0; EXPECT_FALSE(cmd.resetView()); snap();
    env.live = 100000; c.session().lastTradeMs = 99999; EXPECT_TRUE(cmd.resetView()); snap();
    v.setMaxSpans(40000, 0); events.clear(); EXPECT_TRUE(cmd.resetView()); snap();
    env.mid = 0; EXPECT_TRUE(cmd.resetView()); snap();
    v.handlePanStart({0,0}); EXPECT_FALSE(cmd.resetView()); snap();
    pin(
        "0:100000:0x1.9p+5:0x1.2cp+7:0x1p-2:0x1.8p-1:2:000000000:0x0p+0:0x0p+0:|"
        "8000:108000:0x1.9p+5:0x1.2cp+7:0x1p+0:0x1p-1:3:111010000:0x0p+0:0x0p+0:auto,follow,autoTick,update,viewport,update,sink,sink,live,update,|"
        "63200:103200:0x1.9p+5:0x1.2cp+7:0x1p+0:0x1p-1:5:111010000:0x0p+0:0x0p+0:autoTick,update,viewport,update,sink,sink,live,update,|"
        "63200:103200:0x1.9p+5:0x1.2cp+7:0x1p+0:0x1p-1:5:111010000:0x0p+0:0x0p+0:autoTick,update,sink,live,update,|"
        "63200:103200:0x1.9p+5:0x1.2cp+7:0x1p+0:0x1p-1:5:111010001:0x0p+0:0x0p+0:|"
    );
}
TEST_F(CommandsTest, AutoPriceScale) {
    cmd.setAutoPriceScale(true); snap(); cmd.setAutoPriceScale(false); snap();
    env.mid = 0; cmd.setAutoPriceScale(true); snap();
    pin(
        "0:100000:0x1.9p+5:0x1.2cp+7:0x1p-2:0x1p-1:2:101000000:0x0p+0:0x0p+0:auto,autoTick,update,sink,update,|"
        "0:100000:0x1.9p+5:0x1.2cp+7:0x1p-2:0x1p-1:2:001000000:0x0p+0:0x0p+0:auto,autoTick,update,|"
        "0:100000:0x1.9p+5:0x1.2cp+7:0x1p-2:0x1p-1:2:101000000:0x0p+0:0x0p+0:auto,|"
    );
}
// Reset zoom only drops a pending drag offset: the camera does not change, so it
// publishes no camera revision and no viewportChanged; the offset signal only when
// there was an offset.
TEST_F(CommandsTest, ResetZoomPublishesOnlyTheDroppedOffset) {
    int viewports = 0, pans = 0;
    QObject::connect(&v, &GridViewState::viewportChanged, &c, [&] { ++viewports; });
    QObject::connect(&v, &GridViewState::panVisualOffsetChanged, &c, [&] { ++pans; });
    const auto revision = v.getViewportVersion();
    cmd.resetZoom();
    EXPECT_EQ(viewports, 0);
    EXPECT_EQ(pans, 0);
    EXPECT_EQ(v.getViewportVersion(), revision);
    v.handlePanStart(QPointF(100, 100));
    v.handlePanMove(QPointF(120, 110));
    pans = 0;
    cmd.resetZoom();
    EXPECT_EQ(viewports, 0);
    EXPECT_EQ(pans, 1);
    EXPECT_EQ(v.getPanVisualOffset(), QPointF());
    EXPECT_EQ(v.getViewportVersion(), revision);
}
TEST_F(CommandsTest, PanDirections) {
    cmd.panLeft(); snap(); cmd.panRight(); snap(); cmd.panUp(); snap(); cmd.panDown(); snap();
    v.setAutoPriceScale(true); events.clear(); cmd.panUp(); snap(); cmd.panDown(); snap();
    cmd.resetZoom(); snap(); pin(
        "-10000:90000:0x1.9p+5:0x1.2cp+7:0x1p-2:0x1.8p-1:3:000000000:0x0p+0:0x0p+0:viewport,update,sink,update,|"
        "0:100000:0x1.9p+5:0x1.2cp+7:0x1p-2:0x1.8p-1:4:000000000:0x0p+0:0x0p+0:viewport,update,sink,update,|"
        "0:100000:0x1.ep+5:0x1.4p+7:0x1p-2:0x1.8p-1:5:000000000:0x0p+0:0x0p+0:viewport,update,sink,price,update,|"
        "0:100000:0x1.9p+5:0x1.2cp+7:0x1p-2:0x1.8p-1:6:000000000:0x0p+0:0x0p+0:viewport,update,sink,price,update,|"
        "0:100000:0x1.9p+5:0x1.2cp+7:0x1p-2:0x1.8p-1:6:100000000:0x0p+0:0x0p+0:update,|"
        "0:100000:0x1.9p+5:0x1.2cp+7:0x1p-2:0x1.8p-1:6:100000000:0x0p+0:0x0p+0:update,|"
        "0:100000:0x1.9p+5:0x1.2cp+7:0x1p-2:0x1.8p-1:6:100000000:0x0p+0:0x0p+0:update,|"
    );
}
TEST_F(CommandsTest, PanGesture) {
    v.enableAutoScroll(true); events.clear();
    env.shown = false; cmd.beginPanAt(0,0); cmd.updatePanAt(20,10); snap();
    env.shown = true; cmd.beginPanAt(100,100); snap(); cmd.updatePanAt(120,110); snap(); cmd.endPanAt(); snap();
    cmd.endPanAt(); snap();
    env.size.dpr = 2; v.setAutoPriceScale(true); events.clear();
    cmd.beginPanAt(0,0); cmd.updatePanAt(2.4,3.6); cmd.endPanAt(); snap();
    pin(
        "0:100000:0x1.9p+5:0x1.2cp+7:0x1p+0:0x1.8p-1:2:010000000:0x0p+0:0x0p+0:|"
        "0:100000:0x1.9p+5:0x1.2cp+7:0x1p+0:0x1.8p-1:2:000000001:0x0p+0:0x0p+0:follow,update,|"
        "0:100000:0x1.9p+5:0x1.2cp+7:0x1p+0:0x1.8p-1:2:000000001:0x1.4p+4:0x1.4p+3:pan,update,|"
        "-2500:97500:0x1.a4p+5:0x1.31p+7:0x1p+0:0x1.8p-1:3:000000000:0x1.4p+4:0x1.4p+3:viewport,update,sink,price,update,|"
        "-2500:97500:0x1.a4p+5:0x1.31p+7:0x1p+0:0x1.8p-1:3:000000000:0x1.4p+4:0x1.4p+3:update,|"
        "-2813:97187:0x1.a4p+5:0x1.31p+7:0x1p+0:0x1.8p-1:4:100000000:0x1.3333333333333p+1:0x0p+0:update,pan,autoTick,update,update,autoTick,update,viewport,update,sink,update,|"
    );
}
TEST_F(CommandsTest, HeatmapSnapshot) {
    c.flags().priceKnown = false; snapshot(); snap();
    snapshot(); snap();
    c.flags().reseedPrice = true; env.mid = 120; snapshot(); snap();
    env.mid = 0; snapshot(); snap(); pin(
        "0:100000:0x1.8666666666666p+5:0x1.2e66666666666p+7:0x1p-2:0x1p-1:3:001000000:0x0p+0:0x0p+0:viewport,update,sink,sink,update,update,|"
        "0:100000:0x1.8666666666666p+5:0x1.2e66666666666p+7:0x1p-2:0x1p-1:3:001000000:0x0p+0:0x0p+0:update,|"
        "0:100000:0x1.1333333333333p+6:0x1.5666666666666p+7:0x1p-2:0x1p-1:4:001000000:0x0p+0:0x0p+0:viewport,update,sink,sink,update,update,|"
        "0:100000:0x1.1333333333333p+6:0x1.5666666666666p+7:0x1p-2:0x1p-1:4:001000000:0x0p+0:0x0p+0:update,|"
    );
}
TEST_F(CommandsTest, HeatmapLive) {
    live(); snap();
    v.enableAutoScroll(true); events.clear(); live(); snap();
    env.live = 150000; c.session().lastTradeMs = 149999; v.setAutoPriceScale(true); events.clear(); live(); snap();
    v.handlePanStart({0,0}); live(); snap();
    pin(
        "0:100000:0x1.9p+5:0x1.2cp+7:0x1p-2:0x1.8p-1:2:000000000:0x0p+0:0x0p+0:live,update,|"
        "8000:108000:0x1.9p+5:0x1.2cp+7:0x1p+0:0x1.8p-1:3:010000000:0x0p+0:0x0p+0:viewport,update,sink,live,live,update,|"
        "58000:158000:0x1.9p+5:0x1.2cp+7:0x1p+0:0x1.8p-1:4:110000000:0x0p+0:0x0p+0:autoTick,update,viewport,update,sink,live,live,update,|"
        "58000:158000:0x1.9p+5:0x1.2cp+7:0x1p+0:0x1.8p-1:4:110000001:0x0p+0:0x0p+0:live,update,autoTick,update,|");
}
TEST_F(CommandsTest, HeatmapTick) {
    env.spanLimits = {1000, 50000, 2.5}; cmd.onHeatmapTick(); snap();
    v.setAutoPriceScale(true); events.clear(); env.mid = 120; cmd.onHeatmapTick(); snap();
    c.flags().limitsDeferred = true; env.spanLimits = {1000, 25000, 2.5}; cmd.onHeatmapTick(); snap(); pin(
        "0:100000:0x1.9p+5:0x1.2cp+7:0x1p-2:0x1.8p-1:2:000000000:0x0p+0:0x0p+0:sink,tick,viewport,update,|"
        "0:100000:0x1.9p+5:0x1.2cp+7:0x1p-2:0x1.8p-1:2:100000000:0x0p+0:0x0p+0:sink,tick,viewport,update,|"
        "0:100000:0x1.9p+5:0x1.2cp+7:0x1p-2:0x1.8p-1:2:100000000:0x0p+0:0x0p+0:sink,tick,viewport,update,|"
    );
}
struct FixedCandles final : chart::ICandleSource {
    double lo = 120, hi = 130;
    void visibleBars(const QString&, int64_t tf, int64_t start, int64_t end,
                     std::vector<chart::CandleBar>& out) const override {
        out.clear();
        for (int64_t t = start; t < end; t += tf) {
            chart::CandleBar bar;
            bar.timeStartMs = t, bar.timeEndMs = t + tf, bar.low = lo, bar.high = hi, bar.open = lo, bar.close = hi;
            out.push_back(bar);
        }
    }
    int64_t oldestTimeMs(const QString&, int64_t) const override { return 0; }
};
// A tick or Auto/Manual change keeps the stored price bounds and the limits (limits are
// the chart's, whatever the layer reports with the tick). With the auto price scale on,
// only a price outside the view refits; with it off, nothing refits.
TEST_F(CommandsTest, ATickChangeKeepsBoundsAndLimitsAndRefitsOnlyAPriceOutsideUnderAutoScale) {
    FixedCandles candles;
    c.priceFitter().setCandleSource(&candles);
    c.session().bookMid = 100;
    env.spanLimits = {1000, 50000, 2.5};
    c.applyGpuLimits();
    const double minSpan = v.minPriceSpan(), maxSpan = v.maxPriceSpan();
    EXPECT_DOUBLE_EQ(minSpan, 10);
    EXPECT_DOUBLE_EQ(maxSpan, 256);
    auto bounds = [&] { return std::pair{v.getMinPrice(), v.getMaxPrice()}; };
    const auto before = bounds();
    env.spanLimits = {1000, 25000, 25}; // what a tick-derived limit used to change
    cmd.onHeatmapTick();
    EXPECT_EQ(bounds(), before);
    EXPECT_EQ(v.minPriceSpan(), minSpan);
    EXPECT_EQ(v.maxPriceSpan(), maxSpan);
    v.setAutoPriceScale(true);
    cmd.onHeatmapTick();
    EXPECT_EQ(bounds(), before) << "the candles are inside: no refit";
    candles.lo = 400, candles.hi = 410;
    cmd.onHeatmapTick();
    EXPECT_LE(v.getMinPrice(), 400) << "outside under the auto price scale: refit";
    EXPECT_GE(v.getMaxPrice(), 410);
    const auto refit = bounds();
    v.setAutoPriceScale(false);
    candles.lo = 600, candles.hi = 610;
    cmd.onHeatmapTick();
    EXPECT_EQ(bounds(), refit) << "auto price scale off: nothing refits";
}

// The zero floor: a price window never extends below zero; it moves up by the overshoot,
// its span kept, on every route. A pan stops at zero like a limit, and its release keeps
// exactly the dragged picture and its rest class; explicit bounds and a fit move up.
TEST_F(CommandsTest, ThePriceWindowNeverExtendsBelowZero) {
    // A pan (whole 4 px rows of $1: price $100 over 400 px).
    const auto whole = c.camera().restCameraNow(false);
    ASSERT_FALSE(whole.free);
    cmd.beginPanAt(400, 300);
    cmd.updatePanAt(400, 300 - 1000); // far below zero
    const auto dragged = c.camera().rasterCameraNow(true);
    EXPECT_GE(dragged.drawnMinPrice, -1e-9) << "the drag stops at zero";
    EXPECT_LT(dragged.drawnMinPrice, 0.25 + 1e-9) << "within a device pixel of it";
    cmd.endPanAt();
    EXPECT_GE(v.getMinPrice(), 0.0);
    EXPECT_NEAR(v.getMaxPrice() - v.getMinPrice(), 100, 1e-9) << "the span kept";
    const auto released = c.camera().restCameraNow(false);
    EXPECT_FALSE(released.free) << "the rest class kept";
    EXPECT_NEAR(released.yDev(50), dragged.yDev(50), 1e-6) << "no release jump";
    // Explicit bounds below zero move up, span kept; a whole-row span stays whole.
    Request below;
    below.priceMin = -60, below.priceMax = 40;
    ASSERT_TRUE(cmd.applyViewportRequest(below).isEmpty());
    EXPECT_DOUBLE_EQ(v.getMinPrice(), 0);
    EXPECT_DOUBLE_EQ(v.getMaxPrice(), 100);
    EXPECT_FALSE(c.camera().restCameraNow(false).free);
    // The same in a tiny symbol's price units.
    below.priceMin = -0.00001, below.priceMax = 0.00003;
    ASSERT_TRUE(cmd.applyViewportRequest(below).isEmpty());
    EXPECT_DOUBLE_EQ(v.getMinPrice(), 0);
    EXPECT_NEAR(v.getMaxPrice(), 0.00004, 1e-18);
    // A fit whose margin reaches below zero moves up.
    FixedCandles candles;
    candles.lo = 1, candles.hi = 100;
    c.priceFitter().setCandleSource(&candles);
    Request fit;
    fit.fit = "price";
    ASSERT_TRUE(cmd.applyViewportRequest(fit).isEmpty());
    EXPECT_DOUBLE_EQ(v.getMinPrice(), 0);
    EXPECT_GE(v.getMaxPrice(), 100 + 99 * chart::PriceFitter::kFitPriceMargin);
    c.priceFitter().setCandleSource(nullptr);
}

// A new price limit never moves a resting view (the reviewer's case: auto price scale off,
// $1 rows of one pixel over [0, 400] on 400 px; the book mid crosses $128 so the limit
// halves from 512 to 256). It only bounds zoom-outs: the wider view stays, zooms in freely,
// and a zoom-out on it does nothing.
TEST_F(CommandsTest, ANewPriceLimitNeverMovesTheRestingView) {
    c.flags().markPriceKnown();
    v.setViewport(0, 100000, 0, 400);
    c.livePlacement().setLiveBookTop(128.00, 128.02);
    ASSERT_DOUBLE_EQ(v.maxPriceSpan(), 512);
    const auto rest = c.camera().restCameraNow(false);
    const uint64_t version = v.getViewportVersion();
    c.livePlacement().setLiveBookTop(127.99, 128.01);
    ASSERT_DOUBLE_EQ(v.maxPriceSpan(), 256);
    EXPECT_EQ(v.getViewportVersion(), version) << "no viewport change";
    EXPECT_DOUBLE_EQ(v.getMinPrice(), 0);
    EXPECT_DOUBLE_EQ(v.getMaxPrice(), 400);
    EXPECT_EQ(c.camera().restCameraNow(false).free, rest.free) << "the rest class kept";
    Request wider;
    wider.priceMin = 0, wider.priceMax = 600;
    ASSERT_TRUE(cmd.applyViewportRequest(wider).isEmpty());
    EXPECT_DOUBLE_EQ(v.getMaxPrice() - v.getMinPrice(), 400) << "a zoom-out on a wider view does nothing";
    Request narrower;
    narrower.priceMin = 100, narrower.priceMax = 400;
    ASSERT_TRUE(cmd.applyViewportRequest(narrower).isEmpty());
    EXPECT_DOUBLE_EQ(v.getMaxPrice() - v.getMinPrice(), 300) << "zooms in freely";
    Request out;
    out.priceMin = 0, out.priceMax = 1000;
    ASSERT_TRUE(cmd.applyViewportRequest(out).isEmpty());
    EXPECT_DOUBLE_EQ(v.getMaxPrice() - v.getMinPrice(), 300) << "no zoom-out past the limit from inside it either";
}

// A completed fit is committed as fitted, never cropped by the maximum span (the reviewer's
// case: reference $100, limit 256, candles 100..400, $1 rows on 400 px: the whole-row fit
// [50, 450] used to be cut to [122, 378]).
TEST_F(CommandsTest, ACommittedFitIsNeverCroppedByTheLimit) {
    FixedCandles candles;
    candles.lo = 100, candles.hi = 400;
    c.priceFitter().setCandleSource(&candles);
    c.flags().markPriceKnown();
    c.session().bookMid = 100;
    c.applyGpuLimits();
    ASSERT_DOUBLE_EQ(v.maxPriceSpan(), 256);
    Request fit;
    fit.fit = "price";
    ASSERT_TRUE(cmd.applyViewportRequest(fit).isEmpty());
    EXPECT_DOUBLE_EQ(v.getMinPrice(), 50) << "the committed viewport";
    EXPECT_DOUBLE_EQ(v.getMaxPrice(), 450);
    EXPECT_FALSE(c.camera().restCameraNow(false).free) << "whole rows intact";
    c.priceFitter().setCandleSource(nullptr);
}

// A drag stops at zero from the scale the commit uses (the reviewer's case: H 400, $0.01,
// [100000, 100000.039999992] resting on 100 px rows): no negative drawn window, no jump.
TEST_F(CommandsTest, AZeroFloorDragStopsExactlyAtTheCommitsScale) {
    env.tick = 0.01;
    v.setViewport(0, 100000, 100000, 100000.039999992);
    const auto rest = c.camera().restCameraNow(false);
    ASSERT_FALSE(rest.free);
    ASSERT_EQ(rest.rowPx, 100);
    cmd.beginPanAt(400, 300);
    cmd.updatePanAt(400, 300 - 2e9); // far past zero
    const auto dragged = c.camera().rasterCameraNow(true);
    EXPECT_GE(dragged.drawnMinPrice, 0.0);
    EXPECT_LT(dragged.drawnMinPrice, 0.0001 + 1e-9) << "within a device pixel of zero";
    cmd.endPanAt();
    EXPECT_GE(v.getMinPrice(), 0.0);
    const auto released = c.camera().restCameraNow(false);
    EXPECT_NEAR(released.yDev(0.02), dragged.yDev(0.02), 1e-6) << "no release jump";
    EXPECT_EQ(released.free, rest.free);
}

TEST_F(CommandsTest, HeatmapLimits) {
    env.spanLimits = {1000, 50000, 2.5}; cmd.onHeatmapLimits(); snap();
    c.priceFitter().priceCarry() = {.5, 1}; c.flags().reseedPrice = true;
    cmd.onHeatmapLimits(); snap(); v.setAutoPriceScale(true); events.clear(); env.mid = 120;
    cmd.onHeatmapLimits(); snap(); pin(
        "25000:75000:0x1.9p+5:0x1.2cp+7:0x1p-2:0x1.8p-1:3:000000000:0x0p+0:0x0p+0:viewport,update,sink,|"
        "25000:75000:0x1.9p+5:0x1.2cp+7:0x1p-2:0x1.8p-1:3:000100100:0x0p+0:0x0p+0:|"
        "25000:75000:0x1.9p+5:0x1.2cp+7:0x1p-2:0x1.8p-1:3:100100000:0x0p+0:0x0p+0:autoTick,update,|"
    );
}
}

TEST(ProductComparison, MatchesAllocatingUtf8ForEveryScalarAndMalformedInputs) {
    auto check = [](const std::string& bytes) {
        const QString decoded = QString::fromStdString(bytes);
        const QString latin = QString::fromLatin1(bytes.data(), qsizetype(bytes.size()));
        for (const QString& symbol : {decoded, decoded + QChar('!'), latin, QString(), QString(QChar(0xd800))}) {
            ASSERT_EQ(chart::LivePlacement::matchesUtf8Product(symbol, bytes), decoded == symbol)
                << "input=" << QByteArray(bytes.data(), qsizetype(bytes.size())).toHex().toStdString();
        }
    };
    check({});
    for (int a = 0; a < 256; ++a) {
        check(std::string(1, char(a)));
        for (int b = 0; b < 256; ++b) check(std::string{char(a), char(b)});
    }
    for (char32_t scalar = 0; scalar <= 0x10ffff; ++scalar) {
        if (scalar >= 0xd800 && scalar <= 0xdfff) continue;
        check(QString::fromUcs4(&scalar, 1).toStdString());
    }
    const std::string bom = "\xef\xbb\xbf";
    for (const std::string& bytes : {bom, bom + bom, bom + "BTC-USD", std::string("A\0B", 3),
                                    std::string("\xed\xa0\x80"), std::string("\xf0\x9f\x98"),
                                    std::string("\xf4\x90\x80\x80"), std::string("\xf0\x80\x80\x80")}) check(bytes);
    uint32_t seed = 17;
    for (int n = 0; n < 4096; ++n) {
        std::string bytes;
        for (int j = 0; j < 32; ++j) { seed = seed * 1664525u + 1013904223u; bytes += char(seed >> 24); }
        check(bytes); check(bom + bytes);
    }
}
