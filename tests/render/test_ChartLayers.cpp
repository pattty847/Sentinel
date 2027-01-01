#include "../support/FixedDisplayTime.hpp"
#include "models/DisplayTime.hpp"
#include "../support/TestPaths.hpp"
#include <QTimeZone>
#include <QGuiApplication>
#include "chart/layers/ChartLayers.hpp"
#include "chart/shell/LayerVisibility.hpp"
#include "models/PriceAxisModel.hpp"
#include "render/AxisTextService.hpp"
#include "drawing/CandleMagnet.hpp"
#include "drawing/DrawingStudies.hpp"
#include "drawing/Ruler.hpp"
#include "chart/shell/CandleBufferSource.hpp"
#include "chart/layers/CvdLayer.hpp"
#include "chart/layers/PaneFurniture.hpp"
#include "chart/layers/RsiLayer.hpp"
#include "chart/layers/FlowFooterLayer.hpp"
#include "chart/core/PublishedFrame.hpp"
#include "render/ChartPaneItem.hpp"
#include "themes/ThemePalette.hpp"
#include "render/heatmap/HeatmapGpuLayer.hpp"
#include <gtest/gtest.h>
#include "render/FrameContextBuilder.hpp"
#include <memory>
#include <string>
#include <tuple>
#include <vector>
#include <set>
#include <map>
#include "heatmap/HeatmapResolution.hpp"
#include <chrono>
#include <cstdio>
#include "render/ChartRaster.hpp"

#include "chart/core/ChartFrame.hpp"
#include "render/TradeBubbleNode.hpp"
#include <algorithm>
#include <cmath>
#include <limits>
#include <QSGGeometryNode>
#include <QSGSimpleRectNode>
#include <QSGOpacityNode>
#include "render/ChartTextRenderer.hpp"
#include "chart/core/ChartViewController.hpp"
#include "heatmap/HeatmapChartSettings.hpp"
#include "models/ChartInstrument.hpp"
#include "models/PriceUnits.hpp"
#include <QHoverEvent>
#include <QMouseEvent>
#include <QNativeGestureEvent>
#include <QWheelEvent>
#include <QQuickItem>
#include <QQuickWindow>

namespace {
using Calls = std::vector<std::string>;
struct Layer : chart::IChartLayer {
    std::string id;
    Calls& calls;
    Layer(std::string id, Calls& calls) : id(std::move(id)), calls(calls) {}
    std::string_view name() const override { return id; }
    void onRootRebuilt() override { calls.push_back("root:" + id); }
    void sync(const chart::ChartFrame&) override { calls.push_back("sync:" + id); }
    void updateNodes(const chart::ChartFrame&, chart::LayerNodeContext&) override { calls.push_back(id); }
    void afterRendering() override { calls.push_back("after:" + id); }
};
void update(chart::LayerRegistry& registry) {
    chart::ChartFrame frame;
    ChartTextRenderer text;
    ChartTextAtlas atlas;
    registry.updateNodes(frame, {nullptr, nullptr, text, atlas, false});
}
TEST(LayerRegistry, DispatchPreservesRegistrationOrder) {
    Calls calls;
    Layer a("a", calls), b("b", calls);
    chart::LayerRegistry registry;
    registry.add(b); registry.add(a);
    chart::ChartFrame frame;
    registry.sync(frame);
    update(registry);
    registry.afterRendering();
    EXPECT_EQ(calls, (Calls{"sync:b", "sync:a", "b", "a", "after:b", "after:a"}));
}
struct RegistryScene {
    std::unique_ptr<QSGNode> fields, profiles, foreground;
    explicit RegistryScene(chart::LayerRegistry& registry)
        : fields(registry.createRoot(nullptr)),
          profiles(registry.createOutputRoot(chart::LayerPlane::Profiles)),
          foreground(registry.createOutputRoot(chart::LayerPlane::Foreground)) {}
};
TEST(ChartLayerSet, RegistersHeatmapFootprintCellsProfilesLadderText) {
    chart::ChartLayers layers;
    ASSERT_TRUE(layers.registry.precedes("heatmap", "text"));
    EXPECT_TRUE(layers.registry.precedes("profiles", "ladder"));
    // The price line: above the fields and candles (foreground plane), below the ladder badges and every label.
    EXPECT_TRUE(layers.registry.precedes("drawings", "priceLine"));
    EXPECT_TRUE(layers.registry.precedes("priceLine", "ladder"));
    EXPECT_TRUE(layers.registry.precedes("priceLine", "text"));
    EXPECT_TRUE(layers.registry.precedes("ladder", "text"));
    EXPECT_FALSE(layers.registry.precedes("ladder", "profiles"));
    // Drawing labels and the live badge sit above the axis text. The crosshair draws last.
    EXPECT_TRUE(layers.registry.precedes("text", "drawingReadouts"));
    EXPECT_TRUE(layers.registry.precedes("drawingReadouts", "lastPriceLabel"));
    EXPECT_TRUE(layers.registry.precedes("lastPriceLabel", "crosshair"));
    EXPECT_TRUE(layers.registry.precedes("text", "crosshair"));
    layers.heatmap.initialize();
    RegistryScene scene(layers.registry);
    EXPECT_EQ(scene.fields->childCount(), 2);
    EXPECT_EQ(scene.profiles->firstChild()->childCount(), 0) << "the market profile container is lazy: none while it is off";
    EXPECT_EQ(scene.foreground->firstChild()->childCount(), 3) << "the price line is lazy: no node before a price";
    EXPECT_EQ(scene.foreground->firstChild()->lastChild(), layers.crosshair.mesh()->parent()->parent())
        << "the crosshair's container is last: drawn over the text";
    EXPECT_EQ(scene.foreground->firstChild()->firstChild()->type(), QSGNode::OpacityNodeType);
    EXPECT_EQ(layers.priceLine.mesh(), nullptr);
    EXPECT_EQ(scene.fields->firstChild()->type(), QSGNode::OpacityNodeType);
    EXPECT_EQ(scene.fields->firstChild()->childCount(), 0) << "the heatmap tile is lazy: none before an admitted frame";
}
} // namespace

TEST(DrawingLayer, GestureShapesAreStoredInMarketSpaceAndReprojected) {
    chart::DrawingLayer layer;
    auto& box = layer.mailbox;
    box.select("BTC-USD");
    chart::ChartFrame frame;
    frame.context.itemBounds = {0,0,800,600};
    auto& map = frame.context.mapping;
    map.valid = true;
    map.drawRect = frame.context.itemBounds;
    map.srcRect = {0,0,80,60};
    map.tickSize = 2;
    map.appendMs = 60000;
    map.dataStartMs = 1.7e12;
    map.dataMaxPrice = 100000;
    ChartTextRenderer text;
    ChartTextAtlas atlas;
    chart::LayerNodeContext context{nullptr, nullptr, text, atlas, false};
    EXPECT_EQ(layer.createContainer(),nullptr);
    layer.updateNodes(frame,context);
    auto draw = [&](sketch::Path path) {
        box.pressCamera = box.camera;
        for (auto pt : path) box.preview.push_back({pt,0});
        box.finishStroke();
        box.accept();
    };
    draw({{100,100},{400,100},{400,300},{100,300}});
    ASSERT_EQ(box.active->size(),1u);
    const auto& fib = box.active->front();
    ASSERT_EQ(fib.tool,chart::DrawingTool::Retracement);
    ASSERT_EQ(fib.segments.size(),14u);
    EXPECT_EQ(fib.segments.front(),QPointF(1.7e12+600000,99940));
    std::unique_ptr<QSGNode> node(layer.createContainer());
    ASSERT_TRUE(node);
    layer.updateNodes(frame,context);
    auto* geom = static_cast<QSGGeometryNode*>(node.get())->geometry();
    auto* v = geom->vertexDataAsColoredPoint2D();
    EXPECT_FLOAT_EQ(v->x,100);
    EXPECT_FLOAT_EQ(v->y,299);
    map.dataStartMs += 120000;
    map.appendMs *= 2;
    map.dataMaxPrice += 10;
    layer.updateNodes(frame,context);
    EXPECT_EQ(geom->vertexDataAsColoredPoint2D(),v);
    EXPECT_FLOAT_EQ(v->x,40);
    EXPECT_FLOAT_EQ(v->y,349);
    map.dataStartMs += 1200000;
    layer.updateNodes(frame,context);
    EXPECT_FLOAT_EQ(v->x,0);
    EXPECT_FLOAT_EQ(v[2].x,90);
    map.dataStartMs -= 1200000;
    box.select("ETH-USD");
    layer.updateNodes(frame,context);
    EXPECT_FLOAT_EQ(v->x,0);
    EXPECT_FALSE(box.undo());
    box.select("BTC-USD");
    layer.updateNodes(frame,context);
    EXPECT_FLOAT_EQ(v->x,40);
    EXPECT_TRUE(box.undo());
    draw({{100,100},{350,300}});
    draw({{100,100},{400,100},{400,300},{100,300},{100,100}});
    sketch::Path oval;
    for (int i=0; i<=80; ++i) oval.push_back({300+80*std::cos(i*.07854),240+60*std::sin(i*.07854)});
    draw(oval);
    ASSERT_EQ(box.active->size(),3u);
    EXPECT_EQ(box.active->at(0).tool,chart::DrawingTool::Line);
    EXPECT_EQ(box.active->at(1).tool,chart::DrawingTool::Box);
    EXPECT_EQ(box.active->at(2).tool,chart::DrawingTool::Ellipse);
}

namespace {
struct DrawingDraft : testing::Test {
    chart::DrawingMailbox box;
    void SetUp() override {
        box.select("BTC");
        resetCamera();
    }
    void resetCamera() {
        auto& map=box.camera;
        map.valid=true;
        map.drawRect={0,0,800,600};
        map.srcRect={0,0,80,60};
        map.tickSize=2;
        map.appendMs=60000;
        map.dataStartMs=1.7e12;
        map.dataMaxPrice=100000;
    }
    void line() {
        box.pressCamera=box.camera;
        box.preview={{{100,100},0},{{500,100},350}};
        box.finishStroke();
        ASSERT_TRUE(box.draft);
    }
};
}

TEST(DrawingRuler, SignedPricePercentElapsedAndFiniteZero) {
    const auto forward=chart::measureMove(30000,3200,120000,3216);
    ASSERT_TRUE(forward && forward->percent);
    EXPECT_DOUBLE_EQ(forward->price,16);
    EXPECT_DOUBLE_EQ(*forward->percent,.5);
    EXPECT_DOUBLE_EQ(forward->elapsedMs,90000);
    const auto reverse=chart::measureMove(120000,3216,30000,3200);
    ASSERT_TRUE(reverse && reverse->percent);
    EXPECT_DOUBLE_EQ(reverse->price,-16);
    EXPECT_NEAR(*reverse->percent,-.497512437811,1e-10);
    EXPECT_DOUBLE_EQ(reverse->elapsedMs,-90000);
    const auto zero=chart::measureMove(1,0,1,0);
    ASSERT_TRUE(zero);
    EXPECT_FALSE(zero->percent);
    EXPECT_FALSE(chart::measureMove(NAN,2,3,4));
    EXPECT_FALSE(chart::measureMove(1,2,3,INFINITY));
}

namespace {
struct RangeBar {
    int64_t timeStartMs,timeEndMs;
    double volume;
    bool isClosed=true;
};
std::vector<RangeBar> rangeBars(int count,int64_t tf=60000) {
    std::vector<RangeBar> bars;
    for (int i=0;i<count;++i) bars.push_back({i*tf,(i+1)*tf,2.5});
    return bars;
}
}

// Standard C++ only: no QObject, event loop or scene.
TEST(DateRange, CountsWholeTradedBarsAndInstrumentTicksNeverRows) {
    auto bars=rangeBars(10);
    chart::RangeInput in{90000,100,330000,101.5,.01,60000,false,0,540000};
    auto s=chart::measureRange(in,bars);
    EXPECT_DOUBLE_EQ(s.price,1.5);
    EXPECT_DOUBLE_EQ(*s.percent,1.5);
    EXPECT_DOUBLE_EQ(*s.ticks,150);
    EXPECT_DOUBLE_EQ(s.elapsedMs,240000);
    // Bars 1 to 5 touch [90 s, 330 s]. Each counts whole, so the span is wider than the drag.
    EXPECT_EQ(s.bars,chart::RangeStats::Bars::Complete);
    EXPECT_EQ(s.traded,5);
    EXPECT_DOUBLE_EQ(s.volume,12.5);
    EXPECT_EQ(s.fromMs,60000);
    EXPECT_EQ(s.toMs,360000);
    // Reversed anchors measure the same bars with opposite signs. Percent uses the new start.
    std::swap(in.startMs,in.endMs);
    std::swap(in.startPrice,in.endPrice);
    const auto r=chart::measureRange(in,bars);
    EXPECT_DOUBLE_EQ(r.price,-1.5);
    EXPECT_NEAR(*r.percent,-100*1.5/101.5,1e-12);
    EXPECT_DOUBLE_EQ(r.elapsedMs,-240000);
    EXPECT_EQ(r.traded,5);
    EXPECT_DOUBLE_EQ(r.volume,12.5);
    in.tick=0;
    EXPECT_FALSE(chart::measureRange(in,bars).ticks);
    in.tick=NAN;
    EXPECT_FALSE(chart::measureRange(in,bars).ticks);
}

TEST(DateRange, IsHonestAboutGapsQuietBarsPartialDataAndMissingSeries) {
    auto bars=rangeBars(10);
    chart::RangeInput in{90000,100,330000,101,.01,60000,false,0,540000};
    bars.erase(bars.begin()+3);
    auto s=chart::measureRange(in,bars);
    EXPECT_EQ(s.bars,chart::RangeStats::Bars::Gap);
    EXPECT_EQ(s.traded,4);
    EXPECT_EQ(s.missing,1);
    EXPECT_DOUBLE_EQ(s.volume,10);
    bars[2].volume=0; // Present without trades: neither traded nor missing.
    s=chart::measureRange(in,bars);
    EXPECT_EQ(s.traded,3);
    EXPECT_EQ(s.quiet,1);
    EXPECT_EQ(s.missing,1);
    bars=rangeBars(10);
    in.sessions=true; // A closed session is not a gap.
    bars.erase(bars.begin()+3);
    s=chart::measureRange(in,bars);
    EXPECT_EQ(s.bars,chart::RangeStats::Bars::Complete);
    EXPECT_EQ(s.missing,0);
    in.sessions=false;
    bars=rangeBars(10);
    bars[5].isClosed=false; // The forming bar.
    EXPECT_EQ(chart::measureRange(in,bars).bars,chart::RangeStats::Bars::Partial);
    bars=rangeBars(10);
    in.oldestMs=120000; // History before two minutes was never loaded.
    bars.erase(bars.begin(),bars.begin()+2);
    s=chart::measureRange(in,bars);
    EXPECT_EQ(s.bars,chart::RangeStats::Bars::Partial);
    EXPECT_EQ(s.traded,4);
    EXPECT_EQ(s.missing,0);
    in.oldestMs=0;
    in.newestMs=240000; // The range runs past the newest bar.
    bars=rangeBars(5);
    s=chart::measureRange(in,bars);
    EXPECT_EQ(s.bars,chart::RangeStats::Bars::Partial);
    EXPECT_EQ(s.traded,4);
    in.newestMs=540000;
    in.timeframeMs=0; // No candle series for this chart.
    s=chart::measureRange(in,rangeBars(10));
    EXPECT_EQ(s.bars,chart::RangeStats::Bars::Unavailable);
    EXPECT_EQ(s.traded,0);
    EXPECT_DOUBLE_EQ(s.price,1);
    in.timeframeMs=60000;
    // No bar inside loaded history is five missing bars, never an unknown.
    s=chart::measureRange(in,std::vector<RangeBar>{});
    EXPECT_EQ(s.bars,chart::RangeStats::Bars::Gap);
    EXPECT_EQ(s.missing,5);
    EXPECT_EQ(s.traded,0);
    in.oldestMs=in.newestMs=0; // Nothing is known about the series.
    EXPECT_EQ(chart::measureRange(in,std::vector<RangeBar>{}).bars,chart::RangeStats::Bars::Unavailable);
    EXPECT_FALSE(chart::rangeQueryAllowed(0,60000.*chart::kRangeMaxBars,60000));
    EXPECT_TRUE(chart::rangeQueryAllowed(0,60000.*(chart::kRangeMaxBars-1),60000));
    EXPECT_FALSE(chart::rangeQueryAllowed(0,600000,60000,5));
    EXPECT_FALSE(chart::rangeQueryAllowed(0,INFINITY,60000));
}

TEST(DateRange, LabelStatesUnitsBoundsAndEveryUnknown) {
    chart::RangeStats s;
    s.price=52.71; s.percent=7.66; s.ticks=5271; s.elapsedMs=8*86400000.;
    s.bars=chart::RangeStats::Bars::Complete; s.traded=6; s.volume=397.72e6;
    auto text=chart::formatRange(s,{},.01,"BTC");
    EXPECT_STREQ(text.line[0],"+52.71 \xB7 +7.66% \xB7 5,271 ticks");
    EXPECT_STREQ(text.line[1],"6 bars \xB7 8d 00h");
    EXPECT_STREQ(text.line[2],"Vol 397.72M BTC");
    s.price=-52.7; s.percent=-7.1234; s.ticks.reset(); s.elapsedMs=-90000;
    s.bars=chart::RangeStats::Bars::Gap; s.traded=1; s.missing=2; s.volume=12.5;
    text=chart::formatRange(s,{},0,"");
    EXPECT_STREQ(text.line[0],"-52.7 \xB7 -7.12% \xB7 ticks n/a");
    EXPECT_STREQ(text.line[1],"1 bar \xB7 2 missing \xB7 -1m 30s");
    EXPECT_STREQ(text.line[2],"Vol 12.5+");
    s.bars=chart::RangeStats::Bars::Partial; s.missing=0; s.quiet=1; s.percent.reset();
    text=chart::formatRange(s,{},0,"ETH");
    EXPECT_STREQ(text.line[0],"-52.7 \xB7 n/a \xB7 ticks n/a");
    EXPECT_STREQ(text.line[1],"2+ bars \xB7 partial \xB7 -1m 30s");
    EXPECT_STREQ(text.line[2],"Vol 12.5+ ETH");
    s.bars=chart::RangeStats::Bars::Complete;
    EXPECT_STREQ(chart::formatRange(s,{},0,"ETH").line[1],"2 bars \xB7 1 no trades \xB7 -1m 30s");
    s.bars=chart::RangeStats::Bars::Unavailable;
    text=chart::formatRange(s,{},0,"ETH");
    EXPECT_STREQ(text.line[1],"bars n/a \xB7 -1m 30s");
    EXPECT_STREQ(text.line[2],"Vol n/a");
    s.bars=chart::RangeStats::Bars::Gap; s.traded=0; s.quiet=0; s.missing=5; s.volume=0;
    text=chart::formatRange(s,{},0,"ETH");
    EXPECT_STREQ(text.line[1],"0 bars \xB7 5 missing \xB7 -1m 30s");
    EXPECT_STREQ(text.line[2],"Vol n/a");
    // Every character must exist in the chart text atlas (ChartTextLayer.cpp).
    for (const auto& line:text.line) for (const char* c=line;*c;++c)
        EXPECT_TRUE(std::isalnum(static_cast<unsigned char>(*c)) || std::strchr(" .+-,:/%\xB7",*c)) << line;
    EXPECT_EQ(chart::rangeColor(100,100.5),chart::kRangeGain);
    EXPECT_EQ(chart::rangeColor(100,99.5),chart::kRangeLoss);
}

TEST(DateRange, LabelGoesAboveThenBelowThenInsideAndStaysInsideAllFourEdges) {
    using Where=chart::RangeLabelSpot::Where;
    const chart::RangeBox plot{0,0,800,600};
    auto spot=chart::placeRangeLabel({300,200,500,400},160,48,plot);
    EXPECT_EQ(spot.where,Where::Above);
    EXPECT_DOUBLE_EQ(spot.x,320);
    EXPECT_DOUBLE_EQ(spot.y,146);
    spot=chart::placeRangeLabel({300,20,500,400},160,48,plot); // No room above.
    EXPECT_EQ(spot.where,Where::Below);
    EXPECT_DOUBLE_EQ(spot.y,406);
    spot=chart::placeRangeLabel({300,20,500,590},160,48,plot); // Nor below.
    EXPECT_EQ(spot.where,Where::Inside);
    EXPECT_DOUBLE_EQ(spot.y,26);
    spot=chart::placeRangeLabel({300,-900,500,900},160,48,plot); // Zoomed in: both edges off screen.
    EXPECT_EQ(spot.where,Where::Inside);
    EXPECT_DOUBLE_EQ(spot.y,6);
    spot=chart::placeRangeLabel({380,20,420,590},160,48,plot); // Too thin to hold the label.
    EXPECT_EQ(spot.where,Where::Clamped);
    EXPECT_DOUBLE_EQ(spot.y,2);
    EXPECT_DOUBLE_EQ(chart::placeRangeLabel({-40,200,20,400},160,48,plot).x,2);    // left edge
    EXPECT_DOUBLE_EQ(chart::placeRangeLabel({790,200,900,400},160,48,plot).x,638); // right edge
    EXPECT_DOUBLE_EQ(chart::placeRangeLabel({300,590,500,700},160,48,plot).y,536); // bottom edge
    // Narrow plot, wider label: pinned to the left edge and never above the top.
    const chart::RangeBox narrow{0,0,120,90};
    spot=chart::placeRangeLabel({30,10,90,80},160,48,narrow);
    EXPECT_DOUBLE_EQ(spot.x,2);
    EXPECT_GE(spot.y,2);
    EXPECT_LE(spot.y+48,88);
}

TEST_F(DrawingDraft, RangeKeepsWorldAnchorsEditsEndpointsAndJoinsHistoryLockHideAndClear) {
    const auto start=chart::drawingWorld(box.camera,{200,300}), end=chart::drawingWorld(box.camera,{500,120});
    ASSERT_TRUE(box.placeRange(start,end));
    ASSERT_TRUE(box.placeLevel(99990.));
    ASSERT_EQ(box.active->size(),2u);
    const auto range=box.active->front();
    EXPECT_EQ(range.tool,chart::DrawingTool::Range);
    EXPECT_EQ(range.a,start);
    EXPECT_EQ(range.z,end);
    EXPECT_FALSE(box.draft);
    // Pan and zoom: the anchors are world values, so the body follows the camera.
    box.camera.dataStartMs+=120000;
    box.camera.dataMaxPrice+=40;
    EXPECT_EQ(chart::projectDrawing(box.camera,range.a),QPointF(180,500));
    EXPECT_EQ(chart::projectDrawing(box.camera,range.z),QPointF(480,320));
    EXPECT_EQ(box.hit({300,400}),range.id); // interior
    EXPECT_EQ(box.hit({700,500}),0u);
    resetCamera();
    ASSERT_TRUE(box.edit(range.id));
    auto fixed=*box.draft;
    fixed.choose(chart::DrawingTool::Line);
    EXPECT_EQ(fixed.tool,chart::DrawingTool::Range);
    // Drag the end point below the start: the direction reverses and the start stays.
    ASSERT_TRUE(box.startDrag({500,120}));
    box.dragTo({520,420});
    box.endDrag(false);
    EXPECT_EQ(box.draft->a,start);
    EXPECT_LT(box.draft->z.y(),start.y());
    EXPECT_EQ(chart::rangeColor(box.draft->a.y(),box.draft->z.y()),chart::kRangeLoss);
    box.accept();
    ASSERT_TRUE(box.undo());
    EXPECT_EQ(box.active->front(),range);
    ASSERT_TRUE(box.redo());
    EXPECT_LT(box.active->front().z.y(),start.y());
    ASSERT_TRUE(box.undo());
    box.hidden=true;
    EXPECT_FALSE(box.placeRange(start,end));
    EXPECT_EQ(box.hit({300,230}),0u);
    box.hidden=false;
    EXPECT_FALSE(box.placeRange(start,{NAN,1}));
    ASSERT_TRUE(box.edit(range.id));
    box.draft->locked=true;
    box.accept();
    ASSERT_TRUE(box.edit(range.id));
    EXPECT_FALSE(box.startDrag({500,120}));
    EXPECT_FALSE(box.remove());
    box.discard();
    ASSERT_TRUE(box.clearUnlocked()); // The level goes. The locked range stays.
    ASSERT_EQ(box.active->size(),1u);
    EXPECT_EQ(box.active->front().id,range.id);
    ASSERT_TRUE(box.undo());
    EXPECT_EQ(box.active->size(),2u);
    box.select("ETH");
    EXPECT_TRUE(box.active->empty());
    box.select("BTC");
    EXPECT_EQ(box.active->size(),2u);
}

TEST_F(DrawingDraft, HorizontalGeometryUsesActualEdgesUnderAxisBadge) {
    chart::DrawingLayer layer;
    auto& state=layer.mailbox;
    state.select("BTC");
    state.camera=box.camera;
    ASSERT_TRUE(state.placeLevel(99980.));
    chart::ChartFrame frame;
    frame.context.itemBounds=box.camera.drawRect;
    frame.context.mapping=box.camera;
    ChartTextRenderer text;
    ChartTextAtlas atlas;
    chart::LayerNodeContext context{nullptr,nullptr,text,atlas,false};
    std::unique_ptr<QSGNode> node(layer.createContainer());
    ASSERT_TRUE(node);
    auto* geom=static_cast<QSGGeometryNode*>(node.get())->geometry();
    for (const int width:{800,1130,560}) {
        frame.context.itemBounds.setWidth(width);
        frame.context.mapping.drawRect=frame.context.itemBounds;
        frame.context.mapping.dataStartMs+=9e8;
        frame.context.mapping.appendMs*=2;
        layer.updateNodes(frame,context);
        const auto* v=geom->vertexDataAsColoredPoint2D();
        EXPECT_FLOAT_EQ(v[0].x,0);
        EXPECT_FLOAT_EQ(v[2].x,width);
        EXPECT_FLOAT_EQ(v[0].y,99);
        EXPECT_FLOAT_EQ(v[5].y,101);
    }
    state.hidden=true;
    ++state.revision;
    layer.updateNodes(frame,context);
    for (int i=0;i<geom->vertexCount();++i)
        EXPECT_EQ(geom->vertexDataAsColoredPoint2D()[i].a,0);
}

TEST_F(DrawingDraft, LevelOnlyMovesInPriceAndRespectsHiddenAndLocked) {
    ASSERT_TRUE(box.placeLevel(99980.));
    const auto id=box.active->front().id;
    EXPECT_EQ(box.hit({1,100}),id);
    EXPECT_EQ(box.hit({799,100}),id);
    EXPECT_EQ(box.hit({801,100}),0u);
    box.camera.dataStartMs+=9e9;
    box.camera.appendMs=300000;
    EXPECT_EQ(box.hit({470,100}),id);
    ASSERT_TRUE(box.edit(id));
    ASSERT_TRUE(box.startDrag({400,100}));
    box.dragTo({700,180});
    box.endDrag(false);
    EXPECT_EQ(box.draft->a,QPointF(0,99964));
    EXPECT_EQ(box.draft->z,box.draft->a);
    box.hidden=true;
    EXPECT_EQ(box.hit({500,180}),0u);
    EXPECT_FALSE(box.startDrag({500,180}));
    EXPECT_FALSE(box.clearUnlocked());
    EXPECT_FALSE(box.placeLevel(5));
    box.hidden=false;
    box.draft->locked=true;
    box.accept();
    ASSERT_TRUE(box.edit(id));
    EXPECT_FALSE(box.startDrag({500,180}));
    EXPECT_FALSE(box.remove());
    EXPECT_FALSE(box.clearUnlocked());
    box.discard();
    EXPECT_TRUE(box.undo());
    EXPECT_EQ(box.hit({500,100}),id);
    EXPECT_TRUE(box.undo());
    EXPECT_TRUE(box.active->empty());
    EXPECT_FALSE(box.placeLevel(NAN));
}

TEST_F(DrawingDraft, PriceLevelDragUsesZoomedPrecisionAndHistoryRestoresBoth) {
    auto& camera=box.camera;
    camera.tickSize=.000024;
    camera.dataMaxPrice=.12;
    ASSERT_TRUE(box.placeLevel(camera.screenYToPrice(100)));
    const auto original=box.active->front();
    ASSERT_DOUBLE_EQ(original.levelStep,1e-6);
    camera.tickSize/=100;
    camera.dataMaxPrice=original.a.y()+10*camera.tickSize;
    ASSERT_TRUE(box.edit(original.id));
    ASSERT_TRUE(box.startDrag({100,100}));
    box.dragTo({100,110});
    ASSERT_TRUE(box.draft);
    EXPECT_DOUBLE_EQ(box.draft->levelStep,1e-8);
    box.endDrag(true);
    EXPECT_EQ(*box.draft,original);
    ASSERT_TRUE(box.startDrag({100,100}));
    box.dragTo({100,110});
    box.endDrag(false);
    box.accept();
    EXPECT_DOUBLE_EQ(box.active->front().a.y(),camera.screenYToPrice(110));
    EXPECT_DOUBLE_EQ(box.active->front().levelStep,1e-8);
    ASSERT_TRUE(box.undo());
    EXPECT_EQ(box.active->front(),original);
    ASSERT_TRUE(box.redo());
    EXPECT_DOUBLE_EQ(box.active->front().levelStep,1e-8);
}

TEST_F(DrawingDraft, ClearRestoresEveryUnlockedMarkInOneStepInOriginalOrder) {
    line();
    box.accept();
    ASSERT_TRUE(box.placeLevel(99980.));
    ASSERT_TRUE(box.edit(box.active->back().id));
    box.draft->locked=true;
    box.accept();
    ASSERT_TRUE(box.placeLevel(99960.));
    const auto before=*box.active;
    const auto count=box.book->cursor;
    ASSERT_TRUE(box.clearUnlocked());
    EXPECT_EQ(box.book->cursor,count+1);
    ASSERT_EQ(box.active->size(),1u);
    EXPECT_EQ(box.active->front(),before[1]);
    EXPECT_FALSE(box.clearUnlocked());
    box.select("ETH");
    resetCamera();
    ASSERT_TRUE(box.placeLevel(3200.5));
    box.select("BTC");
    ASSERT_TRUE(box.undo());
    EXPECT_EQ(*box.active,before);
    ASSERT_TRUE(box.redo());
    ASSERT_EQ(box.active->size(),1u);
    ASSERT_TRUE(box.undo());
    box.select("ETH");
    ASSERT_EQ(box.active->size(),1u);
    EXPECT_DOUBLE_EQ(box.active->front().a.y(),3200.5);
}

TEST_F(DrawingDraft, HistoryUsesStableIdsAndAnIndependentCursorPerSymbol) {
    line();
    const auto id=box.draft->id;
    box.accept();
    box.edit(id);
    box.accept();
    EXPECT_EQ(box.book->cursor,1u);
    line();
    const auto second=box.draft->id;
    EXPECT_NE(id,second);
    box.accept();
    EXPECT_EQ(box.hit({310,100}),second);
    box.edit(second);
    ASSERT_TRUE(box.remove());
    EXPECT_EQ(box.hit({310,100}),id);
    ASSERT_TRUE(box.undo());
    EXPECT_EQ(box.hit({310,100}),second);
    box.select("ETH");
    resetCamera();
    EXPECT_FALSE(box.undo());
    line();
    box.select("BTC");
    resetCamera();
    EXPECT_TRUE(box.redo());
    EXPECT_EQ(box.hit({310,100}),id);
    EXPECT_TRUE(box.undo());
    line();
    box.accept();
    EXPECT_FALSE(box.redo());
    for (int i=0;i<70;++i) { line(); box.accept(); }
    EXPECT_EQ(box.book->history.size(),64u);
    for (int i=0;i<64;++i) ASSERT_TRUE(box.undo());
    EXPECT_FALSE(box.undo());
}

TEST_F(DrawingDraft, DraftHandlePriorityCameraMotionAndRollback) {
    line();
    const auto original=*box.draft;
    EXPECT_FALSE(box.startDrag({210,100}));
    ASSERT_TRUE(box.startDrag({101,100}));
    box.camera.dataStartMs+=120000;
    box.dragTo({201,150});
    EXPECT_EQ(chart::projectDrawing(box.camera,box.draft->a),QPointF(200,150));
    EXPECT_EQ(box.draft->z,original.z);
    box.endDrag(true);
    EXPECT_EQ(*box.draft,original);
    box.accept();
    box.edit(original.id);
    EXPECT_TRUE(box.startDrag({220,100}));
    box.dragTo({250,180});
    box.endDrag(false);
    EXPECT_NE(box.draft->a,original.a);
    EXPECT_TRUE(box.undo());
    EXPECT_EQ(box.active->front(),original);
    box.edit(original.id);
    box.draft->locked=true;
    EXPECT_FALSE(box.remove());
    EXPECT_FALSE(box.startDrag({80,100}));
    EXPECT_FALSE(box.startDrag({200,100}));
    box.accept();
    EXPECT_TRUE(box.undo());
    EXPECT_EQ(box.active->front(),original);
}

TEST_F(DrawingDraft, ResizeAndTranslationSurviveInkConversionAndHistory) {
    using chart::DrawingTool;
    line();
    const auto initial=*box.draft;
    ASSERT_TRUE(box.startDrag({100,100}));
    box.dragTo({150,160});
    box.endDrag(false);
    const auto resized=*box.draft;
    box.draft->choose(DrawingTool::Ink);
    EXPECT_EQ(box.draft->segments.front(),initial.a);
    box.draft->choose(DrawingTool::Line);
    EXPECT_EQ(*box.draft,resized);
    box.accept();
    box.edit(initial.id);
    box.draft->choose(DrawingTool::Ink);
    ASSERT_TRUE(box.startDrag({250,100}));
    box.dragTo({280,120});
    box.endDrag(false);
    box.accept();
    ASSERT_TRUE(box.undo());
    EXPECT_EQ(box.active->front(),resized);
    ASSERT_TRUE(box.redo());
    box.edit(initial.id);
    box.draft->choose(DrawingTool::Line);
    EXPECT_EQ(chart::projectDrawing(box.camera,box.draft->a),QPointF(180,180));
    EXPECT_EQ(chart::projectDrawing(box.camera,box.draft->z),QPointF(530,120));
}

TEST_F(DrawingDraft, CandleTargetUsesVisibleBucketAndTheWeakReach) {
    auto& m=box.camera;
    m.cellW=10;
    m.dataStartMs=0;
    const int64_t t=10*60000;
    const QPointF middle(t+30000,99980);
    chart::CandleBar bar{t,t+60000,99979,99981,99979,99981,1,true,0,false};
    EXPECT_EQ(chart::candleTarget(middle,m,bar),QPointF(t+30000,99981));
    bar.open=99979.5; bar.close=99980.5;
    EXPECT_EQ(chart::candleTarget(middle,m,bar),QPointF(t+30000,99979.5));
    const QPointF edge(t+30000,99982.9); // 9.5 px above the high
    EXPECT_EQ(chart::candleTarget(edge,m,bar),QPointF(t+30000,99981));
    EXPECT_FALSE(chart::candleTarget({t+30000,99982.902},m,bar)) << "9.51 px";
    m.dpr=2;
    EXPECT_TRUE(chart::candleTarget(edge,m,bar));
    m.srcRect.setHeight(30);
    EXPECT_FALSE(chart::candleTarget(edge,m,bar));
    m.srcRect.setHeight(60);
    EXPECT_EQ(chart::candleTarget({t+59000,99982.9},m,bar),QPointF(t+30000,99981)) << "only the height counts";
    EXPECT_FALSE(chart::candleTarget({t+60000,99980},m,bar));
    m.cellW=.49;
    EXPECT_FALSE(chart::candleTarget(middle,m,bar));
    m.cellW=.5;
    EXPECT_TRUE(chart::candleTarget(middle,m,bar));
    bar.open=std::numeric_limits<double>::quiet_NaN();
    EXPECT_FALSE(chart::candleTarget(middle,m,bar));
    bar.open=99980;
    m.appendMs=100;
    bar.timeStartMs=1000;
    bar.timeEndMs=1100;
    bar.volume=0;
    EXPECT_FALSE(chart::candleTarget({1050,99980},m,bar));
    bar.volume=1;
    EXPECT_TRUE(chart::candleTarget({1050,99980},m,bar));
    m.dataStartMs=2000;
    EXPECT_FALSE(chart::candleTarget({1050,99980},m,bar));
}

TEST_F(DrawingDraft, AMovedCornerTakesAPointKeepsItsOppositeAndNeverCollapses) {
    using chart::DrawingTool;
    line();
    auto& d=*box.draft;
    const auto place=[&](DrawingTool tool) {
        d.tool=tool;
        d.a=chart::drawingWorld(box.camera,{103,103});
        d.z=chart::drawingWorld(box.camera,{503,203});
        d.resizedBounds.reset();
        d.rebuild();
    };
    for (auto tool : {DrawingTool::Line,DrawingTool::Box,DrawingTool::Ellipse,DrawingTool::Retracement,
                      DrawingTool::Extension,DrawingTool::Range}) {
        place(tool);
        const auto before=chart::drawingHandles(d,box.camera);
        for (int i=0;i<before.count;++i) {
            SCOPED_TRACE(testing::Message() << "tool " << int(tool) << " handle " << i);
            const auto pressed=d;
            ASSERT_TRUE(box.startDrag(before.points[i]));
            box.dragTo(before.points[i]+QPointF(1,1));
            EXPECT_FALSE(box.movedCorner()) << "a click on a handle moves nothing";
            box.dragTo(before.points[i]+QPointF(20,10));
            ASSERT_TRUE(box.movedCorner());
            const QPointF to=*box.movedCorner()+QPointF(12345,-1.25);
            ASSERT_TRUE(box.moveCorner(to));
            EXPECT_EQ(box.movedCorner()->x(),to.x());
            EXPECT_EQ(box.movedCorner()->y(),to.y());
            if (tool!=DrawingTool::Line)
                EXPECT_EQ(chart::drawingHandles(d,box.camera).points[i^1],before.points[i^1]);
            ASSERT_TRUE(d.resizedBounds);
            EXPECT_EQ(d.resizedBounds->first,d.a);
            // On the opposite corner's time and price: nothing would be left of the mark.
            const auto held=d;
            const QPointF opposite(i==0 || i==3 ? d.z.x() : d.a.x(),i==0 || i==2 ? d.z.y() : d.a.y());
            EXPECT_FALSE(box.moveCorner(opposite));
            EXPECT_EQ(d,held);
            // On its time alone a line and a range keep their height. A shape has no width left.
            const bool ends=tool==DrawingTool::Line || tool==DrawingTool::Range;
            EXPECT_EQ(box.moveCorner({opposite.x(),to.y()}),ends);
            box.endDrag(true);
            EXPECT_EQ(*box.draft,pressed);
        }
    }
    place(DrawingTool::Box);
    box.editing=false;
    EXPECT_FALSE(box.moveCorner({1,1})) << "no drag";
}

TEST_F(DrawingDraft, PositionDirectionHandlesAndHistoryAreIndependentOfInk) {
    using chart::DrawingTool;
    line();
    const auto id=box.draft->id;
    ASSERT_EQ(box.draft->tool,DrawingTool::Line);
    box.magnet=true;
    box.draft->choose(DrawingTool::Long);
    ASSERT_TRUE(box.magnet) << "the mode is the chart's, not the tool's";
    auto handles=[&]{ return chart::drawingHandles(*box.draft,box.camera); };
    ASSERT_EQ(handles().count,3);
    EXPECT_EQ(handles().points[0],QPointF(100,100));
    EXPECT_EQ(handles().points[1],QPointF(500,52));
    EXPECT_EQ(handles().points[2],QPointF(500,124));
    EXPECT_TRUE(chart::drawingHit(*box.draft,box.camera,{230,115}));
    EXPECT_TRUE(chart::drawingHit(*box.draft,box.camera,{230,80}));
    auto drag=[&](int i,QPointF at) {
        ASSERT_TRUE(box.startDrag(handles().points[i]));
        box.dragTo(at);
        box.endDrag(false);
    };
    const auto initial=*box.draft;
    drag(0,{510,95});
    drag(0,{120,40});
    drag(1,{500,105});
    drag(2,{500,95});
    drag(2,{500,100});
    drag(1,{100,52});
    drag(1,{500,std::numeric_limits<double>::infinity()});
    EXPECT_EQ(*box.draft,initial);
    drag(0,{120,105});
    EXPECT_EQ(handles().points[1],QPointF(500,52));
    EXPECT_EQ(handles().points[2],QPointF(500,124));
    drag(1,{450,65});
    EXPECT_EQ(handles().points[2],QPointF(450,124));
    drag(2,{450,135});
    const auto edited=*box.draft;
    box.draft->choose(DrawingTool::Short);
    EXPECT_EQ(handles().points[0],QPointF(120,105));
    EXPECT_EQ(handles().points[1],QPointF(450,145));
    EXPECT_EQ(handles().points[2],QPointF(450,75));
    box.draft->choose(DrawingTool::Long);
    EXPECT_EQ(*box.draft,edited);
    box.accept();
    box.edit(id);
    box.draft->choose(DrawingTool::Ink);
    ASSERT_TRUE(box.startDrag({250,100}));
    box.dragTo({270,150});
    box.endDrag(false);
    box.draft->choose(DrawingTool::Long);
    EXPECT_EQ(handles().points[2],QPointF(470,185));
    drag(2,{480,200});
    EXPECT_EQ(handles().points[1],QPointF(480,115));
    box.accept();
    ASSERT_TRUE(box.undo());
    EXPECT_EQ(box.active->front(),edited);
    ASSERT_TRUE(box.redo());
    box.edit(id);
    EXPECT_EQ(handles().points[2],QPointF(480,200));
    ASSERT_TRUE(box.startDrag({250,170}));
    box.dragTo({280,185});
    EXPECT_EQ(handles().points[2],QPointF(510,215));
    box.endDrag(true);
    EXPECT_EQ(handles().points[2],QPointF(480,200));
    box.draft->locked=true;
    EXPECT_EQ(handles().count,0);
    EXPECT_FALSE(box.startDrag({250,170}));
}

TEST_F(DrawingDraft, PositionFitSortsBackwardsGestureAndAvoidsBothRegions) {
    box.pressCamera=box.camera;
    box.preview={{{350,250},0},{{100,100},350}};
    box.finishStroke();
    ASSERT_TRUE(box.draft);
    box.draft->choose(chart::DrawingTool::Short);
    auto h=chart::drawingHandles(*box.draft,box.camera);
    EXPECT_EQ(h.points[0],QPointF(100,100));
    EXPECT_EQ(h.points[1],QPointF(350,250));
    EXPECT_EQ(h.points[2],QPointF(350,25));
    auto r=chart::drawingPickerRect(*box.draft,box.camera,{800,600},{120,120});
    EXPECT_FALSE(r.intersects(QRect(100,25,251,226)));
    box.preview={{{350,250},0},{{350,100},350}};
    box.finishStroke();
    box.draft->choose(chart::DrawingTool::Long);
    h=chart::drawingHandles(*box.draft,box.camera);
    EXPECT_EQ(h.points[1],QPointF(422,100));
}

namespace {
struct FlowStudy : testing::Test {
    using Status=SentinelStreamClient::FlowStatus;
    FlowSeriesBuffer::Series bars;
    chart::Drawing mark;
    chart::StudyBudget budget;
    void SetUp() override {
        mark.tool=chart::DrawingTool::Vwap;
        mark.a={1001,1};
        mark.z={4999,2};
        for (int64_t t=1000;t<=4000;t+=1000) bars.coverage[t]={t,t+1000,Status::Complete};
        for (int64_t t : {2000,4000}) {
            auto& record=bars.bars[t];
            record.complete=true;
            auto& b=record.bar;
            b.startMs=t; b.timeframeMs=1000; b.nativeTick=.5; b.priceScale=100;
            b.baseScale=t==2000 ? 10 : 20; b.quoteScale=t==2000 ? 100 : 10;
            b.baseVolume=20; b.quoteVolume=t==2000 ? 20000 : 1300;
            b.count=2; b.lowRow=200; b.sellVol=10; b.buyVol=10;
            b.rows={{0,10,0,1,0},{1,0,10,0,1}};
        }
    }
    chart::StudyResult run(double right=5500,int64_t now=5200) {
        return chart::calculateStudy(mark,&bars,1000,right,now,budget);
    }
};
}
TEST_F(FlowStudy, ScaledTotalsRequireEveryClosedBucketFromTheTrueAnchor) {
    auto study=run();
    ASSERT_EQ(study.curve.size(),3u);
    EXPECT_EQ(study.curve.front(),QPointF(2500,100));
    EXPECT_EQ(study.curve.back(),QPointF(4500,110));
    EXPECT_EQ(run(4500).curve.size(),2u);
    EXPECT_EQ(run(5500,4100).curve.size(),2u);
    bars.coverage.erase(1000);
    EXPECT_TRUE(run().curve.empty());
    bars.coverage[1000]={1050,2000,Status::Complete};
    EXPECT_TRUE(run().curve.empty());
    bars.coverage[1000].fromMs=1000;
    for (auto state:{Status::Live,Status::Partial,Status::Building,Status::Unrecorded,Status::Refused}) {
        bars.coverage[3000].status=state;
        EXPECT_TRUE(run().curve.empty());
    }
    bars.coverage[3000].status=Status::Complete;
    bars.bars[4000].complete=false;
    EXPECT_TRUE(run().curve.empty());
    bars.bars[4000].complete=true;
    bars.bars[4000].bar.quoteScale=0;
    EXPECT_TRUE(run().curve.empty());
    EXPECT_TRUE(run(1e8,100000000).message.contains("limit"));
    mark.a.setX(6000);
    EXPECT_TRUE(run().curve.empty());
}

TEST_F(FlowStudy, ProfilePeakPrefersLowerPriceForEqualSplitAndMixedScaleVolumes) {
    mark.tool=chart::DrawingTool::Profile;
    auto& first=bars.bars[2000].bar;
    first.baseVolume=4; first.sellVol=3; first.buyVol=1;
    first.rows={{0,3,0,1,0},{1,0,1,0,1}};
    auto& next=bars.bars[4000].bar;
    next.sellVol=0;
    auto peak=[&](int64_t units,int64_t scale) {
        next.baseScale=scale;
        next.baseVolume=next.buyVol=units;
        next.rows={{1,0,units,0,1}};
        return run().poc;
    };
    EXPECT_EQ(peak(2,10),0); // 3/10 vs 1/10 + 2/10
    EXPECT_EQ(peak(4,20),0);
    EXPECT_EQ(peak(2000000000001,10000000000000),1);
}

TEST_F(FlowStudy, ProfileIncludesBothEndpointsGroupsRowsAndRejectsUnaccountedVolume) {
    mark.tool=chart::DrawingTool::Profile;
    std::swap(mark.a,mark.z);
    auto result=run(3000);
    ASSERT_EQ(result.bins.size(),2u);
    EXPECT_EQ(result.poc,0);
    EXPECT_EQ(result.bins.front(),QRectF(1000,100,4000,.5));
    EXPECT_TRUE(run(5000,4500).bins.empty());
    auto& b=bars.bars[4000].bar;
    b.rows[1].offset=255;
    result=run();
    ASSERT_EQ(result.bins.size(),2u);
    EXPECT_EQ(result.bins.front().height(),1);
    EXPECT_EQ(result.bins.front().width(),4000);
    EXPECT_EQ(result.bins.back().width(),800);
    b.nativeTick=1;
    EXPECT_TRUE(run().bins.empty());
    b.nativeTick=.5;
    b.baseVolume++;
    EXPECT_TRUE(run().bins.empty());
    b.baseVolume--;
    b.rows.clear();
    EXPECT_TRUE(run().message.contains("Footprint"));
    budget.rows=1;
    EXPECT_TRUE(run().message.contains("Too many"));
    budget.buckets=0;
    EXPECT_TRUE(run().message.contains("budget"));
}

TEST_F(DrawingDraft, StudyGuidesStaySelectableAndHistoryContainsOnlyAnchors) {
    line();
    auto& d=*box.draft;
    const auto id=d.id;
    d.choose(chart::DrawingTool::Profile);
    auto h=chart::drawingHandles(d,box.camera);
    ASSERT_EQ(h.count,2);
    EXPECT_EQ(box.hit({100,250}),id);
    ASSERT_TRUE(box.startDrag(h.points[0]));
    box.dragTo(h.points[0]+QPointF(30,90));
    box.endDrag(false);
    EXPECT_EQ(chart::projectDrawing(box.camera,d.a),QPointF(130,100));
    d.choose(chart::DrawingTool::Ink);
    d.choose(chart::DrawingTool::Vwap);
    EXPECT_EQ(chart::drawingHandles(d,box.camera).count,1);
    EXPECT_EQ(box.hit({130,150}),id);
    box.accept();
    box.edit(id);
    ASSERT_TRUE(box.startDrag({130,200}));
    box.dragTo({180,250});
    box.endDrag(false);
    box.accept();
    EXPECT_EQ(box.hit({180,150}),id);
    ASSERT_TRUE(box.undo());
    EXPECT_EQ(box.hit({130,150}),id);
    ASSERT_TRUE(box.redo());
    EXPECT_EQ(box.hit({180,150}),id);
}

TEST_F(DrawingDraft, PlacementClearsHandlesAndCountdownChargesOnlyUnpausedTime) {
    line();
    const auto r=chart::drawingPickerRect(*box.draft,box.camera,{800,600},{120,100});
    EXPECT_EQ(r.size(),QSize(300,136));
    EXPECT_FALSE(r.intersects(QRect(91,91,19,19)));
    EXPECT_FALSE(r.intersects(QRect(491,91,19,19)));
    for (auto at : {QPoint(0,0),QPoint(700,510),QPoint(600,0),QPoint(0,550)}) {
        auto small=chart::drawingPickerRect(*box.draft,box.camera,{204,118},at);
        EXPECT_TRUE(QRect(0,0,204,118).contains(small));
    }
    sketch::Countdown countdown;
    countdown.begin(6000);
    EXPECT_FALSE(countdown.advance(5999));
    countdown.pause(true);
    EXPECT_FALSE(countdown.advance(7000));
    countdown.pause(false);
    EXPECT_TRUE(countdown.advance(1));
    EXPECT_FALSE(countdown.advance(20));
}

TEST_F(DrawingDraft, AllCornersResizeAndFreehandTranslates) {
    box.pressCamera=box.camera;
    box.preview={{{100,100},0},{{400,100},10},{{400,300},20},{{100,300},30},{{100,100},40}};
    box.finishStroke();
    ASSERT_TRUE(box.draft);
    auto& mark=*box.draft;
    ASSERT_EQ(mark.tool,chart::DrawingTool::Box);
    for (auto tool : {chart::DrawingTool::Box,chart::DrawingTool::Ellipse}) {
        mark.choose(tool);
        ASSERT_EQ(mark.tool,tool);
        auto h=chart::drawingHandles(mark,box.camera);
        ASSERT_EQ(h.count,4);
        for (int i=0;i<4;++i) {
            auto target=h.points[i]+QPointF(30,15);
            ASSERT_TRUE(box.startDrag(h.points[i]));
            box.dragTo(target);
            EXPECT_EQ(chart::drawingHandles(mark,box.camera).points[i],target);
            box.endDrag(true);
        }
    }
    mark.choose(chart::DrawingTool::Ink);
    ASSERT_EQ(mark.tool,chart::DrawingTool::Ink);
    const auto id=mark.id;
    box.accept();
    box.edit(id);
    ASSERT_TRUE(box.startDrag({210,100}));
    box.dragTo({240,170});
    box.endDrag(false);
    EXPECT_EQ(chart::projectDrawing(box.camera,box.draft->segments.front()),QPointF(130,170));
}

TEST(FrameContextBuilder, CapturesEveryOverlayFlag) {
    for (int bits = 0; bits < 4; ++bits) {
        const FrameContext::OverlayActivationSet flags{bool(bits & 1), bool(bits & 2), double(bits * 8)};
        const auto frame = FrameContextBuilder::build({}, 1, 1000, {}, nullptr, flags);
        EXPECT_EQ(frame.overlays.heatmap, flags.heatmap);
        EXPECT_EQ(frame.overlays.footprint, flags.footprint);
        EXPECT_EQ(frame.overlays.ladderPx, flags.ladderPx);
    }
}
TEST(HeatmapLabelSequence, DrawSignature) {
    heatmap::LabelCells labels;
    labels.key.serial = 10;
    const std::vector<uint8_t> columns{1, 0, 1};
    using Layer = heatmap::gpu::HeatmapGpuLayer;
    const auto signature = Layer::labelSignature(&labels, columns, 2);
    EXPECT_EQ(signature, Layer::labelSignature(&labels, columns, 2));
    EXPECT_NE(signature, Layer::labelSignature(&labels, {1, 1, 1}, 3));
    EXPECT_EQ(Layer::labelSignature(nullptr, columns, 2), 0u);

}

#include "chart/feeds/TradeBubbleFeed.hpp"
TEST(TradeBubbleFeed, TapeSettingsAndPublicationStayTogether) {
    chart::TradeBubbleFeed feed;
    Trade trade{};
    trade.trade_id = "one"; trade.price = 10; trade.size = 2;
    trade.timestamp = std::chrono::system_clock::time_point(std::chrono::milliseconds(100));
    EXPECT_FALSE(feed.append(trade)); // hidden tape still ingests
    const auto frame = feed.tradeBubbleRenderFrame();
    ASSERT_EQ(frame->tape->samples().size(), 1u);
    EXPECT_FALSE(feed.append(trade));
    EXPECT_EQ(frame->tape->samples().size(), 1u);
    heatmap::HeatmapChartSettings settings;
    settings.showTrades = true; settings.tradeMinNotional = 30;
    settings.tradesAboveCandles = false;
    int notified = 0;
    feed.setSettings(settings, [&] { ++notified; EXPECT_FALSE(feed.tradesAboveCandles()); });
    feed.setSettings(settings, [&] { ++notified; });
    EXPECT_EQ(notified, 1);
    TimeAxisMapping mapping; mapping.viewStartMs = 42;
    feed.publish(mapping);
    EXPECT_EQ(feed.tradeBubbleRenderFrame(), frame);
    EXPECT_TRUE(frame->enabled); EXPECT_EQ(frame->options.minimum, 30);
    EXPECT_EQ(frame->mapping.viewStartMs, 42);
    feed.disableFrame(); EXPECT_FALSE(frame->enabled);
    feed.clear(); EXPECT_TRUE(frame->tape->samples().empty());
}

TEST(HeatmapLayer, AfterRenderingWithoutHostCallbacksConsumesFrameRequest) {
    chart::HeatmapLayer layer;
    EXPECT_NO_THROW(layer.afterRendering());
    layer.initialize();
    auto stats = layer.gpu->tileStatsPtr();
    stats->wantsFrame.store(true);
    EXPECT_NO_THROW(layer.afterRendering());
    EXPECT_FALSE(stats->wantsFrame.load());
    EXPECT_NO_THROW(layer.afterRendering());
}

// Flow-backed footprint cells: independent of the ladder cases above.
#include "chart/feeds/FlowFeed.hpp"
#include "chart/feeds/FootprintColumns.hpp"
#include "chart/layers/FootprintCellsLayer.hpp"
#include "chart/core/FlowInk.hpp"
#include "chart/shell/LayerVisibility.hpp"
#include "chart/shell/ChartLookSettings.hpp"
#include "mainwindow/ChartAgentPort.hpp"
#include "render/heatmap/HeatmapSettingsStore.hpp"
#include "config/AgentHostMode.hpp"
#include "HostSettingsGuard.hpp"
#include <QSGOpacityNode>
#include <QSGGeometryNode>
#include <QTemporaryDir>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <new>

namespace {
std::atomic<bool> footprintCounting{false};
std::atomic<size_t> footprintAllocations{0};
void* footprintAllocate(std::size_t size) {
    if (footprintCounting.load(std::memory_order_relaxed)) ++footprintAllocations;
    if (void* p = std::malloc(size ? size : 1)) return p;
    throw std::bad_alloc();
}
}
void* operator new(std::size_t n) { return footprintAllocate(n); }
void* operator new[](std::size_t n) { return footprintAllocate(n); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }

TEST_F(DrawingDraft, StudyMeshAndPickerUseDerivedFlowGeometryAndDiscardStaleCurves) {
    line();
    box.camera.viewEndMs=box.now=1700004600000;
    auto& d=*box.draft;
    d.choose(chart::DrawingTool::Profile);
    auto& result=box.studies[d.id];
    result.timeframe=60000;
    result.through=box.now;
    result.poc=1;
    auto world=[&](double x,double y){ return chart::drawingWorld(box.camera,{x,y}); };
    result.bins={{world(100,200),world(350,220)},{world(100,220),world(500,240)}};
    EXPECT_EQ(box.hit({300,230}),d.id);
    const QRect current(160,185,300,136);
    auto panel=chart::drawingPickerRect(d,box.camera,{850,600},{100,200},current,&result);
    EXPECT_FALSE(panel.intersects(QRect(100,200,400,40)));
    chart::DrawingLayer layer;
    layer.mailbox.draft=d;
    layer.mailbox.studies=box.studies;
    chart::ChartFrame frame;
    frame.context.itemBounds={0,0,800,600};
    frame.context.mapping=box.camera;
    frame.context.presentationTimeMs=box.now;
    ChartTextRenderer text;
    ChartTextAtlas atlas;
    chart::LayerNodeContext context{nullptr,nullptr,text,atlas,false};
    std::unique_ptr<QSGNode> node(layer.createContainer());
    layer.updateNodes(frame,context);
    auto* geom=static_cast<QSGGeometryNode*>(node.get())->geometry();
    ASSERT_GT(geom->vertexCount(),12);
    EXPECT_EQ(geom->vertexDataAsColoredPoint2D()[0].a,145);
    EXPECT_EQ(geom->vertexDataAsColoredPoint2D()[6].a,235);
    d.choose(chart::DrawingTool::Vwap);
    result.bins.clear();
    result.curve={world(100,260),world(400,260)};
    EXPECT_EQ(box.hit({250,260}),d.id);
    layer.mailbox.draft=d;
    layer.mailbox.studies=box.studies;
    ++layer.mailbox.revision;
    layer.updateNodes(frame,context);
    EXPECT_EQ(geom->vertexDataAsColoredPoint2D()[2].x,400);
    box.camera.viewEndMs-=60000;
    EXPECT_EQ(box.hit({250,260}),0u);
}

TEST_F(DrawingDraft, PositionMeshClipsPremultipliedFillsAndRetainsStyledBorders) {
    line();
    box.draft->choose(chart::DrawingTool::Long);
    box.draft->heavy=true;
    box.draft->dashed=true;
    chart::DrawingLayer layer;
    layer.mailbox.draft=box.draft;
    chart::ChartFrame frame;
    frame.context.itemBounds={0,0,300,120};
    frame.context.mapping=box.camera;
    ChartTextRenderer text;
    ChartTextAtlas atlas;
    chart::LayerNodeContext context{nullptr,nullptr,text,atlas,false};
    std::unique_ptr<QSGNode> node(layer.createContainer());
    layer.updateNodes(frame,context);
    auto* geom=static_cast<QSGGeometryNode*>(node.get())->geometry();
    ASSERT_GT(geom->vertexCount(),42);
    const auto* v=geom->vertexDataAsColoredPoint2D();
    for (int i=0;i<12;++i) {
        EXPECT_EQ(v[i].a,65);
        EXPECT_LE(v[i].r,v[i].a);
        EXPECT_LE(v[i].g,v[i].a);
        EXPECT_EQ(v[i].g>v[i].r,i<6);
        EXPECT_LE(v[i].x,300);
        EXPECT_LE(v[i].y,120);
    }
    EXPECT_EQ(v[12].a,255);
    layer.updateNodes(frame,context);
    EXPECT_EQ(v,geom->vertexDataAsColoredPoint2D());
}

TEST_F(DrawingDraft, DenseDashedMeshReusesCapacityAndClipsBeforeSubdivision) {
    chart::DrawingLayer layer;
    auto& session=layer.mailbox;
    session.select("BTC");
    session.camera=session.pressCamera=box.camera;
    for (int i=0; i<200; ++i) {
        session.preview={{{-1e7,double(i+10)},0},{{1e7,double(i+10)},100}};
        session.finishStroke();
        ASSERT_TRUE(session.draft);
        session.draft->dashed=true;
        session.draft->color=2;
        session.accept();
    }
    chart::ChartFrame frame;
    frame.context.itemBounds={0,0,800,600};
    frame.context.mapping=box.camera;
    ChartTextRenderer text;
    ChartTextAtlas atlas;
    chart::LayerNodeContext context{nullptr,nullptr,text,atlas,false};
    std::unique_ptr<QSGNode> node(layer.createContainer());
    ASSERT_TRUE(node);
    layer.updateNodes(frame,context);
    auto* geom=static_cast<QSGGeometryNode*>(node.get())->geometry();
    ASSERT_LT(geom->vertexCount(),90000);
    auto* vertices=geom->vertexDataAsColoredPoint2D();
    EXPECT_EQ(vertices->g,0xe2);
    footprintAllocations=0; footprintCounting=true;
    for (int i=0;i<5;++i) {
        layer.updateNodes(frame,context);
        frame.context.mapping.dataMaxPrice+=1;
    }
    footprintCounting=false;
    EXPECT_EQ(footprintAllocations,0u);
    EXPECT_EQ(vertices,geom->vertexDataAsColoredPoint2D());
}

TEST(LayerRegistry, OutputRootsCanSyncAndDieInEitherOrderWithoutSteadyAllocations) {
    for (bool surfaceFirst : {false, true}) {
        for (bool ownerDiesFirst : {false, true}) {
            SCOPED_TRACE(surfaceFirst);
            SCOPED_TRACE(ownerDiesFirst);
            Calls calls;
            Layer fields("fields", calls), profiles("profiles", calls), text("text", calls);
            chart::LayerRegistry registry;
            registry.add(fields);
            registry.add(profiles, FrameProfiler::StageCount, chart::LayerPlane::Profiles);
            registry.add(text, FrameProfiler::StageCount, chart::LayerPlane::Foreground);
            std::unique_ptr<QSGNode> owner, surface;
            if (surfaceFirst) surface.reset(registry.createOutputRoot(chart::LayerPlane::Profiles));
            owner.reset(registry.createRoot(nullptr));
            if (!surfaceFirst) surface.reset(registry.createOutputRoot(chart::LayerPlane::Profiles));
            ASSERT_EQ(surface->childCount(), 1);
            auto* content = surface->firstChild();
            ASSERT_EQ(content->childCount(), 1);
            EXPECT_NE(content->parent(), owner.get());
            auto* ownerPtr = owner.get(); auto* surfacePtr = surface.get();
            footprintAllocations = 0; footprintCounting = true;
            for (int frame = 0; frame < 10; ++frame) {
                registry.createRoot(ownerPtr);
                registry.createOutputRoot(chart::LayerPlane::Profiles, surfacePtr);
            }
            footprintCounting = false;
            EXPECT_EQ(footprintAllocations.load(), 0u);
            EXPECT_EQ(surface->firstChild(), content);
            if (ownerDiesFirst) {
                owner.reset();
                EXPECT_EQ(surface->childCount(), 0);
                owner.reset(registry.createRoot(nullptr));
                ASSERT_EQ(surface->childCount(), 1);
                EXPECT_EQ(surface->firstChild()->childCount(), 1);
            } else {
                surface.reset();
                EXPECT_EQ(content->parent(), owner.get());
                surface.reset(registry.createOutputRoot(chart::LayerPlane::Profiles));
                EXPECT_EQ(surface->firstChild(), content);
            }
        }
    }
}

namespace {
MappingFrameContext footprintFrame() {
    MappingFrameContext f;
    f.activeTimeframeMs = 1000;
    f.surfaceBounds = {0, 0, 200, 180};
    f.surfaceDpr = 1;
    f.viewportValid = true;
    auto& r = f.raster;
    r.valid = true; r.dpr = 1; r.tick = 1; r.tfMs = 1000;
    r.rowPx = 18; r.rowPxF = 18; r.colPx = 100; r.colPxF = 100;
    r.drawnStartMs = 0; r.drawnEndMs = 2000; r.drawnMinPrice = 95; r.drawnMaxPrice = 105;
    r.topF = 1890; r.topRowIndex = 1890; r.heightDev = 180; r.widthDev = 200;
    return f;
}
FlowSeriesBuffer::Series footprintSeries(double nativeTick = 0.5) {
    FlowSeriesBuffer::Series series;
    auto& b = series.bars[0].bar;
    b.startMs = 0; b.timeframeMs = 1000; b.nativeTick = nativeTick;
    b.baseScale = 100; b.lowRow = int64_t(100 / nativeTick);
    b.rows = {{0, 110, 210}, {1, 130, 230}, {2, 170, 270}};
    b.sellVol = 410; b.buyVol = 710; b.delta = 300; b.maxRowVol = 440;
    return series;
}
chart::ChartFrame footprintChartFrame() {
    chart::ChartFrame frame;
    const auto source = footprintFrame();
    frame.context.raster = source.raster;
    frame.context.surfaceBounds = source.surfaceBounds;
    frame.context.surfaceDpr = source.surfaceDpr;
    frame.context.time.activeTimeframeMs = source.activeTimeframeMs;
    frame.context.itemBounds = frame.context.surfaceBounds;
    frame.context.overlays.footprint = true;
    return frame;
}
TEST(FootprintCells, BinsToDrawnTickAndRetainsExactTotals) {
    auto out = std::make_unique<chart::FlowSnapshot>();
    ASSERT_TRUE(chart::FlowFeed::bin(*out, footprintSeries(), footprintFrame()));
    ASSERT_EQ(out->barCount, 1); ASSERT_EQ(out->cellCount, 2);
    EXPECT_EQ(out->cells[0].row, 100); EXPECT_EQ(out->cells[0].span, 1);
    EXPECT_EQ(out->cells[0].bidVol, 240); EXPECT_EQ(out->cells[0].askVol, 440);
    EXPECT_EQ(out->cells[1].bidVol, 170); EXPECT_EQ(out->cells[1].askVol, 270);
    EXPECT_EQ(out->bars[0].bidVol, 410); EXPECT_EQ(out->bars[0].askVol, 710);
    EXPECT_EQ(out->bars[0].delta, 300); EXPECT_EQ(out->bars[0].maxRowVol, 680);
}
sentinel::flow::FlowBar withdrawnFlowBar(int64_t start) {
    // Withdrawing the last provisional fill publishes just the bucket and its scales.
    sentinel::flow::FlowBar bar;
    bar.startMs = start; bar.timeframeMs = 1000;
    bar.nativeTick = .01; bar.priceScale = 100; bar.baseScale = 100; bar.quoteScale = 100;
    return bar;
}
FlowSeriesBuffer::Series lockableSeries(double nativeTick = 1) {
    auto series = footprintSeries(nativeTick);
    auto& bar = series.bars[0].bar;
    bar.priceScale = 1000;
    bar.baseVolume = bar.sellVol + bar.buyVol;
    return series;
}
TEST(FootprintFixed, ManualMenuOnlyOffersWholeVisibleTradeIntervals) {
    using Step = chart::FootprintStep;
    using namespace chart::footprint;
    auto frame = footprintFrame();
    auto series = lockableSeries();
    auto &first = series.bars[0].bar;
    first.nativeTick = .1;
    first.priceScale = 100;
    auto &second = series.bars[1000].bar;
    second = first;
    second.startMs = 1000;
    second.nativeTick = .25;
    second.priceScale = 1000;
    frame.raster = chart_raster::computeRaster({0, 2000, 0, 40, {}, 1000, 2, 300, 119, 1.25}, {});
    const auto grid = manualGrid(series, frame);
    ASSERT_EQ(grid.minimum, (Step{1, 2}));
    const auto choices = manualSteps(grid, {7, 2});
    ASSERT_GE(choices.size(), 3u);
    EXPECT_EQ(choices.front(), grid.minimum);
    EXPECT_EQ(choices[1], (Step{1, 1}));
    EXPECT_NE(std::find(choices.begin(), choices.end(), (Step{7, 2})), choices.end());
    for (const auto price : choices) {
        EXPECT_TRUE(price.multipleOf({1, 10}));
        EXPECT_TRUE(price.multipleOf({1, 4}));
    }
    second.buyVol += 1;
    EXPECT_TRUE(manualSteps(manualGrid(series, frame), {1, 1}).empty());
    frame.viewportValid = true;
    frame.viewportTimeStart = 0;
    frame.viewportTimeEnd = 1000;
    EXPECT_EQ(manualGrid(series, frame).minimum, (Step{1, 10})) << "bad overscan must not disable visible prices";
    EXPECT_EQ((Step{INT64_MAX, 1}.commonMultiple({2, 1})), Step{});
    EXPECT_TRUE(manualSteps({Step{INT64_MAX, 1}, 100}, {}).empty());
}

TEST(FootprintFixed, MixedWholeNativeBinsStayOnTenWhateverTheCameraTick) {
    auto frame = footprintFrame();
    auto series = lockableSeries();
    int64_t start = 0;
    for (int step : {1, 2, 5}) {
        auto& bar = series.bars[start].bar;
        bar = series.bars[0].bar;
        bar.startMs = start; bar.nativeTick = step; bar.lowRow = -1;
        bar.priceScale = step == 2 ? 1000 : 100;
        start += 1000;
    }
    auto out = std::make_unique<chart::FlowSnapshot>();
    for (double tick : {1., 2., 5., 3., 20., 0.}) {
        SCOPED_TRACE(tick);
        frame.raster = chart_raster::computeRaster({0, 3000, 0, 40, {}, 1000, tick, 300, 119, 1.25}, {});
        // A window on both sides of zero.
        frame.raster.drawnMinPrice = -20; frame.raster.drawnMaxPrice = 20;
        ASSERT_TRUE(chart::FlowFeed::binFixed(*out, series, frame, {10, 1}));
        EXPECT_EQ(out->tick, frame.raster.tick);
        EXPECT_EQ(out->rowPrice(), 10);
        ASSERT_EQ(out->barCount, 3);
        ASSERT_EQ(out->cellCount, 6);
        for (const auto& bar : std::span(out->bars).first(3)) {
            ASSERT_EQ(bar.cellCount, 2);
            const auto* rows = &out->cells[size_t(bar.firstCell)];
            EXPECT_EQ(rows[0].row, -1); EXPECT_EQ(rows[1].row, 0);
            EXPECT_EQ(rows[0].span, 1); EXPECT_EQ(rows[1].span, 1);
            EXPECT_EQ(rows[0].bidVol, 110); EXPECT_EQ(rows[0].askVol, 210);
            EXPECT_EQ(rows[1].bidVol, 300); EXPECT_EQ(rows[1].askVol, 500);
            EXPECT_EQ(bar.bidVol, 410); EXPECT_EQ(bar.askVol, 710);
            EXPECT_EQ(bar.maxSideVol, 500); EXPECT_EQ(bar.maxRowVol, 800);
        }
    }
}

TEST(FootprintFixed, OnlyUniformVisibleActualSpansAreCapturable) {
    auto out = std::make_unique<chart::FlowSnapshot>();
    auto frame = footprintFrame();
    frame.raster.colPxF = 50; frame.raster.rowPxF = 2;
    auto series = lockableSeries(2);
    const auto add = [&](int64_t start, double tick) {
        auto& bar = series.bars[start].bar;
        bar = lockableSeries(tick).bars[0].bar; bar.startMs = start;
    };
    add(-3000, .25);
    add(-1000, 1);
    add(2000, .3);
    ASSERT_TRUE(chart::FlowFeed::bin(*out, series, frame));
    EXPECT_EQ(out->bandRows, 3);
    ASSERT_TRUE(out->grouping.canLock());
    EXPECT_EQ(out->grouping.step, (chart::FootprintStep{4, 1})) << "three drawn ticks round up to two whole native bins";
    add(1000, 1);
    ASSERT_TRUE(chart::FlowFeed::bin(*out, series, frame));
    EXPECT_FALSE(out->grouping.canLock());
    EXPECT_EQ(out->grouping.issue, chart::FootprintRowIssue::Mixed);
    series.bars[1000].bar = withdrawnFlowBar(1000);
    ASSERT_TRUE(chart::FlowFeed::bin(*out, series, frame));
    EXPECT_TRUE(out->grouping.canLock());
    EXPECT_DOUBLE_EQ(out->grouping.step.price(), 4);
    frame.raster.drawnMinPrice = 200; frame.raster.drawnMaxPrice = 210;
    ASSERT_TRUE(chart::FlowFeed::bin(*out, series, frame));
    EXPECT_FALSE(out->grouping.canLock());
    frame.raster = chart_raster::computeRaster({0, 2000, 95, 105, {}, 1000, 0, 200, 180, 1}, {});
    ASSERT_TRUE(chart::FlowFeed::bin(*out, series, frame));
    EXPECT_TRUE(out->grouping.canLock());
    EXPECT_DOUBLE_EQ(out->grouping.step.price(), 2);
    frame.raster = chart_raster::computeRaster({0, 2000, 95, 105, {}, 1000, 3, 200, 180, 1}, {});
    ASSERT_TRUE(chart::FlowFeed::bin(*out, series, frame));
    EXPECT_FALSE(out->grouping.canLock());
    EXPECT_EQ(out->grouping.issue, chart::FootprintRowIssue::Incompatible) << "valid rows on a conflicting supplied tick";
    series.bars[0].bar.nativeTick = 1;
    series.bars[0].bar.lowRow = 100;
    series.bars[1000].bar.nativeTick = 2;
    ASSERT_TRUE(chart::FlowFeed::bin(*out, series, frame));
    EXPECT_TRUE(out->grouping.canLock()) << "a withdrawn bar cannot conflict with the supplied tick";
}

TEST(FootprintFixed, FractionalPanAndPriceZoomKeepBothSidesOnTheAbsoluteGrid) {
    auto series = lockableSeries(.01);
    auto& bar = series.bars[0].bar;
    bar.lowRow = 9995;
    bar.rows = {{0, 1, 17}, {4, 2, 16}, {5, 3, 15}, {6, 4, 14}, {14, 5, 13}, {15, 6, 12}, {25, 200, 201}};
    bar.sellVol = 221; bar.buyVol = 288; bar.delta = 67; bar.baseVolume = 509;
    const chart::FlowCell expected[] = {{999, 1, 3, 33}, {1000, 1, 12, 42}, {1001, 1, 6, 12}, {1002, 1, 200, 201}};
    auto frame = footprintFrame();
    auto out = std::make_unique<chart::FlowSnapshot>();
    for (double tick : {.03, .2, 0.}) {
        frame.raster = chart_raster::computeRaster({0, 1000, 99.85, 100.4, {}, 1000, tick, 117, 172, 1.25}, {});
        for (double from : {99.99, 100.101, 100.061, 99.99}) {
            frame.raster.drawnMinPrice = from;
            frame.raster.drawnMaxPrice = from + .08;
            ASSERT_TRUE(chart::FlowFeed::binFixed(*out, series, frame, {10, 100}));
            ASSERT_EQ(out->barCount, 1);
            EXPECT_EQ(out->rowPrice(), .1);
            EXPECT_EQ(out->bars[0].maxSideVol, 201);
            EXPECT_EQ(out->bars[0].maxRowVol, 401);
            EXPECT_EQ(out->bars[0].delta, 67);
            int used = 0;
            for (const auto& row : expected) {
                if (double(row.row + 1) / 10 <= out->low || double(row.row) / 10 >= out->high) continue;
                ASSERT_LT(used, out->cellCount);
                const auto& cell = out->cells[size_t(used++)];
                EXPECT_EQ(cell.row, row.row);
                EXPECT_EQ(cell.bidVol, row.bidVol);
                EXPECT_EQ(cell.askVol, row.askVol);
            }
            EXPECT_EQ(out->cellCount, used);
        }
    }
}

TEST(FootprintFixed, InvalidOrIncompatibleVisibleBarsPauseTheWholeWindow) {
    using Issue = chart::FootprintRowIssue;
    auto frame = footprintFrame();
    auto series = lockableSeries();
    auto& bar = series.bars[1000].bar;
    const auto reset = [&] { bar = series.bars[0].bar; bar.startMs = 1000; };
    auto out = std::make_unique<chart::FlowSnapshot>();
    const auto check = [&](Issue expected = Issue::Invalid) {
        ASSERT_TRUE(chart::FlowFeed::binFixed(*out, series, frame, {5, 1}));
        EXPECT_TRUE(out->grouping.fixed);
        EXPECT_EQ(out->grouping.issue, expected);
        EXPECT_EQ(out->rowPrice(), 5);
        EXPECT_EQ(out->barCount, 0);
        EXPECT_EQ(out->cellCount, 0);
        EXPECT_EQ(out->truncatedBars, 0);
        ASSERT_TRUE(chart::FlowFeed::bin(*out, series, frame));
        if (expected == Issue::Invalid) EXPECT_FALSE(out->grouping.canLock());
    };
    reset(); bar.nativeTick = 2; bar.lowRow = 50; check(Issue::Incompatible);
    reset(); bar.rows[0].bidVol = -1; check();
    reset(); bar.rows[2].askVol = INT64_MAX; check();
    reset(); bar.rows[1].offset = 0; check();
    reset(); bar.delta = 0; check();
    reset(); bar.sellVol += 1; bar.buyVol -= 1; bar.delta -= 2; check();
    reset(); bar.baseVolume -= 1; check();
    reset(); bar.priceScale = 0; check();
    reset(); bar.nativeTick = .0015; check();
    reset(); bar.lowRow = INT64_MIN; check();
    reset(); bar.timeframeMs = 0; check();
    reset(); bar.rows.resize(65536); check();
    reset();
    ASSERT_TRUE(chart::FlowFeed::binFixed(*out, series, frame, {500, 100}));
    EXPECT_FALSE(out->grouping.paused());
    EXPECT_EQ(out->cellCount, 2);
    EXPECT_EQ(out->grouping.step, (chart::FootprintStep{5, 1}));
    ASSERT_FALSE(chart::FlowFeed::binFixed(*out, series, frame, {5, 0}));
    EXPECT_FALSE(out->valid);
    EXPECT_EQ(out->barCount, 0);
}

TEST(FootprintFixed, ActualClippedCapacityIsAllOrNoneAndRecovers) {
    auto frame = footprintFrame();
    frame.raster = chart_raster::computeRaster({0, 4000, 0, 32768, {}, 1000, 1, 400, 32768, 1}, {});
    auto series = lockableSeries();
    auto& first = series.bars[0].bar;
    first.lowRow = 0; first.rows.clear();
    for (int i = 0; i < 32769; ++i) first.rows.push_back({uint16_t(i), 1, i == 32768 ? 100 : 2});
    first.sellVol = 32769; first.buyVol = 32768 * 2 + 100;
    first.delta = first.buyVol - first.sellVol; first.baseVolume = first.sellVol + first.buyVol;
    for (int i : {-1, 1, 2, 3, 4}) {
        auto& copy = series.bars[i * 1000].bar;
        copy = first; copy.startMs = i * 1000;
    }
    auto out = std::make_unique<chart::FlowSnapshot>();
    const auto publish = [&] { return chart::FlowFeed::binFixed(*out, series, frame, {1, 1}); };
    ASSERT_TRUE(publish());
    EXPECT_EQ(out->cellCount, chart::FlowSnapshot::kMaxCells);
    ASSERT_EQ(out->barCount, 4);
    EXPECT_EQ(out->bars[0].startMs, 0); EXPECT_EQ(out->bars[3].startMs, 3000);
    EXPECT_EQ(out->bars[0].maxSideVol, 100);
    EXPECT_EQ(out->bars[0].maxRowVol, 101);
    EXPECT_EQ(out->bars[0].askVol, 32768 * 2 + 100);
    EXPECT_EQ(out->truncatedBars, 0);
    EXPECT_FALSE(out->grouping.paused());
    for (int i : {1, 2, 3}) series.bars[i * 1000].bar.rows.back().offset = 32769;
    frame.raster.drawnMaxPrice = 32768.25;
    ASSERT_TRUE(publish());
    EXPECT_EQ(out->grouping.issue, chart::FootprintRowIssue::Capacity);
    EXPECT_EQ(out->barCount, 0); EXPECT_EQ(out->cellCount, 0);
    EXPECT_EQ(out->truncatedBars, 0);
    frame.raster.drawnMaxPrice = 32768;
    footprintAllocations = 0; footprintCounting = true;
    const bool valid = publish();
    footprintCounting = false;
    EXPECT_TRUE(valid); EXPECT_EQ(footprintAllocations.load(), 0u);
    EXPECT_EQ(out->cellCount, chart::FlowSnapshot::kMaxCells);
    EXPECT_FALSE(out->grouping.paused());
    frame.raster.drawnMaxPrice = 32768.25;
    ASSERT_TRUE(chart::FlowFeed::bin(*out, series, frame));
    EXPECT_FALSE(out->grouping.fixed);
    EXPECT_GT(out->cellCount, 0);
}

TEST(FootprintFixed, ReverseZoomAndSpineReturnToTheColdGlyphs) {
    ChartTextAtlas atlas;
    ChartTextAtlas::BuildParams params;
    params.fontPath = testpaths::qsource("resources/fonts/RobotoMono/RobotoMono-Regular.ttf");
    params.fontPx = 64; params.charset = "0123456789.<>kMBT";
    ASSERT_TRUE(atlas.build(params));
    for (double dpr : {1., 1.25, 2.}) {
        SCOPED_TRACE(dpr);
        chart::FootprintCellsLayer layer;
        auto& look = layer.presentation();
        look.enabled = true; look.spineCandles = false;
        std::unique_ptr<QSGNode> root(layer.createContainer());
        ChartTextRenderer text;
        chart::LayerNodeContext context{nullptr, root.get(), text, atlas, true};
        auto mapping = footprintFrame();
        auto frame = footprintChartFrame();
        auto series = footprintSeries(1);
        auto& bar = series.bars[0].bar;
        bar.priceScale = 100; bar.baseScale = 1000;
        bar.rows = {{0, 67, 89}}; // Both magnitudes need five characters even in Compact.
        bar.sellVol = 67; bar.buyVol = 89; bar.delta = 22; bar.baseVolume = 156;
        const auto draw = [&](int columns, int tf, int low, int high, int height) {
            bar.lowRow = (low + high) / 2;
            bar.timeframeMs = frame.context.time.activeTimeframeMs = mapping.activeTimeframeMs = tf;
            mapping.raster = chart_raster::computeRaster({0, tf * columns, double(low), double(high), {}, double(tf), 0,
                                                         1053, double(height), dpr}, {});
            frame.context.raster = mapping.raster;
            frame.context.surfaceBounds = {0, 0, 1053, double(height)};
            frame.context.surfaceDpr = dpr;
            ASSERT_TRUE(chart::FlowFeed::binFixed(layer.mailbox().back(), series, mapping, {1, 1}));
            layer.mailbox().post();
            layer.sync(frame); layer.updateNodes(frame, context); layer.submitLabels(frame, context);
            ASSERT_TRUE(layer.drawing());
        };
        const auto tight = [&] { draw(12, 900000, 47000, 47200, 4000); };
        tight();
        EXPECT_FALSE(layer.drawingNumbers());
        draw(9, 900000, 47000, 47200, 4000);
        EXPECT_TRUE(layer.drawingNumbers());
        tight();
        EXPECT_FALSE(layer.drawingNumbers());
        look.numbers = false; tight();
        EXPECT_FALSE(layer.drawingNumbers());
        look.numbers = true; tight();
        EXPECT_FALSE(layer.drawingNumbers());
        const auto oneSecond = [&] { draw(9, 1000, 46921, 46955, 754); };
        look.spineCandles = true;
        oneSecond();
        ASSERT_TRUE(layer.drawingNumbers());
        const auto cold = layer.glyphs();
        const auto fit = layer.textFit();
        look.spineCandles = false;
        oneSecond();
        EXPECT_GT(layer.textFit().sizePx, fit.sizePx);
        look.spineCandles = true;
        oneSecond();
        EXPECT_EQ(layer.textFit(), fit);
        ASSERT_EQ(layer.glyphs().size(), cold.size());
        for (size_t i = 0; i < cold.size(); ++i) {
            EXPECT_EQ(layer.glyphs()[i].uv, cold[i].uv);
            EXPECT_EQ(layer.glyphs()[i].rect, cold[i].rect);
            EXPECT_EQ(layer.glyphs()[i].debugAnchor, cold[i].debugAnchor);
        }
        look.spineCandles = false;
        // Either half may clip at the left edge. Both need five characters
        // in full (12.3k) and only three in compact (12k).
        bar.rows = {{0, 12'300'000, 12'300'000}};
        bar.sellVol = bar.buyVol = 12'300'000; bar.delta = 0;
        bar.baseVolume = bar.buyVol + bar.sellVol;
        tight();
        ASSERT_TRUE(layer.drawingNumbers());
        const auto compact = layer.glyphs();
        const auto compactFit = layer.textFit();
        EXPECT_EQ(compactFit.form, int(chart::NumberForm::Compact));
        for (int columns : {9, 20, 9}) {
            draw(columns, 900000, 47000, 47200, 4000);
            if (columns == 9) EXPECT_EQ(layer.textFit().form, int(chart::NumberForm::Full));
            else EXPECT_FALSE(layer.drawingNumbers());
            tight();
            EXPECT_EQ(layer.textFit(), compactFit);
            ASSERT_EQ(layer.glyphCount(), compact.size());
            for (size_t i = 0; i < compact.size(); ++i) {
                EXPECT_EQ(layer.glyphs()[i].uv, compact[i].uv);
                EXPECT_EQ(layer.glyphs()[i].rect, compact[i].rect);
            }
        }
    }
}
TEST(FootprintCells, FreshOneSecondViewKeepsNativeRowsBeforeAnyTickIsOffered) {
    auto frame = footprintFrame();
    chart_raster::RasterInputs in{0, 9000, 46921, 46955, {}, 1000, 0, 1053, 675, 1};
    frame.raster = chart_raster::computeRaster(in, {});
    ASSERT_TRUE(frame.raster.valid);
    EXPECT_EQ(frame.raster.rowPxF, 1);
    EXPECT_DOUBLE_EQ(frame.raster.tick, 34. / 675);
    auto series = footprintSeries(1);
    auto& first = series.bars[0].bar;
    first.priceScale = 100;
    first.lowRow = 46932;
    for (int i = -9; i < 18; ++i) {
        auto& bar = series.bars[i * 1000].bar;
        bar = first;
        bar.startMs = i * 1000;
    }
    auto out = std::make_unique<chart::FlowSnapshot>();
    const auto check = [&] {
        ASSERT_TRUE(chart::FlowFeed::bin(*out, series, frame));
        EXPECT_EQ(out->tick, frame.raster.tick);
        EXPECT_EQ(out->visibleBarCount, 9);
        EXPECT_EQ(out->skippedBars, 0);
        EXPECT_EQ(out->truncatedBars, 0);
        EXPECT_EQ(out->barCount, 27);
        EXPECT_EQ(out->bandRows, 1);
        ASSERT_EQ(out->cellCount, 81);
        EXPECT_EQ(out->cells[0].row, 46932);
        EXPECT_EQ(out->cells[0].bidVol, 110);
        EXPECT_EQ(out->cells[0].askVol, 210);
        EXPECT_EQ(out->bars[0].bidVol, 410);
        EXPECT_EQ(out->bars[0].askVol, 710);
    };
    check();
    in.tick = frame.raster.tick; // An explicit incompatible tick must still skip the bars.
    frame.raster = chart_raster::computeRaster(in, {});
    ASSERT_TRUE(chart::FlowFeed::bin(*out, series, frame));
    EXPECT_EQ(out->skippedBars, 27);
    EXPECT_EQ(out->cellCount, 0);
    in.tick = 1;
    frame.raster = chart_raster::computeRaster(in, {});
    check();
}
TEST(FootprintCells, OnlyVisibleNativeStepsSetTheGridAndCoarseRowsStayWhole) {
    auto frame = footprintFrame();
    frame.raster = chart_raster::computeRaster({0, 2000, 0, 1, {}, 1000, 0, 100, 210, 1}, {});
    auto series = footprintSeries(.02);
    auto& first = series.bars[0].bar;
    first.priceScale = 100;
    first.lowRow = -1;
    auto& next = series.bars[1000].bar;
    next = first; next.startMs = 1000; next.nativeTick = .03; next.lowRow = 1;
    auto& margin = series.bars[2000].bar;
    margin = first; margin.startMs = 2000; margin.nativeTick = .005; margin.priceScale = 1000;
    auto out = std::make_unique<chart::FlowSnapshot>();
    ASSERT_TRUE(chart::FlowFeed::bin(*out, series, frame));
    EXPECT_DOUBLE_EQ(out->rowPrice(), .01);
    EXPECT_EQ(out->bandRows, 3) << "one cent at 2.1 pixels";
    ASSERT_EQ(out->barCount, 3);
    const auto& a = out->bars[0];
    const auto& b = out->bars[1];
    ASSERT_EQ(a.cellCount, 2);
    const auto* cells = &out->cells[size_t(a.firstCell)];
    EXPECT_EQ(cells[0].row, -4);
    EXPECT_EQ(cells[0].span, 4);
    EXPECT_EQ(cells[0].bidVol, 110);
    EXPECT_EQ(cells[0].askVol, 210);
    EXPECT_EQ(cells[1].row, 0);
    EXPECT_EQ(cells[1].bidVol, 300);
    EXPECT_EQ(cells[1].askVol, 500);
    ASSERT_EQ(b.cellCount, 3);
    for (int i = 0; i < b.cellCount; ++i) {
        const auto& cell = out->cells[size_t(b.firstCell + i)];
        EXPECT_EQ(cell.row, (i + 1) * 3);
        EXPECT_EQ(cell.span, 3);
        EXPECT_EQ(cell.bidVol, next.rows[size_t(i)].bidVol);
        EXPECT_EQ(cell.askVol, next.rows[size_t(i)].askVol);
    }
    const auto& fine = out->bars[2];
    ASSERT_EQ(fine.cellCount, 2);
    EXPECT_EQ(out->cells[size_t(fine.firstCell)].row, -3);
    EXPECT_EQ(out->cells[size_t(fine.firstCell + 1)].askVol, 500);
    frame.viewportTimeStart = 1000; frame.viewportTimeEnd = 2000;
    ASSERT_TRUE(chart::FlowFeed::bin(*out, series, frame));
    EXPECT_EQ(out->visibleBarCount, 1);
    EXPECT_DOUBLE_EQ(out->rowPrice(), .03) << "a partial column outside the viewport cannot refine the grid";
}
TEST(FootprintCells, DragUsesTheBarsOnScreenBeforeTheViewportCommits) {
    auto frame = footprintFrame();
    frame.viewportTimeStart = 1000; frame.viewportTimeEnd = 2000;
    frame.viewportDragging = true;
    frame.viewportPanVisualOffset = {100, 0};
    frame.raster = chart_raster::computeRaster({1000, 2000, 95, 105, frame.viewportPanVisualOffset,
                                                1000, 0, 100, 190, 1}, {});
    ASSERT_EQ(frame.raster.drawnStartMs, 0);
    ASSERT_EQ(frame.raster.drawnEndMs, 1000);
    auto series = footprintSeries(1);
    series.bars[0].bar.priceScale = 100;
    auto out = std::make_unique<chart::FlowSnapshot>();
    ASSERT_TRUE(chart::FlowFeed::bin(*out, series, frame));
    EXPECT_EQ(out->visibleBarCount, 1);
    EXPECT_EQ(out->rowPrice(), 1);
    EXPECT_EQ(out->skippedBars, 0);
    EXPECT_EQ(out->cellCount, 3);
    EXPECT_DOUBLE_EQ(out->maxRowVolume, 4.4);
}
TEST(FootprintCells, BadSourcesCannotRefineOrWithdrawAValidFractionalGrid) {
    auto frame = footprintFrame();
    frame.raster = chart_raster::computeRaster({0, 2000, 99, 101, {}, 1000, 0, 200, 350, 1}, {});
    auto series = footprintSeries(.125);
    auto& good = series.bars[1000].bar;
    good = series.bars[0].bar; good.startMs = 1000; good.priceScale = 1000;
    auto& bad = series.bars[0].bar;
    const auto reset = [&] {
        bad = good; bad.startMs = 0; bad.nativeTick = .001; bad.lowRow = 100000;
    };
    auto out = std::make_unique<chart::FlowSnapshot>();
    const auto check = [&](bool oversized = false) {
        ASSERT_TRUE(chart::FlowFeed::bin(*out, series, frame));
        EXPECT_TRUE(out->valid);
        EXPECT_EQ(out->visibleBarCount, 2);
        EXPECT_EQ(out->skippedBars, oversized ? 0 : 1);
        EXPECT_EQ(out->truncatedBars, oversized ? 1 : 0);
        EXPECT_EQ(out->rowPrice(), .125);
        EXPECT_EQ(out->bandRows, 1);
        ASSERT_EQ(out->barCount, 1);
        ASSERT_EQ(out->cellCount, 3);
        EXPECT_EQ(out->bars[0].startMs, 1000);
        EXPECT_EQ(out->cells[0].row, 800);
        EXPECT_EQ(out->cells[2].askVol, 270);
    };
    for (double invalid : {0., -1., .0015, 1e30, std::numeric_limits<double>::infinity(),
                           std::numeric_limits<double>::quiet_NaN()}) {
        reset(); bad.nativeTick = invalid; check();
    }
    reset(); bad.priceScale = 0; check();
    reset(); bad.baseScale = 0; check();
    reset(); bad.timeframeMs = 60000; check();
    reset(); bad.rows.clear(); check();
    reset(); bad.rows[1].askVol = -1; check();
    reset(); bad.rows[2].bidVol = INT64_MAX; check();
    reset(); bad.rows[2].offset = UINT16_MAX; check();
    reset(); bad.lowRow = INT64_MAX; check();
    reset(); bad.lowRow = INT64_MIN; check();
    reset(); bad.nativeTick = 0x1p52; check(); // tick fits the scale, occupied prices overflow it
    reset(); bad.rows.resize(65537); check(true);
    series.bars.erase(1000);
    ASSERT_TRUE(chart::FlowFeed::bin(*out, series, frame));
    EXPECT_EQ(out->rowPrice(), 0);
    EXPECT_EQ(out->visibleBarCount, 1);
    EXPECT_EQ(out->truncatedBars, 1);
    EXPECT_EQ(out->cellCount, 0);
}
TEST(FootprintCells, WithdrawalsKeepEmptyColumnsWithoutChoosingTheNativeGrid) {
    for (double tick : {0., 1.}) {
        SCOPED_TRACE(tick);
        auto frame = footprintFrame();
        frame.raster = chart_raster::computeRaster({0, 2000, 95, 105, {}, 1000, tick, 200, 200, 1}, {});
        auto series = footprintSeries(1);
        series.bars[0].bar.priceScale = 100;
        series.bars[1000].bar = withdrawnFlowBar(1000);
        chart::FootprintPresentation look;
        look.enabled = true;
        chart::FlowMailbox mailbox(&look.coverage);
        auto out = std::make_unique<chart::FlowSnapshot>();
        const auto publish = [&] {
            ASSERT_TRUE(chart::FlowFeed::bin(mailbox.back(), series, frame));
            ASSERT_TRUE(mailbox.post());
            ASSERT_TRUE(mailbox.take(out));
            EXPECT_EQ(out->visibleBarCount, 2);
            EXPECT_EQ(out->skippedBars, 0);
            EXPECT_EQ(out->truncatedBars, 0);
            EXPECT_EQ(out->barCount, 2);
        };
        publish();
        EXPECT_EQ(out->rowPrice(), 1);
        EXPECT_EQ(out->cellCount, 3);
        EXPECT_EQ(out->bars[1].startMs, 1000);
        EXPECT_EQ(out->bars[1].baseScale, 100);
        EXPECT_EQ(out->bars[1].cellCount, 0);
        EXPECT_TRUE(look.spineBar(frame.raster, 0));
        EXPECT_FALSE(look.spineBar(frame.raster, 1000));
        series.bars[0].bar = withdrawnFlowBar(0);
        publish();
        EXPECT_EQ(out->rowPrice(), tick);
        EXPECT_EQ(out->cellCount, 0);
        EXPECT_EQ(out->maxRowVolume, 0);
        EXPECT_EQ(look.coverage.barCount, 0);
        EXPECT_FALSE(look.spine(frame.raster));
        for (int i = 0; i < out->barCount; ++i) {
            const auto& column = out->bars[size_t(i)];
            EXPECT_EQ(column.startMs, i * 1000);
            EXPECT_EQ(column.cellCount, 0);
            EXPECT_EQ(column.bidVol, 0);
            EXPECT_EQ(column.askVol, 0);
            EXPECT_EQ(column.maxRowVol, 0);
        }
    }
}
TEST(FootprintCells, NoNativeRowsInViewIgnoresDrawnMarginsAndCountsMalformedBars) {
    auto frame = footprintFrame();
    frame.raster = chart_raster::computeRaster({0, 2000, 95, 105, {}, 1000, 0, 200, 200, 1}, {});
    frame.viewportTimeStart = 1000; frame.viewportTimeEnd = 2000;
    auto series = footprintSeries(1);
    series.bars[0].bar.priceScale = 100; // drawn margin outside the requested window
    auto out = std::make_unique<chart::FlowSnapshot>();
    const auto check = [&](int visible, int empty, int invalid, int oversized = 0) {
        ASSERT_TRUE(chart::FlowFeed::bin(*out, series, frame));
        EXPECT_EQ(out->rowPrice(), 0);
        EXPECT_EQ(out->cellCount, 0);
        EXPECT_EQ(out->visibleBarCount, visible);
        EXPECT_EQ(out->barCount, empty);
        EXPECT_EQ(out->skippedBars, invalid);
        EXPECT_EQ(out->truncatedBars, oversized);
    };
    check(0, 0, 0);
    auto& bar = series.bars[1000].bar;
    bar = withdrawnFlowBar(1000); check(1, 1, 0);
    EXPECT_EQ(out->bars[0].startMs, 1000);
    bar.baseScale = 0; check(1, 0, 1);
    bar = withdrawnFlowBar(1000); bar.priceScale = 0; check(1, 0, 1);
    bar = withdrawnFlowBar(1000); bar.nativeTick = .015; check(1, 0, 1);
    bar = withdrawnFlowBar(1000); bar.sellVol = 1; check(1, 0, 1);
    bar = withdrawnFlowBar(1000); bar.rows.resize(65536); check(1, 0, 0, 1);
    bar = withdrawnFlowBar(1000); bar.timeframeMs = 0;
    ASSERT_TRUE(chart::FlowFeed::bin(*out, series, frame));
    EXPECT_EQ(out->skippedBars, 1) << "a missing timeframe cannot turn a bad bar into margin";
}
TEST(FootprintCells, AnEqualRealTickRejectsPixelFallbackCellsCoverageAndEmptyState) {
    chart::FootprintCellsLayer layer;
    auto& look = layer.presentation();
    look.enabled = true;
    auto mapping = footprintFrame();
    chart_raster::RasterInputs in{0, 2000, 95, 105, {}, 1000, 0, 200, 200, 1};
    mapping.raster = chart_raster::computeRaster(in, {});
    auto frame = footprintChartFrame();
    frame.context.raster = mapping.raster;
    auto series = footprintSeries(.05);
    series.bars[0].bar.priceScale = 100;
    ASSERT_TRUE(chart::FlowFeed::bin(layer.mailbox().back(), series, mapping));
    layer.mailbox().post();
    layer.sync(frame);
    ASSERT_TRUE(layer.drawing());
    ASSERT_TRUE(look.spineBar(frame.context.raster, 0));
    in.tick = mapping.raster.tick;
    frame.context.raster = chart_raster::computeRaster(in, {});
    layer.sync(frame);
    EXPECT_FALSE(layer.drawing());
    EXPECT_FALSE(look.spineBar(frame.context.raster, 0));
    auto supplied = mapping;
    supplied.raster = frame.context.raster;
    const auto revision = look.coverage.revision;
    const auto bounds = look.coverage.bars[0];
    ASSERT_TRUE(chart::FlowFeed::bin(layer.mailbox().back(), series, supplied));
    EXPECT_TRUE(layer.mailbox().post());
    EXPECT_EQ(look.coverage.bars[0], bounds);
    EXPECT_EQ(look.coverage.revision, revision + 1);
    layer.sync(frame);
    EXPECT_TRUE(layer.drawing());
    EXPECT_TRUE(look.spineBar(frame.context.raster, 0));
    ASSERT_TRUE(chart::FlowFeed::bin(layer.mailbox().back(), {}, mapping));
    layer.mailbox().post();
    layer.sync(frame);
    EXPECT_TRUE(layer.emptyStateText(frame).isEmpty());
    frame.context.raster = mapping.raster;
    layer.sync(frame);
    EXPECT_EQ(layer.emptyStateText(frame), "Footprint: loading trade data");
}
TEST(FootprintCells, CachedRowsReprojectThroughPriceZoomAndHeightResizeBeforeRebin) {
    ChartTextAtlas atlas;
    ChartTextAtlas::BuildParams params;
    params.fontPath = testpaths::qsource("resources/fonts/RobotoMono/RobotoMono-Regular.ttf");
    params.fontPx = 64; params.charset = "0123456789.<>kMBT";
    ASSERT_TRUE(atlas.build(params));
    auto series = footprintSeries(1);
    auto& bar = series.bars[0].bar;
    bar.priceScale = 100; bar.lowRow = 11;
    bar.rows = {{0, 100, 200}};
    bar.sellVol = 100; bar.buyVol = 200; bar.delta = 100; bar.baseVolume = 300;
    for (bool fixed : {false, true}) for (double tick : {0., 1.}) {
        SCOPED_TRACE(fixed);
        SCOPED_TRACE(tick);
        chart::FootprintCellsLayer layer;
        auto& look = layer.presentation();
        look.enabled = true; look.dustNotional = 0;
        std::unique_ptr<QSGNode> root(layer.createContainer());
        ChartTextRenderer text;
        chart::LayerNodeContext context{nullptr, root.get(), text, atlas, true};
        auto mapping = footprintFrame();
        auto frame = footprintChartFrame();
        chart_raster::RasterInputs in{0, 1000, 0, 34, {}, 1000, tick, 117, 675, 1};
        mapping.raster = chart_raster::computeRaster(in, {});
        const auto bin = [&] {
            auto& out = layer.mailbox().back();
            return fixed ? chart::FlowFeed::binFixed(out, series, mapping, {1, 1}) :
                           chart::FlowFeed::bin(out, series, mapping);
        };
        ASSERT_TRUE(bin());
        ASSERT_TRUE(layer.mailbox().post());
        const auto revision = look.coverage.revision;
        const auto drawCached = [&] {
            SCOPED_TRACE(in.maxPrice);
            SCOPED_TRACE(in.itemHeightLogical);
            auto& cam = frame.context.raster;
            cam = chart_raster::computeRaster(in, {});
            frame.context.surfaceBounds = {0, 0, in.itemWidthLogical, in.itemHeightLogical};
            layer.sync(frame); layer.updateNodes(frame, context); layer.submitLabels(frame, context);
            EXPECT_EQ(layer.current().tick, mapping.raster.tick);
            EXPECT_EQ(layer.current().rowPrice(), 1);
            EXPECT_TRUE(look.spineBar(cam, 0));
            EXPECT_TRUE(layer.drawing());
            EXPECT_TRUE(layer.drawingNumbers());
            ASSERT_EQ(layer.cards().size(), 1u);
            const double top = cam.yDev(12), bottom = cam.yDev(11);
            EXPECT_NEAR(layer.cards()[0].top(), top, 1e-9);
            EXPECT_NEAR(layer.cards()[0].bottom(), bottom, 1e-9);
            ASSERT_EQ(layer.vertexCount(), 24);
            auto* geometry = static_cast<QSGGeometryNode*>(root->firstChild())->geometry();
            const auto* vertices = geometry->vertexDataAsColoredPoint2D();
            EXPECT_FLOAT_EQ(vertices[12].y, float(top));
            EXPECT_FLOAT_EQ(vertices[13].y, float(bottom));
            ASSERT_EQ(layer.glyphCount(), 2u);
            for (const auto& glyph : layer.glyphs()) {
                EXPECT_GT(glyph.debugAnchor.y(), top);
                EXPECT_LT(glyph.debugAnchor.y(), bottom);
            }
        };
        drawCached();
        in.maxPrice = 30;
        drawCached(); // On the pixel camera only tick changes, even topF stays fixed.
        in.itemHeightLogical = 810;
        drawCached();
        mapping.raster = frame.context.raster;
        ASSERT_TRUE(bin());
        EXPECT_FALSE(layer.mailbox().post()) << "the same price bounds need no new candle coverage";
        EXPECT_EQ(look.coverage.revision, revision);
        layer.sync(frame);
        EXPECT_EQ(layer.current().tick, mapping.raster.tick);
        frame.context.raster.tickSupplied = true;
        frame.context.raster.tick = 2;
        layer.sync(frame);
        EXPECT_EQ(layer.drawing(), fixed);
        EXPECT_EQ(look.spineBar(frame.context.raster, 0), fixed);
        frame.context.raster = mapping.raster;
        frame.context.time.activeTimeframeMs = 60000;
        frame.context.raster.tfMs = 60000;
        layer.sync(frame);
        EXPECT_FALSE(layer.drawing());
        EXPECT_FALSE(look.spineBar(frame.context.raster, 0));
    }
}
TEST(FootprintCells, CoarseNativeBinSpansRowsWithoutInventingVolume) {
    auto out = std::make_unique<chart::FlowSnapshot>();
    ASSERT_TRUE(chart::FlowFeed::bin(*out, footprintSeries(2), footprintFrame()));
    ASSERT_EQ(out->cellCount, 3);
    for (int i = 0; i < out->cellCount; ++i) {
        EXPECT_EQ(out->cells[size_t(i)].row, 100 + i * 2);
        EXPECT_EQ(out->cells[size_t(i)].span, 2);
    }
    EXPECT_EQ(out->cells[0].bidVol, 110); EXPECT_EQ(out->cells[0].askVol, 210);
    EXPECT_EQ(out->bars[0].bidVol, 410);
}
TEST(FootprintCells, OffscreenRowsRemainInBarTotalsAndBarMaximum) {
    auto out = std::make_unique<chart::FlowSnapshot>();
    auto frame = footprintFrame(); frame.raster.drawnMinPrice = 100; frame.raster.drawnMaxPrice = 100.25;
    ASSERT_TRUE(chart::FlowFeed::bin(*out, footprintSeries(), frame));
    EXPECT_EQ(out->cellCount, 1);
    EXPECT_EQ(out->bars[0].bidVol, 410); EXPECT_EQ(out->bars[0].askVol, 710);
    EXPECT_EQ(out->bars[0].maxRowVol, 680);
}
TEST(FootprintCells, WindowNormalisationAccountsForEachBarsScale) {
    auto out = std::make_unique<chart::FlowSnapshot>();
    auto series = footprintSeries();
    auto second = series.bars[0];
    second.bar.startMs = 1000; second.bar.baseScale = 50;
    series.bars[1000] = second;
    ASSERT_TRUE(chart::FlowFeed::bin(*out, series, footprintFrame()));
    EXPECT_EQ(out->bars[0].maxSideVol, 440);
    chart::FootprintCellsLayer layer;
    layer.presentation().enabled = true;
    layer.presentation().dustNotional = 0;
    layer.mailbox().back() = *out; layer.mailbox().post();
    std::unique_ptr<QSGNode> root(layer.createContainer());
    ChartTextRenderer text; ChartTextAtlas atlas;
    chart::LayerNodeContext context{nullptr, root.get(), text, atlas, false};
    auto frame = footprintChartFrame();
    layer.sync(frame); layer.updateNodes(frame, context);
    auto* geometry = static_cast<QSGGeometryNode*>(root->firstChild())->geometry();
    auto* v = geometry->vertexDataAsColoredPoint2D();
    EXPECT_EQ(v[0].a, 255) << "opaque card covers heatmap";
    EXPECT_FLOAT_EQ(v[0].x, 0); EXPECT_FLOAT_EQ(v[2].x, 100);
    const auto share = [](const QSGGeometry::ColoredPoint2D& vertex) {
        return (vertex.a / 255. - chart::kFlowMinFillAlpha) / (1 - chart::kFlowMinFillAlpha);
    };
    EXPECT_FLOAT_EQ(v[14].x - v[12].x, v[20].x - v[18].x) << "a side fills its whole half whatever its volume";
    EXPECT_NEAR(share(v[12]) / share(v[18]), 240.0 / 440, .01) << "opacity tracks volume";
    EXPECT_FLOAT_EQ(v[14].x, 54.5); EXPECT_FLOAT_EQ(v[18].x, 55.5);
    EXPECT_DOUBLE_EQ(layer.cards().size(), 2);
    const double bidShare = share(v[12]), askShare = share(v[18]);
    layer.presentation().windowIntensity = true;
    layer.sync(frame); layer.updateNodes(frame, context);
    v = geometry->vertexDataAsColoredPoint2D();
    EXPECT_NEAR(share(v[12]), bidShare / 2, .01);
    EXPECT_NEAR(share(v[18]), askShare / 2, .01);
    EXPECT_EQ(v[0].a, 255);
}
// Bars are collected newest first, then outward from the view. Coverage must still ascend: a
// candle finds its spine by binary search.
TEST(FootprintCells, PublishedCoverageAscendsHoweverTheBarsWereCollected) {
    auto series = footprintSeries();
    const auto bar = series.bars[0];
    for (int i : {-2, -1, 1, 2, 3}) {
        series.bars[i * 1000] = bar;
        series.bars[i * 1000].bar.startMs = i * 1000;
    }
    series.bars[1000].bar = withdrawnFlowBar(1000); // no rows: no coverage
    chart::FootprintPresentation look;
    look.enabled = true;
    chart::FlowMailbox mailbox(&look.coverage);
    const auto frame = footprintFrame();
    ASSERT_TRUE(chart::FlowFeed::bin(mailbox.back(), series, frame));
    ASSERT_TRUE(mailbox.post());
    ASSERT_GE(look.coverage.barCount, 3) << "the view and overscan on both sides";
    EXPECT_LT(look.coverage.bars[0].from, 0);
    for (int i = 0; i < look.coverage.barCount; ++i) {
        const double from = look.coverage.bars[size_t(i)].from;
        if (i) EXPECT_LT(look.coverage.bars[size_t(i - 1)].from, from);
        EXPECT_TRUE(look.spineBar(frame.raster, from)) << from;
    }
    EXPECT_FALSE(look.spineBar(frame.raster, 1000));
}
TEST(FootprintCells, InvalidBarDoesNotWithdrawCompatibleBars) {
    auto out = std::make_unique<chart::FlowSnapshot>();
    auto series = footprintSeries(0.3);
    auto good = footprintSeries().bars[0]; good.bar.startMs = 1000;
    series.bars[1000] = good;
    ASSERT_TRUE(chart::FlowFeed::bin(*out, series, footprintFrame()));
    EXPECT_TRUE(out->valid); EXPECT_EQ(out->skippedBars, 1);
    ASSERT_EQ(out->barCount, 1); EXPECT_EQ(out->bars[0].startMs, 1000);
    EXPECT_EQ(out->bars[0].bidVol, 410); EXPECT_EQ(out->cellCount, 2);
}
TEST(FootprintCells, CapacityRetainsNearestBarsAndNeverPartialBarCells) {
    auto out = std::make_unique<chart::FlowSnapshot>();
    auto series = footprintSeries();
    auto frame = footprintFrame(); frame.raster.drawnEndMs = 9000000; frame.raster.widthDev = 900000;
    for (int i = -1000; i < 10000; ++i) {
        series.bars[i * 1000] = series.bars[0]; series.bars[i * 1000].bar.startMs = i * 1000;
    }
    ASSERT_TRUE(chart::FlowFeed::bin(*out, series, frame));
    EXPECT_TRUE(out->valid); EXPECT_EQ(out->barCount, chart::FlowSnapshot::kMaxBars);
    EXPECT_GT(out->truncatedBars, 0);
    EXPECT_EQ(out->bars[0].startMs, 9000000 - chart::FlowSnapshot::kMaxBars * 1000) << "the far past is trimmed";
    EXPECT_EQ(out->bars[size_t(out->barCount - 1)].startMs, 8999000) << "never the newest edge";
    // A view that fits the cap shrinks its overscan instead of truncating.
    frame.raster.drawnEndMs = 7000000; frame.raster.widthDev = 700000;
    ASSERT_TRUE(chart::FlowFeed::bin(*out, series, frame));
    EXPECT_EQ(out->truncatedBars, 0);
    EXPECT_EQ(out->fromMs, -596000); EXPECT_EQ(out->toMs, 7596000);
    EXPECT_EQ(out->barCount, chart::FlowSnapshot::kMaxBars - 2);
    // The nearest oversized bar cannot corrupt the following small bar's cells.
    series = footprintSeries();
    auto huge = series.bars[0]; huge.bar.rows.resize(65537); // exceeds per-bar scratch even when the snapshot has room
    series.bars[0] = huge;
    auto small = footprintSeries().bars[0]; small.bar.startMs = 1000; series.bars[1000] = small;
    ASSERT_TRUE(chart::FlowFeed::bin(*out, series, footprintFrame()));
    EXPECT_EQ(out->truncatedBars, 1); ASSERT_EQ(out->barCount, 1);
    EXPECT_EQ(out->bars[0].firstCell, 0); EXPECT_EQ(out->cellCount, 2);
    EXPECT_EQ(out->cells[0].bidVol, 240);
}
FlowSeriesBuffer::Series ladderSeries(int rows, int64_t nativeTick = 1) {
    FlowSeriesBuffer::Series series;
    auto& b = series.bars[0].bar;
    b.startMs = 0; b.timeframeMs = 1000; b.nativeTick = double(nativeTick); b.baseScale = 1;
    b.lowRow = 100 / nativeTick;
    for (int i = 0; i < rows; ++i) b.rows.push_back({uint16_t(i), 10 + i, 100 + i});
    return series;
}
MappingFrameContext stripFrame(double rowPx) {
    auto frame = footprintFrame();
    frame.raster.colPxF = 10; frame.raster.rowPxF = rowPx;
    return frame;
}
TEST(FootprintBands, MergedBandsSumBidAndAskAcrossRowBoundaries) {
    auto out = std::make_unique<chart::FlowSnapshot>();
    ASSERT_EQ(chart::footprintLod(10, 2), chart::FootprintStage::Strip);
    ASSERT_TRUE(chart::FlowFeed::bin(*out, ladderSeries(6), stripFrame(2))); // k = 3
    ASSERT_EQ(out->cellCount, 3);
    const int64_t starts[] = {99, 102, 105}, bids[] = {10 + 11, 12 + 13 + 14, 15}, asks[] = {100 + 101, 102 + 103 + 104, 105};
    for (int i = 0; i < 3; ++i) {
        EXPECT_EQ(out->cells[size_t(i)].row, starts[i]); EXPECT_EQ(out->cells[size_t(i)].span, 3);
        EXPECT_EQ(out->cells[size_t(i)].bidVol, bids[i]); EXPECT_EQ(out->cells[size_t(i)].askVol, asks[i]);
    }
    EXPECT_EQ(out->bars[0].bidVol, 0) << "bar totals come from the bar, not the bands";
    EXPECT_EQ(out->bars[0].maxRowVol, 12 + 13 + 14 + 102 + 103 + 104);
    EXPECT_EQ(out->bars[0].lowRow, 99); EXPECT_EQ(out->bars[0].highRow, 108);
    // Coarse native bins stay whole: span 2 with k = 3 bands by 4.
    ASSERT_TRUE(chart::FlowFeed::bin(*out, ladderSeries(3, 2), stripFrame(2)));
    ASSERT_EQ(out->cellCount, 2);
    EXPECT_EQ(out->cells[0].row, 100); EXPECT_EQ(out->cells[0].span, 4);
    EXPECT_EQ(out->cells[0].bidVol, 21); EXPECT_EQ(out->cells[1].row, 104); EXPECT_EQ(out->cells[1].bidVol, 12);
    // Rows that already reach the band height are not merged.
    ASSERT_TRUE(chart::FlowFeed::bin(*out, ladderSeries(6), stripFrame(6)));
    EXPECT_EQ(out->cellCount, 6); EXPECT_EQ(out->cells[0].span, 1);
}
TEST(FootprintBands, PanKeepsTheSameBandsForTheSamePrices) {
    auto first = std::make_unique<chart::FlowSnapshot>(), panned = std::make_unique<chart::FlowSnapshot>();
    const auto series = ladderSeries(9);
    ASSERT_TRUE(chart::FlowFeed::bin(*first, series, stripFrame(2)));
    for (double shift : {1., 2., 2.5, 7.}) {
        auto frame = stripFrame(2);
        auto& r = frame.raster;
        r.topF += shift * 2; r.drawnMinPrice += shift; r.drawnMaxPrice += shift;
        r.leftF += shift; r.drawnStartMs += shift * 100; r.drawnEndMs += shift * 100;
        ASSERT_TRUE(chart::FlowFeed::bin(*panned, series, frame));
        ASSERT_EQ(panned->cellCount, first->cellCount) << shift;
        for (int i = 0; i < first->cellCount; ++i) {
            EXPECT_EQ(panned->cells[size_t(i)].row, first->cells[size_t(i)].row) << shift;
            EXPECT_EQ(panned->cells[size_t(i)].bidVol, first->cells[size_t(i)].bidVol) << shift;
        }
    }
}
TEST(FootprintBands, WidestStripViewFitsEveryVisibleBarAndTheCellBudget) {
    // 2 px columns across a 4096 px surface with sub-pixel rows: every visible bar keeps its bands.
    auto out = std::make_unique<chart::FlowSnapshot>();
    auto series = ladderSeries(200);
    for (int i = 0; i < 2048; ++i) { series.bars[i * 1000] = series.bars[0]; series.bars[i * 1000].bar.startMs = i * 1000; }
    auto frame = stripFrame(.25);
    auto& r = frame.raster;
    r.colPxF = 2; r.drawnStartMs = 0; r.drawnEndMs = 2048000; r.drawnMinPrice = 0; r.drawnMaxPrice = 400;
    r.widthDev = 4096; r.heightDev = 100;
    ASSERT_TRUE(chart::FlowFeed::bin(*out, series, frame));
    EXPECT_EQ(out->barCount, 2048); EXPECT_EQ(out->truncatedBars, 0);
    EXPECT_LE(out->cellCount, chart::FlowSnapshot::kMaxCells);
    EXPECT_EQ(out->bars[0].cellCount, 9) << "200 rows in 24-row bands from row 96";
}
// 4096 px of 2 px columns, 800 native rows per bar under 0.25 px rows, prices 0..1000.
FlowSeriesBuffer::Series denseSeries(int first, int last) {
    auto series = ladderSeries(800);
    for (int i = first; i < last; ++i) { series.bars[i * 1000] = series.bars[0]; series.bars[i * 1000].bar.startMs = i * 1000; }
    return series;
}
MappingFrameContext denseFrame() {
    auto frame = stripFrame(.25);
    auto& r = frame.raster;
    r.colPxF = 2; r.drawnStartMs = 0; r.drawnEndMs = 2048000; r.drawnMinPrice = 0; r.drawnMaxPrice = 1000;
    r.widthDev = 4096; r.heightDev = 250;
    return frame;
}
int visibleBars(const chart::FlowSnapshot& out, const MappingFrameContext& frame) {
    int count = 0;
    for (int i = 0; i < out.barCount; ++i)
        count += double(out.bars[size_t(i)].startMs) + 1000 > frame.raster.drawnStartMs &&
                 double(out.bars[size_t(i)].startMs) < frame.raster.drawnEndMs;
    return count;
}
int visibleBars60(const chart::FlowSnapshot& out, const MappingFrameContext& frame) {
    int count = 0;
    for (int i = 0; i < out.barCount; ++i)
        count += double(out.bars[size_t(i)].startMs) + 60000 > frame.raster.drawnStartMs &&
                 double(out.bars[size_t(i)].startMs) < frame.raster.drawnEndMs;
    return count;
}
TEST(FootprintBands, FullNativeBarKeepsItsLastValidOffset) {
    auto frame = stripFrame(18);
    frame.raster.drawnMinPrice = 65625;
    frame.raster.drawnMaxPrice = 65635;
    auto out = std::make_unique<chart::FlowSnapshot>();
    ASSERT_TRUE(chart::FlowFeed::bin(*out, ladderSeries(65535), frame));
    ASSERT_EQ(out->truncatedBars, 0);
    ASSERT_GT(out->cellCount, 0);
    const auto& last = out->cells[size_t(out->cellCount - 1)];
    EXPECT_EQ(last.row, 100 + 65534);
    EXPECT_EQ(last.askVol, 100 + 65534);
}
TEST(FootprintBands, FullSnapshotDropsOnlyTheExtraOverscanCell) {
    auto series = ladderSeries(128);
    for (int i = 1; i < 1024; ++i) {
        auto& bar = series.bars[i * 1000].bar;
        bar = series.bars[0].bar;
        bar.startMs = i * 1000;
    }
    auto frame = stripFrame(6);
    auto& r = frame.raster;
    r.widthDev = 2000; r.colPx = 2; r.colPxF = 2; r.drawnEndMs = 1000000;
    r.heightDev = 768; r.rowPx = 6; r.drawnMinPrice = 100; r.drawnMaxPrice = 228;
    auto out = std::make_unique<chart::FlowSnapshot>();
    for (int extra : {0, 1}) {
        if (extra) {
            auto& bar = series.bars[1024000].bar;
            bar = series.bars[0].bar;
            bar.startMs = 1024000;
            bar.rows.resize(1);
        }
        ASSERT_TRUE(chart::FlowFeed::bin(*out, series, frame));
        ASSERT_EQ(out->bandRows, 1);
        EXPECT_EQ(visibleBars(*out, frame), 1000);
        EXPECT_EQ(out->truncatedBars, extra);
        ASSERT_EQ(out->barCount, 1024);
        ASSERT_EQ(out->cellCount, 131072);
        EXPECT_EQ(out->cellCount, chart::FlowSnapshot::kMaxCells);
        EXPECT_EQ(out->bars[1023].startMs, 1023000);
        EXPECT_EQ(out->cells.back().row, 227);
    }
}
TEST(FootprintBands, DenseViewKeepsPixelLimitedBandsAndBothSidesOfEveryBar) {
    auto out = std::make_unique<chart::FlowSnapshot>();
    const auto frame = denseFrame();
    ASSERT_TRUE(chart::FlowFeed::bin(*out, denseSeries(0, 2048), frame));
    ASSERT_EQ(out->bandRows, 24) << "24 rows reach 6 px and now fit the budget";
    ASSERT_EQ(out->barCount, 2048); EXPECT_EQ(out->truncatedBars, 0);
    ASSERT_EQ(out->cellCount, 2048 * 34);
    for (int i = 0; i < out->barCount; ++i) {
        const auto& bar = out->bars[size_t(i)];
        ASSERT_EQ(bar.startMs, i * 1000);
        ASSERT_EQ(bar.cellCount, 34);
        ASSERT_GE(bar.firstCell, 0);
        ASSERT_LE(bar.firstCell + bar.cellCount, out->cellCount);
        int64_t bid = 0, ask = 0;
        for (int j = 0; j < bar.cellCount; ++j) {
            const auto& cell = out->cells[size_t(bar.firstCell + j)];
            ASSERT_EQ(cell.row, 96 + 24 * j);
            bid += cell.bidVol;
            ask += cell.askVol;
        }
        EXPECT_EQ(bid, 800 * 10 + 799 * 400);
        EXPECT_EQ(ask, 800 * 100 + 799 * 400);
    }
    EXPECT_LE(out->cellCount, chart::FlowSnapshot::kMaxCells);
}
TEST(FootprintBands, PanNeverDropsAVisibleBarOrFlipsTheBandFactor) {
    auto out = std::make_unique<chart::FlowSnapshot>();
    const auto series = denseSeries(-200, 2300);
    for (double shift : {0., 300., 500., 1700., 2500.5, -999.}) {
        auto frame = denseFrame();
        auto& r = frame.raster;
        r.drawnStartMs += shift; r.drawnEndMs += shift; r.leftF += shift / 500;
        r.drawnMinPrice += shift / 1000; r.drawnMaxPrice += shift / 1000;
        ASSERT_TRUE(chart::FlowFeed::bin(*out, series, frame, chart::FootprintStage::Strip, 24));
        EXPECT_EQ(out->bandRows, 24) << shift;
        const int expected = int(std::ceil(r.drawnEndMs / 1000) - std::floor(r.drawnStartMs / 1000));
        EXPECT_EQ(visibleBars(*out, frame), expected) << shift;
        EXPECT_LE(out->cellCount, chart::FlowSnapshot::kMaxCells);
    }
}
TEST(FootprintBands, MissingTickBudgetsPriceRowsAndRetainsTheGridWhilePanning) {
    auto frame = footprintFrame();
    const auto camera = chart_raster::computeRaster({0, 4096000, 0, 2.99, {}, 1000, 0, 8192, 601, 1}, {});
    auto series = ladderSeries(30);
    auto& first = series.bars[0].bar;
    first.nativeTick = .01; first.priceScale = 100; first.lowRow = 1;
    for (auto& row : first.rows) row.offset *= 10;
    for (int i = -1; i < 4098; ++i) {
        auto& bar = series.bars[i * 1000].bar;
        bar = first; bar.startMs = i * 1000;
    }
    auto out = std::make_unique<chart::FlowSnapshot>();
    frame.raster = camera;
    ASSERT_TRUE(chart::FlowFeed::bin(*out, series, frame));
    for (int dx : {0, -1, 1}) {
        frame.raster = chart_raster::shiftedRaster(camera, dx, 1);
        footprintAllocations = 0; footprintCounting = true;
        const bool valid = chart::FlowFeed::bin(*out, series, frame);
        footprintCounting = false;
        ASSERT_TRUE(valid);
        EXPECT_EQ(footprintAllocations.load(), 0u);
        EXPECT_EQ(out->bandRows, 10) << "4097 bars, 300 price rows, at most 30 bands per column plus an edge";
        EXPECT_EQ(out->low, frame.raster.drawnMinPrice);
        EXPECT_EQ(out->high, frame.raster.drawnMaxPrice);
        EXPECT_EQ(out->truncatedBars, 0);
        EXPECT_EQ(out->skippedBars, 0);
        EXPECT_EQ(visibleBars(*out, frame), dx == 0 ? 4096 : 4097);
        ASSERT_EQ(out->cellCount, 4099 * 30);
        EXPECT_LE(out->cellCount, chart::FlowSnapshot::kMaxCells);
        const auto& bar = out->bars[1];
        ASSERT_EQ(bar.startMs, 0);
        ASSERT_EQ(bar.cellCount, 30);
        for (int j = 0; j < bar.cellCount; ++j) {
            const auto& cell = out->cells[size_t(bar.firstCell + j)];
            EXPECT_EQ(cell.row, j * 10);
            EXPECT_EQ(cell.bidVol, 10 + j);
            EXPECT_EQ(cell.askVol, 100 + j);
        }
    }
}
TEST(FootprintBands, BudgetBandFactorIgnoresPanRoundingOnADecimalTick) {
    // Real free-camera arithmetic (shiftedRaster): drawn bounds carry ~1e-10 rounding on a .01 tick.
    auto frame = footprintFrame();
    auto base = frame.raster;
    base.free = true; base.widthDev = 8192; base.heightDev = 299; base.colPx = 2; base.rowPx = 1;
    base.colPxF = 2; base.rowPxF = 1; base.dpr = 1; base.tick = .01; base.tfMs = 1000;
    base.topF = 6553897; base.leftF = 2000000;
    const FlowSeriesBuffer::Series empty;
    auto out = std::make_unique<chart::FlowSnapshot>();
    std::set<int64_t> factors;
    for (int step = 1; step <= 64; ++step) {
        for (const auto& raster : {chart_raster::shiftedRaster(base, 0, step * .25),   // price pan across 6553898/9
                                   chart_raster::shiftedRaster(base, step * .37, 0)}) { // fractional time pan
            frame.raster = raster;
            ASSERT_TRUE(chart::FlowFeed::bin(*out, empty, frame, chart::FootprintStage::Strip, 0)) << step;
            factors.insert(out->bandRows);
        }
    }
    EXPECT_EQ(factors, std::set<int64_t>{10}) << "4097 bars x 300 rows: k = 10 on every pan";
}
TEST(FootprintBands, BudgetBandFactorHoldsAcrossZoomAtItsBoundary) {
    // 4097 bars leave 30 bands per bar in 131072 cells: 271 rows need k = 10, 270 rows fit
    // k = 9. A price zoom jittering across that boundary must not flip the band factor.
    auto frame = footprintFrame();
    auto& r = frame.raster;
    r.widthDev = 8192; r.colPx = 2; r.colPxF = 2; r.dpr = 1; r.heightDev = 299; r.rowPx = 1;
    const FlowSeriesBuffer::Series empty;
    auto out = std::make_unique<chart::FlowSnapshot>();
    const auto band = [&](double rows, int64_t previous) {
        r.rowPxF = 299 / (rows - 1.5); // footprintSpanCount: ceil(299 / row) + 1 == rows
        EXPECT_TRUE(chart::FlowFeed::bin(*out, empty, frame, chart::FootprintStage::Strip, previous));
        return out->bandRows;
    };
    ASSERT_EQ(band(271, 0), 10);
    ASSERT_EQ(band(270, 0), 9) << "no history: the plain budget factor";
    int64_t k = 10, changes = 0;
    for (double rows : {270., 271., 270., 269., 271., 265., 270.}) {
        const auto next = band(rows, k);
        changes += next != k; k = next;
    }
    EXPECT_EQ(changes, 0) << "the held factor still fits the budget";
    EXPECT_EQ(band(240, k), 9) << "a clear zoom in lowers the factor";
    EXPECT_EQ(band(271, 9), 10) << "growing to fit the budget is immediate";
    EXPECT_LE(out->cellCount, chart::FlowSnapshot::kMaxCells);
}
// 1m history one bar wider than the widest supported view, 200 rows per bar spread
// over 2880 rows, one unit of delta per bar.
const FlowSeriesBuffer::Series& widestSeries() {
    static const FlowSeriesBuffer::Series series = [] {
        FlowSeriesBuffer::Series out;
        sentinel::flow::FlowBar bar;
        bar.timeframeMs = 60000; bar.nativeTick = 1; bar.baseScale = 1; bar.lowRow = 100; bar.delta = 1;
        for (int i = 0; i < 200; ++i) bar.rows.push_back({uint16_t(i * 14), 10 + i, 100 + i});
        for (int i = -100; i < heatmap::kMaxChartColumns + 100; ++i) {
            auto& slot = out.bars[int64_t(i) * 60000].bar; slot = bar; slot.startMs = int64_t(i) * 60000;
        }
        return out;
    }();
    return series;
}
// Full zoom-out (or a fraction of it) through the real camera inputs: the shared limit
// sets the span; prices 0..2880 over 2880 logical px.
chart_raster::RasterInputs zoomedOut(double shiftBars, double widthLogical, double dpr, double spanScale = 1) {
    chart_raster::RasterInputs in;
    const double span = heatmap::maxTimeSpanMs(widthLogical, 60000) * spanScale;
    in.timeStart = std::llround(shiftBars * 60000); in.timeEnd = in.timeStart + int64_t(span);
    in.minPrice = shiftBars * .37; in.maxPrice = in.minPrice + 2880; in.tick = 1; in.tfMs = 60000;
    in.itemWidthLogical = widthLogical; in.itemHeightLogical = 2880; in.dpr = dpr;
    return in;
}
constexpr double kWidestLogical = heatmap::kMaxChartColumns * heatmap::kMinChartCellLogicalPx;
MappingFrameContext frameFor(const chart_raster::RasterCamera& camera) {
    auto frame = footprintFrame();
    frame.activeTimeframeMs = 60000;
    frame.raster = camera;
    return frame;
}
// The free camera a pinch or glide draws: a fractional left edge.
MappingFrameContext widestFrame(double shiftBars) {
    return frameFor(chart_raster::continuousRaster(zoomedOut(shiftBars, kWidestLogical, 1)));
}
// The same bars through the real retention path (history page, then eviction).
FlowSeriesBuffer retainedWidest() {
    FlowSeriesBuffer buffer;
    FlowSeriesBuffer::Batch batch;
    batch.symbol = "BTC-USD"; batch.timeframeMs = 60000;
    for (const auto& [start, record] : widestSeries().bars) {
        auto& next = batch.bars.emplace_back(record); next.complete = true;
        next.source = SentinelStreamClient::FlowSource::Store;
    }
    buffer.apply(batch, 0);
    return buffer;
}
// Bars of the full history (before retention) that the drawn window touches.
int historyBarsIn(const chart_raster::RasterCamera& r) {
    int count = 0;
    for (const auto& [start, record] : widestSeries().bars)
        count += double(start) + 60000 > r.drawnStartMs && double(start) < r.drawnEndMs;
    return count;
}
double drawnColumns(const chart_raster::RasterCamera& camera) {
    return double(camera.widthDev) / (camera.free ? camera.colPxF : double(camera.colPx));
}
TEST(ChartZoomLimit, HeatmapLimitDrawsAtMostTheLogicalWidthAtRestAndMidGlide) {
    EXPECT_EQ(heatmap::kMinChartCellLogicalPx, 1);
    for (int widthDev : {1920, 2560, 5120, 10000})
        for (double dpr : {1., 2.}) {
            const double logical = widthDev / dpr, limit = std::min(8192.0, std::floor(logical)) + 2;
            const auto in = zoomedOut(100.5, logical, dpr);
            const auto rest = chart_raster::computeRaster(in, {});
            const auto free = chart_raster::continuousRaster(in);
            const auto near = chart_raster::computeRaster(zoomedOut(100.5, logical, dpr, .02), {});
            const auto glide = chart_raster::glideRaster(near, free, double(in.timeStart) + (in.timeEnd - in.timeStart) / 2.0, 1440, .5);
            for (const auto& camera : {rest, free, glide}) {
                ASSERT_TRUE(camera.valid) << widthDev << ' ' << dpr;
                EXPECT_LE(drawnColumns(camera), limit) << widthDev << " dpr " << dpr << (camera.free ? " free" : " rest");
            }
        }
    // A resize or dpr glide: the from camera moves onto the to surface first.
    struct Surface { double logical, dpr; };
    for (auto [from, to] : {std::pair{Surface{2560, 1}, Surface{1920, 1}}, std::pair{Surface{1920, 1}, Surface{2560, 1}},
                           std::pair{Surface{2560, 1}, Surface{2560, 2}}, std::pair{Surface{5000, 2}, Surface{1280, 1}}}) {
        const auto a = chart_raster::continuousRaster(zoomedOut(100.5, from.logical, from.dpr));
        const auto b = chart_raster::continuousRaster(zoomedOut(100.5, to.logical, to.dpr));
        for (double e : {.25, .5, .75}) {
            const auto mid = chart_raster::glideRaster(a, b, double(zoomedOut(100.5, to.logical, to.dpr).timeStart), 1440, e);
            ASSERT_TRUE(mid.valid);
            EXPECT_LE(drawnColumns(mid), std::min(8192.0, std::floor(to.logical)) + 2) << from.logical << " -> " << to.logical << " e " << e;
        }
    }
}
TEST(ChartZoomLimit, ColumnsStopAtOneLogicalPixel) {
    EXPECT_DOUBLE_EQ(heatmap::maxTimeSpanMs(1500.5, 60000), 1500.5 * 60000);
}
TEST(ChartZoomLimit, EveryVisibleBarIsRetainedAndBinnedAtFullZoomOut) {
    const auto buffer = retainedWidest();
    const auto* series = buffer.series(60000);
    ASSERT_EQ(series->bars.size(), FlowSeriesBuffer::kMaxBuckets);
    const int64_t newest = series->bars.rbegin()->first / 60000;
    auto out = std::make_unique<chart::FlowSnapshot>();
    struct Surface { double logical, dpr; };
    for (auto surface : {Surface{1920, 1}, Surface{1280, 2}, Surface{2560, 1}, Surface{2560, 2}, Surface{5000, 2},
                        Surface{10000, 1}, Surface{kWidestLogical, 1}}) {
        const double columns = heatmap::maxTimeSpanMs(surface.logical, 60000) / 60000;
        const auto in = zoomedOut(double(newest + 1) - columns - .5, surface.logical, surface.dpr);
        for (const auto& camera : {chart_raster::computeRaster(in, {}), chart_raster::continuousRaster(in)}) {
            ASSERT_TRUE(camera.valid);
            const auto frame = frameFor(camera);
            ASSERT_TRUE(chart::FlowFeed::bin(*out, *series, frame, chart::FootprintStage::Strip, 0));
            const int expected = historyBarsIn(camera);
            EXPECT_LE(expected, heatmap::kMaxChartSurfaceBars) << surface.logical;
            EXPECT_EQ(visibleBars60(*out, frame), expected) << surface.logical << (camera.free ? " free" : " rest");
            EXPECT_EQ(out->truncatedBars, 0) << surface.logical;
            EXPECT_LE(out->cellCount, chart::FlowSnapshot::kMaxCells) << surface.logical;
        }
    }
}
TEST(FootprintBands, WidestSupportedViewKeepsEveryVisibleBarWithinTheCellBudget) {
    auto out = std::make_unique<chart::FlowSnapshot>();
    const auto frame = widestFrame(0);
    ASSERT_DOUBLE_EQ(frame.raster.colPxF, 1);
    double best = 1e9;
    for (int run = 0; run < 3; ++run) {
        const auto start = std::chrono::steady_clock::now();
        ASSERT_TRUE(chart::FlowFeed::bin(*out, widestSeries(), frame, chart::FootprintStage::Strip, 0));
        best = std::min(best, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
    }
    std::printf("footprint bin at the widest supported 1m view: %d bars, %d cells, k=%lld, %.2f ms\n",
                out->barCount, out->cellCount, (long long)out->bandRows, best);
    RecordProperty("bin_ms", std::to_string(best));
    EXPECT_EQ(visibleBars60(*out, frame), heatmap::kMaxChartColumns);
    EXPECT_EQ(out->truncatedBars, 0);
    EXPECT_EQ(out->bandRows, 206) << "8193 bars x 2881 rows fit 131072 cells at 206 rows per band";
    EXPECT_LE(out->cellCount, chart::FlowSnapshot::kMaxCells);
}
TEST(FootprintBands, PanAtTheNarrowestColumnsKeepsEveryVisibleBarAndTheBandFactor) {
    auto out = std::make_unique<chart::FlowSnapshot>();
    for (double shift : {0., .3, .5, 1.7, 2.5, -.999, 37.25}) {
        const auto frame = widestFrame(shift);
        const auto& r = frame.raster;
        ASSERT_TRUE(chart::FlowFeed::bin(*out, widestSeries(), frame, chart::FootprintStage::Strip, 206));
        EXPECT_EQ(out->bandRows, 206) << shift;
        EXPECT_EQ(visibleBars60(*out, frame), historyBarsIn(r)) << shift;
        EXPECT_LE(out->cellCount, chart::FlowSnapshot::kMaxCells);
    }
}
TEST(CvdFeed, DayAndSessionKeepTheNewestPointAtFullZoomOutFromRetainedHistory) {
    DisplayTime::instance().setZone("UTC");
    const auto buffer = retainedWidest();
    const auto* series = buffer.series(60000);
    const int64_t newest = series->bars.rbegin()->first;
    const auto frame = widestFrame(double(newest / 60000 + 1 - heatmap::kMaxChartColumns) - .5);
    for (auto reset : {chart::CvdReset::Day, chart::CvdReset::Session}) {
        auto snapshot = std::make_unique<chart::CvdSnapshot>();
        chart::CvdFeed::build(*snapshot, *series, frame, reset, SessionCalendar::Unit::Day);
        const auto& points = snapshot->series;
        ASSERT_EQ(points.count, heatmap::kMaxChartColumns + 1) << "8193 visible bars";
        EXPECT_EQ(points.overflow, 0);
        EXPECT_EQ(points.points[size_t(points.count - 1)].timeMs, newest);
        EXPECT_TRUE(snapshot->totals[size_t(points.count - 1)].valid);
        EXPECT_EQ(snapshot->totals[size_t(points.count - 1)].delta, 1);
        if (reset == chart::CvdReset::Day)
            EXPECT_EQ(points.points[size_t(points.count - 1)].value, double(newest % 86400000 / 60000 + 1))
                << "one per bar since the UTC day began";
    }
}
TEST(FootprintBands, BarCapIsTheWidestSupportedView) {
    for (int64_t tf : {int64_t(1000), int64_t(60000), int64_t(300000), int64_t(3600000), int64_t(86400000)})
        EXPECT_EQ(int64_t(heatmap::maxTimeSpanMs(kWidestLogical, tf)) / tf + 2, chart::FlowSnapshot::kMaxBars) << tf;
    EXPECT_EQ(int(FlowSeriesBuffer::kMaxBuckets), chart::FlowSnapshot::kMaxBars);
    EXPECT_EQ(chart::CvdSeries::kCapacity, chart::FlowSnapshot::kMaxBars);
}
TEST(FootprintBands, ThinColumnsTileWithoutOverlap) {
    chart::FootprintCellsLayer layer;
    layer.presentation().enabled = true;
    layer.presentation().dustNotional = 0;
    auto series = ladderSeries(1);
    series.bars[1000] = series.bars[0]; series.bars[1000].bar.startMs = 1000;
    auto binFrame = stripFrame(6); binFrame.raster.colPxF = 1;
    ASSERT_TRUE(chart::FlowFeed::bin(layer.mailbox().back(), series, binFrame));
    layer.mailbox().post();
    std::unique_ptr<QSGNode> root(layer.createContainer());
    ChartTextRenderer text; ChartTextAtlas atlas;
    chart::LayerNodeContext context{nullptr, root.get(), text, atlas, false};
    auto frame = footprintChartFrame();
    frame.context.raster.colPxF = 1; frame.context.raster.rowPxF = 6; frame.context.raster.topF = 110 * 6;
    layer.sync(frame); layer.updateNodes(frame, context);
    ASSERT_EQ(layer.stage(), chart::FootprintStage::Strip);
    ASSERT_EQ(layer.vertexCount(), 12);
    auto* v = static_cast<QSGGeometryNode*>(root->firstChild())->geometry()->vertexDataAsColoredPoint2D();
    EXPECT_FLOAT_EQ(v[0].x, 0); EXPECT_FLOAT_EQ(v[2].x, 1) << "a strip fills exactly its column, like a candle body";
    EXPECT_FLOAT_EQ(v[6].x, 1); EXPECT_FLOAT_EQ(v[8].x, 2);
}
TEST(FootprintBands, FullSplitGeometryFitsExactlyAndReusesItsBuffer) {
    chart::FootprintCellsLayer layer;
    layer.presentation().enabled = true;
    layer.presentation().dustNotional = 0;
    auto& data = layer.mailbox().back();
    data.valid = true; data.tick = 1; data.timeframeMs = 1000;
    data.barCount = chart::FlowSnapshot::kMaxBars;
    for (int i = 0; i < data.barCount; ++i) {
        auto& bar = data.bars[size_t(i)];
        bar.startMs = i * 1000; bar.maxSideVol = 1; bar.maxRowVol = 2;
        bar.firstCell = data.cellCount;
        bar.cellCount = (chart::FlowSnapshot::kMaxCells - data.cellCount) / (data.barCount - i);
        bar.lowRow = 100; bar.highRow = 100 + bar.cellCount;
        for (int j = 0; j < bar.cellCount; ++j)
            data.cells[size_t(data.cellCount++)] = {100 + j, 1, 1, 1};
    }
    // Synthetic surface large enough for every card, divider and both fills at once.
    auto frame = footprintChartFrame();
    frame.context.surfaceBounds = {0, 0, 100. * data.barCount, 16 * 18};
    frame.context.raster.topF = 116 * 18;
    layer.mailbox().post();
    std::unique_ptr<QSGNode> root(layer.createContainer());
    ChartTextRenderer text; ChartTextAtlas atlas;
    chart::LayerNodeContext context{nullptr, root.get(), text, atlas, false};
    layer.sync(frame); layer.updateNodes(frame, context);
    constexpr int peak = 12 * (chart::FlowSnapshot::kMaxCells + chart::FlowSnapshot::kMaxBars);
    ASSERT_EQ(layer.vertexCount(), peak);
    EXPECT_EQ(layer.vertexCapacity(), peak);
    auto* geometry = static_cast<QSGGeometryNode*>(root->firstChild())->geometry();
    const auto* buffer = geometry->vertexData();
    layer.presentation().spineCandles = false;
    footprintAllocations = 0; footprintCounting = true;
    layer.sync(frame); layer.updateNodes(frame, context);
    footprintCounting = false;
    EXPECT_EQ(footprintAllocations.load(), 0u);
    EXPECT_EQ(geometry->vertexData(), buffer);
    EXPECT_EQ(layer.vertexCount(), peak);
}
TEST(FootprintBands, StripDrawsOneTintedCellPerBandWithoutCardOrSpine) {
    chart::FootprintCellsLayer layer;
    layer.presentation().enabled = true;
    layer.presentation().dustNotional = 0;
    auto series = ladderSeries(6);
    series.bars[0].bar.rows[0] = {0, 500, 1}; // bid-dominant lowest band
    ASSERT_TRUE(chart::FlowFeed::bin(layer.mailbox().back(), series, stripFrame(2)));
    layer.mailbox().post();
    std::unique_ptr<QSGNode> root(layer.createContainer());
    ChartTextRenderer text; ChartTextAtlas atlas;
    chart::LayerNodeContext context{nullptr, root.get(), text, atlas, false};
    auto frame = footprintChartFrame();
    frame.context.raster.colPxF = 10; frame.context.raster.rowPxF = 2; frame.context.raster.topF = 110 * 2;
    layer.sync(frame); layer.updateNodes(frame, context);
    EXPECT_EQ(layer.stage(), chart::FootprintStage::Strip);
    ASSERT_TRUE(layer.drawing());
    EXPECT_EQ(layer.vertexCount(), 3 * 6) << "one quad per band, no card or mid line";
    EXPECT_TRUE(layer.cards().empty());
    EXPECT_FALSE(layer.presentation().spine(frame.context.raster));
    auto* v = static_cast<QSGGeometryNode*>(root->firstChild())->geometry()->vertexDataAsColoredPoint2D();
    EXPECT_FLOAT_EQ(v[0].x, 0); EXPECT_FLOAT_EQ(v[2].x, 10) << "the band spans the whole column";
    const auto sell = chart::ChartLookSettings::footprintSellAggr(), buy = chart::ChartLookSettings::footprintBuyAggr();
    EXPECT_EQ(v[0].a, 255 * sell.alpha() / 255) << "the sell-dominant band is the bar's busiest";
    EXPECT_EQ(v[0].r, sell.red() * v[0].a / 255) << "sell aggression is the down colour";
    EXPECT_EQ(v[0].g, sell.green() * v[0].a / 255);
    EXPECT_EQ(v[6].g, buy.green() * v[6].a / 255) << "a buy-dominant band is the up colour";
    EXPECT_LT(v[12].a, v[6].a) << "intensity follows band volume";
    layer.submitLabels(frame, context);
    EXPECT_EQ(layer.glyphCount(), 0u);
    const auto strip = [&] {
        const auto* g = static_cast<QSGGeometryNode*>(root->firstChild())->geometry();
        return QByteArray(static_cast<const char*>(g->vertexData()), layer.vertexCount() * g->sizeOfVertex());
    };
    const auto original = strip();
    for (const auto fill : {chart::FootprintFill::Length, chart::FootprintFill::Both}) {
        layer.presentation().fill = fill;
        layer.sync(frame); layer.updateNodes(frame, context);
        EXPECT_EQ(strip(), original);
    }
}
namespace {
struct CellsRig {
    chart::FootprintCellsLayer layer;
    std::unique_ptr<QSGNode> root;
    ChartTextRenderer text; ChartTextAtlas atlas;
    chart::ChartFrame frame = footprintChartFrame();
    using Rows = decltype(FlowSeriesBuffer::Record{}.bar.rows);
    explicit CellsRig(Rows rows, double dust = 2500) {
        layer.presentation().enabled = true;
        layer.presentation().dustNotional = dust;
        auto series = footprintSeries();
        series.bars[0].bar.rows = std::move(rows);
        EXPECT_TRUE(chart::FlowFeed::bin(layer.mailbox().back(), series, footprintFrame()));
        layer.mailbox().post();
        root.reset(layer.createContainer());
        chart::LayerNodeContext context{nullptr, root.get(), text, atlas, false};
        layer.sync(frame); layer.updateNodes(frame, context);
    }
    const QSGGeometry::ColoredPoint2D* vertices() const {
        return static_cast<QSGGeometryNode*>(root->firstChild())->geometry()->vertexDataAsColoredPoint2D();
    }
};
}
TEST(FootprintAggressorColours, BuyIsGreenOnTheRightAndSellIsRedOnTheLeft) {
    const auto buy = chart::ChartLookSettings::footprintBuyAggr(), sell = chart::ChartLookSettings::footprintSellAggr();
    ASSERT_EQ(buy, theme::positive()); ASSERT_EQ(sell, theme::negative());
    CellsRig onlyBuy({{0, 0, 300}}, 0);   // row = {index, bidVol, askVol}: askVol is buy aggression
    ASSERT_EQ(onlyBuy.layer.vertexCount(), 12 + 6);
    const auto* v = onlyBuy.vertices() + 12;
    EXPECT_GT(v[0].x, 55) << "buy fill is the right half";
    EXPECT_EQ(v[0].g, buy.green() * v[0].a / 255); EXPECT_EQ(v[0].r, buy.red() * v[0].a / 255);
    EXPECT_GT(v[0].g, v[0].r) << "green, not red";
    CellsRig onlySell({{0, 300, 0}}, 0);
    ASSERT_EQ(onlySell.layer.vertexCount(), 12 + 6);
    v = onlySell.vertices() + 12;
    EXPECT_LT(v[2].x, 55) << "sell fill is the left half";
    EXPECT_EQ(v[0].r, sell.red() * v[0].a / 255); EXPECT_EQ(v[0].g, sell.green() * v[0].a / 255);
    EXPECT_GT(v[0].r, v[0].g) << "red, not green";
}
TEST(FootprintAggressorColours, FillIsFullHalfWidthAndOpacityTracksVolume) {
    CellsRig rig({{0, 100, 200}}, 0);
    ASSERT_EQ(rig.layer.vertexCount(), 12 + 12);
    const auto* sell = rig.vertices() + 12; const auto* buy = rig.vertices() + 18;
    const float sellWidth = sell[2].x - sell[0].x, buyWidth = buy[2].x - buy[0].x;
    EXPECT_FLOAT_EQ(sellWidth, buyWidth) << "both halves are filled across, whatever the volume";
    EXPECT_GT(sellWidth, 40);
    EXPECT_GT(buy[0].a, sell[0].a) << "twice the volume is more opaque";
    EXPECT_GE(sell[0].a, 45) << "the weakest fill stays visible (alpha .18)";
    EXPECT_NEAR(sell[0].a / 255., chart::flowFillAlpha(1, 2), 1. / 255);
}
TEST(FootprintAggressorColours, RenderedHalvesFollowAggressorColourFullWidthAndVolumeOpacity) {
    CellsRig rig({{0, 100, 200}}, 0);  // sell 1.0 on the left, buy 2.0 on the right, normaliser 2.0
    ASSERT_EQ(rig.layer.vertexCount(), 12 + 12);
    const auto* sell = rig.vertices() + 12; const auto* buy = rig.vertices() + 18;
    const auto up = theme::positive(), down = theme::negative();
    EXPECT_LT(sell[2].x, 55) << "sell aggression is the left half";
    EXPECT_GT(buy[0].x, 55) << "buy aggression is the right half";
    EXPECT_NEAR(sell[2].x - sell[0].x, buy[2].x - buy[0].x, 1e-4) << "both fills span their whole half";
    EXPECT_GT(sell[2].x - sell[0].x, 40);
    EXPECT_NEAR(sell[0].a, 150, 1) << "alpha .18 + .82 * (1 / 2)";
    EXPECT_NEAR(buy[0].a, 255, 1) << "full volume is opaque";
    EXPECT_NEAR(sell[0].r, down.red() * sell[0].a / 255., 1.5) << "sell is the down colour";
    EXPECT_NEAR(sell[0].g, down.green() * sell[0].a / 255., 1.5);
    EXPECT_NEAR(buy[0].r, up.red() * buy[0].a / 255., 1.5) << "buy is the up colour";
    EXPECT_NEAR(buy[0].g, up.green() * buy[0].a / 255., 1.5);
}
TEST(FootprintAggressorColours, DustDrawsItsFillWithoutANumber) {
    CellsRig rig({{0, 1, 0}});  // 0.01 contracts at ~100 is far under the 2500 notional
    ASSERT_EQ(rig.layer.vertexCount(), 12 + 6) << "a dust cell still draws its fill";
    EXPECT_GT(rig.vertices()[12].a, 0);
    EXPECT_EQ(chart::flowTier(.01, 100, 1, 2500), chart::FlowTier::Dust);
    EXPECT_DOUBLE_EQ(chart::flowTextAlpha(chart::FlowTier::Dust), 0);
}
TEST(FootprintBands, StripBuyDominantBandIsGreen) {
    chart::FootprintCellsLayer layer;
    layer.presentation().enabled = true;
    layer.presentation().dustNotional = 0;
    auto series = ladderSeries(6);
    series.bars[0].bar.rows[0] = {0, 1, 500};
    ASSERT_TRUE(chart::FlowFeed::bin(layer.mailbox().back(), series, stripFrame(2)));
    layer.mailbox().post();
    std::unique_ptr<QSGNode> root(layer.createContainer());
    ChartTextRenderer text; ChartTextAtlas atlas;
    chart::LayerNodeContext context{nullptr, root.get(), text, atlas, false};
    auto frame = footprintChartFrame();
    frame.context.raster.colPxF = 10; frame.context.raster.rowPxF = 2; frame.context.raster.topF = 110 * 2;
    layer.sync(frame); layer.updateNodes(frame, context);
    auto* v = static_cast<QSGGeometryNode*>(root->firstChild())->geometry()->vertexDataAsColoredPoint2D();
    const auto buy = chart::ChartLookSettings::footprintBuyAggr();
    EXPECT_EQ(v[0].g, buy.green() * v[0].a / 255); EXPECT_GT(v[0].g, v[0].r);
}
TEST(FootprintCells, RegistrySlotAndNoData) {
    chart::ChartLayers layers;
    layers.heatmap.initialize();
    RegistryScene scene(layers.registry);
    auto& root = *scene.fields;
    EXPECT_EQ(root.childAtIndex(1)->type(), QSGNode::OpacityNodeType);
    EXPECT_EQ(root.childAtIndex(1)->firstChild()->type(), QSGNode::GeometryNodeType);
    auto frame = footprintChartFrame();
    layers.footprintCells.presentation().enabled = true;
    layers.footprintCells.sync(frame);
    EXPECT_FALSE(layers.footprintCells.drawing());
    EXPECT_EQ(layers.footprintCells.vertexCount(), 0);
}
TEST(FootprintEmptyState, CoverageDistinguishesLoadingRefusedAndProvenEmpty) {
    FlowSeriesBuffer::Series series;
    using State = chart::FlowSnapshot::WindowState;
    using Status = SentinelStreamClient::FlowStatus;
    auto frame = footprintFrame();
    frame.viewportTimeStart = 0; frame.viewportTimeEnd = 2000;
    frame.raster.drawnEndMs = 2000.25; // the raster extends into an unrequested bucket
    EXPECT_EQ(chart::FlowFeed::windowState(series, frame), State::Loading);
    series.coverage[0] = {0, 1000, Status::Complete};
    EXPECT_EQ(chart::FlowFeed::windowState(series, frame), State::Loading);
    series.coverage[1000] = {1000, 2000, Status::Building};
    EXPECT_EQ(chart::FlowFeed::windowState(series, frame), State::Loading);
    series.coverage[1000].status = Status::Refused;
    EXPECT_EQ(chart::FlowFeed::windowState(series, frame), State::Unavailable);
    series.coverage[1000].status = Status::Complete;
    EXPECT_EQ(chart::FlowFeed::windowState(series, frame), State::Ready);
    series.coverage.clear();
    series.coverage[0] = {0, 3600000, Status::Complete};
    series.coverage[1000] = {1000, 2000, Status::Partial};
    EXPECT_EQ(chart::FlowFeed::windowState(series, frame), State::Loading);
    series.coverage[1000].status = Status::Building;
    EXPECT_EQ(chart::FlowFeed::windowState(series, frame), State::Loading);
    series.coverage.erase(1000);
    EXPECT_EQ(chart::FlowFeed::windowState(series, frame), State::Ready);
}
TEST(FootprintEmptyState, MessageRequiresProvenEmptyVisibleWindow) {
    chart::FootprintCellsLayer layer;
    layer.presentation().enabled = true;
    auto frame = footprintChartFrame();
    auto publish = [&](const FlowSeriesBuffer::Series& series, chart::FlowSnapshot::WindowState state) {
        ASSERT_TRUE(chart::FlowFeed::bin(layer.mailbox().back(), series, footprintFrame()));
        layer.mailbox().back().windowState = state;
        layer.mailbox().post();
        layer.sync(frame);
    };
    FlowSeriesBuffer::Series empty;
    publish(empty, chart::FlowSnapshot::WindowState::Loading);
    EXPECT_EQ(layer.emptyStateText(frame), "Footprint: loading trade data");
    publish(empty, chart::FlowSnapshot::WindowState::Unavailable);
    EXPECT_EQ(layer.emptyStateText(frame), "Footprint: trade data unavailable for this window");
    publish(empty, chart::FlowSnapshot::WindowState::Ready);
    EXPECT_EQ(layer.emptyStateText(frame), "Footprint: no trade data recorded for this window");
    frame.context.raster.drawnStartMs += 1;
    EXPECT_TRUE(layer.emptyStateText(frame).isEmpty()) << "the feed has not classified the new window yet";
    frame.context.raster.drawnStartMs -= 1;
    publish(empty, chart::FlowSnapshot::WindowState::Incomplete);
    EXPECT_TRUE(layer.emptyStateText(frame).isEmpty());
    publish(footprintSeries(), chart::FlowSnapshot::WindowState::Incomplete);
    EXPECT_TRUE(layer.drawing());
    EXPECT_TRUE(layer.emptyStateText(frame).isEmpty());
    publish(footprintSeries(), chart::FlowSnapshot::WindowState::Ready);
    EXPECT_TRUE(layer.emptyStateText(frame).isEmpty());
    auto priceFrame = footprintFrame();
    priceFrame.raster.drawnMinPrice = 200; priceFrame.raster.drawnMaxPrice = 210;
    auto chartPriceFrame = frame; chartPriceFrame.context.raster = priceFrame.raster;
    ASSERT_TRUE(chart::FlowFeed::bin(layer.mailbox().back(), footprintSeries(), priceFrame));
    layer.mailbox().back().windowState = chart::FlowSnapshot::WindowState::Ready;
    EXPECT_EQ(layer.mailbox().back().visibleBarCount, 1);
    EXPECT_EQ(layer.mailbox().back().maxRowVolume, 0);
    layer.mailbox().post(); layer.sync(chartPriceFrame);
    EXPECT_TRUE(layer.emptyStateText(chartPriceFrame).isEmpty());
    ASSERT_TRUE(chart::FlowFeed::bin(layer.mailbox().back(), footprintSeries(0.6), footprintFrame()));
    EXPECT_EQ(layer.mailbox().back().barCount, 0);
    EXPECT_EQ(layer.mailbox().back().skippedBars, 1);
    EXPECT_EQ(layer.mailbox().back().visibleBarCount, 1) << "invalid geometry still means recorded trade data";
    layer.mailbox().back().windowState = chart::FlowSnapshot::WindowState::Ready;
    layer.mailbox().post(); layer.sync(frame);
    EXPECT_TRUE(layer.emptyStateText(frame).isEmpty());
    auto timeFrame = footprintFrame();
    timeFrame.viewportTimeStart = 1000; timeFrame.viewportTimeEnd = 2000;
    ASSERT_TRUE(chart::FlowFeed::bin(layer.mailbox().back(), footprintSeries(), timeFrame));
    EXPECT_EQ(layer.mailbox().back().visibleBarCount, 0) << "drawn overscan is outside the visible window";
    frame.context.overlays.footprint = false;
    EXPECT_TRUE(layer.emptyStateText(frame).isEmpty());
}
TEST(ChartEmptyStateText, EmptyLabelsUseMsdfAndAvoidVisibleCandles) {
    QTemporaryDir cache;
    QString error;
    HostSettingsGuard hostSettings; // before activate: it records the isolated QSettings state
    ASSERT_TRUE(AgentHostMode::activate(cache.path(), {}, &error)) << error.toStdString();
    chart::ChartLayers layers;
    auto& atlas = layers.text.atlas;
    ChartTextAtlas::BuildParams params;
    params.fontPath = testpaths::qsource("resources/fonts/RobotoMono/RobotoMono-Regular.ttf");
    params.fontPx = 64;
    params.charset = " 0123456789.+-,:/<>$%kMBABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    ASSERT_TRUE(atlas.build(params));
    auto frame = footprintChartFrame();
    frame.context.surfaceBounds = {0, 0, 800, 400};
    frame.context.itemBounds = frame.context.surfaceBounds;
    layers.footprintCells.presentation().enabled = true;
    FlowSeriesBuffer::Series empty;
    ASSERT_TRUE(chart::FlowFeed::bin(layers.footprintCells.mailbox().back(), empty, footprintFrame()));
    layers.footprintCells.mailbox().back().windowState = chart::FlowSnapshot::WindowState::Ready;
    layers.footprintCells.mailbox().post();
    QSGNode root;
    chart::LayerNodeContext context{nullptr, &root, layers.text.renderer, atlas, true};
    for (double dpr : {1.0, 2.0}) {
        frame.context.surfaceDpr = dpr;
        frame.context.raster.dpr = dpr;
        layers.footprintCells.sync(frame);
        layers.text.updateNodes(frame, context);
        const auto& glyphs = layers.text.emptyGlyphs();
        ASSERT_GT(glyphs.size(), 30u);
        EXPECT_EQ(glyphs.size(), size_t(layers.text.renderer.submittedGlyphs()));
        double left = 1e9, right = -1e9, top = 1e9, bottom = -1e9;
        for (const auto& glyph : glyphs) {
            left = std::min(left, glyph.rect.left()); right = std::max(right, glyph.rect.right());
            top = std::min(top, glyph.rect.top()); bottom = std::max(bottom, glyph.rect.bottom());
            EXPECT_EQ(glyph.color, QColor(143, 163, 184));
        }
        EXPECT_NEAR((left + right) * 0.5, frame.context.surfaceBounds.center().x(), 2.0);
        EXPECT_NEAR((top + bottom) * 0.5, frame.context.surfaceBounds.center().y(), 2.0);
    }
    chart::CandleBar candle;
    candle.timeStartMs = 0; candle.timeEndMs = 2000;
    candle.high = 95; candle.low = 92;
    frame.context.surfaceDpr = 1; frame.context.raster.dpr = 1;
    frame.context.raster.colPxF = 400;
    layers.text.setCandleEnvelope({candle}, 2000);
    layers.text.sync(frame);
    layers.text.updateNodes(frame, context);
    ASSERT_FALSE(layers.text.emptyGlyphs().empty());
    double labelBottom = -1e9;
    for (const auto& glyph : layers.text.emptyGlyphs()) labelBottom = std::max(labelBottom, glyph.rect.bottom());
    EXPECT_LT(labelBottom, 177.0) << "the centre text box crosses this candle's wick";
    layers.footprintCells.mailbox().back().windowState = chart::FlowSnapshot::WindowState::Loading;
    layers.footprintCells.mailbox().post();
    layers.footprintCells.sync(frame);
    layers.text.updateNodes(frame, context);
    EXPECT_TRUE(layers.text.emptyGlyphs().empty());
}
TEST(FootprintFixed, AFullHeightCandleCannotSuppressThePauseOrItsRecovery) {
    chart::ChartLayers layers;
    auto& layer = layers.footprintCells;
    layer.presentation().enabled = true;
    auto& atlas = layers.text.atlas;
    ChartTextAtlas::BuildParams params;
    params.fontPath = testpaths::qsource("resources/fonts/RobotoMono/RobotoMono-Regular.ttf");
    params.fontPx = 64;
    params.charset = " 0123456789.+-,:/<>$%kMBABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    ASSERT_TRUE(atlas.build(params));
    auto mapping = footprintFrame();
    auto frame = footprintChartFrame();
    chart::CandleBar candle;
    candle.timeStartMs = 0; candle.timeEndMs = 2000; candle.low = 95; candle.high = 105;
    layers.text.setCandleEnvelope({candle}, 2000);
    layers.text.sync(frame);
    std::unique_ptr<QSGNode> root(layers.text.createContainer());
    chart::LayerNodeContext context{nullptr, root.get(), layers.text.renderer, atlas, true};
    ASSERT_TRUE(chart::FlowFeed::binFixed(layer.mailbox().back(), lockableSeries(2), mapping, {5, 1}));
    layer.mailbox().post();
    for (double width : {800., 200., 128.}) {
        SCOPED_TRACE(width);
        frame.context.surfaceBounds.setWidth(width);
        frame.context.raster.colPxF = width / 2;
        layer.sync(frame);
        layers.text.updateNodes(frame, context);
        EXPECT_FALSE(layer.drawing());
        EXPECT_TRUE(layer.cards().empty());
        EXPECT_FALSE(layer.presentation().spine(frame.context.raster));
        ASSERT_FALSE(layers.text.emptyGlyphs().empty());
        auto* backing = dynamic_cast<QSGSimpleRectNode*>(root->firstChild());
        ASSERT_NE(backing, nullptr);
        EXPECT_EQ(backing->color().alpha(), 255);
        EXPECT_TRUE(frame.context.surfaceBounds.contains(backing->rect()));
        for (const auto& glyph : layers.text.emptyGlyphs()) EXPECT_TRUE(backing->rect().contains(glyph.rect));
        footprintAllocations = 0; footprintCounting = true;
        layers.text.updateNodes(frame, context);
        footprintCounting = false;
        EXPECT_EQ(footprintAllocations.load(), 0u);
    }
    // The old text container owns its backing. A rebuilt scene must create a new one.
    root.reset();
    layers.text.onRootRebuilt();
    root.reset(layers.text.createContainer());
    context.root = root.get();
    layers.text.updateNodes(frame, context);
    auto* rebuilt = dynamic_cast<QSGSimpleRectNode*>(root->firstChild());
    ASSERT_NE(rebuilt, nullptr);
    EXPECT_FALSE(rebuilt->rect().isEmpty());
    frame.context.surfaceBounds.setWidth(50);
    layers.text.updateNodes(frame, context);
    EXPECT_TRUE(layers.text.emptyGlyphs().empty());
    EXPECT_TRUE(static_cast<QSGSimpleRectNode*>(root->firstChild())->rect().isEmpty());
    frame.context.surfaceBounds.setWidth(128);
    frame.context.raster.drawnStartMs += 1;
    layer.sync(frame); layers.text.updateNodes(frame, context);
    EXPECT_EQ(layer.pauseIssue(frame), chart::FootprintRowIssue::Loading) << "don't classify a new window with an old failure";
    EXPECT_FALSE(layers.text.emptyGlyphs().empty()) << "the narrow chart still offers a way to unlock";
    const auto bounds = frame.context.surfaceBounds;
    frame.context.surfaceBounds = {0, 0, 260, 36};
    layers.text.updateNodes(frame, context);
    EXPECT_FALSE(layers.text.emptyGlyphs().empty()) << "a short surface can still fit an unlock cue on one line";
    EXPECT_TRUE(frame.context.surfaceBounds.contains(rebuilt->rect()));
    frame.context.surfaceBounds = bounds;
    frame.context.surfaceBounds.setWidth(50);
    layers.text.updateNodes(frame, context);
    EXPECT_TRUE(layers.text.emptyGlyphs().empty());
    EXPECT_TRUE(rebuilt->rect().isEmpty());
    frame.context.surfaceBounds.setWidth(128);
    frame.context.raster.drawnStartMs -= 1;
    ASSERT_TRUE(chart::FlowFeed::binFixed(layer.mailbox().back(), lockableSeries(), mapping, {5, 1}));
    layer.mailbox().post();
    layer.sync(frame); layers.text.updateNodes(frame, context);
    EXPECT_TRUE(layer.drawing());
    EXPECT_TRUE(layers.text.emptyGlyphs().empty());
    EXPECT_TRUE(static_cast<QSGSimpleRectNode*>(root->firstChild())->rect().isEmpty());
}
TEST(FootprintFixed, MovingAPausedWindowKeepsANeutralCueUntilRowsAreReplaced) {
    using Issue = chart::FootprintRowIssue;
    chart::ChartLayers layers;
    auto& layer = layers.footprintCells;
    auto& look = layer.presentation();
    look.enabled = true;
    auto& atlas = layers.text.atlas;
    ChartTextAtlas::BuildParams params;
    params.fontPath = testpaths::qsource("resources/fonts/RobotoMono/RobotoMono-Regular.ttf");
    params.fontPx = 64;
    params.charset = " .ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    ASSERT_TRUE(atlas.build(params));
    std::unique_ptr<QSGNode> root(layers.text.createContainer());
    chart::LayerNodeContext context{nullptr, root.get(), layers.text.renderer, atlas, true};
    // Every window in the drag has 512 full columns of 257 rows and exceeds the cell limit.
    auto series = lockableSeries();
    auto& bar = series.bars[0].bar;
    bar.lowRow = 10000; bar.rows.clear();
    for (uint16_t i = 0; i < 257; ++i) bar.rows.push_back({i, 1, 1});
    bar.sellVol = bar.buyVol = 257; bar.delta = 0; bar.baseVolume = 514; bar.maxRowVol = 2;
    for (int i = 1; i < 550; ++i) {
        auto& col = series.bars[i * 1000].bar;
        col = bar; col.startMs = i * 1000;
    }
    auto frame = footprintChartFrame();
    auto& cam = frame.context.raster;
    frame.context.surfaceBounds = {0, 0, 1024, 620};
    const auto draw = [&] {
        layer.sync(frame);
        layers.text.updateNodes(frame, context);
    };
    const auto message = [&] {
        QString text;
        for (const auto& glyph : layers.text.emptyGlyphs())
            for (const auto c : QStringLiteral(".ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"))
                if (atlas.glyph(c).uv == glyph.uv) { text += c; break; }
        return text;
    };
    const auto publish = [&] {
        auto mapping = footprintFrame();
        mapping.raster = cam;
        ASSERT_TRUE(chart::FlowFeed::binFixed(layer.mailbox().back(), series, mapping, {1, 1}));
        layer.mailbox().post();
        draw();
    };
    for (double dpr : {1., 2.}) {
        SCOPED_TRACE(dpr);
        frame.context.surfaceDpr = dpr;
        cam = chart_raster::computeRaster({0, 512000, 9990, 10300, {}, 1000, 1, 1024, 620, dpr}, {});
        publish();
        ASSERT_EQ(layer.pauseIssue(frame), Issue::Capacity);
        const auto full = message();
        ASSERT_TRUE(full.contains("Toomanyrows.ZoominoruseAdaptive"));
        const auto compact = [&](int width, int height, const QString& expected) {
            const auto bounds = frame.context.surfaceBounds;
            frame.context.surfaceBounds = {0, 0, double(width), double(height)};
            draw();
            EXPECT_EQ(message(), expected);
            const auto box = static_cast<QSGSimpleRectNode*>(root->firstChild())->rect();
            EXPECT_TRUE(frame.context.surfaceBounds.contains(box));
            frame.context.surfaceBounds = bounds;
        };
        compact(260, 36, QStringLiteral("Toomanyrows.Zoomin"));
        compact(128, 56, QStringLiteral("ToomanyrowsZoomin"));
        compact(128, 36, QStringLiteral("Rowspaused"));
        const auto move = [&](double ms) {
            cam.leftF += ms * cam.pxPerMs();
            cam.drawnStartMs += ms; cam.drawnEndMs += ms;
            draw();
            EXPECT_EQ(layer.pauseIssue(frame), Issue::Loading);
            EXPECT_EQ(message(), "Footprintpaused.Checkingrows.UseAdaptive");
            EXPECT_FALSE(layer.drawing());
            EXPECT_EQ(look.coverage.barCount, 0);
            EXPECT_TRUE(layer.cards().empty());
            auto pending = footprintFrame();
            pending.raster = cam;
            const auto selection = layer.mailbox().drawnRows(pending, look.stageGeneration);
            EXPECT_EQ(selection.issue, Issue::Loading);
            EXPECT_EQ(selection.step.units, 0);
            EXPECT_FALSE(selection.canLock());
            EXPECT_TRUE(layer.emptyStateText(frame).isEmpty());
            EXPECT_FALSE(static_cast<QSGSimpleRectNode*>(root->firstChild())->rect().isEmpty());
        };
        for (int i = 0; i < 20; ++i) move(1500);
        compact(260, 36, QStringLiteral("Rowspaused.UseAdaptive"));
        compact(128, 56, QStringLiteral("RowspausedUseAdaptive"));
        compact(128, 36, QStringLiteral("Rowspaused"));
        for (int i = 0; i < 6; ++i) {
            move(1000);
            publish();
            EXPECT_EQ(message(), full);
        }
        cam.topF += .25 * cam.pxPerPrice();
        cam.drawnMinPrice += .25; cam.drawnMaxPrice += .25;
        move(0);
        footprintAllocations = 0; footprintCounting = true;
        draw();
        footprintCounting = false;
        EXPECT_EQ(footprintAllocations.load(), 0u);
        look.enabled = false; draw();
        EXPECT_TRUE(message().isEmpty());
        look.enabled = true;
        frame.context.overlays.footprint = false; draw();
        EXPECT_TRUE(message().isEmpty());
        frame.context.overlays.footprint = true;
        cam.valid = false; draw();
        EXPECT_TRUE(message().isEmpty());
        cam.valid = true;
        cam.heightDev = 0; draw();
        EXPECT_TRUE(message().isEmpty());
        cam.heightDev = int(620 * dpr);
        const auto moved = cam;
        cam.drawnEndMs = cam.drawnStartMs; draw();
        EXPECT_TRUE(message().isEmpty());
        cam = moved;
        cam.drawnMinPrice = std::numeric_limits<double>::quiet_NaN(); draw();
        EXPECT_TRUE(message().isEmpty());
        cam = moved;
        cam.tick = 0; draw();
        EXPECT_TRUE(message().isEmpty());
        cam = moved;
        cam.tick = std::numeric_limits<double>::infinity(); draw();
        EXPECT_TRUE(message().isEmpty());
        cam = moved;
        cam.tickSupplied = false;
        move(0);
        cam = moved;
        frame.context.time.activeTimeframeMs = 60000; draw();
        EXPECT_TRUE(message().isEmpty());
        frame.context.time.activeTimeframeMs = 1000;
        ++look.coverage.scopeGeneration; draw();
        EXPECT_TRUE(message().isEmpty()) << "a different symbol can use the same interval";
        --look.coverage.scopeGeneration;
        cam = chart_raster::computeRaster({0, 8000, 9990, 10300, {}, 1000, 1, 1024, 620, dpr}, {});
        move(0);
        publish();
        EXPECT_TRUE(layer.drawing());
        EXPECT_EQ(layer.pauseIssue(frame), Issue::None);
        EXPECT_TRUE(message().isEmpty());
        EXPECT_TRUE(static_cast<QSGSimpleRectNode*>(root->firstChild())->rect().isEmpty());
        cam.drawnEndMs += 1000;
        draw();
        EXPECT_TRUE(message().isEmpty()) << "a successful replacement ends the pause";
    }
    auto mapping = footprintFrame();
    cam = mapping.raster;
    ASSERT_TRUE(chart::FlowFeed::binFixed(layer.mailbox().back(), lockableSeries(2), mapping, {5, 1}));
    layer.mailbox().post(); draw();
    ASSERT_EQ(layer.pauseIssue(frame), Issue::Incompatible);
    cam.drawnStartMs += 1000; draw();
    EXPECT_EQ(layer.pauseIssue(frame), Issue::Loading);
    ASSERT_TRUE(chart::FlowFeed::bin(layer.mailbox().back(), lockableSeries(2), mapping));
    layer.mailbox().post(); draw();
    EXPECT_TRUE(message().isEmpty()) << "unlocking never keeps the old pause";
    ASSERT_TRUE(chart::FlowFeed::binFixed(layer.mailbox().back(), {}, mapping, {5, 1}));
    layer.mailbox().back().windowState = chart::FlowSnapshot::WindowState::Ready;
    layer.mailbox().post(); draw();
    EXPECT_TRUE(message().isEmpty()) << "an old empty window cannot classify a new window";
    cam = mapping.raster; draw();
    EXPECT_TRUE(layer.emptyStateText(frame).contains("no trade data"));
    EXPECT_TRUE(message().contains("notradedata"));
}
TEST(FootprintCells, TwoFramesAfterDataAndChangedSnapshotAllocateNothing) {
    chart::FootprintCellsLayer layer;
    layer.presentation().enabled = true;
    auto frame = footprintChartFrame();
    ASSERT_TRUE(chart::FlowFeed::bin(layer.mailbox().back(), footprintSeries(), footprintFrame()));
    layer.mailbox().post();
    std::unique_ptr<QSGNode> root(layer.createContainer());
    ChartTextRenderer text; ChartTextAtlas atlas;
    chart::LayerNodeContext context{nullptr, root.get(), text, atlas, false};
    layer.sync(frame); layer.updateNodes(frame, context);
    ASSERT_TRUE(layer.drawing()); ASSERT_EQ(layer.vertexCount(), 12 + 2 * 12) << "card, spine and a fill per side for each visible row, dust included";
    EXPECT_EQ(layer.stage(), chart::FootprintStage::Numbers);
    EXPECT_TRUE(layer.presentation().spineBar(frame.context.raster, 0));
    EXPECT_FALSE(layer.presentation().spineBar(frame.context.raster, 1000));
    // Fresh data and geometry every frame, not just a cache hit.
    for (int i = 0; i < 2; ++i) {
        ASSERT_TRUE(chart::FlowFeed::bin(layer.mailbox().back(), footprintSeries(), footprintFrame()));
        layer.mailbox().post();
        footprintAllocations = 0; footprintCounting = true;
        layer.sync(frame); layer.updateNodes(frame, context); layer.submitLabels(frame, context);
        footprintCounting = false;
        EXPECT_EQ(footprintAllocations.load(), 0u);
    }
    auto* geometry = static_cast<QSGGeometryNode*>(root->firstChild())->geometry();
    auto* vertices = geometry->vertexDataAsColoredPoint2D();
    EXPECT_FLOAT_EQ(vertices[0].x, 0); EXPECT_FLOAT_EQ(vertices[2].x, 100);
    layer.presentation().numbers = false; layer.sync(frame);
    EXPECT_EQ(layer.stage(), chart::FootprintStage::Cells);
    frame.context.raster.tick = 2; layer.sync(frame);
    EXPECT_FALSE(layer.drawing());
}
TEST(FootprintCells, GutterToggleMovesBothFillsAndDividerWithoutChangingCameraOrData) {
    chart::FootprintCellsLayer layer;
    layer.presentation().enabled = true;
    auto frame = footprintChartFrame();
    ASSERT_TRUE(chart::FlowFeed::bin(layer.mailbox().back(), footprintSeries(), footprintFrame()));
    layer.mailbox().post();
    std::unique_ptr<QSGNode> root(layer.createContainer());
    ChartTextRenderer text; ChartTextAtlas atlas;
    chart::LayerNodeContext context{nullptr, root.get(), text, atlas, false};
    for (const bool spine : {true, false, true, false}) {
        layer.presentation().spineCandles = spine;
        layer.sync(frame); layer.updateNodes(frame, context);
        ASSERT_EQ(layer.stage(), chart::FootprintStage::Numbers);
        ASSERT_EQ(layer.vertexCount(), 36);
        const auto* v = static_cast<QSGGeometryNode*>(root->firstChild())->geometry()->vertexDataAsColoredPoint2D();
        const float mid = spine ? 55 : 50;
        EXPECT_FLOAT_EQ(v[6].x, mid - .5f);
        EXPECT_FLOAT_EQ(v[12].x, spine ? 10.5f : .5f);
        EXPECT_FLOAT_EQ(v[14].x, mid - .5f);
        EXPECT_FLOAT_EQ(v[18].x, mid + .5f);
        EXPECT_FLOAT_EQ(v[20].x, 99.5f);
    }
    frame.context.raster.leftF = 10;
    frame.context.surfaceBounds.setWidth(80);
    layer.sync(frame); layer.updateNodes(frame, context);
    const auto* v = static_cast<QSGGeometryNode*>(root->firstChild())->geometry()->vertexDataAsColoredPoint2D();
    EXPECT_FLOAT_EQ(v[12].x, 0);
    EXPECT_FLOAT_EQ(v[6].x, 39.5f);
    EXPECT_FLOAT_EQ(v[20].x, 80);
}

TEST(FootprintCells, NativePricesPlaceClippedHistogramsSpinesAndOnlyWholeNonDustLabels) {
    ChartTextAtlas atlas;
    ChartTextAtlas::BuildParams params;
    params.fontPath = testpaths::qsource("resources/fonts/RobotoMono/RobotoMono-Regular.ttf");
    params.fontPx = 64; params.charset = "0123456789.<>kMBT";
    ASSERT_TRUE(atlas.build(params));
    chart::FootprintCellsLayer layer;
    auto& look = layer.presentation();
    look.enabled = true; look.fill = chart::FootprintFill::Length; look.dustNotional = 100;
    auto mapping = footprintFrame();
    mapping.raster = chart_raster::computeRaster({0, 1000, 99.625, 100.625, {}, 1000, 0, 100, 80, 1}, {});
    auto series = footprintSeries(.25);
    auto& bar = series.bars[0].bar;
    bar.lowRow = 399; bar.priceScale = 100;
    // The first bid is dust at 99.875, the last visible ask clips at the top.
    // The 4-unit bid at 102.75 sets the width denominator beyond price overscan.
    bar.rows = {{0, 100, 0}, {1, 100, 200}, {2, 0, 100}, {3, 0, 100}, {12, 400, 0}};
    bar.sellVol = 600; bar.buyVol = 400; bar.delta = -200; bar.baseVolume = 1000;
    ASSERT_TRUE(chart::FlowFeed::bin(layer.mailbox().back(), series, mapping));
    ASSERT_TRUE(layer.mailbox().post());
    auto frame = footprintChartFrame();
    auto& cam = frame.context.raster;
    cam = mapping.raster;
    frame.context.surfaceBounds = {0, 0, 100, 80};
    std::unique_ptr<QSGNode> root(layer.createContainer());
    ChartTextRenderer text;
    chart::LayerNodeContext context{nullptr, root.get(), text, atlas, true};
    const auto draw = [&] {
        layer.sync(frame); layer.updateNodes(frame, context); layer.submitLabels(frame, context);
    };
    draw();
    ASSERT_TRUE(layer.drawing());
    EXPECT_EQ(layer.current().tick, .0125);
    EXPECT_EQ(layer.current().rowPrice(), .25);
    EXPECT_EQ(layer.current().maxRowVolume, 3);
    ASSERT_EQ(layer.current().cellCount, 4);
    EXPECT_EQ(layer.current().bars[0].maxSideVol, 400);
    ASSERT_TRUE(look.spineBar(cam, 0));
    EXPECT_EQ(look.coverage.bars[0].low, 99.75);
    EXPECT_EQ(look.coverage.bars[0].high, 103);
    ASSERT_EQ(layer.cards().size(), 1u);
    EXPECT_EQ(layer.cards()[0], QRectF(0, 0, 100, 70));
    ASSERT_EQ(layer.vertexCount(), 42);
    const auto* v = static_cast<QSGGeometryNode*>(root->firstChild())->geometry()->vertexDataAsColoredPoint2D();
    EXPECT_FLOAT_EQ(v[18].x, 54.5f - 11);
    EXPECT_FLOAT_EQ(v[26].x, 55.5f + 22);
    EXPECT_FLOAT_EQ(v[18].y, 30);
    EXPECT_FLOAT_EQ(v[19].y, 50);
    EXPECT_FLOAT_EQ(v[36].y, 0);
    EXPECT_FLOAT_EQ(v[37].y, 10);
    ASSERT_EQ(layer.glyphCount(), 3u);
    EXPECT_GT(layer.glyphs()[0].debugAnchor.y(), 30);
    EXPECT_LT(layer.glyphs()[0].debugAnchor.y(), 50);
    EXPECT_EQ(layer.glyphs()[0].debugAnchor.y(), layer.glyphs()[1].debugAnchor.y());
    EXPECT_EQ(layer.glyphs()[2].debugAnchor.y(), layer.glyphs()[0].debugAnchor.y() - 20);
    const auto glyphs = layer.glyphs();
    const auto card = layer.cards()[0];
    const auto dustAndStrip = [&] {
        look.dustNotional = 100.25;
        draw();
        EXPECT_EQ(layer.glyphCount(), 2u);
        cam.colPxF = 16;
        draw();
        EXPECT_EQ(layer.stage(), chart::FootprintStage::Strip);
        EXPECT_EQ(layer.vertexCount(), 18);
        EXPECT_TRUE(layer.cards().empty());
        EXPECT_FALSE(layer.drawingNumbers());
        EXPECT_FALSE(look.spineBar(cam, 0));
    };
    dustAndStrip();
    look.dustNotional = 100;
    cam = mapping.raster;
    ASSERT_TRUE(chart::FlowFeed::binFixed(layer.mailbox().back(), series, mapping, {1, 4}));
    EXPECT_TRUE(layer.mailbox().post());
    footprintAllocations = 0; footprintCounting = true;
    draw();
    footprintCounting = false;
    EXPECT_EQ(footprintAllocations.load(), 0u);
    EXPECT_EQ(layer.current().bars[0].maxSideVol, 400);
    ASSERT_EQ(layer.cards().size(), 1u);
    EXPECT_EQ(layer.cards()[0], card);
    ASSERT_EQ(layer.glyphCount(), glyphs.size());
    for (size_t i = 0; i < glyphs.size(); ++i) EXPECT_EQ(layer.glyphs()[i].rect, glyphs[i].rect);
    EXPECT_TRUE(look.spineBar(cam, 0));
    dustAndStrip();
}

TEST(FootprintCells, HistogramsScaleBothSidesToTheWholeBarAndClipAfterSizing) {
    using Fill = chart::FootprintFill;
    chart::FootprintCellsLayer layer;
    auto& look = layer.presentation();
    look.enabled = true;
    EXPECT_EQ(look.fill, Fill::Intensity);
    auto frame = footprintChartFrame();
    auto series = footprintSeries();
    auto& bar = series.bars[0].bar;
    // Two half-tick rows beyond overscan merge into the peak bid (800), with a larger total (900).
    bar.rows = {{0, 200, 400}, {2, 0, 100}, {40, 450, 100}, {41, 350, 0}};
    ASSERT_TRUE(chart::FlowFeed::bin(layer.mailbox().back(), series, footprintFrame()));
    ASSERT_EQ(layer.mailbox().back().cellCount, 2);
    ASSERT_EQ(layer.mailbox().back().bars[0].maxSideVol, 800);
    ASSERT_EQ(layer.mailbox().back().bars[0].maxRowVol, 900);
    layer.mailbox().post();
    std::unique_ptr<QSGNode> root(layer.createContainer());
    ChartTextRenderer text; ChartTextAtlas atlas;
    chart::LayerNodeContext context{nullptr, root.get(), text, atlas, false};
    const auto draw = [&](Fill fill) {
        look.fill = fill;
        layer.sync(frame); layer.updateNodes(frame, context);
        return static_cast<QSGGeometryNode*>(root->firstChild())->geometry()->vertexDataAsColoredPoint2D();
    };
    const auto* v = draw(Fill::Intensity);
    ASSERT_EQ(layer.vertexCount(), 30);
    EXPECT_FLOAT_EQ(v[12].x, 10.5f);
    EXPECT_FLOAT_EQ(v[20].x, 99.5f);
    for (const auto fill : {Fill::Length, Fill::Both}) {
        look.windowIntensity = false;
        v = draw(fill);
        EXPECT_FLOAT_EQ(v[12].x, 54.5f - 11);
        EXPECT_FLOAT_EQ(v[14].x, 54.5f);
        EXPECT_FLOAT_EQ(v[18].x, 55.5f);
        EXPECT_FLOAT_EQ(v[20].x, 55.5f + 22);
        EXPECT_FLOAT_EQ(v[26].x, 55.5f + 5.5f);
        EXPECT_EQ(v[12].a == v[18].a, fill == Fill::Length);
        const auto alpha = v[12].a;
        look.windowIntensity = true;
        v = draw(fill);
        EXPECT_FLOAT_EQ(v[12].x, 43.5f);
        EXPECT_FLOAT_EQ(v[20].x, 77.5f);
        EXPECT_EQ(v[12].a != alpha, fill == Fill::Both);
    }
    EXPECT_FLOAT_EQ(draw(Fill::Intensity)[12].x, 10.5f);
    look.spineCandles = false;
    for (const auto fill : {Fill::Length, Fill::Both}) {
        v = draw(fill);
        EXPECT_FLOAT_EQ(v[12].x, 49.5f - 12.25f);
        EXPECT_FLOAT_EQ(v[20].x, 50.5f + 24.5f);
        EXPECT_NEAR(v[12].a / 255., fill == Fill::Length ? .5 : .34, .004);
        EXPECT_NEAR(v[18].a / 255., .5, .004);
    }
    look.spineCandles = true;
    frame.context.raster.leftF = 45;
    frame.context.surfaceBounds.setWidth(20);
    v = draw(Fill::Length);
    EXPECT_FLOAT_EQ(v[12].x, 0);
    EXPECT_FLOAT_EQ(v[14].x, 9.5f);
    EXPECT_FLOAT_EQ(v[20].x, 20);
}

TEST(FootprintCells, SettingsPersistAndRejectInvalidVariantsAtomically) {
    QTemporaryDir dir;
    QSettings settings(dir.filePath("chart.ini"), QSettings::IniFormat);
    heatmap::HeatmapSettingsStore store(settings);
    heatmap::HeatmapChartSettings value;
    EXPECT_TRUE(heatmap::applySettingsPatch(value, {{"footprintFill", "both"}, {"footprintIntensity", "window"},
        {"footprintCandle", "full"}, {"footprintNumbers", false}}).isEmpty());
    store.save("test", value);
    auto loaded = store.load("test", ClientHeatmapConfig{});
    EXPECT_EQ(loaded.footprintFill, "both");
    EXPECT_EQ(loaded.footprintIntensity, "window");
    EXPECT_EQ(loaded.footprintCandle, "full"); EXPECT_FALSE(loaded.footprintNumbers);
    EXPECT_FALSE(heatmap::applySettingsPatch(loaded, {{"footprintIntensity", "bad"}, {"footprintNumbers", true}}).isEmpty());
    EXPECT_EQ(loaded.footprintIntensity, "window"); EXPECT_FALSE(loaded.footprintNumbers);
    settings.setValue("heatmap/test/footprintFill", "unknown");
    const auto fallback = store.load("test", ClientHeatmapConfig{});
    EXPECT_EQ(fallback.footprintFill, "brightness");
    EXPECT_EQ(fallback.footprintIntensity, "window");
    chart::LayerVisibility visibility;
    EXPECT_TRUE(visibility.setProperty("footprintFill", "length"));
    EXPECT_TRUE(visibility.setProperty("footprintFill", "unknown"));
    EXPECT_EQ(visibility.footprintFill(), "length");
    EXPECT_TRUE(visibility.setProperty("footprintIntensity", "window"));
    EXPECT_TRUE(visibility.setProperty("footprintNumbers", false));
    EXPECT_TRUE(visibility.setProperty("footprintCandle", "full"));
    EXPECT_EQ(visibility.footprintIntensity(), "window");
    EXPECT_FALSE(visibility.footprintNumbers()); EXPECT_EQ(visibility.footprintCandle(), "full");
}
TEST(FootprintCells, FootprintHasNoSourceSettingAndStaleSavedKeyIsIgnored) {
    heatmap::HeatmapChartSettings value;
    const auto error = heatmap::applySettingsPatch(value, {{"footprintSource", "cells"}});
    EXPECT_EQ(error, "Unknown heatmap setting: footprintSource");
    EXPECT_FALSE(heatmap::settingsJson(value).contains("footprintSource"));
    chart::LayerVisibility visibility;
    EXPECT_LT(visibility.metaObject()->indexOfProperty("footprintSource"), 0);
    QTemporaryDir dir;
    QSettings settings(dir.filePath("chart.ini"), QSettings::IniFormat);
    settings.setValue("heatmap/test/footprintSource", "q16");
    settings.setValue("heatmap/test/footprintIntensity", "window");
    heatmap::HeatmapSettingsStore store(settings);
    const auto loaded = store.load("test", ClientHeatmapConfig{});
    EXPECT_EQ(loaded.footprintFill, "brightness");
    EXPECT_EQ(loaded.footprintIntensity, "window");
    EXPECT_EQ(loaded.footprintCandle, heatmap::HeatmapChartSettings{}.footprintCandle);
}
} // namespace

TEST(FootprintCells, ShortLabelsFitSplitCellsWithoutChangingBands) {
    ChartTextAtlas atlas;
    ChartTextAtlas::BuildParams params;
    params.fontPath = testpaths::qsource("resources/fonts/RobotoMono/RobotoMono-Regular.ttf");
    params.fontPx = 64; params.charset = "0123456789.<>kMBT";
    ASSERT_TRUE(atlas.build(params));
    chart::FootprintCellsLayer layer;
    auto& look = layer.presentation();
    look.enabled = true;
    look.spineCandles = false;
    look.dustNotional = 0;
    ASSERT_TRUE(chart::FlowFeed::bin(layer.mailbox().back(), footprintSeries(), footprintFrame()));
    layer.mailbox().post();
    std::unique_ptr<QSGNode> root(layer.createContainer());
    ChartTextRenderer text;
    chart::LayerNodeContext context{nullptr, root.get(), text, atlas, true};
    auto frame = footprintChartFrame();
    auto& cam = frame.context.raster;
    const auto draw = [&](double width, double height, chart::ChartTextRule rule = {}) {
        cam.colPxF = width * cam.dpr;
        cam.rowPxF = height * cam.dpr;
        cam.topF = 105 * cam.rowPxF;
        layer.sync(frame); layer.updateNodes(frame, context); layer.submitLabels(frame, context, rule);
        return layer.glyphCount();
    };
    for (double dpr : {1., 1.5, 2.}) {
        cam.dpr = frame.context.surfaceDpr = dpr;
        // 2.4, 4.4, 1.7 and 2.7 fit, without the five-digit Numbers grouping.
        EXPECT_EQ(draw(68, 20), 12u);
        EXPECT_EQ(layer.stage(), chart::FootprintStage::Cells);
        EXPECT_TRUE(layer.drawingNumbers());
        EXPECT_EQ(layer.current().bandRows, 1);
        const auto original = layer.glyphs();
        for (auto fill : {chart::FootprintFill::Length, chart::FootprintFill::Both, chart::FootprintFill::Intensity}) {
            look.fill = fill;
            ASSERT_EQ(draw(68, 20), 12u);
            ASSERT_EQ(layer.glyphs().size(), original.size());
            for (size_t i = 0; i < original.size(); ++i) {
                const auto& glyph = layer.glyphs()[i];
                EXPECT_EQ(glyph.rect, original[i].rect);
                if (fill != chart::FootprintFill::Intensity)
                    EXPECT_EQ(glyph.color.rgb(), chart::ChartLookSettings::footprintText().rgb());
            }
        }
        look.numbers = false;
        EXPECT_EQ(draw(68, 20), 0u);
        EXPECT_FALSE(layer.drawingNumbers());
        look.numbers = true;
        EXPECT_EQ(draw(68, 17), 0u); // cold entry needs one spare vertical pixel
        EXPECT_EQ(draw(68, 18), 12u);
        EXPECT_EQ(draw(68, 17), 12u);
        EXPECT_EQ(draw(68, 16), 0u);
        EXPECT_EQ(draw(68, 20, chart::ChartTextRule::clamped(17, 18, 2)), 0u);
        EXPECT_EQ(draw(68, 20), 12u);
        EXPECT_EQ(draw(48, 20), 0u);
        EXPECT_EQ(draw(20, 20), 0u);
        EXPECT_EQ(layer.stage(), chart::FootprintStage::Strip);
        EXPECT_EQ(draw(68, 20), 12u);
        look.spineCandles = true;
        EXPECT_EQ(draw(62, 20), 0u);
        look.spineCandles = false;
        EXPECT_EQ(draw(62, 20), 12u);
        EXPECT_EQ(draw(100, 20), 12u);
        EXPECT_EQ(layer.stage(), chart::FootprintStage::Numbers);
    }
    auto& compact = layer.mailbox().back(); compact = layer.current();
    compact.cells[0].bidVol = 99'960; // rounds up to 1k
    compact.cells[0].askVol = 1'230'000; // 12.3k compresses to 12k
    layer.mailbox().post();
    footprintAllocations = 0; footprintCounting = true;
    const auto count = draw(68, 20);
    footprintCounting = false;
    EXPECT_EQ(footprintAllocations.load(), 0u);
    EXPECT_EQ(count, 11u);
    EXPECT_EQ(layer.textFit().form, int(chart::NumberForm::Compact));
    auto& mixed = layer.mailbox().back(); mixed = layer.current();
    mixed.cells[0].askVol = 440;
    mixed.cells[0].bidVol = 12'300'000; // 123k no longer fits, even in Compact
    layer.mailbox().post();
    EXPECT_EQ(draw(68, 20), 0u);
    EXPECT_FALSE(layer.drawingNumbers());
    EXPECT_EQ(draw(68, 20, chart::ChartTextRule::clamped(11, 18, 2)), 13u);
}

TEST(FootprintCells, NumbersLayoutIsBoundedAndAllocatesNothingAfterWarmup) {
    QTemporaryDir cache;
    QString error;
    HostSettingsGuard hostSettings; // before activate: it records the isolated QSettings state
    ASSERT_TRUE(AgentHostMode::activate(cache.path(), {}, &error)) << error.toStdString();
    ChartTextAtlas atlas;
    ChartTextAtlas::BuildParams params;
    params.fontPath = testpaths::qsource("resources/fonts/RobotoMono/RobotoMono-Regular.ttf");
    params.fontPx = 64; params.charset = " 0123456789.+-,:/<>$%kMBABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    ASSERT_TRUE(atlas.build(params));
    const double widest = chart::kFlowMagnitudeGlyphs * atlas.glyph(QChar('8')).advance * chart::kFootprintTextPx / atlas.fontPx();
    EXPECT_LE(widest, (chart::kFootprintNumbersFitColumn - chart::kFootprintCandleSpace) / 2 - 2 * chart::ChartTextRule::kDefaultPadPx);
    chart::FootprintCellsLayer layer;
    layer.presentation().enabled = true;
    auto frame = footprintChartFrame();
    ASSERT_TRUE(chart::FlowFeed::bin(layer.mailbox().back(), footprintSeries(), footprintFrame()));
    layer.mailbox().post();
    std::unique_ptr<QSGNode> root(layer.createContainer());
    ChartTextRenderer text;
    chart::LayerNodeContext context{nullptr, root.get(), text, atlas, true};
    layer.sync(frame); layer.updateNodes(frame, context); layer.submitLabels(frame, context);
    EXPECT_EQ(layer.glyphCount(), 0u) << "default dust threshold hides every fixture number";
    layer.presentation().dustNotional = 0;
    layer.sync(frame); layer.updateNodes(frame, context); layer.submitLabels(frame, context);
    ASSERT_GT(layer.glyphCount(), 0u);
    EXPECT_TRUE(layer.drawingNumbers());
    const auto first = layer.glyphs().front().debugAnchor.x();
    layer.presentation().spineCandles = false;
    layer.sync(frame); layer.updateNodes(frame, context); layer.submitLabels(frame, context);
    ASSERT_FALSE(layer.glyphs().empty());
    EXPECT_NEAR(layer.glyphs().front().debugAnchor.x(), first - 7.5, .51);
    layer.presentation().spineCandles = true;
    layer.sync(frame); layer.updateNodes(frame, context); layer.submitLabels(frame, context);
    ASSERT_FALSE(layer.glyphs().empty());
    EXPECT_DOUBLE_EQ(layer.glyphs().front().debugAnchor.x(), first);
    for (int i = 0; i < 2; ++i) {
        footprintAllocations = 0; footprintCounting = true;
        layer.sync(frame); layer.updateNodes(frame, context); layer.submitLabels(frame, context);
        footprintCounting = false;
        EXPECT_EQ(footprintAllocations.load(), 0u);
    }
    // Zero side is absent, while the other side keeps its full formatted run.
    auto& next = layer.mailbox().back();
    next = layer.current();
    next.bars[0].cellCount = 1; next.cellCount = 1;
    next.cells[0].bidVol = 0; next.cells[0].askVol = 245;
    layer.mailbox().post();
    layer.sync(frame); layer.updateNodes(frame, context); layer.submitLabels(frame, context);
    ASSERT_EQ(layer.glyphCount(), 4u); // 2.45, no zero-side glyph
    frame.context.raster.rowPxF = chart::kFootprintNumbersRow;
    frame.context.raster.topF = 105 * chart::kFootprintNumbersRow;
    layer.sync(frame); layer.updateNodes(frame, context); layer.submitLabels(frame, context);
    EXPECT_EQ(layer.glyphCount(), 4u) << "13 px numbers fit at the row entry threshold with the full chart atlas";
    layer.presentation().dustNotional = 2500;
    layer.updateNodes(frame, context); layer.submitLabels(frame, context);
    EXPECT_EQ(layer.glyphCount(), 0u) << "numbers below the dust threshold are omitted";
    layer.presentation().dustNotional = 0;
    layer.updateNodes(frame, context); layer.submitLabels(frame, context);
    for (const auto& glyph : layer.glyphs()) EXPECT_DOUBLE_EQ(glyph.color.alphaF(), 1);
    // Rebuild warmed geometry and label runs, not merely a cache hit.
    for (int i = 0; i < 3; ++i) {
        auto& changed = layer.mailbox().back(); changed = layer.current();
        changed.cells[0].askVol = 250 + i;
        layer.mailbox().post();
        footprintAllocations = 0; footprintCounting = true;
        layer.sync(frame); layer.updateNodes(frame, context); layer.submitLabels(frame, context);
        footprintCounting = false;
        EXPECT_EQ(footprintAllocations.load(), 0u);
    }
    auto& widestRow = layer.mailbox().back(); widestRow = layer.current();
    widestRow.cells[0].bidVol = 123400; widestRow.cells[0].askVol = 123400;
    layer.mailbox().post();
    frame.context.raster.colPxF = chart::kFootprintNumbersColumn;
    frame.context.raster.rowPxF = chart::kFootprintNumbersRow;
    frame.context.raster.topF = 105 * frame.context.raster.rowPxF;
    layer.sync(frame); layer.updateNodes(frame, context); layer.submitLabels(frame, context);
    ASSERT_EQ(layer.glyphCount(), 10u); // 1.23k on both sides
    frame.context.raster.colPxF = chart::kFootprintNumbersFitColumn;
    frame.context.raster.rowPxF = chart::kFootprintNumbersFitRow;
    frame.context.raster.topF = 105 * frame.context.raster.rowPxF;
    layer.sync(frame); layer.updateNodes(frame, context); layer.submitLabels(frame, context);
    EXPECT_EQ(layer.stage(), chart::FootprintStage::Numbers);
    EXPECT_EQ(layer.glyphCount(), 10u) << "widest labels survive at the hysteresis exit edge";
    // All or none (chart text rule): each number is its own per-value text, centred; at 18 px
    // "5" fits its half column and "123k" does not, so the frame shows no number at all.
    auto& mixed = layer.mailbox().back(); mixed = layer.current();
    mixed.cells[0].bidVol = 500; mixed.cells[0].askVol = 12'300'000;
    layer.mailbox().post();
    frame.context.raster.colPxF = chart::kFootprintNumbersColumn;
    frame.context.raster.rowPxF = 24; // one row per band, tall enough for 18 px with its padding
    frame.context.raster.topF = 102 * frame.context.raster.rowPxF;
    const auto large = chart::ChartTextRule::clamped(18, 18, 2);
    layer.sync(frame); layer.updateNodes(frame, context); layer.submitLabels(frame, context, large);
    EXPECT_EQ(layer.glyphCount(), 0u);
    EXPECT_FALSE(layer.textFit().on);
    // Each value prints per value: 5 and 123k, and that text fits the default rule.
    layer.submitLabels(frame, context, chart::ChartTextRule{});
    EXPECT_EQ(layer.glyphCount(), 5u) << "5 and 123k at the default rule";
    EXPECT_TRUE(layer.textFit().on);
    // A new timeframe (or tick, or a symbol switch through invalid data) forgets the decision.
    auto other = frame;
    other.context.time.activeTimeframeMs = 5000;
    layer.sync(other);
    EXPECT_EQ(layer.textFit(), chart::ChartTextFit{});
    layer.sync(frame); layer.updateNodes(frame, context); layer.submitLabels(frame, context, chart::ChartTextRule{});
    EXPECT_TRUE(layer.textFit().on);
    layer.presentation().numbers = false;
    layer.sync(frame); layer.submitLabels(frame, context);
    EXPECT_EQ(layer.glyphCount(), 0u);
    EXPECT_TRUE(layer.drawing());
    EXPECT_FALSE(layer.drawingNumbers());
}

// Footprint numbers (owner 2026-11-18): each number is the shared formatter's per-value text
// in the layer's form, its ink box centred in its usable half cell (clear of the candle space
// and the spine). Pen start and baseline are device-snapped; centring error <= half a device px.
struct FootprintNumber { std::string text; double inkLeft = 0, inkRight = 0; QPointF anchor; };
struct FootprintRun {
    std::vector<FootprintNumber> numbers;
    double scale = 0, mid = 0, colLogical = 0;
    std::string full[4], compact[4];
};
FootprintRun footprintRun(const std::array<int64_t, 4>& volumes, double colLogical, double dpr) {
    FootprintRun out;
    ChartTextAtlas atlas;
    ChartTextAtlas::BuildParams params;
    params.fontPath = testpaths::qsource("resources/fonts/RobotoMono/RobotoMono-Regular.ttf");
    params.fontPx = 64; params.charset = "0123456789.<>kMBT";
    EXPECT_TRUE(atlas.build(params));
    chart::FootprintCellsLayer layer;
    layer.presentation().enabled = true;
    layer.presentation().dustNotional = 0;
    auto frame = footprintChartFrame();
    auto& raster = frame.context.raster;
    raster.dpr = dpr;
    raster.colPxF = colLogical * dpr;
    raster.rowPxF = 24 * dpr;
    raster.topF = 102 * raster.rowPxF;
    EXPECT_TRUE(chart::FlowFeed::bin(layer.mailbox().back(), footprintSeries(), footprintFrame()));
    auto& data = layer.mailbox().back();
    EXPECT_EQ(data.cellCount, 2);
    data.cells[0].bidVol = volumes[0]; data.cells[0].askVol = volumes[1];
    data.cells[1].bidVol = volumes[2]; data.cells[1].askVol = volumes[3];
    for (size_t i = 0; i < 4; ++i) {
        char t[24];
        chart::formatChartNumber(double(volumes[i]) / 100, t);
        out.full[i] = t;
        chart::formatChartNumber(double(volumes[i]) / 100, t, {chart::NumberForm::Compact});
        out.compact[i] = t;
    }
    layer.mailbox().post();
    std::unique_ptr<QSGNode> root(layer.createContainer());
    ChartTextRenderer text;
    chart::LayerNodeContext context{nullptr, root.get(), text, atlas, true};
    layer.sync(frame); layer.updateNodes(frame, context); layer.submitLabels(frame, context);
    EXPECT_TRUE(layer.textFit().on);
    out.scale = layer.textFit().sizePx / atlas.fontPx();
    out.colLogical = colLogical;
    out.mid = (colLogical + chart::kFootprintCandleSpace) * .5;
    const double pad = atlas.paddingPx() * out.scale;
    for (const auto& glyph : layer.glyphs()) {
        char c = '?';
        for (const char k : std::string(params.charset.toLatin1().constData()))
            if (atlas.glyph(QChar(k)).uv == glyph.uv) c = k;
        if (out.numbers.empty() || out.numbers.back().anchor != glyph.debugAnchor) {
            out.numbers.push_back({"", glyph.rect.left() + pad, 0, glyph.debugAnchor});
        }
        out.numbers.back().text += c;
        out.numbers.back().inkRight = glyph.rect.right() - pad;
    }
    return out;
}

TEST(FootprintCells, NumbersAreCentredInTheirHalfCell) {
    QTemporaryDir cache;
    QString error;
    HostSettingsGuard hostSettings; // before activate: it records the isolated QSettings state
    ASSERT_TRUE(AgentHostMode::activate(cache.path(), {}, &error)) << error.toStdString();
    for (const double dpr : {1.0, 2.0})
        for (const double col : {160.0, 161.0, 163.5}) {
            SCOPED_TRACE(std::to_string(dpr) + " x " + std::to_string(col));
            const auto run = footprintRun({22, 373, 3, 1240}, col, dpr); // 0.22 | 3.73, 0.03 | 12.4
            ASSERT_EQ(run.numbers.size(), 4u);
            for (const auto& n : run.numbers) {
                EXPECT_NEAR(n.anchor.x() * dpr, std::round(n.anchor.x() * dpr), 1e-6) << "pen start snapped";
                EXPECT_NEAR(n.anchor.y() * dpr, std::round(n.anchor.y() * dpr), 1e-6) << "baseline snapped";
                const bool sell = n.inkRight <= run.mid;
                const double boxLeft = sell ? chart::kFootprintCandleSpace : run.mid, boxRight = sell ? run.mid : col;
                EXPECT_LE(std::abs((n.inkLeft + n.inkRight) * .5 - (boxLeft + boxRight) * .5), 0.5 / dpr + 1e-6) << n.text;
            }
        }
}

// A mixed-magnitude frame prints each value exactly as the formatter does in the layer's
// form: no shared unit, no shared decimals.
TEST(FootprintCells, MixedMagnitudesPrintTheFormatterText) {
    QTemporaryDir cache;
    QString error;
    HostSettingsGuard hostSettings; // before activate: it records the isolated QSettings state
    ASSERT_TRUE(AgentHostMode::activate(cache.path(), {}, &error)) << error.toStdString();
    const auto run = footprintRun({123'400, 1'234'500, 24'500, 3}, 200, 1); // 1234 | 12345, 245 | 0.03
    std::multiset<std::string> drawn, expected;
    for (const auto& n : run.numbers) drawn.insert(n.text);
    for (const auto& t : run.full) expected.insert(t);
    EXPECT_EQ(drawn, expected);
    EXPECT_EQ(expected, (std::multiset<std::string>{"1.23k", "12.3k", "245", "0.03"}));
}

// A coalesced symbol switch (a new scope generation, no invalid snapshot between) forgets
// the text decision.
TEST(FootprintCells, AScopeSwitchForgetsTheDecision) {
    QTemporaryDir cache;
    QString error;
    HostSettingsGuard hostSettings; // before activate: it records the isolated QSettings state
    ASSERT_TRUE(AgentHostMode::activate(cache.path(), {}, &error)) << error.toStdString();
    ChartTextAtlas atlas;
    ChartTextAtlas::BuildParams params;
    params.fontPath = testpaths::qsource("resources/fonts/RobotoMono/RobotoMono-Regular.ttf");
    params.fontPx = 64; params.charset = "0123456789.<>kMBT";
    ASSERT_TRUE(atlas.build(params));
    chart::FootprintCellsLayer layer;
    layer.presentation().enabled = true;
    layer.presentation().dustNotional = 0;
    auto frame = footprintChartFrame();
    frame.context.raster.colPxF = 160;
    frame.context.raster.rowPxF = 24;
    frame.context.raster.topF = 102 * frame.context.raster.rowPxF;
    std::unique_ptr<QSGNode> root(layer.createContainer());
    ChartTextRenderer text;
    chart::LayerNodeContext context{nullptr, root.get(), text, atlas, true};
    const auto publish = [&](uint64_t generation) {
        ASSERT_TRUE(chart::FlowFeed::bin(layer.mailbox().back(), footprintSeries(), footprintFrame()));
        layer.mailbox().back().scopeGeneration = generation;
        layer.mailbox().post();
    };
    publish(1);
    layer.sync(frame); layer.updateNodes(frame, context); layer.submitLabels(frame, context);
    ASSERT_TRUE(layer.textFit().on);
    publish(2);
    layer.sync(frame);
    EXPECT_EQ(layer.textFit(), chart::ChartTextFit{}) << "a new scope generation forgets the decision";
}

// All or none at the footprint's budgets: more wanted numbers than the collection holds,
// or more glyphs than kMaxGlyphs in every form, draw no number at all (never a subset).
TEST(FootprintCells, CollectionOverflowAndGlyphBudgetDrawNone) {
    QTemporaryDir cache;
    QString error;
    HostSettingsGuard hostSettings; // before activate: it records the isolated QSettings state
    ASSERT_TRUE(AgentHostMode::activate(cache.path(), {}, &error)) << error.toStdString();
    ChartTextAtlas atlas;
    ChartTextAtlas::BuildParams params;
    params.fontPath = testpaths::qsource("resources/fonts/RobotoMono/RobotoMono-Regular.ttf");
    params.fontPx = 64; params.charset = "0123456789.<>kMBT";
    ASSERT_TRUE(atlas.build(params));
    const auto run = [&](int bars, int rows, int64_t volume) {
        chart::FootprintCellsLayer layer;
        layer.presentation().enabled = true;
        layer.presentation().dustNotional = 0;
        chart::ChartFrame frame;
        auto& f = frame.context;
        f.surfaceBounds = {0, 0, double(bars) * 160, double(rows) * 18 + 10};
        f.itemBounds = f.surfaceBounds;
        f.time.activeTimeframeMs = 1000;
        f.overlays.footprint = true;
        auto& r = f.raster;
        r.valid = true; r.dpr = 1; r.tick = 1; r.tfMs = 1000;
        r.rowPx = 18; r.rowPxF = 18; r.colPx = 160; r.colPxF = 160;
        r.drawnStartMs = 0; r.drawnEndMs = bars * 1000.0; r.drawnMinPrice = 100; r.drawnMaxPrice = 100.0 + rows;
        r.topF = (100.0 + rows) * 18; r.heightDev = rows * 18 + 10; r.widthDev = bars * 160;
        auto& data = layer.mailbox().back();
        data.valid = true; data.timeframeMs = 1000; data.tick = 1;
        for (int b = 0; b < bars; ++b) {
            auto& bar = data.bars[size_t(b)];
            bar.startMs = b * 1000; bar.baseScale = 100;
            bar.firstCell = data.cellCount; bar.cellCount = rows; bar.lowRow = 100; bar.highRow = 100 + rows;
            for (int row = 0; row < rows; ++row) {
                auto& cell = data.cells[size_t(data.cellCount++)];
                cell.row = 100 + row; cell.span = 1; cell.bidVol = volume; cell.askVol = volume;
            }
            bar.maxSideVol = volume; bar.maxRowVol = 2 * volume;
        }
        data.barCount = bars; data.visibleBarCount = bars;
        layer.mailbox().post();
        std::unique_ptr<QSGNode> root(layer.createContainer());
        ChartTextRenderer text;
        chart::LayerNodeContext context{nullptr, root.get(), text, atlas, true};
        layer.sync(frame); layer.updateNodes(frame, context); layer.submitLabels(frame, context);
        EXPECT_EQ(layer.stage(), chart::FootprintStage::Numbers);
        return std::pair{layer.glyphCount(), layer.textFit().on};
    };
    // A small frame of the same cells draws its numbers ("123k" in both forms: four glyphs).
    EXPECT_GT(run(4, 10, 12'345'600).first, 0u);
    // 20 x 300 bands, both sides: 12,000 numbers, more than the collection holds.
    EXPECT_EQ(run(20, 300, 12'345'600), (std::pair<size_t, bool>{0u, false}));
    // The same overflow with one-glyph numbers (5): within the glyph budget, still none.
    EXPECT_EQ(run(20, 300, 500), (std::pair<size_t, bool>{0u, false}));
    // 20 x 240 x 2 = 9,600 numbers of four glyphs or more: 38,400 > 32,000 in every form.
    EXPECT_EQ(run(20, 240, 12'345'600), (std::pair<size_t, bool>{0u, false}));
    // 20 x 180 x 2 = 7,200 numbers: within the budget, every number drawn.
    EXPECT_EQ(run(20, 180, 12'345'600).first, 7'200u * 4);
}

TEST(FootprintSource, CellsAreTheOnlyFootprintLayerAndNeedNoSourceSetting) {
    chart::ChartLayers layers;
    EXPECT_FALSE(layers.registry.precedes("footprint", "footprintCells"));
    EXPECT_FALSE(layers.registry.precedes("footprint", "profiles"));
    EXPECT_TRUE(layers.registry.precedes("heatmap", "footprintCells"));
    EXPECT_TRUE(layers.registry.precedes("footprintCells", "profiles"));
    auto frame = footprintChartFrame();
    auto& look = layers.footprintCells.presentation();
    look.enabled = true;
    ASSERT_TRUE(chart::FlowFeed::bin(layers.footprintCells.mailbox().back(), footprintSeries(), footprintFrame()));
    layers.footprintCells.mailbox().post();
    layers.footprintCells.sync(frame);
    EXPECT_TRUE(layers.footprintCells.drawing()) << "enabled footprint draws cells with no source choice";
    EXPECT_TRUE(look.spineBar(frame.context.raster, 0));
    EXPECT_FALSE(look.spineBar(frame.context.raster, 1000));
    frame.context.overlays.footprint = false;
    layers.footprintCells.sync(frame);
    EXPECT_FALSE(layers.footprintCells.drawing());
}

TEST(FootprintMotion, OverscanRetainsVisibleRowsAcrossPanAndFollowLiveWithoutAllocation) {
    chart::FootprintCellsLayer layer;
    layer.presentation().windowIntensity = true;
    layer.presentation().enabled = true;
    auto series = footprintSeries();
    for (int i : {-2, -1, 1, 2, 3}) {
        series.bars[i * 1000] = series.bars[0]; series.bars[i * 1000].bar.startMs = i * 1000;
    }
    ASSERT_TRUE(chart::FlowFeed::bin(layer.mailbox().back(), series, footprintFrame()));
    EXPECT_EQ(layer.mailbox().back().barCount, 6);
    EXPECT_EQ(layer.mailbox().back().fromMs, -2000); EXPECT_EQ(layer.mailbox().back().toMs, 4000);
    EXPECT_EQ(layer.mailbox().back().low, 85); EXPECT_EQ(layer.mailbox().back().high, 115);
    layer.mailbox().post();
    std::unique_ptr<QSGNode> root(layer.createContainer());
    ChartTextRenderer text; ChartTextAtlas atlas;
    chart::LayerNodeContext context{nullptr, root.get(), text, atlas, false};
    auto frame = footprintChartFrame();
    layer.sync(frame); layer.updateNodes(frame, context);
    ASSERT_TRUE(layer.presentation().spine(frame.context.raster));
    // 1 px, quarter viewport, follow-live column, and beyond overscan containment.
    for (double dx : {1., 28., 56., 168.}) {
        frame = footprintChartFrame();
        auto& r = frame.context.raster;
        r.leftF += dx; r.drawnStartMs += dx / 100 * 1000; r.drawnEndMs += dx / 100 * 1000;
        r.topF += 1; r.drawnMinPrice += 1. / 16; r.drawnMaxPrice += 1. / 16;
        footprintAllocations = 0; footprintCounting = true;
        layer.sync(frame); layer.updateNodes(frame, context);
        footprintCounting = false;
        EXPECT_EQ(footprintAllocations.load(), 0u);
        EXPECT_TRUE(layer.drawing()); EXPECT_GT(layer.vertexCount(), 0);
        EXPECT_TRUE(layer.presentation().spineBar(r, 1000));
    }
}
TEST(FootprintCells, FlatBinningReusesStorageAndWindowMaximumExcludesOverscan) {
    auto out = std::make_unique<chart::FlowSnapshot>();
    auto series = footprintSeries();
    auto far = series.bars[0]; far.bar.startMs = 2000;
    for (auto& row : far.bar.rows) { row.bidVol *= 100; row.askVol *= 100; }
    series.bars[2000] = far;
    const auto frame = footprintFrame();
    chart::FlowFeed::bin(*out, series, frame);
    footprintAllocations = 0; footprintCounting = true;
    chart::FlowFeed::bin(*out, series, frame);
    footprintCounting = false;
    EXPECT_EQ(footprintAllocations.load(), 0u);
    EXPECT_DOUBLE_EQ(out->maxRowVolume, 6.8);
    EXPECT_EQ(out->barCount, 2);
}

TEST(CvdLayer, EnabledIndicatorsNeverEnterThePriceRegistry) {
    chart::ChartLayers layers;
    layers.heatmap.initialize();
    RegistryScene scene(layers.registry);
    auto& root = *scene.foreground->firstChild();
    ChartTextRenderer text; ChartTextAtlas atlas;
    chart::LayerNodeContext context{nullptr, &root, text, atlas, false};
    const auto frame = footprintChartFrame();
    layers.registry.sync(frame); layers.registry.updateNodes(frame, context);
    const auto count = root.childCount();
    auto& data = *layers.panes->cvd;
    data.presentation().reset = chart::CvdReset::Visible;
    data.presentation().stripPx = 50; data.presentation().flowFooter = true;
    chart::CvdFeed::build(data.mailbox().back(), footprintSeries(), footprintFrame(), chart::CvdReset::Visible, SessionCalendar::Unit::Day);
    data.mailbox().post();
    layers.registry.sync(frame); layers.registry.updateNodes(frame, context);
    EXPECT_EQ(root.childCount(), count);
    EXPECT_TRUE(data.presentation().drawable(1000));
}
// Indicator paint order is grid, curve, then the latest badge and hover marker.
static QSGGeometry* indicatorCurve(QSGNode* root) {
    return static_cast<QSGGeometryNode*>(root->firstChild()->nextSibling())->geometry();
}

class EmptyFlowPane : public testing::Test {
protected:
    QTemporaryDir cache;
    HostSettingsGuard hostSettings;
    ChartTextAtlas atlas;
    ChartTextRenderer text;
    void SetUp() override {
        QString error;
        ASSERT_TRUE(AgentHostMode::activate(cache.path(), {}, &error)) << error.toStdString();
        ChartTextAtlas::BuildParams params;
        params.fontPath = testpaths::qsource("resources/fonts/RobotoMono/RobotoMono-Regular.ttf");
        params.fontPx = 64; params.charset = " 0123456789.+-<>kMBDELTACUMVORSIabcdefghijklmnopqrstuvwxyz:";
        ASSERT_TRUE(atlas.build(params));
    }
    void expectRectangle(const QSGGeometry::ColoredPoint2D* vertices, const QRectF& box, QColor color) {
        int i = 0;
        for (const auto p : {box.topLeft(), box.bottomLeft(), box.topRight(), box.topRight(), box.bottomLeft(), box.bottomRight()}) {
            const auto& v = vertices[i++];
            EXPECT_FLOAT_EQ(v.x, float(p.x())); EXPECT_FLOAT_EQ(v.y, float(p.y()));
            EXPECT_EQ(v.r, color.red()); EXPECT_EQ(v.g, color.green()); EXPECT_EQ(v.b, color.blue());
            EXPECT_EQ(v.a, color.alpha());
        }
    }
    void expectLabels(std::span<const ChartGlyphInstance> glyphs, std::string_view title, const QRectF& bounds,
                      QColor color = theme::text3(), size_t primary = std::string_view::npos) {
        ASSERT_EQ(glyphs.size(), title.size());
        EXPECT_EQ(text.submittedGlyphs(), int(title.size()));
        for (size_t i = 0; i < title.size(); ++i) {
            EXPECT_EQ(glyphs[i].uv, atlas.glyph(QChar(title[i])).uv);
            EXPECT_EQ(glyphs[i].color, i < primary ? color : QColor(0xab, 0xb7, 0xc7));
            EXPECT_TRUE(bounds.contains(glyphs[i].rect));
        }
    }
};
TEST_F(EmptyFlowPane, VolumeAxisStaysInsideItsGutterAndNeverLeavesStaleLabels) {
    chart::PaneFurniture labels;
    std::unique_ptr<QSGNode> root(text.createRoot());
    const auto draw = [&](double height, double width, double peak) {
        const QRectF strip{0, 0, 400, height}, gutter{400, 0, width, height};
        text.beginFrame(root.get(), nullptr, atlas);
        labels.volumeLabels(strip, gutter, {{0, peak}, 1, height}, text, atlas);
        text.endFrame();
        EXPECT_EQ(text.submittedGlyphs(), labels.glyphs().size());
        for (const auto& glyph : labels.glyphs()) EXPECT_TRUE(gutter.contains(glyph.rect));
    };
    for (double height : {24., 64., 120., 400.}) {
        for (double peak : {.45, 4., 1700., 2350000.}) {
            SCOPED_TRACE(::testing::Message() << "height=" << height << " peak=" << peak);
            draw(height, 74, peak);
            EXPECT_FALSE(labels.glyphs().empty());
        }
    }
    // At this height the 0 and 100 labels would straddle the pane edges.
    // There is room for three full labels on their actual value rows.
    draw(84, 74, 105);
    ASSERT_NO_FATAL_FAILURE(expectLabels(labels.glyphs(), "255075", {400, 0, 74, 84}, QColor(0xab, 0xb7, 0xc7)));
    const chart::PaneValueMap scale{{0, 105}, 1, 84};
    for (size_t i = 0; i < 3; ++i) {
        const auto row = labels.glyphs()[i * 2].rect.united(labels.glyphs()[i * 2 + 1].rect);
        EXPECT_NEAR(row.center().y(), scale.y((i + 1) * 25), .01);
    }
    draw(64, 74, 0);
    EXPECT_TRUE(labels.glyphs().empty());
    draw(64, 0, 4);
    EXPECT_TRUE(labels.glyphs().empty());
    draw(8, 74, 4);
    EXPECT_TRUE(labels.glyphs().empty());
}
TEST_F(EmptyFlowPane, CvdKeepsChromeWhileWaitingForData) {
    chart::CvdLayer layer;
    layer.presentation().stripPx = 96;
    auto frame = paneFrame(footprintFrame(), {7, 13, 400, 96}, 56);
    layer.sync(frame);
    std::unique_ptr<QSGNode> root(layer.createContainer());
    ASSERT_TRUE(root);
    chart::LayerNodeContext context{nullptr, root.get(), text, atlas, true};
    const auto paint = [&] {
        layer.sync(frame); text.beginFrame(root.get(), nullptr, atlas);
        layer.updateNodes(frame, context); layer.submitLabels(frame, context);
    };
    const auto expectEmpty = [&] {
        paint();
        EXPECT_FALSE(layer.drawing());
        EXPECT_DOUBLE_EQ(static_cast<QSGOpacityNode*>(root.get())->opacity(), 1);
        ASSERT_EQ(layer.vertexCount(), 0) << "no stale curve";
        const auto* grid = static_cast<QSGGeometryNode*>(root->firstChild())->geometry();
        expectRectangle(grid->vertexDataAsColoredPoint2D(), frame.context.surfaceBounds, theme::bg0());
#if QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)
        EXPECT_EQ(grid->vertexCount(), 6) << "only the background, with no stale guides";
#endif
        EXPECT_EQ(indicatorCurve(root.get())->vertexDataAsColoredPoint2D()[0].a, 0);
        expectLabels(layer.labelGlyphs(), "CVD", frame.context.surfaceBounds);
        EXPECT_FALSE(layer.gutterValues().valid);
    };
    expectEmpty(); // cold load: no snapshot has been published
    frame.context.raster.valid = false; frame.context.raster.dpr = 0;
    expectEmpty(); // chrome does not need a time mapping
    context.atlasReady = false; paint();
    EXPECT_EQ(layer.vertexCount(), 0); EXPECT_EQ(text.submittedGlyphs(), 0);
    context.atlasReady = true;
    frame = paneFrame(footprintFrame(), {7, 13, 400, 96}, 56);
    chart::CvdFeed::build(layer.mailbox().back(), footprintSeries(), footprintFrame(), chart::CvdReset::Day, SessionCalendar::Unit::Day);
    layer.mailbox().post(); paint();
    ASSERT_TRUE(layer.drawing()); ASSERT_GE(layer.vertexCount(), 6);
    frame.context.time.activeTimeframeMs = 60000; expectEmpty();
    frame.context.time.activeTimeframeMs = 1000; paint();
    ASSERT_TRUE(layer.drawing()); ASSERT_GE(layer.vertexCount(), 6);
    layer.presentation().reset = chart::CvdReset::Week; expectEmpty();
    layer.presentation().reset = chart::CvdReset::Day; paint();
    ASSERT_TRUE(layer.drawing());
    layer.mailbox().back().series.clear(); layer.mailbox().post(); expectEmpty(); // symbol withdrawal
    frame.context.surfaceBounds.setHeight(32); expectEmpty(); // the short title fits in either data state
    footprintAllocations = 0; footprintCounting = true;
    paint();
    footprintCounting = false;
    EXPECT_EQ(footprintAllocations.load(), 0u);
    frame.context.surfaceBounds.setHeight(0); paint(); // still enabled, but no actual pane extent
    EXPECT_DOUBLE_EQ(static_cast<QSGOpacityNode*>(root.get())->opacity(), 0);
    EXPECT_TRUE(layer.labelGlyphs().empty()); EXPECT_EQ(text.submittedGlyphs(), 0);
    frame.context.surfaceBounds.setHeight(32); expectEmpty();
    layer.presentation().stripPx = 0; paint();
    EXPECT_DOUBLE_EQ(static_cast<QSGOpacityNode*>(root.get())->opacity(), 0);
    EXPECT_EQ(text.submittedGlyphs(), 0);
}
TEST_F(EmptyFlowPane, CvdTitleSurvivesDataArrivalInShortPanes) {
    chart::CvdLayer layer;
    layer.presentation().stripPx = 96;
    auto frame = paneFrame(footprintFrame(), {7, 13, 400, 96});
    layer.sync(frame);
    std::unique_ptr<QSGNode> root(layer.createContainer());
    ASSERT_TRUE(root);
    chart::LayerNodeContext context{nullptr, root.get(), text, atlas, true};
    for (int height : {20, 21, 32, 77, 78, 80}) {
        SCOPED_TRACE(height);
        for (int width : {16, 80, 400}) {
            SCOPED_TRACE(width);
            frame.context.surfaceBounds.setSize({double(width), double(height)});
            for (bool hasData : {false, true, false}) {
                SCOPED_TRACE(hasData);
                if (hasData) {
                    chart::CvdFeed::build(layer.mailbox().back(), footprintSeries(), footprintFrame(),
                                          chart::CvdReset::Day, SessionCalendar::Unit::Day);
                } else layer.mailbox().back().series.clear();
                layer.mailbox().post(); layer.sync(frame);
                text.beginFrame(root.get(), nullptr, atlas);
                layer.updateNodes(frame, context); layer.submitLabels(frame, context);
                const auto title = height < 21 || width < 80 ? "" :
                    hasData && height >= 78 && width == 400 ? "CVDSincedaystart" : hasData ? "CVDday" : "CVD";
                // The readout follows the title in its own colour; the title itself never changes.
                const auto glyphs = layer.labelGlyphs();
                const bool readout = hasData && height >= 78 && width == 400;
                EXPECT_EQ(glyphs.size() > std::strlen(title), readout);
                text.beginFrame(root.get(), nullptr, atlas);
                const std::vector<ChartGlyphInstance> titleGlyphs(glyphs.begin(), glyphs.begin() + std::min(glyphs.size(), std::strlen(title)));
                text.submitGlyphs(titleGlyphs, ChartTextRenderer::Priority::High);
                expectLabels(titleGlyphs, title, frame.context.surfaceBounds,
                             hasData ? chart::ChartLookSettings::footprintText() : theme::text3(), 3);
                EXPECT_EQ(layer.drawing(), hasData);
            }
        }
    }
}
TEST_F(EmptyFlowPane, FooterKeepsChromeWhileWaitingForData) {
    auto data = std::make_shared<chart::CvdState>();
    data->presentation().flowFooter = true;
    chart::FlowFooterLayer footer(data);
    auto frame = paneFrame(footprintFrame(), {7, 13, 400, chart::FlowFooterLayout::height});
    footer.sync(frame);
    std::unique_ptr<QSGNode> root(footer.createContainer());
    ASSERT_TRUE(root);
    chart::LayerNodeContext context{nullptr, root.get(), text, atlas, true};
    const auto paint = [&] {
        footer.sync(frame); text.beginFrame(root.get(), nullptr, atlas);
        footer.updateNodes(frame, context); footer.submitLabels(frame, context);
    };
    const auto expectEmpty = [&](std::string_view title = "DELTACUMVOLday") {
        paint();
        EXPECT_FALSE(footer.drawing()); EXPECT_EQ(footer.columnCount(), 0);
        EXPECT_DOUBLE_EQ(static_cast<QSGOpacityNode*>(root.get())->opacity(), 1);
        const auto* geometry = static_cast<QSGGeometryNode*>(root->firstChild())->geometry();
#if QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)
        EXPECT_EQ(geometry->vertexCount(), 6) << "background only, with no stale delta pills";
#endif
        expectRectangle(geometry->vertexDataAsColoredPoint2D(), footer.bounds(), theme::bg0());
        expectLabels(footer.glyphs(), title, footer.bounds());
    };
    expectEmpty();
    frame.context.raster.valid = false; frame.context.raster.dpr = 0;
    expectEmpty();
    context.atlasReady = false; paint();
    EXPECT_DOUBLE_EQ(static_cast<QSGOpacityNode*>(root.get())->opacity(), 1);
    EXPECT_EQ(text.submittedGlyphs(), 0);
    context.atlasReady = true;
    frame = paneFrame(footprintFrame(), {7, 13, 400, chart::FlowFooterLayout::height});
    auto source = footprintSeries();
    source.bars[1000] = source.bars[0]; source.bars[1000].bar.startMs = 1000;
    chart::CvdFeed::build(data->mailbox().back(), source, footprintFrame(), chart::CvdReset::Day, SessionCalendar::Unit::Day);
    std::snprintf(data->mailbox().back().unit.data(), data->mailbox().back().unit.size(), "BTC");
    data->mailbox().post(); paint();
    ASSERT_TRUE(footer.drawing()); ASSERT_GT(footer.columnCount(), 0);
    frame.context.time.activeTimeframeMs = 60000; expectEmpty();
    frame.context.time.activeTimeframeMs = 1000; paint();
    ASSERT_TRUE(footer.drawing()); ASSERT_GT(footer.columnCount(), 0);
    data->presentation().reset = chart::CvdReset::Week; expectEmpty("DELTACUMVOLweek");
    data->presentation().reset = chart::CvdReset::Day; paint();
    ASSERT_TRUE(footer.drawing());
    data->mailbox().back().series.clear(); data->mailbox().post(); expectEmpty();
    footprintAllocations = 0; footprintCounting = true;
    paint();
    footprintCounting = false;
    EXPECT_EQ(footprintAllocations.load(), 0u);
    frame.context.surfaceBounds.setHeight(chart::FlowFooterLayout::height - 1); paint();
    EXPECT_FALSE(footer.drawing()); EXPECT_EQ(footer.columnCount(), 0);
    EXPECT_DOUBLE_EQ(static_cast<QSGOpacityNode*>(root.get())->opacity(), 0);
    EXPECT_TRUE(footer.glyphs().empty()); EXPECT_EQ(text.submittedGlyphs(), 0);
    frame.context.surfaceBounds.setHeight(chart::FlowFooterLayout::height); expectEmpty();
    data->presentation().flowFooter = false; paint();
    EXPECT_DOUBLE_EQ(static_cast<QSGOpacityNode*>(root.get())->opacity(), 0);
    EXPECT_EQ(text.submittedGlyphs(), 0);
}
TEST_F(EmptyFlowPane, CvdColorsFollowTheSampleWhileTheBadgeKeepsTheLastValue) {
    chart::CvdLayer layer;
    layer.presentation().stripPx = 130;
    layer.presentation().reset = chart::CvdReset::Visible;
    auto frame = paneFrame(footprintFrame(), {0, 0, 400, 130}, 72);
    frame.context.raster.drawnEndMs = 4000;
    layer.sync(frame);
    std::unique_ptr<QSGNode> root(layer.createContainer());
    chart::LayerNodeContext context{nullptr, root.get(), text, atlas, true};
    auto* marks = static_cast<QSGGeometryNode*>(root->firstChild()->nextSibling()->nextSibling())->geometry();
    const auto draw = [&](double last, int hovered) {
        auto& snapshot = layer.mailbox().back();
        snapshot.timeframeMs = 1000;
        snapshot.reset = chart::CvdReset::Visible;
        std::strcpy(snapshot.unit.data(), "BTC");
        std::strcpy(snapshot.label.data(), "CVD since view start");
        snapshot.series.clear();
        snapshot.series.push(0, 1, 0, true);
        snapshot.series.push(1000, -2, 0, true);
        snapshot.series.push(2000, last + 1, 0, true);
        layer.mailbox().post();
        layer.setInteraction({hovered >= 0, 0, hovered * 1000. + 100, 1000}, nullptr);
        layer.sync(frame);
        text.beginFrame(root.get(), nullptr, atlas);
        layer.updateNodes(frame, context);
        layer.submitLabels(frame, context);
        text.endFrame();
    };
    const auto expectColors = [&](double last, int hovered, QColor reading, QColor badge) {
        draw(last, hovered);
        ASSERT_TRUE(layer.lastBadgeShown());
        const auto* ink = marks->vertexDataAsColoredPoint2D();
        EXPECT_EQ(QColor(ink->r, ink->g, ink->b), badge);
        const auto glyphs = layer.labelGlyphs();
        constexpr auto title = std::string_view("CVDSinceviewstart");
        ASSERT_GT(glyphs.size(), title.size());
        EXPECT_EQ(glyphs[title.size()].color, reading);
        EXPECT_EQ(glyphs.back().color, Qt::white);
        EXPECT_TRUE(layer.badge().contains(glyphs.back().rect));
    };
    const QColor gain(0x20, 0xcf, 0xa1), loss(0xff, 0x69, 0x77), quiet(0xab, 0xb7, 0xc7);
    const QColor up(0x0d, 0x71, 0x5a), down(0xab, 0x34, 0x46);
    expectColors(2, -1, gain, up);
    expectColors(-2, -1, loss, down);
    expectColors(0, -1, quiet, QColor(0x38, 0x42, 0x51));
    expectColors(-2, 0, gain, down);
    expectColors(2, 1, loss, up);
    expectColors(2, 3, quiet, up);
    EXPECT_EQ(layer.hoveredSample(), -1);
    EXPECT_TRUE(layer.readout().ends_with(" no data"));
    footprintAllocations = 0; footprintCounting = true;
    for (int i = 0; i < 20; ++i) draw(i % 2 ? -2 : 2, i % 4);
    footprintCounting = false;
    EXPECT_EQ(footprintAllocations.load(), 0u);
}

// Time to come is not a gap: the title stays and the pane says nothing else. The same bucket
// without that proof, and every missing one before it, keeps its "no data".
TEST_F(EmptyFlowPane, AnEmptyFutureLeavesOnlyTheStudyNameInCvdAndRsi) {
    chart::CvdLayer cvd;
    cvd.presentation().stripPx = 130;
    cvd.presentation().reset = chart::CvdReset::Visible;
    auto frame = paneFrame(footprintFrame(), {0, 0, 400, 130}, 72);
    frame.context.raster.drawnEndMs = 6000;
    auto& snapshot = cvd.mailbox().back();
    snapshot.timeframeMs = 1000;
    snapshot.reset = chart::CvdReset::Visible;
    std::strcpy(snapshot.unit.data(), "BTC");
    std::strcpy(snapshot.label.data(), "CVD since view start");
    snapshot.series.push(0, 1, 0, true);
    snapshot.series.push(2000, 3, 0, true); // no bucket at 1000
    cvd.mailbox().post();
    auto state = std::make_shared<chart::RsiState>();
    chart::RsiLayer rsi(state);
    auto values = std::make_shared<std::vector<chart::RsiSample>>();
    values->push_back({0, 52});
    values->push_back({2000, 70});
    state->publish({values, 1000});
    cvd.sync(frame);
    std::unique_ptr<QSGNode> cvdRoot(cvd.createContainer()), rsiRoot(rsi.createContainer());
    const auto draw = [&](auto& layer, QSGNode& root, double ms, bool ahead) {
        chart::LayerNodeContext context{nullptr, &root, text, atlas, true};
        layer.setInteraction({true, 0, ms, 1000, 0, 0, false, ahead}, nullptr);
        layer.sync(frame);
        text.beginFrame(&root, nullptr, atlas);
        layer.updateNodes(frame, context);
        layer.submitLabels(frame, context);
        text.endFrame();
        return std::string(layer.readout());
    };
    const auto both = [&](auto& layer, QSGNode& root) {
        EXPECT_TRUE(draw(layer, root, 1100, false).ends_with(" no data")) << "a real gap";
        EXPECT_TRUE(draw(layer, root, 4100, false).ends_with(" no data")) << "a bucket that is due";
        const auto due = layer.labelGlyphs().size();
        EXPECT_EQ(draw(layer, root, 4100, true), "");
        EXPECT_EQ(layer.hoveredSample(), -1);
        EXPECT_LT(layer.labelGlyphs().size(), due);
        EXPECT_GT(layer.labelGlyphs().size(), 0u) << "the study's name stays";
        EXPECT_FALSE(draw(layer, root, 2100, false).empty());
        EXPECT_EQ(layer.readout().find("no data"), std::string_view::npos) << "and a value returns";
    };
    { SCOPED_TRACE("cvd"); both(cvd, *cvdRoot); }
    { SCOPED_TRACE("rsi"); both(rsi, *rsiRoot); }
}

// Partial coverage is named in the title, and time to come leaves the mode alone. Since when is
// the hover's (ChartPaneItem::coverageDetail). Elsewhere a whole period keeps its words.
TEST_F(EmptyFlowPane, TheCvdTitleNamesItsPeriodWithoutTheLoadTimeAndIsBriefInTheFuture) {
    const auto title = [&](const char* label, bool ahead) {
        chart::CvdLayer layer;
        layer.presentation().stripPx = 130;
        auto frame = paneFrame(footprintFrame(), {0, 0, 400, 130}, 72);
        auto& snapshot = layer.mailbox().back();
        snapshot.timeframeMs = 1000;
        std::strcpy(snapshot.label.data(), label);
        snapshot.reset = layer.presentation().reset = chart::CvdReset::Day;
        snapshot.series.push(0, 1, 0, true);
        layer.mailbox().post();
        layer.setInteraction({true, 0, ahead ? 9000. : 100., 1000, 0, 0, false, ahead}, nullptr);
        layer.sync(frame);
        std::unique_ptr<QSGNode> root(layer.createContainer());
        chart::LayerNodeContext context{nullptr, root.get(), text, atlas, true};
        text.beginFrame(root.get(), nullptr, atlas);
        layer.updateNodes(frame, context);
        layer.submitLabels(frame, context);
        text.endFrame();
        EXPECT_EQ(layer.readout().empty(), ahead);
        // The title row without its reading, and without the axis labels and the badge.
        const auto reading = std::count_if(layer.readout().begin(), layer.readout().end(), [](char c) { return c != ' '; });
        return std::count_if(layer.labelGlyphs().begin(), layer.labelGlyphs().end(),
                             [&](const auto& glyph) { return glyph.rect.right() < layer.gutter().left(); }) - reading;
    };
    const auto letters = [](std::string_view text) { return std::ssize(text); };
    for (const bool ahead : {true, false}) {
        SCOPED_TRACE(ahead ? "time to come" : "over a bucket");
        EXPECT_EQ(title("CVD day since 2026-09-30 20:00 loaded", ahead), letters("CVDdaypartial"));
        EXPECT_EQ(title("CVD since day start", ahead), letters(ahead ? "CVDday" : "CVDSincedaystart"));
        EXPECT_EQ(title("CVD session calendar unavailable", ahead), letters("CVDsessioncalendarunavailable"));
    }
}

TEST_F(EmptyFlowPane, RsiLevelsSurviveTickBadgeCollisionAndHeldScalesClipTheBand) {
    auto state = std::make_shared<chart::RsiState>();
    chart::RsiLayer layer(state);
    chart::PaneValueAxis axis;
    auto frame = paneFrame(footprintFrame(), {0, 0, 400, 120}, 72);
    auto values = std::make_shared<std::vector<chart::RsiSample>>();
    values->push_back({0, 52});
    values->push_back({1000, 70});
    state->publish({values, 1000});
    std::unique_ptr<QSGNode> root(layer.createContainer());
    chart::LayerNodeContext context{nullptr, root.get(), text, atlas, true};
    const auto draw = [&](int hover) {
        layer.setInteraction({hover >= 0, 0, hover * 1000. + 50, 1000}, &axis);
        layer.sync(frame);
        text.beginFrame(root.get(), nullptr, atlas);
        layer.updateNodes(frame, context);
        layer.submitLabels(frame, context);
        text.endFrame();
    };
    draw(-1);
    const auto* grid = static_cast<QSGGeometryNode*>(root->firstChild())->geometry();
    const auto* marks = static_cast<QSGGeometryNode*>(root->firstChild()->nextSibling()->nextSibling())->geometry();
    auto color = [](const auto& v) { return QColor(v.r, v.g, v.b); };
    ASSERT_TRUE(layer.last());
    EXPECT_EQ(*layer.last(), 70);
    EXPECT_EQ(color(indicatorCurve(root.get())->vertexDataAsColoredPoint2D()[0]), QColor("#4c91ff"));
    EXPECT_EQ(color(marks->vertexDataAsColoredPoint2D()[0]), QColor("#235ddd"));
    ASSERT_GT(layer.labelGlyphs().size(), 5u);
    EXPECT_EQ(layer.labelGlyphs()[5].color, QColor("#6c9fff"));
    const auto countRows = [&] {
        const auto* v = grid->vertexDataAsColoredPoint2D();
        int dots = 0;
        for (int i = 6; i < grid->vertexCount(); i += 6) {
            if (color(v[i]) != QColor("#758599")) continue;
            EXPECT_TRUE(v[i].y == std::round(axis.drawn().y(30)) || v[i].y == std::round(axis.drawn().y(70)));
            ++dots;
        }
        return dots;
    };
    EXPECT_EQ(countRows(), 200) << "two rows of 100 dots, including the level behind the badge";
    const auto* band = grid->vertexDataAsColoredPoint2D() + 6;
    EXPECT_EQ(band[0].a, 34);
    EXPECT_FLOAT_EQ(band[0].y, axis.drawn().y(70));
    EXPECT_FLOAT_EQ(band[1].y, axis.drawn().y(30));
    for (const auto& glyph : layer.labelGlyphs())
        if (layer.badge().intersects(glyph.rect)) EXPECT_EQ(glyph.color, Qt::white);
    const auto builds = layer.geometryBuilds();
    draw(2);
    EXPECT_TRUE(layer.readout().ends_with(" no data"));
    EXPECT_EQ(layer.labelGlyphs()[5].color, QColor("#abb7c7"));
    draw(0);
    footprintAllocations = 0; footprintCounting = true;
    for (int i = 0; i < 30; ++i) draw(i % 3);
    footprintCounting = false;
    EXPECT_EQ(footprintAllocations.load(), 0u);
    EXPECT_EQ(layer.geometryBuilds(), builds);
    const double anchor = axis.drawn().y(50);
    ASSERT_TRUE(axis.begin(anchor));
    axis.drag(anchor - 4);
    ASSERT_TRUE(axis.drag(anchor - 154));
    axis.end();
    draw(-1);
    ASSERT_GT(axis.drawn().range.min, 30);
    ASSERT_LT(axis.drawn().range.max, 70);
    EXPECT_FALSE(layer.badge().isValid());
    EXPECT_EQ(countRows(), 0);
    band = grid->vertexDataAsColoredPoint2D() + 6;
    EXPECT_EQ(band[0].a, 34);
    EXPECT_FLOAT_EQ(band[0].y, axis.drawn().top);
    EXPECT_FLOAT_EQ(band[1].y, axis.drawn().bottom);
    ASSERT_TRUE(axis.reset());
    draw(-1);
    EXPECT_EQ(countRows(), 200);
}

TEST_F(EmptyFlowPane, ColoredFooterHeaderAndHoverReuseGeometryAndDiscloseOneSecondTotals) {
    auto data = std::make_shared<chart::CvdState>();
    auto& look = data->presentation();
    look.flowFooter = true;
    look.footerMode = chart::FooterMode::ExactCells;
    look.reset = chart::CvdReset::Visible;
    chart::FlowFooterLayer layer(data);
    auto frame = paneFrame(footprintFrame(), {0, 0, 1000, chart::FlowFooterLayout::cellsHeight});
    frame.context.time.activeTimeframeMs = frame.context.raster.tfMs = 100;
    frame.context.raster.colPxF = 20;
    auto& snapshot = data->mailbox().back();
    snapshot.timeframeMs = 1000;
    snapshot.reset = look.reset;
    std::strcpy(snapshot.unit.data(), "BTC");
    snapshot.series.push(0, 3, 0, true);
    snapshot.series.push(1000, 1.234567, 0, true);
    snapshot.totals[0] = {3, 4, true};
    snapshot.totals[1] = {1.234567, 3, true};
    data->mailbox().post();
    layer.sync(frame);
    std::unique_ptr<QSGNode> root(layer.createContainer());
    chart::LayerNodeContext context{nullptr, root.get(), text, atlas, true};
    layer.updateNodes(frame, context);
    ASSERT_TRUE(layer.drawing());
    const auto builds = layer.builds();
    const auto draw = [&](int64_t ms) {
        text.beginFrame(root.get(), nullptr, atlas);
        layer.submitLabels(frame, context);
        layer.submitReadout({ms >= 0, 0, double(ms), 100}, atlas, text);
        text.endFrame();
    };
    draw(-1);
    EXPECT_EQ(layer.readout(), "Order flow  BTC  1s totals");
    ASSERT_FALSE(layer.readoutGlyphs().empty());
    EXPECT_NE(layer.readoutGlyphs().front().color, layer.readoutGlyphs().back().color);
    draw(1050);
    EXPECT_TRUE(layer.readout().find("DELTA +1.234567") != std::string_view::npos);
    EXPECT_TRUE(layer.readout().ends_with("one total for 10 candles"));
    const auto first = std::string(layer.readout());
    draw(1960);
    EXPECT_EQ(layer.readout(), first);
    draw(2100);
    EXPECT_TRUE(layer.readout().find("no data") != std::string_view::npos);
    text.beginFrame(root.get(), nullptr, atlas);
    layer.submitReadout({true, 0, 2100, 100, 0, 0, false, true}, atlas, text);
    text.endFrame();
    EXPECT_EQ(layer.readout(), "Order flow  BTC  1s totals") << "time to come: the pane's own title";
    draw(1050);
    EXPECT_EQ(layer.readout(), first) << "and back";
    footprintAllocations = 0; footprintCounting = true;
    for (int i = 0; i < 30; ++i) draw(i % 3 * 1000 + 30);
    footprintCounting = false;
    EXPECT_EQ(footprintAllocations.load(), 0u);
    EXPECT_EQ(layer.builds(), builds);
    draw(-1);
    EXPECT_EQ(layer.readout(), "Order flow  BTC  1s totals");
    EXPECT_FALSE(layer.hovered());
}

TEST(CvdLayer, LineAreaBoundsAndFreshFramesAllocateNothing) {
    chart::CvdLayer layer;
    layer.presentation().reset = chart::CvdReset::Day;
    layer.presentation().stripPx = 50;
    auto frame = footprintChartFrame();
    frame.context.surfaceBounds = {0, 50, 112, 50}; // the pane owns this rectangle
    frame.context.itemBounds = {0, 0, 160, 120}; frame.context.rightGutterPx = 48;
    frame.context.overlays.footprint = false;
    auto series = footprintSeries();
    series.bars[1000] = series.bars[0]; series.bars[1000].bar.startMs = 1000;
    series.bars[1000].bar.delta = -600;
    chart::CvdFeed::build(layer.mailbox().back(), series, footprintFrame(), chart::CvdReset::Day, SessionCalendar::Unit::Day);
    layer.mailbox().post(); layer.sync(frame);
    std::unique_ptr<QSGNode> root(layer.createContainer());
    ChartTextRenderer text; ChartTextAtlas atlas;
    chart::LayerNodeContext context{nullptr, root.get(), text, atlas, false};
    layer.updateNodes(frame, context);
    ASSERT_TRUE(layer.drawing()); ASSERT_GE(layer.vertexCount(), 12);
    EXPECT_EQ(layer.strip(), QRectF(0, 50, 112, 50));
    auto* geometry = indicatorCurve(root.get());
    auto* vertices = geometry->vertexDataAsColoredPoint2D();
    const auto lineVertex = vertices[1];
    layer.presentation().area = true;
    for (int i = 0; i < 2; ++i) {
        chart::CvdFeed::build(layer.mailbox().back(), series, footprintFrame(), chart::CvdReset::Day, SessionCalendar::Unit::Day);
        layer.mailbox().post();
        footprintAllocations = 0; footprintCounting = true;
        layer.sync(frame); layer.updateNodes(frame, context); layer.submitLabels(frame, context);
        footprintCounting = false;
        EXPECT_EQ(footprintAllocations.load(), 0u);
    }
    EXPECT_NE(vertices[1].y, lineVertex.y); EXPECT_EQ(vertices[1].a, 110);
    bool green = false, red = false;
    for (int i = 0; i < layer.vertexCount(); ++i) {
        EXPECT_GE(vertices[i].x, 0); EXPECT_LE(vertices[i].x, 112);
        EXPECT_GE(vertices[i].y, 50); EXPECT_LE(vertices[i].y, 100);
        green |= vertices[i].g > vertices[i].r;
        red |= vertices[i].r > vertices[i].g;
    }
    EXPECT_TRUE(green); EXPECT_TRUE(red);
    layer.presentation().stripPx = 1; layer.presentation().area = false;
    frame.context.surfaceBounds = {0, 99, 112, 1};
    layer.sync(frame); layer.updateNodes(frame, context);
    for (int i = 0; i < layer.vertexCount(); ++i) {
        EXPECT_GE(vertices[i].y, 99); EXPECT_LE(vertices[i].y, 100);
    }
}
using CvdVertex = QSGGeometry::ColoredPoint2D;
std::vector<CvdVertex> cvdAreaVertices(const std::array<double, 3>& values, chart::CvdFillAnchor anchor,
                                       bool area = true, int stripPx = 60) {
    chart::CvdLayer layer;
    layer.presentation().reset = chart::CvdReset::Visible;
    layer.presentation().stripPx = stripPx;
    layer.presentation().area = area;
    layer.presentation().fillAnchor = anchor;
    auto frame = footprintChartFrame();
    frame.context.surfaceBounds = {0, double(100 - stripPx), 300, double(stripPx)};
    frame.context.itemBounds = frame.context.surfaceBounds;
    frame.context.raster.widthDev = 300;
    frame.context.raster.drawnEndMs = 3000;
    auto& snapshot = layer.mailbox().back();
    snapshot.series.clear(); snapshot.timeframeMs = 1000; snapshot.reset = chart::CvdReset::Visible;
    for (int i = 0; i < 3; ++i) snapshot.series.points[size_t(i)] = {i * 1000, 0, values[size_t(i)], 0};
    snapshot.series.count = 3;
    layer.mailbox().post(); layer.sync(frame);
    std::unique_ptr<QSGNode> root(layer.createContainer());
    ChartTextRenderer text; ChartTextAtlas atlas;
    chart::LayerNodeContext context{nullptr, root.get(), text, atlas, false};
    layer.updateNodes(frame, context);
    const auto* vertices = indicatorCurve(root.get())->vertexDataAsColoredPoint2D();
    return {vertices, vertices + layer.vertexCount()};
}
TEST(CvdLayer, AutoAnchorsNegativeAreaAtTopEdgeAndPositiveAtBottomEdge) {
    const auto negative = cvdAreaVertices({-1130, -1060, -1100}, chart::CvdFillAnchor::Auto);
    const auto positive = cvdAreaVertices({1130, 1060, 1100}, chart::CvdFillAnchor::Auto);
    const auto forcedEdge = cvdAreaVertices({-1130, -1060, -1100}, chart::CvdFillAnchor::Edge);
    // Three filled segments, in the curve mesh alone.
    ASSERT_GE(negative.size(), 18u); ASSERT_GE(positive.size(), 18u);
    const chart::CvdStripLayout layout{60, {}};
    const float top = float(40 + layout.lineY(1));
    const float bottom = float(40 + layout.lineY(0));
    EXPECT_FLOAT_EQ(negative[1].y, top);
    EXPECT_GT(negative[0].y, 40); EXPECT_LT(negative[0].y, 100);
    EXPECT_FLOAT_EQ(positive[1].y, bottom);
    EXPECT_FLOAT_EQ(forcedEdge[1].y, top);
    EXPECT_GT(positive[0].y, 40); EXPECT_LT(positive[0].y, 100);
    for (size_t i = 0; i < negative.size(); ++i) {
        EXPECT_GE(negative[i].y, top); EXPECT_LE(negative[i].y, bottom);
        EXPECT_GE(positive[i].y, top); EXPECT_LE(positive[i].y, bottom);
    }
}
TEST(CvdLayer, EdgeFillUsesSeriesSignWhenFirstPointOrFlatBarIsAtExtreme) {
    const chart::CvdStripLayout layout{60, {}};
    const float top = float(40 + layout.lineY(1));
    const float bottom = float(40 + layout.lineY(0));
    for (const auto& values : {std::array<double, 3>{-1060, -1100, -1130},
                               std::array<double, 3>{-1060, -1060, -1130}}) {
        const auto vertices = cvdAreaVertices(values, chart::CvdFillAnchor::Auto);
        ASSERT_GE(vertices.size(), 12u);
        for (const size_t first : {0u, 6u}) {
            EXPECT_GT(vertices[first].r, vertices[first].g);
            EXPECT_FLOAT_EQ(vertices[first + 1].y, top);
        }
    }
    for (const auto& values : {std::array<double, 3>{1060, 1100, 1130},
                               std::array<double, 3>{1060, 1060, 1130}}) {
        const auto vertices = cvdAreaVertices(values, chart::CvdFillAnchor::Auto);
        ASSERT_GE(vertices.size(), 12u);
        for (const size_t first : {0u, 6u}) {
            EXPECT_GT(vertices[first].g, vertices[first].r);
            EXPECT_FLOAT_EQ(vertices[first + 1].y, bottom);
        }
    }
}
TEST(CvdLayer, EdgeFillStaysBelowDividerAndTitleBand) {
    constexpr int stripPx = 80;
    const chart::CvdStripLayout layout{stripPx, {}};
    ASSERT_TRUE(layout.titleFits());
    const float plotTop = float(100 - stripPx + layout.lineY(1));
    const float plotBottom = float(100 - stripPx + layout.lineY(0));
    for (const auto& values : {std::array<double, 3>{-1060, -1100, -1130},
                               std::array<double, 3>{1060, 1100, 1130}}) {
        const auto vertices = cvdAreaVertices(values, chart::CvdFillAnchor::Auto, true, stripPx);
        ASSERT_GE(vertices.size(), 18u);
        for (size_t i = 0; i < vertices.size(); ++i) {
            EXPECT_GE(vertices[i].y, plotTop);
            EXPECT_LE(vertices[i].y, plotBottom);
        }
    }
}
TEST(CvdLayer, CrossingZeroKeepsZeroFillAndNoneUsesLineGeometry) {
    const std::array<double, 3> values{-10, 5, -3};
    const auto automatic = cvdAreaVertices(values, chart::CvdFillAnchor::Auto);
    const auto legacy = cvdAreaVertices(values, chart::CvdFillAnchor::Zero);
    const auto forcedEdge = cvdAreaVertices(values, chart::CvdFillAnchor::Edge);
    ASSERT_EQ(automatic.size(), legacy.size());
    ASSERT_EQ(forcedEdge.size(), legacy.size());
    for (size_t i = 0; i < automatic.size(); ++i) {
        EXPECT_FLOAT_EQ(automatic[i].x, legacy[i].x);
        EXPECT_FLOAT_EQ(automatic[i].y, legacy[i].y);
        EXPECT_EQ(automatic[i].a, legacy[i].a);
        EXPECT_FLOAT_EQ(forcedEdge[i].x, legacy[i].x);
        EXPECT_FLOAT_EQ(forcedEdge[i].y, legacy[i].y);
        EXPECT_EQ(forcedEdge[i].a, legacy[i].a);
    }
    const auto forcedZero = cvdAreaVertices({-1130, -1060, -1100}, chart::CvdFillAnchor::Zero);
    EXPECT_NE(forcedZero[1].y, 40);
    const auto none = cvdAreaVertices(values, chart::CvdFillAnchor::None);
    const auto line = cvdAreaVertices(values, chart::CvdFillAnchor::Auto, false);
    ASSERT_EQ(none.size(), line.size());
    for (size_t i = 0; i < none.size(); ++i) {
        EXPECT_FLOAT_EQ(none[i].x, line[i].x);
        EXPECT_FLOAT_EQ(none[i].y, line[i].y);
        EXPECT_EQ(none[i].a, line[i].a);
    }
}
TEST(CvdLayer, AHeldRangeCutsTheCurveAtTheBandInsteadOfFlatteningIt) {
    for (const bool area : {false, true}) {
        SCOPED_TRACE(area);
        chart::CvdLayer layer;
        chart::PaneValueAxis axis;
        layer.presentation().stripPx = 100; layer.presentation().area = area;
        layer.presentation().reset = chart::CvdReset::Visible;
        auto frame = footprintChartFrame();
        frame.context.surfaceBounds = {0, 0, 400, 100}; frame.context.itemBounds = frame.context.surfaceBounds;
        frame.context.raster.drawnEndMs = 3000;
        auto& snapshot = layer.mailbox().back();
        snapshot.series.clear(); snapshot.timeframeMs = 1000; snapshot.reset = chart::CvdReset::Visible;
        snapshot.series.push(0, -100, 0, true); snapshot.series.push(1000, 200, 0, true); snapshot.series.push(2000, -200, 0, true);
        layer.mailbox().post();
        layer.setInteraction({}, &axis); layer.sync(frame);
        std::unique_ptr<QSGNode> root(layer.createContainer());
        ChartTextRenderer text; ChartTextAtlas atlas;
        chart::LayerNodeContext context{nullptr, root.get(), text, atlas, false};
        layer.updateNodes(frame, context);
        ASSERT_TRUE(axis.begin(axis.drawn().y(0)));
        axis.drag(axis.drawn().y(0) - 4); ASSERT_TRUE(axis.drag(axis.drawn().y(0) - 104));
        layer.sync(frame); layer.updateNodes(frame, context);
        const auto& map = layer.valueMap();
        ASSERT_LT(map.range.max, 100); ASSERT_GT(map.range.min, -100);
        const auto* v = indicatorCurve(root.get())->vertexDataAsColoredPoint2D();
        double edgeRun = 0;
        for (int i = 0; i + 2 < layer.vertexCount(); i += 3) {
            for (int k = 0; k < 3; ++k) { ASSERT_GE(v[i + k].y, map.top - .01); ASSERT_LE(v[i + k].y, map.bottom + layer.style().linePx + .01); }
            if (std::abs(v[i].y - v[i + 2].y) < .01) edgeRun += std::abs(v[i + 2].x - v[i].x);
        }
        if (!area) EXPECT_LT(edgeRun, .01) << "no line along an edge where the value is beyond it";
    }
}
TEST(CvdFeed, SumsAllLoadedBarsAndRespectsSessionOpenAndBaseScale) {
    auto source = footprintSeries();
    auto frame = footprintFrame();
    frame.raster.drawnStartMs = 1000;
    source.bars[1000] = source.bars[0]; source.bars[1000].bar.startMs = 1000;
    source.bars[1000].bar.baseScale = 50;
    chart::CvdSnapshot snapshot;
    chart::CvdFeed::build(snapshot, source, frame, chart::CvdReset::Day, SessionCalendar::Unit::Day);
    ASSERT_EQ(snapshot.series.count, 1); EXPECT_EQ(snapshot.series.points[0].value, 9);
    const int64_t open = 86400000; // the second UTC calendar day
    source.bars.clear();
    for (auto time : {open - 1000, open, open + 1000}) {
        auto& bar = source.bars[time].bar;
        bar.startMs = time; bar.timeframeMs = 1000; bar.baseScale = 1; bar.delta = 5;
    }
    frame.raster.drawnStartMs = open; frame.raster.drawnEndMs = open + 2000;
    chart::CvdFeed::build(snapshot, source, frame, chart::CvdReset::Session, SessionCalendar::Unit::Day);
    ASSERT_EQ(snapshot.series.count, 2); EXPECT_EQ(snapshot.series.points[0].value, 5);
    EXPECT_EQ(snapshot.series.points[1].value, 10);
}

TEST(CvdFeed, CalendarDayAccumulationResetsAtNormalAndDstLocalMidnight) {
    auto& display = DisplayTime::instance();
    const auto before = display.zoneId();
    ASSERT_TRUE(display.setZone("America/New_York"));
    auto source = footprintSeries();
    auto frame = footprintFrame();
    for (const auto reset : {chart::CvdReset::Day, chart::CvdReset::Session})
    for (const auto date : {QDate(2026, 2, 10), QDate(2026, 3, 8)}) {
        const auto start = QDateTime(date, QTime(5, 0), QTimeZone::UTC).toMSecsSinceEpoch();
        const auto end = QDateTime(date.addDays(1), QTime(date.month() == 3 ? 4 : 5, 0), QTimeZone::UTC).toMSecsSinceEpoch();
        source.bars.clear();
        for (const auto time : {start - 1000, start, end - 1000, end}) {
            auto& bar = source.bars[time].bar;
            bar.startMs = time; bar.timeframeMs = 1000; bar.baseScale = 1; bar.delta = 5;
        }
        frame.raster.drawnStartMs = start - 1000; frame.raster.drawnEndMs = end + 1000;
        chart::CvdSnapshot snapshot;
        chart::CvdFeed::build(snapshot, source, frame, reset, SessionCalendar::Unit::Day);
        EXPECT_EQ(snapshot.series.count, 4);
        EXPECT_EQ(snapshot.series.points[1].resetMs, start);
        EXPECT_EQ(snapshot.series.points[1].value, 5);
        EXPECT_EQ(snapshot.series.points[2].resetMs, start);
        EXPECT_EQ(snapshot.series.points[2].value, 10);
        EXPECT_EQ(snapshot.series.points[3].resetMs, end);
        EXPECT_EQ(snapshot.series.points[3].value, 5);
    }
    display.setZone(before);
}

TEST(CvdFeed, RuntimeZoneChangeRejectsOldPrefixThenUsesReanchoredHistory) {
    auto& display = DisplayTime::instance();
    const auto before = display.zoneId();
    const auto at = QDateTime(QDate(2026, 3, 8), QTime(12, 0), QTimeZone::UTC).toMSecsSinceEpoch();
    for (const auto reset : {chart::CvdReset::Day, chart::CvdReset::Week, chart::CvdReset::Session}) {
        ASSERT_TRUE(display.setZone("UTC"));
        auto source = footprintSeries(); source.bars.clear();
        auto& bar = source.bars[at].bar;
        bar.startMs = at; bar.timeframeMs = 1000; bar.baseScale = 1; bar.delta = 3;
        const auto midnight = at - 12 * 3600000;
        source.anchorMs = reset == chart::CvdReset::Week ? midnight - 6 * 86400000 : midnight;
        source.loadedFromMs = source.anchorMs; source.prefixThroughMs = at; source.prefixDelta = 1000;
        const auto localStart = source.anchorMs + 5 * 3600000;
        auto frame = footprintFrame(); frame.raster.drawnStartMs = at; frame.raster.drawnEndMs = at + 1000;
        chart::CvdSnapshot snapshot;
        chart::CvdFeed::build(snapshot, source, frame, reset, SessionCalendar::Unit::Day);
        EXPECT_EQ(snapshot.series.count, 1);
        EXPECT_EQ(snapshot.series.points[0].value, 1003);
        const char* mode = reset == chart::CvdReset::Day ? "day" : reset == chart::CvdReset::Week ? "week" : "session";
        const auto fullLabel = std::string("CVD since ") + mode + " start";
        EXPECT_STREQ(snapshot.label.data(), fullLabel.c_str());
        EXPECT_TRUE(display.setZone("America/New_York"));
        chart::CvdFeed::build(snapshot, source, frame, reset, SessionCalendar::Unit::Day);
        EXPECT_EQ(snapshot.series.points[0].resetMs, localStart);
        EXPECT_EQ(snapshot.series.points[0].value, 3) << "the old UTC prefix must not leak into the local period";
        EXPECT_EQ(snapshot.series.incompleteStart(), at);
        const auto partialLabel = std::string("CVD ") + mode + " since 08:00 loaded";
        EXPECT_STREQ(snapshot.label.data(), partialLabel.c_str());
        source.anchorMs = localStart; source.loadedFromMs = localStart; source.prefixDelta = 20;
        chart::CvdFeed::build(snapshot, source, frame, reset, SessionCalendar::Unit::Day);
        EXPECT_EQ(snapshot.series.points[0].value, 23);
        EXPECT_EQ(snapshot.series.incompleteStart(), -1);
        EXPECT_STREQ(snapshot.label.data(), fullLabel.c_str());
    }
    display.setZone(before);
}

TEST(CvdFeed, WeekResetsOnLocalMondayAndVisibleKeepsItsFirstBarAtZero) {
    auto& display = DisplayTime::instance();
    const auto before = display.zoneId();
    ASSERT_TRUE(display.setZone("America/New_York"));
    const auto monday = QDateTime(QDate(2026, 3, 9), QTime(4, 0), QTimeZone::UTC).toMSecsSinceEpoch();
    auto source = footprintSeries(); source.bars.clear();
    for (const auto time : {monday - 1000, monday, monday + 1000}) {
        auto& bar = source.bars[time].bar;
        bar.startMs = time; bar.timeframeMs = 1000; bar.baseScale = 1; bar.delta = 5;
    }
    auto frame = footprintFrame(); frame.raster.drawnStartMs = monday - 1000; frame.raster.drawnEndMs = monday + 2000;
    chart::CvdSnapshot snapshot;
    chart::CvdFeed::build(snapshot, source, frame, chart::CvdReset::Week, SessionCalendar::Unit::Day);
    ASSERT_EQ(snapshot.series.count, 3);
    EXPECT_EQ(snapshot.series.points[1].resetMs, monday);
    EXPECT_EQ(snapshot.series.points[1].value, 5);
    EXPECT_EQ(snapshot.series.points[2].value, 10);
    chart::CvdFeed::build(snapshot, source, frame, chart::CvdReset::Visible, SessionCalendar::Unit::Day);
    EXPECT_EQ(snapshot.series.points[0].value, 0);
    EXPECT_EQ(snapshot.series.points[1].value, 5);
    EXPECT_EQ(snapshot.series.points[2].value, 10);
    EXPECT_EQ(snapshot.series.points[2].resetMs, monday - 1000);
    EXPECT_STREQ(snapshot.label.data(), "CVD since view start");
    display.setZone(before);
}

TEST(CvdLayer, LabelsAreBoundedAndFreshDataFramesAllocateNothing) {
    QTemporaryDir cache;
    QString error;
    HostSettingsGuard hostSettings; // before activate: it records the isolated QSettings state
    ASSERT_TRUE(AgentHostMode::activate(cache.path(), {}, &error)) << error.toStdString();
    ChartTextAtlas atlas;
    ChartTextAtlas::BuildParams params;
    params.fontPath = testpaths::qsource("resources/fonts/RobotoMono/RobotoMono-Regular.ttf");
    params.fontPx = 64; params.charset = " 0123456789.e+-CVDSsinceTPOUdaylotrvw";
    ASSERT_TRUE(atlas.build(params));
    chart::CvdLayer layer;
    layer.presentation().reset = chart::CvdReset::Visible;
    layer.presentation().stripPx = 80;
    auto frame = footprintChartFrame(); frame.context.surfaceBounds = {0, 0, 400, 80};
    frame.context.itemBounds = frame.context.surfaceBounds; frame.context.rightGutterPx = 56;
    auto labelledSeries = footprintSeries();
    labelledSeries.bars[1000] = labelledSeries.bars[0];
    labelledSeries.bars[1000].bar.startMs = 1000;
    chart::CvdFeed::build(layer.mailbox().back(), labelledSeries, footprintFrame(), chart::CvdReset::Visible, SessionCalendar::Unit::Day);
    layer.mailbox().post(); layer.sync(frame);
    std::unique_ptr<QSGNode> root(layer.createContainer());
    ChartTextRenderer text;
    chart::LayerNodeContext context{nullptr, root.get(), text, atlas, true};
    layer.updateNodes(frame, context); layer.submitLabels(frame, context);
    const std::string_view title(layer.current().label.data());
    const size_t titleCount = std::count_if(title.begin(), title.end(), [](char c) { return c != ' '; });
    ASSERT_GT(text.submittedGlyphs(), int(titleCount)) << "the readout, the ticks and the last value follow the title";
    EXPECT_TRUE(layer.lastBadgeShown());
    for (int height : {20, 21, 39, 40, 58, 59, 77, 78, 80}) {
        SCOPED_TRACE(height);
        layer.presentation().stripPx = height;
        frame.context.surfaceBounds.setHeight(height);
        layer.sync(frame); layer.updateNodes(frame, context);
        text.beginFrame(root.get(), nullptr, atlas);
        layer.submitLabels(frame, context);
        EXPECT_EQ(layer.lastBadgeShown(), height >= 21);
        EXPECT_EQ(layer.labelGlyphs().empty(), height < 21);
        for (const auto& glyph : layer.labelGlyphs())
            EXPECT_TRUE(layer.strip().contains(glyph.rect) || layer.gutter().contains(glyph.rect));
        text.endFrame();
    }
    for (int i = 0; i < 2; ++i) {
        auto series = footprintSeries(); series.bars[0].bar.delta += i + 1;
        chart::CvdFeed::build(layer.mailbox().back(), series, footprintFrame(), chart::CvdReset::Visible, SessionCalendar::Unit::Day);
        layer.mailbox().post();
        footprintAllocations = 0; footprintCounting = true;
        layer.sync(frame); layer.updateNodes(frame, context); layer.submitLabels(frame, context);
        footprintCounting = false;
        EXPECT_EQ(footprintAllocations.load(), 0u);
    }
}

TEST(CvdFeed, SubsecondChartUsesOneSecondFlow) {
    auto frame = footprintFrame(); frame.activeTimeframeMs = 100;
    chart::CvdSnapshot snapshot;
    chart::CvdFeed::build(snapshot, footprintSeries(), frame, chart::CvdReset::Day, SessionCalendar::Unit::Day);
    EXPECT_EQ(snapshot.timeframeMs, 1000); ASSERT_EQ(snapshot.series.count, 1);
    EXPECT_EQ(snapshot.series.points[0].value, 3);
}

// One-second history as the server sends it: one range per second, a bar only where trades happened.
TEST(CvdFeed, ProvenQuietSecondsHoldTheTotalAndUnprovenSecondsStayGaps) {
    using Status = SentinelStreamClient::FlowStatus;
    DisplayTime::instance().setZone("UTC");
    SentinelStreamClient::FlowBatch page;
    page.symbol = "BTC-USD"; page.timeframeMs = 1000; page.secondHistory = true;
    const auto second = [&](int64_t s, Status status, int64_t delta = 0) {
        page.ranges.push_back({s * 1000, (s + 1) * 1000, status});
        if (!delta) return;
        auto record = footprintSeries().bars.at(0);
        record.bar.startMs = s * 1000; record.bar.baseScale = 1; record.bar.delta = delta;
        record.complete = true;
        page.bars.push_back(record);
    };
    second(0, Status::Complete);      // quiet before the first bar never starts a total
    second(1, Status::Complete, 5);
    second(2, Status::Complete); second(3, Status::Complete);
    second(4, Status::Complete, 7);
    second(5, Status::Building); second(6, Status::Partial); second(7, Status::Unrecorded); // 8 has no answer
    second(9, Status::Complete, -2);
    second(10, Status::Complete);
    FlowSeriesBuffer buffer; buffer.apply(page, 0);
    auto source = *buffer.series(1000);
    auto stale = source.bars.at(1000); // a one-minute bar must never enter a one-second total
    stale.bar.startMs = 6000; stale.bar.timeframeMs = 60000; stale.bar.delta = 1000;
    source.bars[6000] = stale;
    const std::vector<int64_t> times{1000, 2000, 3000, 4000, 9000, 10000};
    for (const auto timeframe : {int64_t(100), int64_t(1000)}) {
        for (const auto reset : {chart::CvdReset::Visible, chart::CvdReset::Day}) {
            SCOPED_TRACE(testing::Message() << "tf=" << timeframe << " reset=" << int(reset));
            auto frame = footprintFrame(); frame.activeTimeframeMs = timeframe;
            frame.raster.drawnStartMs = 0; frame.raster.drawnEndMs = 11000;
            chart::CvdSnapshot out;
            chart::CvdFeed::build(out, source, frame, reset, SessionCalendar::Unit::Day);
            const double base = reset == chart::CvdReset::Visible ? 0 : 5;
            const std::vector<double> values{base, base, base, base + 7, base + 5, base + 5};
            ASSERT_EQ(out.series.count, int(times.size()));
            for (size_t i = 0; i < times.size(); ++i) {
                EXPECT_EQ(out.series.points[i].timeMs, times[i]);
                EXPECT_EQ(out.series.points[i].value, values[i]) << times[i];
                EXPECT_EQ(out.totals[i].valid, source.bars.contains(times[i])) << "no footer volume is made up";
            }
        }

        // A fractional pan excludes the bar at 1000. Quiet seconds cannot anchor the view.
        SCOPED_TRACE(timeframe);
        auto frame = footprintFrame(); frame.activeTimeframeMs = timeframe;
        frame.raster.drawnStartMs = 1000.5; frame.raster.drawnEndMs = 5000;
        chart::CvdSnapshot out;
        chart::CvdFeed::build(out, source, frame, chart::CvdReset::Visible, SessionCalendar::Unit::Day);
        EXPECT_EQ(out.series.count, 1);
        EXPECT_EQ(out.series.points[0].timeMs, 4000);
        EXPECT_EQ(out.series.points[0].value, 0);
    }
}

TEST(CvdFeed, QuietBucketsAreFilledOnlyBelowOneMinute) {
    auto source = footprintSeries();
    auto record = source.bars.at(0); source.bars.clear();
    record.bar.timeframeMs = 60000;
    for (const int64_t time : {0, 120000}) { record.bar.startMs = time; source.bars[time] = record; }
    source.coverage[60000] = {60000, 120000, SentinelStreamClient::FlowStatus::Complete};
    auto frame = footprintFrame(); frame.activeTimeframeMs = 60000;
    frame.raster.drawnStartMs = 0; frame.raster.drawnEndMs = 180000;
    chart::CvdSnapshot out;
    chart::CvdFeed::build(out, source, frame, chart::CvdReset::Visible, SessionCalendar::Unit::Day);
    EXPECT_EQ(out.series.count, 2);
}

TEST(CvdFeed, CoverageAndEachResetPeriodDetermineTheBaselineLabel) {
    DisplayTime::instance().setZone("UTC");
    auto series = footprintSeries();
    auto frame = footprintFrame();
    constexpr int64_t hour = 3600000;
    auto record = series.bars[0]; series.bars.clear();
    record.bar.startMs = 9 * hour; series.bars[9 * hour] = record;
    frame.raster.drawnStartMs = 9 * hour; frame.raster.drawnEndMs = 9 * hour + 1000;
    chart::CvdSnapshot snapshot;
    chart::CvdFeed::build(snapshot, series, frame, chart::CvdReset::Day, SessionCalendar::Unit::Day);
    EXPECT_STREQ(snapshot.label.data(), "CVD day since 09:00 loaded");
    series.coverage[0] = {0, 9 * hour, SentinelStreamClient::FlowStatus::Complete};
    chart::CvdFeed::build(snapshot, series, frame, chart::CvdReset::Day, SessionCalendar::Unit::Day);
    EXPECT_STREQ(snapshot.label.data(), "CVD since day start");
    series.coverage[0].status = SentinelStreamClient::FlowStatus::Building;
    chart::CvdFeed::build(snapshot, series, frame, chart::CvdReset::Day, SessionCalendar::Unit::Day);
    EXPECT_STREQ(snapshot.label.data(), "CVD day since 09:00 loaded");
    record.bar.startMs = 86400000; series.bars[record.bar.startMs] = record;
    frame.raster.drawnEndMs = 86401000;
    chart::CvdFeed::build(snapshot, series, frame, chart::CvdReset::Day, SessionCalendar::Unit::Day);
    EXPECT_STREQ(snapshot.label.data(), "CVD day since 1970-01-01 09:00 loaded");
    chart::CvdFeed::build(snapshot, series, frame, chart::CvdReset::Visible, SessionCalendar::Unit::Day);
    EXPECT_STREQ(snapshot.label.data(), "CVD since view start");
    frame.raster.drawnStartMs = 86400000;
    chart::CvdFeed::build(snapshot, series, frame, chart::CvdReset::Day, SessionCalendar::Unit::Day);
    EXPECT_STREQ(snapshot.label.data(), "CVD since day start");
}

// Partial coverage uses the chosen zone and still identifies the reset mode.
TEST(CvdFeed, BaselineClockFollowsTheDisplayZone) {
    auto series = footprintSeries();
    auto frame = footprintFrame();
    constexpr int64_t hour = 3600000;
    auto record = series.bars[0]; series.bars.clear();
    record.bar.startMs = 9 * hour; series.bars[9 * hour] = record;
    frame.raster.drawnStartMs = 9 * hour; frame.raster.drawnEndMs = 9 * hour + 1000;
    auto& time = DisplayTime::instance();
    time.setLocalZone(QTimeZone("Asia/Kolkata"));
    time.setZone("local");
    chart::CvdSnapshot snapshot;
    chart::CvdFeed::build(snapshot, series, frame, chart::CvdReset::Day, SessionCalendar::Unit::Day);
    EXPECT_STREQ(snapshot.label.data(), "CVD day since 14:30 loaded");
    record.bar.startMs = 86400000; series.bars[record.bar.startMs] = record;
    frame.raster.drawnEndMs = 86401000;
    chart::CvdFeed::build(snapshot, series, frame, chart::CvdReset::Day, SessionCalendar::Unit::Day);
    EXPECT_STREQ(snapshot.label.data(), "CVD day since 1970-01-01 14:30 loaded");
    series.coverage[0] = {0, 86400000, SentinelStreamClient::FlowStatus::Complete};
    frame.raster.drawnStartMs = 86400000;
    chart::CvdFeed::build(snapshot, series, frame, chart::CvdReset::Day, SessionCalendar::Unit::Day);
    EXPECT_STREQ(snapshot.label.data(), "CVD since day start");
    time.setZone("UTC");
    time.setLocalZone(QTimeZone());
    chart::CvdFeed::build(snapshot, series, frame, chart::CvdReset::Day, SessionCalendar::Unit::Day);
    EXPECT_STREQ(snapshot.label.data(), "CVD since day start");
}

TEST(CvdFeed, VisibleStartsInsideDrawnWindowAndReanchorsOnPan) {
    auto source = footprintSeries(); source.bars.clear();
    auto frame = footprintFrame();
    for (int i = -20; i < 8; ++i) {
        auto& bar = source.bars[i * 1000].bar;
        bar.startMs = i * 1000; bar.timeframeMs = 1000; bar.baseScale = 2; bar.delta = 2 * (i + 1);
    }
    frame.raster.drawnStartMs = 500; frame.raster.drawnEndMs = 6000;
    chart::CvdSnapshot first, panned;
    chart::CvdFeed::build(first, source, frame, chart::CvdReset::Visible, SessionCalendar::Unit::Day);
    ASSERT_EQ(first.series.count, 5);
    EXPECT_EQ(first.series.points[0].timeMs, 1000); EXPECT_EQ(first.series.points[0].value, 0);
    EXPECT_EQ(first.series.points[4].value, 18); EXPECT_STREQ(first.label.data(), "CVD since view start");
    frame.raster.drawnStartMs = 2500;
    chart::CvdFeed::build(panned, source, frame, chart::CvdReset::Visible, SessionCalendar::Unit::Day);
    ASSERT_EQ(panned.series.count, 3); EXPECT_EQ(panned.series.points[0].timeMs, 3000);
    EXPECT_EQ(panned.series.points[0].value, 0);
    for (int i = 0; i < 3; ++i) EXPECT_EQ(first.series.points[size_t(i + 2)].value - panned.series.points[size_t(i)].value, 7);
    source.bars[5000].bar.delta = -2;
    chart::CvdFeed::build(panned, source, frame, chart::CvdReset::Visible, SessionCalendar::Unit::Day);
    ASSERT_EQ(panned.series.count, 3); EXPECT_EQ(panned.series.points[2].value, 4);
}

TEST(FlowFooter, TotalsAndCumulativeShareEveryResetAndIgnoreMissingBars) {
    auto source = footprintSeries();
    const auto original = source.bars.at(0);
    source.bars.clear();
    constexpr int64_t open = 13 * 3600000;
    for (int i : {-1, 0, 2}) {
        auto record = original;
        record.bar.startMs = open + i * 1000;
        record.bar.baseScale = 100; record.bar.sellVol = 100;
        record.bar.buyVol = i == 2 ? 50 : 400;
        record.bar.delta = record.bar.buyVol - record.bar.sellVol;
        source.bars[record.bar.startMs] = record;
    }
    auto frame = footprintFrame();
    frame.raster.drawnStartMs = open; frame.raster.drawnEndMs = open + 3000;
    chart::CvdLayer cvd;
    cvd.presentation().reset = chart::CvdReset::Visible;
    cvd.presentation().flowFooter = true;
    for (const auto reset : {chart::CvdReset::Visible, chart::CvdReset::Day, chart::CvdReset::Week, chart::CvdReset::Session}) {
        cvd.presentation().reset = reset;
        chart::CvdFeed::build(cvd.mailbox().back(), source, frame, reset, SessionCalendar::Unit::Day);
        cvd.mailbox().post(); cvd.sync(footprintChartFrame());
        const auto& s = cvd.current();
        ASSERT_EQ(s.series.count, 2);
        EXPECT_EQ(s.series.points[0].timeMs, open); EXPECT_EQ(s.series.points[1].timeMs, open + 2000);
        EXPECT_TRUE(s.totals[0].valid); EXPECT_TRUE(s.totals[1].valid);
        EXPECT_EQ(s.totals[0].delta, 3); EXPECT_EQ(s.totals[0].volume, 5);
        EXPECT_EQ(s.totals[1].delta, -.5); EXPECT_EQ(s.totals[1].volume, 1.5);
        const double anchor = reset == chart::CvdReset::Visible ? 0 : 6; // a Day session is the UTC day
        EXPECT_EQ(s.series.points[0].value, anchor); EXPECT_EQ(s.series.points[1].value, anchor - .5);
    }
}

TEST(FlowFooter, SharedMailboxDoesNotRequireACvdLayerOrItsSync) {
    auto data = std::make_shared<chart::CvdState>();
    data->presentation().reset = chart::CvdReset::Visible;
    data->presentation().flowFooter = true;
    chart::CvdFeed::build(data->mailbox().back(), footprintSeries(), footprintFrame(), chart::CvdReset::Visible, SessionCalendar::Unit::Day);
    data->mailbox().post();
    chart::FlowFooterLayer footer(data);
    auto frame = paneFrame(footprintFrame(), {0, 0, 400, chart::FlowFooterLayout::height});
    footer.sync(frame);
    EXPECT_TRUE(footer.drawing());
    EXPECT_EQ(data->revision(), 1u);
    EXPECT_EQ(footer.bounds(), frame.context.surfaceBounds);
    EXPECT_EQ(data->presentation().stripPx, 0);
    footer.sync(frame);
    EXPECT_EQ(data->revision(), 1u);
    data->presentation().flowFooter = false;
    footer.sync(frame);
    EXPECT_FALSE(footer.drawing());
}
TEST(FlowFooter, FreshDataPanAndLabelsAllocateNothingAfterWarmup) {
    QTemporaryDir cache;
    QString error;
    HostSettingsGuard hostSettings; // before activate: it records the isolated QSettings state
    ASSERT_TRUE(AgentHostMode::activate(cache.path(), {}, &error)) << error.toStdString();
    ChartTextAtlas atlas;
    ChartTextAtlas::BuildParams params;
    params.fontPath = testpaths::qsource("resources/fonts/RobotoMono/RobotoMono-Regular.ttf");
    params.fontPx = 64; params.charset = " 0123456789.+-<>kMBDELTACUMVOviewdays";
    ASSERT_TRUE(atlas.build(params));
    chart::CvdLayer cvd;
    cvd.presentation().reset = chart::CvdReset::Visible;
    chart::FlowFooterLayer footer(cvd.state());
    cvd.presentation().flowFooter = true; cvd.presentation().stripPx = 60;
    auto frame = footprintChartFrame(); frame.context.surfaceBounds = {0, 0, 400, 220};
    auto source = footprintSeries();
    for (int i = 1; i < 4; ++i) { source.bars[i * 1000] = source.bars[0]; source.bars[i * 1000].bar.startMs = i * 1000; }
    auto feedFrame = footprintFrame(); feedFrame.raster.drawnEndMs = 4000;
    chart::CvdFeed::build(cvd.mailbox().back(), source, feedFrame, chart::CvdReset::Visible, SessionCalendar::Unit::Day);
    cvd.mailbox().post(); cvd.sync(frame); footer.sync(frame);
    std::unique_ptr<QSGNode> root(footer.createContainer());
    ChartTextRenderer text;
    chart::LayerNodeContext context{nullptr, root.get(), text, atlas, true};
    text.beginFrame(root.get(), nullptr, atlas);
    footer.updateNodes(frame, context); footer.submitLabels(frame, context);
    ASSERT_EQ(footer.columnCount(), 3); ASSERT_FALSE(footer.glyphs().empty());
    std::string rendered;
    for (const auto& glyph : footer.glyphs()) {
        for (const auto c : params.charset) {
            if (atlas.glyph(c).uv == glyph.uv) { rendered += c.toLatin1(); break; }
        }
    }
    EXPECT_EQ(rendered, "+3+311.2+3+611.2+3+911.2DELTACUMVOLview");
    for (const auto& glyph : footer.glyphs()) {
        EXPECT_GE(glyph.rect.left(), frame.context.surfaceBounds.left());
        EXPECT_LE(glyph.rect.right(), frame.context.surfaceBounds.right());
        EXPECT_GE(glyph.rect.top(), footer.bounds().top());
        EXPECT_LE(glyph.rect.bottom(), footer.bounds().bottom());
    }
    for (int i = 0; i < 4; ++i) {
        source.bars[1000].bar.delta += 10;
        chart::CvdFeed::build(cvd.mailbox().back(), source, feedFrame, chart::CvdReset::Visible, SessionCalendar::Unit::Day);
        cvd.mailbox().post(); frame.context.raster.leftF += .1;
        footprintAllocations = 0; footprintCounting = true;
        text.beginFrame(root.get(), nullptr, atlas);
        cvd.sync(frame); footer.sync(frame); footer.updateNodes(frame, context); footer.submitLabels(frame, context);
        footprintCounting = false;
        EXPECT_EQ(footprintAllocations.load(), 0u);
    }
    cvd.mailbox().back().series.clear(); cvd.mailbox().post();
    cvd.sync(frame); footer.sync(frame); footer.updateNodes(frame, context);
    EXPECT_FALSE(footer.drawing()); EXPECT_EQ(footer.columnCount(), 0); EXPECT_FALSE(footer.glyphs().empty());

    chart::FootprintCellsLayer cells;
    cells.presentation().enabled = true; cells.presentation().dustNotional = 0;
    ASSERT_TRUE(chart::FlowFeed::bin(cells.mailbox().back(), footprintSeries(), footprintFrame()));
    cells.mailbox().post(); cells.sync(frame);
    std::unique_ptr<QSGNode> cellsRoot(cells.createContainer());
    cells.updateNodes(frame, context); cells.submitLabels(frame, context);
    const auto fullCount = cells.glyphCount(); ASSERT_GT(fullCount, 0u);
    for (const auto& glyph : cells.glyphs()) EXPECT_LE(glyph.rect.bottom(), frame.context.surfaceBounds.bottom());
    cells.submitLabels(frame, context);
    EXPECT_EQ(cells.glyphCount(), fullCount);
}

TEST(FlowFooter, FooterOnlyPublishesRetainedFlowWithTheSelectedCvdAnchor) {
    chart::CvdLayer cvd;
    cvd.presentation().reset = chart::CvdReset::Visible;
    chart::CvdFeed feed(cvd.mailbox(), cvd.presentation());
    auto frame = footprintFrame(); frame.raster.drawnStartMs = 1000;
    feed.setPorts({[&] { return frame; }, [] { return QStringLiteral("BTC-USD"); }, [] { return SessionCalendar::Unit::Day; }, [] {}});
    auto batch = std::make_shared<SentinelStreamClient::FlowBatch>();
    batch->symbol = "BTC-USD"; batch->timeframeMs = 1000;
    for (int i = 0; i < 2; ++i) {
        auto& bar = batch->bars.emplace_back().bar;
        bar.startMs = i * 1000; bar.timeframeMs = 1000; bar.baseScale = 100;
        bar.sellVol = 100; bar.buyVol = 300; bar.delta = 200;
    }
    feed.receive(batch);
    cvd.presentation().flowFooter = true;
    for (auto reset : {chart::CvdReset::Visible, chart::CvdReset::Day, chart::CvdReset::Week, chart::CvdReset::Session}) {
        cvd.presentation().reset = reset; feed.publish(); cvd.sync(footprintChartFrame());
        const auto& data = cvd.current();
        ASSERT_EQ(data.series.count, 1);
        EXPECT_EQ(data.series.points[0].value, reset == chart::CvdReset::Visible ? 0 : 4);
        EXPECT_EQ(data.totals[0].delta, 2); EXPECT_EQ(data.totals[0].volume, 4);
        EXPECT_STREQ(data.unit.data(), "BTC") << "the footer's unit is the base asset";
        EXPECT_FALSE(cvd.drawing());
    }
}

// The unit follows a symbol switch and keeps the whole base asset (the symbol rule
// allows 20 characters a side); the footer, not the feed, shortens it for display.
TEST(FlowFooter, UnitFollowsASymbolSwitchWithTheWholeBaseAsset) {
    chart::CvdLayer cvd;
    cvd.presentation().reset = chart::CvdReset::Visible;
    chart::CvdFeed feed(cvd.mailbox(), cvd.presentation());
    QString symbol = QStringLiteral("BTC-USD");
    feed.setPorts({[] { return footprintFrame(); }, [&] { return symbol; }, [] { return SessionCalendar::Unit::Day; }, [] {}});
    cvd.presentation().flowFooter = true;
    feed.publish(); cvd.sync(footprintChartFrame());
    EXPECT_STREQ(cvd.current().unit.data(), "BTC");
    for (const char* base : {"FARTCOIN", "ABCDEFGHIJKLMNOPQRST"}) {
        symbol = QString::fromLatin1(base) + QStringLiteral("-USD");
        feed.publish(); cvd.sync(footprintChartFrame());
        EXPECT_STREQ(cvd.current().unit.data(), base);
    }
}
TEST(FlowFooterPolicy, UnitShowsEightCharactersThenAnEllipsisAndResetLabelsAreShort) {
    char out[chart::kFooterUnitGlyphs + 1];
    chart::footerUnit("BTC", out); EXPECT_STREQ(out, "BTC");
    chart::footerUnit("FARTCOIN", out); EXPECT_STREQ(out, "FARTCOIN");
    chart::footerUnit("FARTCOINS", out); EXPECT_STREQ(out, "FARTCO..");
    chart::footerUnit("ABCDEFGHIJKLMNOPQRST", out); EXPECT_STREQ(out, "ABCDEF..");
    chart::footerUnit("", out); EXPECT_STREQ(out, "");
    EXPECT_STREQ(chart::footerResetLabel(chart::CvdReset::Visible), "view");
    EXPECT_STREQ(chart::footerResetLabel(chart::CvdReset::Day), "day");
    EXPECT_STREQ(chart::footerResetLabel(chart::CvdReset::Week), "week");
    EXPECT_STREQ(chart::footerResetLabel(chart::CvdReset::Session), "sess");
}

// OVL-2: the three rows share one column grid (every value ends on its column's right
// edge), the row labels start at one fixed gutter edge, and the unit is stated once.
TEST(FlowFooter, RowsShareOneColumnGridBesideAFixedLabelGutter) {
    QTemporaryDir cache;
    QString error;
    HostSettingsGuard hostSettings; // before activate: it records the isolated QSettings state
    ASSERT_TRUE(AgentHostMode::activate(cache.path(), {}, &error)) << error.toStdString();
    ChartTextAtlas atlas;
    ChartTextAtlas::BuildParams params;
    params.fontPath = testpaths::qsource("resources/fonts/RobotoMono/RobotoMono-Regular.ttf");
    params.fontPx = 64; params.charset = " 0123456789.+-<>kMBDELTACUMVOviewdays";
    ASSERT_TRUE(atlas.build(params));
    chart::CvdLayer cvd;
    cvd.presentation().reset = chart::CvdReset::Visible;
    chart::FlowFooterLayer footer(cvd.state());
    cvd.presentation().flowFooter = true;
    auto frame = footprintChartFrame(); frame.context.surfaceBounds = {0, 0, 400, 220};
    auto source = footprintSeries();
    source.bars[0].bar.sellVol = 50; source.bars[0].bar.buyVol = 350; // delta 3, volume 4
    for (int i = 1; i < 4; ++i) { source.bars[i * 1000] = source.bars[0]; source.bars[i * 1000].bar.startMs = i * 1000; }
    auto feedFrame = footprintFrame(); feedFrame.raster.drawnEndMs = 4000;
    chart::CvdFeed::build(cvd.mailbox().back(), source, feedFrame, chart::CvdReset::Visible, SessionCalendar::Unit::Day);
    cvd.mailbox().back().unit = {'B', 'T', 'C'};
    cvd.mailbox().post(); cvd.sync(frame); footer.sync(frame);
    std::unique_ptr<QSGNode> root(footer.createContainer());
    ChartTextRenderer text;
    chart::LayerNodeContext context{nullptr, root.get(), text, atlas, true};
    footer.updateNodes(frame, context);
    ASSERT_GE(footer.columnCount(), 2);
    const auto& glyphs = footer.glyphs();
    std::string rendered;
    for (const auto& glyph : glyphs)
        for (const auto c : params.charset)
            if (atlas.glyph(c).uv == glyph.uv) { rendered += c.toLatin1(); break; }
    const std::string column = "+3+34";
    ASSERT_EQ(rendered.substr(0, column.size()), column);
    EXPECT_EQ(rendered.substr(rendered.size() - 18), "DELTACUMVOLBTCview") << "the unit once, after DELTA";
    const double scale = chart::FlowFooterLayout::textPx / atlas.fontPx();
    const auto pen = [&](size_t i, char c) { return glyphs[i].rect.left() - atlas.glyph(QChar(c)).bounds.left() * scale; };
    const auto end = [&](size_t i, char c) { return pen(i, c) + atlas.glyph(QChar(c)).advance * scale; };
    for (int col = 0; col < footer.columnCount(); ++col) {
        const size_t base = size_t(col) * 5; // +3 / +3 / 4
        SCOPED_TRACE(col);
        const auto at = [&](size_t i) { return end(i, rendered[i]); };
        EXPECT_NEAR(at(base + 1), at(base + 3), 1e-6) << "DELTA and CUM end together";
        EXPECT_NEAR(at(base + 1), at(base + 4), 1e-6) << "VOL (one character shorter) too";
    }
    const size_t labels = glyphs.size() - 18;
    EXPECT_NEAR(pen(labels, 'D'), footer.bounds().left() + 4, 1e-6);
    EXPECT_NEAR(pen(labels + 5, 'C'), pen(labels, 'D'), 1e-6) << "CUM starts at the gutter edge";
    EXPECT_NEAR(pen(labels + 8, 'V'), pen(labels, 'D'), 1e-6) << "VOL starts at the gutter edge";
    const double delta = atlas.glyph(QChar(' ')).advance * scale + [&] {
        double w = 0; for (char c : std::string("DELTA")) w += atlas.glyph(QChar(c)).advance; return w * scale; }();
    EXPECT_NEAR(pen(labels + 11, 'B'), pen(labels, 'D') + delta, 1e-6);
    const double cum = atlas.glyph(QChar(' ')).advance * scale + [&] {
        double w = 0; for (char c : std::string("CUM")) w += atlas.glyph(QChar(c)).advance; return w * scale; }();
    EXPECT_NEAR(pen(labels + 14, 'v'), pen(labels, 'D') + cum, 1e-6) << "the reset after CUM";
    for (const auto& glyph : glyphs) EXPECT_LE(glyph.rect.right(), footer.bounds().right());
}

// Footer only (no strip, so no CVD title): the CUM label names its reset, and a long
// unit widens the gutter, or ends in ".." past eight characters, never under a value.
TEST(FlowFooter, FooterOnlyGutterNamesTheResetAndFitsLongUnits) {
    QTemporaryDir cache;
    QString error;
    HostSettingsGuard hostSettings; // before activate: it records the isolated QSettings state
    ASSERT_TRUE(AgentHostMode::activate(cache.path(), {}, &error)) << error.toStdString();
    ChartTextAtlas atlas;
    ChartTextAtlas::BuildParams params;
    params.fontPath = testpaths::qsource("resources/fonts/RobotoMono/RobotoMono-Regular.ttf");
    params.fontPx = 64;
    params.charset = " 0123456789.+-<>kMBABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    ASSERT_TRUE(atlas.build(params));
    auto source = footprintSeries();
    for (int i = 1; i < 6; ++i) { source.bars[i * 1000] = source.bars[0]; source.bars[i * 1000].bar.startMs = i * 1000; }
    struct Case { chart::CvdReset reset; const char* unit; std::string tail; };
    const Case cases[] = {{chart::CvdReset::Visible, "FARTCOIN", "DELTACUMVOLFARTCOINview"},
                          {chart::CvdReset::Day, "FARTCOIN", "DELTACUMVOLFARTCOINday"},
                          {chart::CvdReset::Week, "FARTCOIN", "DELTACUMVOLFARTCOINweek"},
                          {chart::CvdReset::Session, "FARTCOIN", "DELTACUMVOLFARTCOINsess"},
                          {chart::CvdReset::Visible, "ABCDEFGHIJKLMNOPQRST", "DELTACUMVOLABCDEF..view"}};
    for (const auto& c : cases) {
        SCOPED_TRACE(c.tail);
        chart::CvdLayer cvd;
    cvd.presentation().reset = chart::CvdReset::Visible;
        chart::FlowFooterLayer footer(cvd.state());
        cvd.presentation().flowFooter = true; cvd.presentation().stripPx = 0; cvd.presentation().reset = c.reset;
        auto frame = footprintChartFrame(); frame.context.surfaceBounds = {0, 0, 600, 220};
        auto feedFrame = footprintFrame(); feedFrame.raster.drawnEndMs = 6000;
        chart::CvdFeed::build(cvd.mailbox().back(), source, feedFrame, c.reset, SessionCalendar::Unit::Day);
        cvd.mailbox().back().unit = {};
        std::copy_n(c.unit, std::strlen(c.unit), cvd.mailbox().back().unit.begin());
        cvd.mailbox().post(); cvd.sync(frame); footer.sync(frame);
        ASSERT_TRUE(footer.drawing());
        EXPECT_FALSE(cvd.drawing()) << "no strip: no CVD title";
        std::unique_ptr<QSGNode> root(footer.createContainer());
        ChartTextRenderer text;
        chart::LayerNodeContext context{nullptr, root.get(), text, atlas, true};
        footer.updateNodes(frame, context);
        ASSERT_GE(footer.columnCount(), 1);
        const auto& glyphs = footer.glyphs();
        std::string rendered;
        for (const auto& glyph : glyphs)
            for (const auto ch : params.charset)
                if (!glyph.uv.isNull() && atlas.glyph(ch).uv == glyph.uv) { rendered += ch.toLatin1(); break; }
        ASSERT_GE(rendered.size(), c.tail.size());
        EXPECT_EQ(rendered.substr(rendered.size() - c.tail.size()), c.tail);
        const size_t gutter = glyphs.size() - c.tail.size();
        double gutterRight = 0, valueLeft = 1e9;
        for (size_t i = 0; i < glyphs.size(); ++i)
            (i < gutter ? valueLeft : gutterRight) = i < gutter ? std::min(valueLeft, glyphs[i].rect.left())
                                                                : std::max(gutterRight, glyphs[i].rect.right());
        EXPECT_LT(gutterRight, valueLeft) << "the gutter never runs under the first value column";
    }
}

TEST(FlowFooter, PanAndMagnitudeChangesKeepTheSameAbsoluteColumnPhase) {
    QTemporaryDir cache;
    QString error;
    HostSettingsGuard hostSettings; // before activate: it records the isolated QSettings state
    ASSERT_TRUE(AgentHostMode::activate(cache.path(), {}, &error));
    ChartTextAtlas atlas;
    ChartTextAtlas::BuildParams params;
    params.fontPath = testpaths::qsource("resources/fonts/RobotoMono/RobotoMono-Regular.ttf");
    params.fontPx = 64; params.charset = " 0123456789.+-<>kMBDELTACUMVO";
    ASSERT_TRUE(atlas.build(params));
    chart::CvdLayer cvd;
    cvd.presentation().reset = chart::CvdReset::Visible; chart::FlowFooterLayer footer(cvd.state());
    cvd.presentation().flowFooter = true;
    auto source = footprintSeries();
    for (int i = 0; i <= 12; ++i) {
        auto& bar = source.bars[i * 1000].bar;
        bar.startMs = i * 1000; bar.timeframeMs = 1000; bar.baseScale = 100;
        bar.sellVol = 0; bar.buyVol = bar.delta = i == 12 ? 1000000000000000LL : 1;
    }
    auto frame = footprintChartFrame(); frame.context.surfaceBounds = {0, 0, 600, 180};
    frame.context.raster.colPxF = 50; frame.context.raster.drawnEndMs = 12000;
    ChartTextRenderer text;
    chart::LayerNodeContext context{nullptr, nullptr, text, atlas, true};
    std::unique_ptr<QSGNode> root;
    std::vector<int64_t> previous;
    for (int pan : {0, 1, 0}) {
        frame.context.raster.leftF = pan * 50;
        frame.context.raster.drawnStartMs = pan * 1000;
        frame.context.raster.drawnEndMs = (pan + 12) * 1000;
        auto feedFrame = footprintFrame(); feedFrame.raster = frame.context.raster;
        chart::CvdFeed::build(cvd.mailbox().back(), source, feedFrame, chart::CvdReset::Visible, SessionCalendar::Unit::Day);
        cvd.mailbox().post(); cvd.sync(frame); footer.sync(frame);
        if (!root) root.reset(footer.createContainer());
        context.root = root.get(); footer.updateNodes(frame, context);
        EXPECT_EQ(footer.columnStride(), 2);
        std::vector<int64_t> columns;
        auto* geometry = static_cast<QSGGeometryNode*>(root->firstChild())->geometry();
        const auto* vertices = geometry->vertexDataAsColoredPoint2D();
        for (int i = 0; i < footer.columnCount(); ++i) {
            const auto& centre = vertices[6 + i * 36];
            columns.push_back(int64_t(std::llround((centre.x + pan * 50 - 25) / 50)));
            const auto positive = theme::positive();
            EXPECT_EQ(centre.r, positive.red() * centre.a / 255);
            EXPECT_EQ(centre.g, positive.green() * centre.a / 255);
            EXPECT_EQ(centre.b, positive.blue() * centre.a / 255);
        }
        ASSERT_FALSE(columns.empty());
        for (int64_t index : {4, 6, 8, 10}) EXPECT_EQ(std::count(columns.begin(), columns.end(), index), 1);
        for (const auto index : columns) EXPECT_EQ(index % 2, 0);
        if (pan == 0 && previous.empty()) previous = columns;
        else {
            for (int64_t index : {4, 6, 8, 10})
                EXPECT_EQ(std::count(previous.begin(), previous.end(), index), std::count(columns.begin(), columns.end(), index));
        }
    }
    for (auto& [time, record] : source.bars) { record.bar.delta = 1; record.bar.baseScale = 1000; }
    auto feedFrame = footprintFrame(); feedFrame.raster = frame.context.raster;
    chart::CvdFeed::build(cvd.mailbox().back(), source, feedFrame, chart::CvdReset::Visible, SessionCalendar::Unit::Day);
    cvd.mailbox().post(); cvd.sync(frame); footer.sync(frame); footer.updateNodes(frame, context);
    auto* geometry = static_cast<QSGGeometryNode*>(root->firstChild())->geometry();
#if QT_VERSION >= QT_VERSION_CHECK(6, 10, 0)
    EXPECT_EQ(geometry->vertexCount(), 6) << "subcent deltas must not draw pills";
#else
    const auto* vertices = geometry->vertexDataAsColoredPoint2D();
    for (int i = 6; i < geometry->vertexCount(); ++i) EXPECT_EQ(vertices[i].a, 0);
#endif
}

// OVL-3: every DELTA pill is the direction pair at 25%, whatever its magnitude; the
// value is in the direction colour (down: the small-text token #FF8C82).
TEST(FlowFooter, DeltaPillsShareOneStyleInTheDirectionPair) {
    QTemporaryDir cache;
    QString error;
    HostSettingsGuard hostSettings; // before activate: it records the isolated QSettings state
    ASSERT_TRUE(AgentHostMode::activate(cache.path(), {}, &error));
    ChartTextAtlas atlas;
    ChartTextAtlas::BuildParams params;
    params.fontPath = testpaths::qsource("resources/fonts/RobotoMono/RobotoMono-Regular.ttf");
    params.fontPx = 64; params.charset = " 0123456789.+-<>kMBDELTACUMVO";
    ASSERT_TRUE(atlas.build(params));
    chart::CvdLayer cvd;
    cvd.presentation().reset = chart::CvdReset::Visible; chart::FlowFooterLayer footer(cvd.state());
    cvd.presentation().flowFooter = true;
    auto source = footprintSeries();
    const auto delta = [](int i) { return (i % 2 ? -1 : 1) * (i + 1) * 100LL; }; // +-1 .. +-13
    for (int i = 0; i <= 12; ++i) {
        auto& bar = source.bars[i * 1000].bar;
        bar.startMs = i * 1000; bar.timeframeMs = 1000; bar.baseScale = 100;
        bar.delta = delta(i); bar.buyVol = std::max<int64_t>(0, bar.delta); bar.sellVol = std::max<int64_t>(0, -bar.delta);
    }
    auto frame = footprintChartFrame(); frame.context.surfaceBounds = {0, 0, 1200, 180};
    frame.context.raster.colPxF = 90; frame.context.raster.leftF = 0;
    frame.context.raster.drawnStartMs = 0; frame.context.raster.drawnEndMs = 13000;
    auto feedFrame = footprintFrame(); feedFrame.raster = frame.context.raster;
    chart::CvdFeed::build(cvd.mailbox().back(), source, feedFrame, chart::CvdReset::Visible, SessionCalendar::Unit::Day);
    cvd.mailbox().post(); cvd.sync(frame); footer.sync(frame);
    std::unique_ptr<QSGNode> root(footer.createContainer());
    ChartTextRenderer text;
    chart::LayerNodeContext context{nullptr, root.get(), text, atlas, true};
    footer.updateNodes(frame, context);
    ASSERT_EQ(footer.columnStride(), 1);
    ASSERT_GE(footer.columnCount(), 8);
    const auto* vertices = static_cast<QSGGeometryNode*>(root->firstChild())->geometry()->vertexDataAsColoredPoint2D();
    int up = 0, down = 0;
    for (int i = 0; i < footer.columnCount(); ++i) {
        const auto& centre = vertices[6 + i * 36];
        const auto bar = int(std::llround((centre.x - 45) / 90));
        const QColor want = delta(bar) > 0 ? theme::positive() : theme::negative();
        (delta(bar) > 0 ? up : down) += 1;
        EXPECT_EQ(centre.a, 64) << "bar " << bar << ": 25% for every magnitude";
        EXPECT_EQ(centre.r, want.red() * 64 / 255);
        EXPECT_EQ(centre.g, want.green() * 64 / 255);
        EXPECT_EQ(centre.b, want.blue() * 64 / 255);
    }
    EXPECT_GT(up, 1); EXPECT_GT(down, 1);
    int upText = 0, downText = 0;
    for (const auto& glyph : footer.glyphs()) {
        upText += glyph.color == theme::positive();
        downText += glyph.color == QColor(0xFF, 0x8C, 0x82);
        EXPECT_NE(glyph.color, theme::negative()) << "below 4.5:1 on its pill";
    }
    EXPECT_GT(upText, 0); EXPECT_GT(downText, 0);
}

TEST(CvdLayer, OpaquePanelDottedZeroAndNeutralStrokeReachGeometry) {
    chart::CvdLayer layer;
    layer.presentation().reset = chart::CvdReset::Visible;
    layer.presentation().stripPx = 80;
    auto frame = footprintChartFrame();
    chart::CvdFeed::build(layer.mailbox().back(), footprintSeries(), footprintFrame(), chart::CvdReset::Visible, SessionCalendar::Unit::Day);
    layer.mailbox().post(); layer.sync(frame);
    std::unique_ptr<QSGNode> root(layer.createContainer());
    ChartTextRenderer text; ChartTextAtlas atlas;
    chart::LayerNodeContext context{nullptr, root.get(), text, atlas, false};
    layer.updateNodes(frame, context);
    const auto* grid = static_cast<QSGGeometryNode*>(root->firstChild())->geometry();
    const auto* vertices = grid->vertexDataAsColoredPoint2D();
    for (int i = 0; i < 6; ++i) {
        EXPECT_EQ(vertices[i].a, 255);
        EXPECT_EQ(vertices[i].r, theme::bg0().red());
        EXPECT_EQ(vertices[i].g, theme::bg0().green());
        EXPECT_EQ(vertices[i].b, theme::bg0().blue());
    }
    int dots = 0;
    for (int i = 6; i < grid->vertexCount(); i += 6) {
        const auto& dot = vertices[i];
        if (dot.r != 0x75 || dot.g != 0x85 || dot.b != 0x99) continue;
        EXPECT_EQ(dot.a, 255);
        EXPECT_FLOAT_EQ(dot.x, dots * 4);
        EXPECT_FLOAT_EQ(dot.y, std::round(layer.valueMap().y(0)));
        EXPECT_FLOAT_EQ(vertices[i + 1].y - dot.y, 1);
        EXPECT_FLOAT_EQ(vertices[i + 2].x - dot.x, 1);
        ++dots;
    }
    EXPECT_EQ(dots, 50);
    ASSERT_EQ(layer.vertexCount(), 6);
    const auto* curve = indicatorCurve(root.get())->vertexDataAsColoredPoint2D();
    EXPECT_EQ(curve[0].r, 0xab);
    EXPECT_EQ(curve[0].g, 0xb7);
    EXPECT_EQ(curve[0].b, 0xc7);
    EXPECT_FLOAT_EQ(curve[1].y, float(layer.valueMap().y(0) + 1.8));
    EXPECT_DOUBLE_EQ(layer.style().fillAlpha, 1.0);
    EXPECT_EQ(layer.gutterValues().min, 0); EXPECT_EQ(layer.gutterValues().max, 0); EXPECT_EQ(layer.gutterValues().last, 0);
}

#include "render/ChartTextLayout.hpp"
namespace {
class CvdPriceTicks final : public AxisModel {
public:
    CvdPriceTicks() { m_ticks = {{1, 50, "1"}, {2, 120, "2"}, {3, 180, "3"}}; }
    void recalculateTicks() override {}
private:
    void calculateTicks() override {}
    QString formatLabel(double) const override { return {}; }
};
}
TEST(PricePane, PriceLabelsUseTheirOwnHeight) {
    ChartTextAtlas atlas;
    ChartTextAtlas::BuildParams params;
    params.fontPath = testpaths::qsource("resources/fonts/RobotoMono/RobotoMono-Regular.ttf");
    params.fontPx = 48; params.charset = " $0123456789.";
    ASSERT_TRUE(atlas.build(params));
    CvdPriceTicks ticks;
    AxisTextService axes(atlas); axes.setPriceAxisSource(&ticks);
    ChartTextRenderer text;
    std::unique_ptr<QSGNode> root(text.createRoot());
    for (int height : {120, 200, 120, 200}) {
        const auto safe = AxisLayout::priceLabelRect(400, height, 0, axes.renderPriceAxisWidth());
        EXPECT_EQ(safe.bottom(), height);
        text.beginFrame(root.get(), nullptr, atlas);
        axes.submitAxisText(text, atlas, 400, height);
        EXPECT_EQ(text.submittedGlyphs(), height == 120 ? 1 : 3);
        text.endFrame();
    }
}

TEST(CvdLayer, LastBadgeTracksCurveEndpointAndNoTickTouchesIt) {
    QTemporaryDir cache;
    QString error;
    HostSettingsGuard hostSettings; // before activate: it records the isolated QSettings state
    ASSERT_TRUE(AgentHostMode::activate(cache.path(), {}, &error));
    ChartTextAtlas atlas;
    ChartTextAtlas::BuildParams params;
    params.fontPath = testpaths::qsource("resources/fonts/RobotoMono/RobotoMono-Regular.ttf");
    params.fontPx = 64; params.charset = " 0123456789.-CVD";
    ASSERT_TRUE(atlas.build(params));
    chart::CvdLayer layer;
    layer.presentation().reset = chart::CvdReset::Visible;
    layer.presentation().stripPx = 100;
    auto frame = footprintChartFrame();
    frame.context.surfaceBounds.setWidth(400); frame.context.itemBounds = frame.context.surfaceBounds;
    frame.context.rightGutterPx = 56;
    frame.context.raster.drawnEndMs = 3000;
    layer.sync(frame);
    std::unique_ptr<QSGNode> root(layer.createContainer());
    ChartTextRenderer text;
    chart::LayerNodeContext context{nullptr, root.get(), text, atlas, true};
    for (int height : {39, 70, 100, 160}) {
        for (double fraction : {0., .2, .4, .6, .8, 1.}) {
            SCOPED_TRACE(height);
            SCOPED_TRACE(fraction);
            auto& snapshot = layer.mailbox().back();
            snapshot.series.clear(); snapshot.timeframeMs = 1000; snapshot.reset = chart::CvdReset::Visible;
            std::strcpy(snapshot.label.data(), "CVD");
            snapshot.series.push(0, -10, 0, true);
            snapshot.series.push(1000, 20, 0, true);
            const double value = fraction * 20 - 10;
            snapshot.series.push(2000, value - 10, 0, true);
            layer.mailbox().post(); layer.presentation().stripPx = height;
            frame.context.surfaceBounds.setHeight(height);
            layer.sync(frame); layer.updateNodes(frame, context);
            text.beginFrame(root.get(), nullptr, atlas); layer.submitLabels(frame, context);
            char formatted[24];
            chart::CvdGutterValues::format(value, formatted);
            const auto glyphs = layer.labelGlyphs();
            const size_t count = std::strlen(formatted);
            ASSERT_GE(glyphs.size(), count);
            QRectF last;
            for (const auto& glyph : glyphs.last(count)) last = last.united(glyph.rect);
            const auto* vertices = indicatorCurve(root.get())->vertexDataAsColoredPoint2D();
            // The final ribbon's second triangle starts at its endpoint (before stroke thickness).
            const double endpoint = vertices[layer.vertexCount() - 3].y;
            const double low = layer.strip().top() + 2 + 8.5, high = layer.strip().bottom() - 2 - 8.5;
            EXPECT_NEAR(last.center().y(), std::clamp(endpoint, low, high), .5 + 1e-4) << "snapped to a device pixel";
            for (const auto& glyph : glyphs.first(glyphs.size() - count))
                EXPECT_FALSE(last.intersects(glyph.rect));
            EXPECT_TRUE(layer.gutter().contains(last));
            text.endFrame();
        }
    }
}

// INV-186: resetForTests() alone leaves QSettings on the NATIVE format (the owner's plist); the guard
// puts back the format and the INI paths a binary isolated at start-up.
TEST(HostSettingsGuard, KeepsAnIsolatedSettingsFormatAndPathAcrossAHostScope) {
    const auto outerFormat = QSettings::defaultFormat();
    const QString outerUser = HostSettingsGuard::iniDir(QSettings::UserScope);
    const QString outerSystem = HostSettingsGuard::iniDir(QSettings::SystemScope);
    struct Restore {
        QSettings::Format format; QString user, system;
        ~Restore() {
            QSettings::setDefaultFormat(format);
            QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, user);
            QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, system);
        }
    } restore{outerFormat, outerUser, outerSystem};
    QTemporaryDir isolated, host;
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, isolated.path());
    QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, isolated.path());
    const QString isolatedUser = HostSettingsGuard::iniDir(QSettings::UserScope);
    ASSERT_NE(isolatedUser, outerUser);

    QString error;
    {
        HostSettingsGuard guard;
        ASSERT_TRUE(AgentHostMode::activate(host.path(), {}, &error)) << error.toStdString();
        EXPECT_NE(HostSettingsGuard::iniDir(QSettings::UserScope), isolatedUser) << "activate moves QSettings into the host";
    }
    EXPECT_EQ(QSettings::defaultFormat(), QSettings::IniFormat);
    EXPECT_EQ(HostSettingsGuard::iniDir(QSettings::UserScope), isolatedUser);
    EXPECT_EQ(HostSettingsGuard::iniDir(QSettings::SystemScope), isolatedUser);
    EXPECT_FALSE(AgentHostMode::active());

    // The bare reset is the hazard the guard exists for.
    ASSERT_TRUE(AgentHostMode::activate(host.path(), {}, &error)) << error.toStdString();
    AgentHostMode::resetForTests();
    EXPECT_EQ(QSettings::defaultFormat(), QSettings::NativeFormat);
}

namespace {
// Rest camera, dpr 1: tick 1, 2 device px per row, price p at y = 200 - 2p; 100 x 80 px.
chart::ChartFrame priceLineFrame(double lastTrade) {
    chart::ChartFrame frame;
    auto& cam = frame.context.raster;
    cam.valid = true; cam.dpr = 1;
    cam.rowPx = 2; cam.colPx = 10; cam.rowPxF = 2; cam.colPxF = 10;
    cam.tick = 1; cam.tfMs = 1000; cam.topRowIndex = 100; cam.topF = 200;
    cam.widthDev = 100; cam.heightDev = 80;
    cam.drawnMinPrice = 60; cam.drawnMaxPrice = 100;
    frame.context.surfaceBounds = QRectF(0, 0, 100, 80);
    frame.context.surfaceDpr = 1;
    frame.context.time.activeTimeframeMs = 1000;
    frame.linePrice = lastTrade;
    return frame;
}
struct PriceLineHarness {
    chart::PriceLineLayer layer{chart::price_line::Style{}};
    std::unique_ptr<QSGNode> root{layer.createContainer()};
    ChartTextRenderer text;
    ChartTextAtlas atlas;
    void draw(const chart::ChartFrame& frame) {
        layer.sync(frame);
        if (!root) root.reset(layer.createContainer()); // the registry's retry after sync
        if (!root) return;
        chart::LayerNodeContext context{nullptr, root.get(), text, atlas, false};
        layer.updateNodes(frame, context);
    }
    double opacity() const { return static_cast<QSGOpacityNode*>(root.get())->opacity(); }
    double rowY() const { return layer.rowYDev(); } // dpr 1
    const QSGGeometry& geometry() const { return *layer.mesh()->geometry(); }
};
} // namespace

TEST(PriceLineLayer, DrawsRoundDotsAcrossThePlotAtTheLastTradeRow) {
    PriceLineHarness h;
    EXPECT_EQ(h.root, nullptr) << "no node before a price";
    h.draw(priceLineFrame(0));
    EXPECT_EQ(h.root, nullptr) << "no node before a price";
    h.draw(priceLineFrame(90));
    ASSERT_TRUE(h.layer.shown());
    EXPECT_DOUBLE_EQ(h.opacity(), 1);
    EXPECT_DOUBLE_EQ(h.rowY(), 20); // rows 19 and 20 hold the price's row boundary: whole pixels
    ASSERT_EQ(h.geometry().vertexCount(), 25 * 6);
    const auto* v = static_cast<const trade_bubble_mesh::Vertex*>(h.geometry().vertexData());
    const QColor ink = theme::text();
    for (int dot : {0, 24}) {
        float minX = 1e9f, maxX = -1e9f, minY = 1e9f, maxY = -1e9f;
        for (int k = 0; k < 6; ++k) {
            const auto& p = v[dot * 6 + k];
            minX = std::min(minX, p.x); maxX = std::max(maxX, p.x);
            minY = std::min(minY, p.y); maxY = std::max(maxY, p.y);
            // A plain antialiased disc of the bubble shader: uv spans the quad, no capsule, no ring.
            EXPECT_EQ(std::abs(p.u), 1.0f);
            EXPECT_EQ(std::abs(p.v), 1.0f);
            EXPECT_EQ(p.halfLength, 0.0f);
            EXPECT_EQ(p.ringWidth, 0.0f);
            EXPECT_NEAR(p.a, 0.9f, 1e-6);
            EXPECT_NEAR(p.r, ink.redF() * 0.9f, 1e-6); // premultiplied theme text ink
        }
        // A 2 px disc with a one-pixel antialiased edge: a 3 px quad centred on the dot.
        EXPECT_FLOAT_EQ(maxX - minX, 3);
        EXPECT_FLOAT_EQ(maxY - minY, 3);
        EXPECT_FLOAT_EQ((minX + maxX) / 2, 1 + 4 * dot);
        EXPECT_FLOAT_EQ((minY + maxY) / 2, 20);
        EXPECT_LE(maxX, 100.0f); // the last dot (and its edge ramp) ends inside the plot
    }
}

TEST(PriceLineLayer, APriceMoveOnlyTranslatesAndOffOrNoPriceDoesNoWork) {
    PriceLineHarness h;
    h.draw(priceLineFrame(90));
    EXPECT_EQ(h.layer.meshBuilds(), 1u);
    h.draw(priceLineFrame(89));
    EXPECT_EQ(h.layer.meshBuilds(), 1u) << "a price change rebuilds nothing";
    EXPECT_DOUBLE_EQ(h.rowY(), 22);
    const auto* v = static_cast<const trade_bubble_mesh::Vertex*>(h.geometry().vertexData());
    EXPECT_FLOAT_EQ(v[0].y, 22 - 1.5f); // only the row moved
    EXPECT_FLOAT_EQ(v[0].x, 1 - 1.5f);
    const auto marks = h.layer.dirtyMarks();
    h.draw(priceLineFrame(89));
    EXPECT_EQ(h.layer.dirtyMarks(), marks) << "an unchanged price touches nothing";
    h.layer.setEnabled(false);
    h.draw(priceLineFrame(89));
    EXPECT_FALSE(h.layer.shown());
    EXPECT_DOUBLE_EQ(h.opacity(), 0);
    h.draw(priceLineFrame(88));
    EXPECT_EQ(h.layer.dirtyMarks(), marks + 1) << "off: later frames touch nothing";
    h.layer.setEnabled(true);
    h.draw(priceLineFrame(88));
    EXPECT_TRUE(h.layer.shown());
    EXPECT_DOUBLE_EQ(h.rowY(), 24);
    h.draw(priceLineFrame(0)); // a symbol switch: no price for the new symbol yet
    EXPECT_FALSE(h.layer.shown());
    h.draw(priceLineFrame(150)); // above the visible prices
    EXPECT_FALSE(h.layer.shown());
    EXPECT_EQ(h.layer.meshBuilds(), 1u);
}

TEST(PriceLineLayer, UsesTheFullPricePane) {
    PriceLineHarness h;
    h.draw(priceLineFrame(72));
    EXPECT_TRUE(h.layer.shown());
    EXPECT_EQ(h.rowY(), 56);
    auto smaller = priceLineFrame(72);
    smaller.context.raster.heightDev = 50;
    smaller.context.surfaceBounds.setHeight(50);
    h.draw(smaller);
    EXPECT_FALSE(h.layer.shown());
}

TEST(PriceLineLayer, AsksForAFrameOnlyForANewPriceTheLineCanShow) {
    PriceLineHarness h;
    h.draw(priceLineFrame(90));
    EXPECT_FALSE(h.layer.needsFrame(90)) << "already drawn";
    EXPECT_TRUE(h.layer.needsFrame(91));
    EXPECT_FALSE(h.layer.needsFrame(91)) << "repeats ask once";
    EXPECT_FALSE(h.layer.needsFrame(std::numeric_limits<double>::quiet_NaN()));
    EXPECT_TRUE(h.layer.needsFrame(150)) << "a drawn line must hide";
    h.draw(priceLineFrame(150));
    ASSERT_FALSE(h.layer.shown());
    EXPECT_FALSE(h.layer.needsFrame(160)) << "hidden and still off-screen";
    EXPECT_TRUE(h.layer.needsFrame(80)) << "back inside the drawn prices";
    h.draw(priceLineFrame(90));
    EXPECT_TRUE(h.layer.needsFrame(0)) << "a withdrawn price must hide the drawn line";
    h.draw(priceLineFrame(0));
    ASSERT_FALSE(h.layer.shown());
    EXPECT_FALSE(h.layer.needsFrame(0));
    EXPECT_TRUE(h.layer.needsFrame(90)) << "the same price returns";
    h.layer.setEnabled(false);
    EXPECT_FALSE(h.layer.needsFrame(85)) << "off";
}

TEST(PriceLineLayer, DrawsAcrossTheVolumeBarsTheyOverlayThePricePane) {
    // Volume bars sit in the bottom ~22% of the price pane on the same price rows: a price
    // there is a visible price, so the line draws above the bars through the pane bottom.
    PriceLineHarness h;
    h.draw(priceLineFrame(62)); // y = 76 of 80: inside the bottom 22% (y > 62.4)
    ASSERT_TRUE(h.layer.shown());
    EXPECT_DOUBLE_EQ(h.rowY(), 76);
}

TEST(PriceLineLayer, PricesOutsideItsOwnPaneAskForNoFrame) {
    PriceLineHarness h;
    auto frame = priceLineFrame(72);
    frame.context.raster.heightDev = 50;
    frame.context.surfaceBounds.setHeight(50);
    h.draw(frame);
    ASSERT_FALSE(h.layer.shown());
    EXPECT_FALSE(h.layer.needsFrame(71));
    EXPECT_FALSE(h.layer.needsFrame(72.5));
    EXPECT_FALSE(h.layer.needsFrame(75));
    EXPECT_TRUE(h.layer.needsFrame(80));
}

TEST(PaneFrames, PublishedPanAndGlideColumnsMatchCandlesInBothPanes) {
    ChartTextAtlas atlas;
    ChartTextAtlas::BuildParams params;
    params.fontPath = testpaths::qsource("resources/fonts/RobotoMono/RobotoMono-Regular.ttf");
    params.fontPx = 64; params.charset = " 0123456789.+-<>kMBDELTACUMVOLview";
    ASSERT_TRUE(atlas.build(params));
    chart::PublishedFrame published;
    for (const int tf : {100, 1000, 60000}) for (const double dpr : {1., 2.}) {
        const int dataTf = std::max(1000, tf);
        auto source = std::make_shared<chart::CvdState>();
        auto& look = source->presentation();
        look.stripPx = 96; look.flowFooter = true; look.reset = chart::CvdReset::Visible;
        auto& data = source->mailbox().back();
        data.timeframeMs = dataTf; data.reset = look.reset; data.series.count = 5;
        for (int i = 0; i < 5; ++i) {
            data.series.points[size_t(i)] = {int64_t(i) * dataTf, int64_t(i) * dataTf, double(i + 1), 0};
            data.totals[size_t(i)] = {1, 2, true};
        }
        source->mailbox().post();
        chart::CvdLayer cvd(source);
        chart::FlowFooterLayer footer(source);
        std::unique_ptr<QSGNode> cvdRoot, footerRoot;
        ChartTextRenderer cvdText, footerText;
        const auto start = chart_raster::computeRaster({0, 6 * dataTf, 90, 110, {}, double(tf), 1, 900, 400, dpr}, {});
        const auto target = chart_raster::computeRaster({0, 5 * dataTf, 90, 110, {13.25, 0}, double(tf), 1, 900, 400, dpr}, {});
        for (const double progress : {0., .125, .5, .875, 1.}) {
            MappingFrameContext mapping;
            mapping.activeTimeframeMs = tf; mapping.surfaceDpr = dpr; mapping.surfaceBounds = {0, 0, 900, 400};
            mapping.raster = chart_raster::glideRaster(start, target, 3 * dataTf, 100, progress);
            mapping.mapping = chart_raster::toMapping(mapping.raster);
            published.publish(mapping);
            auto c = paneFrame(published.current(), {0, 0, 900, 96}, 80);
            auto f = paneFrame(published.current(), {0, 0, 900, chart::FlowFooterLayout::height});
            footer.sync(f); cvd.sync(c); // footer first: no layer ordering dependency
            if (!cvdRoot) cvdRoot.reset(cvd.createContainer());
            if (!footerRoot) footerRoot.reset(footer.createContainer());
            chart::LayerNodeContext cc{nullptr, cvdRoot.get(), cvdText, atlas, true};
            chart::LayerNodeContext fc{nullptr, footerRoot.get(), footerText, atlas, true};
            cvd.updateNodes(c, cc); footer.updateNodes(f, fc);
            ASSERT_TRUE(cvd.drawing()); ASSERT_GE(footer.columnCount(), 3);
            EXPECT_EQ(c.context.surfaceBounds.height(), 96);
            EXPECT_EQ(f.context.surfaceBounds.height(), chart::FlowFooterLayout::height);
            EXPECT_DOUBLE_EQ(c.context.raster.colPxF, mapping.raster.colPxF);
            EXPECT_DOUBLE_EQ(f.context.raster.leftF, mapping.raster.leftF);
            const auto* cv = indicatorCurve(cvdRoot.get())->vertexDataAsColoredPoint2D();
            const auto* fv = static_cast<QSGGeometryNode*>(footerRoot->firstChild())->geometry()->vertexDataAsColoredPoint2D();
            // Each unconnected CVD segment ends at its bucket centre. Footer pills
            // start with a fan centre, after the background's six vertices.
            for (int i = 1; i < 4; ++i) {
                const double time = (i + .5) * dataTf;
                const double candle = mapping.mapping.timeToScreenX(time);
                bool curveMatches = false, footerMatches = false;
                for (int v = 0; v < cvd.vertexCount(); ++v) curveMatches |= std::abs(cv[v].x - candle) < .001;
                for (int v = 6; v < 6 + footer.columnCount() * 36; v += 36)
                    footerMatches |= std::abs(fv[v].x - candle) < .001;
                EXPECT_TRUE(curveMatches) << "tf=" << tf << " progress=" << progress << " x=" << candle;
                EXPECT_TRUE(footerMatches) << "tf=" << tf << " progress=" << progress << " x=" << candle;
            }
            EXPECT_GT(cvd.camera().revision, 0u);
            EXPECT_LE(cvd.camera().min, 1);
            EXPECT_GE(cvd.camera().max, 4);
        }
    }
}

namespace {
class PaneProvider final : public QObject, public ITimeAxisMappingProvider {
public:
    std::shared_ptr<PaneRenderSource> source = std::make_shared<PaneRenderSource>();
    std::shared_ptr<PaneRenderSource> paneRenderSource() const override { return source; }
    MappingFrameContext currentFrameContext() const override { return source->mapping; }
    TimeAxisMapping currentTimeAxisMapping() const override { return source->mapping.mapping; }
    QObject* viewNotifications() override { return this; }
};
class PaneTestItem : public ChartPaneItem {
public:
    using ChartPaneItem::updatePaintNode;
};
}
TEST(PaneFrames, ItemsReadAfterSyncAndSurviveRootWindowAndProviderReplacement) {
    int argc = 1;
    char name[] = "pane-lifecycle";
    char* argv[] = {name, nullptr};
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QGuiApplication app(argc, argv);
    QQuickWindow first, second;
    PaneTestItem item;
    auto provider = std::make_unique<PaneProvider>();
    provider->source->mapping = footprintFrame();
    auto& data = *provider->source->cvd;
    data.presentation().stripPx = 96; data.presentation().reset = chart::CvdReset::Visible;
    chart::CvdFeed::build(data.mailbox().back(), footprintSeries(), footprintFrame(), chart::CvdReset::Visible, SessionCalendar::Unit::Day);
    data.mailbox().post();
    item.setParentItem(first.contentItem()); item.setSize({280, 96}); item.setGutterWidth(80);
    item.setMappingProvider(provider.get());
    std::unique_ptr<QSGNode> root(item.updatePaintNode(nullptr, nullptr));
    ASSERT_TRUE(root);
    // Publication after this item's sync is still used by the same frame.
    provider->source->mapping.raster.leftF = 7.25;
    first.afterSynchronizing();
    ASSERT_EQ(root->firstChild()->type(), QSGNode::OpacityNodeType);
    auto* geometry = indicatorCurve(root->firstChild());
    const auto* vertices = geometry->vertexDataAsColoredPoint2D();
    EXPECT_NEAR(vertices[2].x, 42.75, .001); // end of the first 1s segment
    item.setParentItem(second.contentItem());
    std::unique_ptr<QSGNode> replacement(item.updatePaintNode(nullptr, nullptr));
    root.reset(); // destruction in the old window must not clear the new link
    second.afterSynchronizing();
    ASSERT_EQ(replacement->firstChild()->type(), QSGNode::OpacityNodeType);
    provider.reset();
    replacement.reset(item.updatePaintNode(replacement.release(), nullptr));
    EXPECT_EQ(replacement, nullptr);
    second.afterSynchronizing();
    item.setParentItem(nullptr);
}

TEST(CvdLayer, ActualPaneBoundsOwnThePlotAndResizeDoesNotReviseTheValueCamera) {
    chart::CvdLayer layer;
    layer.presentation().stripPx = 80; layer.presentation().reset = chart::CvdReset::Visible;
    chart::CvdFeed::build(layer.mailbox().back(), footprintSeries(), footprintFrame(), chart::CvdReset::Visible, SessionCalendar::Unit::Day);
    layer.mailbox().post();
    auto frame = paneFrame(footprintFrame(), {0, 0, 400, 120}, 72);
    layer.sync(frame);
    std::unique_ptr<QSGNode> root(layer.createContainer());
    ChartTextRenderer text; ChartTextAtlas atlas;
    chart::LayerNodeContext context{nullptr, root.get(), text, atlas, false};
    layer.updateNodes(frame, context);
    EXPECT_EQ(layer.strip(), frame.context.surfaceBounds);
    EXPECT_EQ(layer.gutter(), QRectF(400, 0, 72, 120));
    auto* geometry = static_cast<QSGGeometryNode*>(root->firstChild())->geometry();
    const auto* vertices = geometry->vertexDataAsColoredPoint2D();
    for (int i = 0; i < 6; ++i) EXPECT_LE(vertices[i].x, 400) << "background must leave gutter chrome visible";
    const auto camera = layer.camera();
    frame.context.surfaceBounds.setHeight(24);
    layer.sync(frame); layer.updateNodes(frame, context);
    EXPECT_EQ(layer.strip(), frame.context.surfaceBounds);
    EXPECT_EQ(layer.camera().revision, camera.revision);
}

TEST(PricePane, TimeTextIsSubmittedOnlyByTheTimeAxisPane) {
    ChartTextAtlas atlas;
    ChartTextAtlas::BuildParams params;
    params.fontPath = testpaths::qsource("resources/fonts/RobotoMono/RobotoMono-Regular.ttf");
    params.fontPx = 48; params.charset = " 123";
    ASSERT_TRUE(atlas.build(params));
    auto time = std::make_shared<TimeAxisText>();
    CvdPriceTicks ticks;
    AxisTextService axes(atlas, nullptr, time);
    axes.setTimeAxisSource(&ticks);
    ChartTextRenderer priceText, timeText;
    std::unique_ptr<QSGNode> priceRoot(priceText.createRoot()), timeRoot(timeText.createRoot());
    priceText.beginFrame(priceRoot.get(), nullptr, atlas);
    axes.submitAxisText(priceText, atlas, 400, 300);
    EXPECT_EQ(priceText.submittedGlyphs(), 0);
    timeText.beginFrame(timeRoot.get(), nullptr, atlas);
    time->submit(timeText, atlas, {0, 0, 400, 24});
    EXPECT_EQ(timeText.submittedGlyphs(), 3);
    for (const auto& glyph : time->glyphs) {
        EXPECT_GE(glyph.rect.top(), 0);
        EXPECT_LE(glyph.rect.bottom(), 24);
    }
}

TEST(PaneFrames, IdleSyncReusesAllPaneTextAndGeometryUntilAnInputChanges) {
    int argc = 1; char name[] = "pane-idle"; char* argv[] = {name, nullptr};
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QGuiApplication app(argc, argv);
    QQuickWindow window;
    PaneProvider provider;
    provider.source->mapping = footprintFrame();
    auto& data = *provider.source->cvd;
    data.presentation().stripPx = 96; data.presentation().flowFooter = true;
    data.presentation().reset = chart::CvdReset::Visible;
    chart::CvdFeed::build(data.mailbox().back(), footprintSeries(), footprintFrame(), chart::CvdReset::Visible, SessionCalendar::Unit::Day);
    data.mailbox().post();
    ChartTextAtlas::BuildParams params;
    params.fontPath = testpaths::qsource("resources/fonts/RobotoMono/RobotoMono-Regular.ttf");
    params.fontPx = 48; params.charset = " 0123456789.+-kMBDELTACUMVOLviewsincetr";
    ASSERT_TRUE(provider.source->atlas.build(params));
    const std::vector<TimeAxisText::Tick> ticks{{100, "123"}};
    provider.source->timeText->publish(ticks, .25f);
    for (auto kind : {ChartPaneItem::Cvd, ChartPaneItem::Footer, ChartPaneItem::TimeAxis}) {
        PaneTestItem item;
        item.setParentItem(window.contentItem()); item.setKind(kind);
        item.setSize({400, kind == ChartPaneItem::TimeAxis ? 24. : 96.});
        item.setMappingProvider(&provider);
        std::unique_ptr<QSGNode> root(item.updatePaintNode(nullptr, nullptr));
        window.afterSynchronizing();
        const auto count = chart_panes::drawCount(root.get());
        ASSERT_EQ(count, 1u);
        for (int i = 0; i < 10; ++i) {
            provider.source->timeText->publish(ticks, .25f); // unchanged publication stays idle
            window.afterSynchronizing();
        }
        EXPECT_EQ(chart_panes::drawCount(root.get()), count);
        provider.source->mapping.raster.leftF += .25;
        window.afterSynchronizing();
        EXPECT_EQ(chart_panes::drawCount(root.get()), count + 1);
        item.setHeight(item.height() + 1);
        root.reset(item.updatePaintNode(root.release(), nullptr)); window.afterSynchronizing();
        EXPECT_EQ(chart_panes::drawCount(root.get()), count + 2);
        if (kind == ChartPaneItem::TimeAxis) {
            provider.source->timeText->publish(ticks, .30f);
        } else {
            chart::CvdFeed::build(data.mailbox().back(), footprintSeries(), footprintFrame(), chart::CvdReset::Visible, SessionCalendar::Unit::Day);
            data.mailbox().post();
        }
        window.afterSynchronizing();
        EXPECT_EQ(chart_panes::drawCount(root.get()), count + 3);
        window.afterSynchronizing();
        EXPECT_EQ(chart_panes::drawCount(root.get()), count + 3);
        item.setParentItem(nullptr);
    }
}

TEST(PaneFrames, CvdCoverageIsReadOnHoverFromTheShownPublication) {
    int argc = 1;
    char name[] = "pane-coverage";
    char* argv[] = {name, nullptr};
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QGuiApplication app(argc, argv);
    QQuickWindow window;
    PaneProvider provider;
    provider.source->mapping = footprintFrame();
    PaneTestItem item;
    item.setParentItem(window.contentItem());
    item.setKind(ChartPaneItem::Cvd);
    item.setMappingProvider(&provider);
    EXPECT_EQ(item.coverageDetail(), "") << "nothing published";
    auto& cvd = *provider.source->cvd;
    const auto publish = [&](const char* label, bool data) {
        auto& next = cvd.mailbox().back();
        std::strcpy(next.label.data(), label);
        next.reset = chart::CvdReset::Day;
        next.series.clear();
        if (data) next.series.push(0, 1, 0, true);
        cvd.mailbox().post();
    };
    publish("CVD day since 2026-09-30 20:00 loaded", true);
    EXPECT_TRUE(item.coverageDetail().startsWith("CVD day since 2026-09-30 20:00 loaded\n")) << "when, and that it is partial";
    EXPECT_TRUE(item.coverageDetail().contains("Partial"));
    publish("CVD since day start", true);
    EXPECT_EQ(item.coverageDetail(), "CVD since day start");
    cvd.presentation().reset = chart::CvdReset::Week;
    EXPECT_EQ(item.coverageDetail(), "") << "the shown total still has the other rule";
    cvd.presentation().reset = chart::CvdReset::Day;
    publish("CVD since day start", false);
    EXPECT_EQ(item.coverageDetail(), "") << "another symbol's start never stays";
    item.setKind(ChartPaneItem::Footer);
    EXPECT_EQ(item.coverageDetail(), "");
    item.setParentItem(nullptr);
}

// ---------------------------------------------------------------- crosshair
namespace {
// Rest camera, dpr 1, 100 x 80 px: tick 1 at 2 px per row (price = (200 - y) / 2), 1 s
// columns of 10 px from 1.7e12 ms (time = 1.7e12 + 100 x).
chart::ChartFrame crosshairFrame() {
    auto frame = priceLineFrame(0);
    frame.context.raster.leftF = 1.7e12 / 1000 * 10;
    frame.context.itemBounds = QRectF(0, 0, 100, 80);
    return frame;
}
const ChartTextAtlas& crosshairAtlas() {
    static ChartTextAtlas atlas = [] {
        ChartTextAtlas out;
        ChartTextAtlas::BuildParams params;
        params.fontPath = testpaths::qsource("resources/fonts/RobotoMono/RobotoMono-Regular.ttf");
        params.fontPx = 48; params.charset = " 0123456789.,:-";
        out.build(params);
        return out;
    }();
    return atlas;
}
struct CrosshairHarness {
    PaneRenderSource panes;
    chart::CrosshairLayer layer{panes};
    std::unique_ptr<QSGNode> root{layer.createContainer()};
    ChartTextRenderer text;
    CrosshairHarness() { panes.timeText->publish(std::vector<TimeAxisText::Tick>{}, 0.25f); }
    void draw(const chart::ChartFrame& frame) {
        layer.sync(frame);
        chart::LayerNodeContext context{nullptr, root.get(), text, crosshairAtlas(), crosshairAtlas().isBuilt()};
        layer.updateNodes(frame, context);
    }
    double gate() const { return static_cast<QSGOpacityNode*>(root->firstChild())->opacity(); }
    const QSGGeometry& mesh() const { return *layer.mesh()->geometry(); }
    QString price() const { return layer.priceBadge().text(); }
};
// The bounds of quad `i` of a vertex-colour mesh.
QRectF quadRect(const QSGGeometry& g, int i) {
    const auto* v = g.vertexDataAsColoredPoint2D() + 6 * i;
    float x0 = v[0].x, x1 = v[0].x, y0 = v[0].y, y1 = v[0].y;
    for (int k = 1; k < 6; ++k) {
        x0 = std::min(x0, v[k].x); x1 = std::max(x1, v[k].x);
        y0 = std::min(y0, v[k].y); y1 = std::max(y1, v[k].y);
    }
    return QRectF(QPointF(x0, y0), QPointF(x1, y1));
}
// One offscreen application per test, as the pane tests above make theirs.
struct CrosshairApp {
    int argc = 1;
    char name[10] = "crosshair";
    char* argv[2] = {name, nullptr};
    bool offscreen = (qputenv("QT_QPA_PLATFORM", "offscreen"), true);
    QGuiApplication app{argc, argv};
};
} // namespace

TEST(CrosshairLayer, DashedGuidesAndThePriceBadgeSitOnThePointersPixelInTheDrawnCamera) {
    CrosshairApp app;
    ASSERT_TRUE(crosshairAtlas().isBuilt());
    CrosshairHarness h;
    ASSERT_TRUE(h.layer.enabled()) << "on by default";
    h.layer.setPointer({true, 30.5, 41.2});
    h.draw(crosshairFrame());
    ASSERT_TRUE(h.layer.drawn().shown);
    EXPECT_DOUBLE_EQ(h.gate(), 1);
    // 4 px dashes every 7 px from the plot's corner: 15 across 100 px, 12 down 80 px.
    ASSERT_EQ(h.mesh().vertexCount(), (15 + 12) * 6);
    EXPECT_EQ(quadRect(h.mesh(), 0), QRectF(0, 41, 4, 1)) << "the row the pointer is on, one device px";
    EXPECT_EQ(quadRect(h.mesh(), 14), QRectF(98, 41, 2, 1)) << "the last dash ends at the plot's right edge";
    EXPECT_EQ(quadRect(h.mesh(), 15), QRectF(30, 0, 1, 4)) << "the column the pointer is on";
    EXPECT_EQ(quadRect(h.mesh(), 26), QRectF(30, 77, 1, 3)) << "and ends at the price plot's bottom";
    const auto* v = h.mesh().vertexDataAsColoredPoint2D();
    EXPECT_EQ(v[0].a, 153) << "subtle: 60% of the dim text role";
    EXPECT_EQ(v[0].r, uchar(theme::text3().red() * 0.6)) << "premultiplied";
    // The price where the pointer is (not the row's): (200 - 41.2) / 2 = 79.4 at tick 1.
    EXPECT_EQ(h.price(), "79");
    const QRectF pill = h.layer.priceBadge().pill();
    EXPECT_DOUBLE_EQ(pill.left(), 101) << "in the price axis column, right of the plot";
    EXPECT_NEAR(pill.center().y(), 41.5, 0.5) << "centred on the horizontal guide";
    // The time goes to the time-axis pane, centred on the vertical guide.
    const auto& time = h.panes.crosshairTime;
    EXPECT_TRUE(time.shown);
    EXPECT_DOUBLE_EQ(time.x, 30.5);
    EXPECT_DOUBLE_EQ(time.timeMs, 1.7e12 + 3050);
    EXPECT_EQ(time.timeframeMs, 1000);
}

TEST(CrosshairLayer, PriceBadgeSharesTheRightEdgeAcrossDigitCounts) {
    CrosshairApp app;
    CrosshairHarness h;
    h.panes.timeText->setPriceColumn(75);
    for (double y : {9.2, 41.2, 63.2}) {
        h.layer.setPointer({true, 30.5, y});
        h.draw(crosshairFrame());
        const QRectF pill = h.layer.priceBadge().pill();
        EXPECT_FALSE(pill.isEmpty());
        EXPECT_NEAR(pill.right(), 174, 0.5);
    }
}

// The lower panes learn whether their bucket under the guide has begun on the frame's clock.
TEST(CrosshairLayer, ThePaneBucketIsAheadOnlyOnceItsStartIsPastTheFramesClock) {
    CrosshairApp app;
    CrosshairHarness h;
    h.layer.setPointer({true, 30.5, 41.2}); // 3050 after the camera's left edge, in the bucket at 3000
    auto frame = crosshairFrame();
    const auto ahead = [&](int64_t now) {
        frame.context.presentationTimeMs = now;
        h.draw(frame);
        EXPECT_TRUE(h.panes.crosshairTime.shown);
        return h.panes.crosshairTime.ahead;
    };
    constexpr int64_t left = 1'700'000'000'000;
    EXPECT_TRUE(ahead(left + 2999));
    EXPECT_FALSE(ahead(left + 3000)) << "begun: a missing bucket is a gap, though the guide is later";
    EXPECT_FALSE(ahead(left + 9000));
    EXPECT_FALSE(ahead(0)) << "no clock proves nothing";
    frame.context.time.activeTimeframeMs = 100; // the panes still count whole seconds
    EXPECT_FALSE(ahead(left + 3001));
    EXPECT_TRUE(ahead(left + 2950));

    // The chart's own candle at 3050 starts at 3000, and at 3750 at 3700.
    const auto candleAhead = [&](int64_t now) { ahead(now); return h.panes.crosshairTime.candleAhead; };
    EXPECT_TRUE(candleAhead(left + 2999));
    EXPECT_FALSE(candleAhead(left + 3000));
    h.layer.setPointer({true, 37.5, 41.2});
    EXPECT_TRUE(candleAhead(left + 3699));
    EXPECT_FALSE(h.panes.crosshairTime.ahead) << "its flow bucket began at 3000";
    EXPECT_FALSE(candleAhead(left + 3700));
    EXPECT_FALSE(candleAhead(0)) << "no clock";
    frame.context.time.activeTimeframeMs = 0;
    EXPECT_FALSE(candleAhead(left + 3600)) << "no interval";
}

// A 100 ms chart: RSI follows its candles while flow and CVD count whole seconds. From the real
// crosshair, a candle that has not begun is quiet in RSI inside a second that is already due in CVD.
TEST_F(EmptyFlowPane, ASubsecondFutureIsQuietInRsiWhileTheCurrentCvdSecondIsStillDue) {
    constexpr int64_t origin = 1'700'000'000'000;
    auto frame = crosshairFrame();
    frame.context.time.activeTimeframeMs = 100;
    frame.context.raster.tfMs = 100;
    frame.context.raster.leftF = double(origin) / 100 * 10;
    frame.context.raster.drawnStartMs = origin;
    frame.context.raster.drawnEndMs = origin + 1000;
    CrosshairHarness cursor;
    auto state = std::make_shared<chart::RsiState>();
    chart::RsiLayer rsi(state);
    auto samples = std::make_shared<std::vector<chart::RsiSample>>();
    samples->push_back({origin, 52});
    samples->push_back({origin + 100, 70});
    state->publish({samples, 100});
    chart::CvdLayer cvd;
    cvd.presentation().stripPx = 130;
    auto pane = frame;
    pane.context.surfaceBounds = {0, 0, 400, 130};
    pane.context.itemBounds = {0, 0, 328, 130};
    pane.context.rightGutterPx = 72;
    cvd.sync(pane);
    std::unique_ptr<QSGNode> rsiRoot(rsi.createContainer()), cvdRoot(cvd.createContainer());
    const auto draw = [&](auto& layer, QSGNode& root) {
        chart::LayerNodeContext context{nullptr, &root, text, atlas, true};
        layer.setInteraction(cursor.panes.crosshairTime, nullptr);
        layer.sync(pane);
        text.beginFrame(&root, nullptr, atlas);
        layer.updateNodes(pane, context);
        layer.submitLabels(pane, context);
        text.endFrame();
        return std::string(layer.readout());
    };
    const auto at = [&](double x, int64_t now) { // x: 10 px per candle
        cursor.layer.setPointer({true, x, 41.2});
        frame.context.presentationTimeMs = pane.context.presentationTimeMs = origin + now;
        cursor.draw(frame);
        EXPECT_TRUE(cursor.panes.crosshairTime.shown);
        return std::pair{draw(rsi, *rsiRoot), draw(cvd, *cvdRoot)};
    };
    const auto missing = [](const std::string& text) { return text.ends_with(" no data"); };

    auto [rsiText, cvdText] = at(75, 200); // the candle at .700
    EXPECT_EQ(rsiText, "");
    EXPECT_GT(rsi.labelGlyphs().size(), 0u) << "the study's name stays";
    EXPECT_TRUE(missing(cvdText)) << cvdText;
    std::tie(rsiText, cvdText) = at(75, 700);
    EXPECT_TRUE(missing(rsiText)) << "due from its first millisecond: " << rsiText;
    EXPECT_TRUE(missing(cvdText)) << cvdText;
    std::tie(rsiText, cvdText) = at(35, 800);
    EXPECT_TRUE(missing(rsiText)) << "an older gap: " << rsiText;
    std::tie(rsiText, cvdText) = at(15, 800);
    EXPECT_TRUE(rsiText.ends_with(" 70.0")) << "a value: " << rsiText;
    std::tie(rsiText, cvdText) = at(75, -1); // the whole second is ahead
    EXPECT_EQ(rsiText, "");
    EXPECT_EQ(cvdText, "");
}

// Tick candles: positions count executions, so the time comes from the candle under the
// pointer, and there is none beyond the candles.
TEST(CrosshairLayer, OnTheExecutionAxisTheTimeIsTheCandlesFirstExecution) {
    CrosshairApp app;
    CrosshairHarness h;
    h.layer.setPointer({true, 30.5, 41.2}); // 3050 after the camera's left edge
    auto& clock = h.layer.executions();
    clock = {true, 2000, {{int64_t(1.7e12) + 2000, 1'797'552'000'123}}};
    auto& zone = h.layer.zone();
    zone.reset(1'797'000'000'000, 1'798'000'000'000);
    zone.add(1'797'000'000'000, -18'000);
    auto frame = crosshairFrame();
    frame.context.raster.tick = 0.1234567;
    frame.context.raster.tickSupplied = false;
    h.draw(frame);
    const auto& time = h.panes.crosshairTime;
    ASSERT_TRUE(time.shown);
    EXPECT_DOUBLE_EQ(time.timeMs, 1'797'552'000'123.0);
    EXPECT_EQ(time.timeframeMs, 1) << "to the millisecond";
    EXPECT_EQ(time.offsetSeconds, -18'000) << "looked up at the exchange time, not at the position";
    EXPECT_LE(h.price().size() - h.price().indexOf('.'), 2) << h.price().toStdString();
    clock.candles.front().start -= 2000; // the pointer is now past the newest candle
    h.draw(frame);
    EXPECT_TRUE(h.layer.drawn().shown) << "the guides and the price stay";
    EXPECT_FALSE(time.shown);
}

TEST(CrosshairLayer, AStillPointerReadsTheMovingCameraAndMovesTouchOnlyVertices) {
    CrosshairApp app;
    CrosshairHarness h;
    h.layer.setPointer({true, 30.5, 41.2});
    auto frame = crosshairFrame();
    h.draw(frame);
    ASSERT_EQ(h.layer.meshBuilds(), 1u);
    const auto writes = h.layer.vertexWrites();
    frame.context.raster.topF += 20; // a price glide under the still pointer: +$10
    frame.context.raster.leftF += 5; // and a half-column time pan
    h.draw(frame);
    EXPECT_EQ(h.price(), "89") << "the drawn camera's price, not the last pointer event's";
    EXPECT_DOUBLE_EQ(h.panes.crosshairTime.timeMs, 1.7e12 + 3550);
    EXPECT_EQ(h.layer.vertexWrites(), writes) << "the guides stay on the pointer: nothing rewritten";
    const auto capacity = h.layer.priceBadge().capacityBytes();
    for (int i = 0; i < 20; ++i) {
        h.layer.setPointer({true, 10.0 + i, 5.0 + i * 3});
        h.draw(frame);
    }
    EXPECT_EQ(h.layer.meshBuilds(), 1u) << "moves rewrite vertices, never rebuild the mesh";
    EXPECT_EQ(h.layer.vertexWrites(), writes + 20);
    EXPECT_EQ(h.layer.priceBadge().capacityBytes(), capacity) << "a moving readout allocates nothing";
    EXPECT_EQ(quadRect(h.mesh(), 0).top(), 62);
    frame.context.raster.widthDev = 140; // the plot resized
    h.draw(frame);
    EXPECT_EQ(h.layer.meshBuilds(), 2u);
    EXPECT_EQ(h.mesh().vertexCount(), (20 + 12) * 6);
}

TEST(CrosshairLayer, LeavingDisablingOrLosingTheCameraLeavesNoStaleGuide) {
    CrosshairApp app;
    CrosshairHarness h;
    const auto shown = [&] {
        h.layer.setPointer({true, 50, 40});
        h.draw(crosshairFrame());
        return h.layer.drawn().shown && h.gate() == 1 && h.layer.priceBadge().shown() && h.panes.crosshairTime.shown;
    };
    const auto hidden = [&] {
        return !h.layer.drawn().shown && h.gate() == 0 && !h.layer.priceBadge().shown() && !h.panes.crosshairTime.shown;
    };
    ASSERT_TRUE(shown());
    h.layer.setPointer({});
    h.draw(crosshairFrame());
    EXPECT_TRUE(hidden()) << "the pointer left";
    ASSERT_TRUE(shown());
    h.layer.setEnabled(false);
    h.draw(crosshairFrame());
    EXPECT_TRUE(hidden()) << "the arrow mode";
    h.layer.setEnabled(true);
    ASSERT_TRUE(shown());
    auto lost = crosshairFrame();
    lost.context.raster.valid = false;
    h.draw(lost);
    EXPECT_TRUE(hidden()) << "no drawn camera";
    ASSERT_TRUE(shown());
    auto shorter = crosshairFrame();
    shorter.context.raster.heightDev = 30; // the CVD strip grew: y 40 is no longer the price plot
    h.draw(shorter);
    EXPECT_TRUE(hidden());
}

TEST(CrosshairLayer, ThePriceBadgeStaysWhollyInsideThePlotsHeightAtTheEdgesAndDpr) {
    CrosshairApp app;
    CrosshairHarness h;
    for (const double y : {0.0, 0.4, 79.9}) {
        SCOPED_TRACE(y);
        h.layer.setPointer({true, 50, y});
        h.draw(crosshairFrame());
        const QRectF pill = h.layer.priceBadge().pill();
        ASSERT_TRUE(h.layer.priceBadge().shown());
        EXPECT_GE(pill.top(), 0);
        EXPECT_LE(pill.bottom(), 80);
    }
    auto hiDpi = crosshairFrame(); // the same 100 x 80 logical plot at 2x
    auto& cam = hiDpi.context.raster;
    cam.dpr = 2; cam.widthDev = 200; cam.heightDev = 160; cam.rowPxF = 4; cam.colPxF = 20; cam.topF = 400;
    cam.leftF = 1.7e12 / 1000 * 20;
    h.layer.setPointer({true, 30.5, 41.2});
    h.draw(hiDpi);
    EXPECT_EQ(h.layer.drawn().xDev, 61);
    EXPECT_EQ(h.layer.drawn().yDev, 82);
    EXPECT_EQ(quadRect(h.mesh(), 0), QRectF(0, 41, 4, 0.5)) << "one device pixel at 2x";
    EXPECT_EQ(h.price(), "79") << "the same price as at 1x";
    EXPECT_DOUBLE_EQ(h.panes.crosshairTime.x, 30.75) << "the device column's centre";
    const QRectF pill = h.layer.priceBadge().pill();
    EXPECT_DOUBLE_EQ(pill.top() * 2, std::round(pill.top() * 2)) << "on device pixels";
}

TEST(CrosshairLayer, ThePriceBadgeShowsTheSymbolsDisplayUnit) {
    CrosshairApp app;
    CrosshairHarness h;
    auto frame = crosshairFrame();
    auto& cam = frame.context.raster;
    cam.tick = 1e-8; cam.topF = 0.00000600 / 1e-8 * 2; // PEPE: $0.000006 at the top, 1e-8 rows of 2 px
    h.layer.setFormat({sentinel::PriceDisplayUnit{6}});
    h.layer.setPointer({true, 50, 40.2});
    h.draw(frame);
    EXPECT_EQ(h.price(), "5.80") << "x1M, the row's decimals, as the price axis shows it";
}

TEST(PaneFrames, TheTimeAxisDrawsTheCrosshairTimeCentredOnTheGuideAndHidesIt) {
    CrosshairApp app;
    QQuickWindow window;
    PaneProvider provider;
    provider.source->mapping = footprintFrame();
    ChartTextAtlas::BuildParams params;
    params.fontPath = testpaths::qsource("resources/fonts/RobotoMono/RobotoMono-Regular.ttf");
    params.fontPx = 48; params.charset = " 0123456789.,:-";
    ASSERT_TRUE(provider.source->atlas.build(params));
    provider.source->timeText->publish(std::vector<TimeAxisText::Tick>{}, .25f);
    PaneTestItem item;
    item.setParentItem(window.contentItem()); item.setKind(ChartPaneItem::TimeAxis);
    item.setSize({400, 24});
    item.setMappingProvider(&provider);
    std::unique_ptr<QSGNode> root(item.updatePaintNode(nullptr, nullptr));
    window.afterSynchronizing();
    const auto pill = [&] { // the badge's subtree is the root's last child; its first, the pill
        return quadRect(*static_cast<QSGGeometryNode*>(root->lastChild()->firstChild())->geometry(), 0);
    };
    EXPECT_TRUE(pill().isNull()) << "no pointer: no badge";
    const auto draws = chart_panes::drawCount(root.get());
    provider.source->crosshairTime = {true, 200, 1766068325987.0, 60000, 0};
    window.afterSynchronizing();
    EXPECT_EQ(chart_panes::drawCount(root.get()), draws + 1) << "a pointer move redraws the axis";
    EXPECT_NEAR(pill().center().x(), 200, 0.5);
    EXPECT_GT(pill().width(), 40) << "the measured text: 2025-12-18 14:32";
    EXPECT_GE(pill().top(), 0);
    EXPECT_LE(pill().bottom(), 24);
    provider.source->crosshairTime.x = 399; // at the right edge: kept inside the plot
    window.afterSynchronizing();
    EXPECT_LE(pill().right(), 400);
    provider.source->crosshairTime.x = 1;
    window.afterSynchronizing();
    EXPECT_GE(pill().left(), 0);
    provider.source->crosshairTime = {};
    window.afterSynchronizing();
    EXPECT_TRUE(pill().isNull()) << "the pointer left: no stale badge";
    item.setParentItem(nullptr);
}

namespace {
struct CrosshairPorts final : chart::IChartEnvironment, chart::ITickOracle, chart::IHeatmapViewSink {
    bool attached() const override { return false; }
    chart::SurfaceFacts surface() const override { return {}; }
    double drawnTick() const override { return 0; }
    double priceScale() const override { return 0; }
    bool priceScaleCurrent() const override { return false; }
    chart::SpanLimits limits() const override { return {}; }
    int64_t liveAnchorMs() const override { return 0; }
    int64_t liveOpenEndMs() const override { return 0; }
    int64_t oldestAvailableMs() const override { return 0; }
    double recentMidPrice() const override { return 0; }
    std::optional<heatmap::gpu::ViewWindow> restView() const override { return std::nullopt; }
    int64_t predictTickUnits(const heatmap::gpu::ViewWindow&) const override { return 0; }
    void setView(const heatmap::gpu::ViewWindow&, bool) override {}
};
// The chart item's input as UGR wires it: the router over a plain item and the layers.
struct CrosshairInput {
    QQuickWindow window;
    QQuickItem item;
    CrosshairPorts ports;
    chart::PublishedFrame published;
    chart::ChartViewController view{ports, ports, ports, published};
    chart::ChartLayers layers;
    chart::ChartLookSettings look{layers};
    CrosshairInput() {
        item.setParentItem(window.contentItem());
        item.setSize({400, 300});
        item.setAcceptHoverEvents(false); // as UGR sets it before init
        layers.input = std::make_unique<chart::ChartInputRouter>(item, view, layers.drawings.mailbox, layers.crosshair);
    }
    bool hover(QEvent::Type type, QPointF at) {
        QHoverEvent event(type, at, at, QPointF(-1, -1));
        event.ignore();
        return layers.input->route(&event) && event.isAccepted();
    }
    void mouse(QEvent::Type type, QPointF at, Qt::MouseButtons buttons) {
        QMouseEvent event(type, at, at, type == QEvent::MouseMove ? Qt::NoButton : Qt::LeftButton, buttons, Qt::NoModifier);
        if (type == QEvent::MouseButtonPress) layers.input->mousePress(&event);
        else if (type == QEvent::MouseMove) layers.input->mouseMove(&event);
        else layers.input->mouseRelease(&event);
    }
    const chart::crosshair::Pointer& pointer() const { return layers.crosshair.pointer(); }
    void setMode(bool crosshair) {
        heatmap::HeatmapChartSettings settings;
        settings.crosshair = crosshair;
        look.setCrosshair(settings);
    }
};
} // namespace

TEST(DrawingInput, HiddenHoldAndSlowDragBecomeAPanEvenAfterTheSketchThreshold) {
    CrosshairApp app;
    CrosshairInput in;
    auto& router=*in.layers.input;
    router.select("BTC-USD");
    router.editor.invoke("visibility");
    const auto send=[&](QEvent::Type type,QPointF at,quint64 stamp) {
        QMouseEvent event(type,at,at,type==QEvent::MouseMove ? Qt::NoButton : Qt::LeftButton,
                          Qt::LeftButton,Qt::NoModifier);
        event.setTimestamp(stamp);
        if (type==QEvent::MouseButtonPress) router.mousePress(&event);
        else router.mouseMove(&event);
    };
    send(QEvent::MouseButtonPress,{100,80},1000);
    send(QEvent::MouseMove,{102,80},1400);
    EXPECT_FALSE(in.view.viewPtr()->isDragging());
    send(QEvent::MouseMove,{108,80},1600);
    EXPECT_TRUE(in.view.viewPtr()->isDragging());
    in.mouse(QEvent::MouseButtonRelease,{108,80},Qt::NoButton);
    EXPECT_FALSE(in.view.viewPtr()->isDragging());
    EXPECT_TRUE(in.layers.drawings.mailbox.preview.empty());
    EXPECT_FALSE(in.layers.drawings.mailbox.draft);
}

TEST(DrawingInput, VerticalRangeOnAnExactOpenCountsThatCandleAndItsVolume) {
    CrosshairApp app;
    CandleSeriesBuffer buffer;
    chart::CandleBufferSource source;
    source.setBuffer(&buffer);
    CrosshairInput in;
    auto& router = *in.layers.input;
    auto& box = in.layers.drawings.mailbox;
    const QString symbol = QStringLiteral("BTC-USD");
    constexpr int64_t open = 1'700'000'040'000, tf = 60'000;
    buffer.applyHistory(symbol, tf, {{open - tf, open, 100, 101, 99, 100, 9, true},
                                     {open, open + tf, 100, 101, 99, 100, 2.5, true},
                                     {open + tf, open + 2 * tf, 100, 101, 99, 100, 7, true}});
    in.view.session().setSymbol(symbol);
    in.view.session().timeframeMs = tf;
    in.view.setCandleSource(&source);
    router.select(symbol);
    ASSERT_TRUE(router.editor.setProperty("candleSymbol", symbol));
    auto& map = box.camera;
    map.valid = true;
    map.drawRect = {0, 0, 400, 300};
    map.srcRect = {0, 0, 40, 30};
    map.tickSize = 2;
    map.appendMs = tf;
    map.dataStartMs = open - 10 * tf;
    map.dataMaxPrice = 130;
    const QPointF from(100, 150), to(100, 144);
    ASSERT_EQ(map.screenXToTime(from.x()), open);
    QMouseEvent press(QEvent::MouseButtonPress, from, from, Qt::LeftButton, Qt::LeftButton, Qt::ShiftModifier);
    router.mousePress(&press);
    ASSERT_TRUE(box.ruler);
    QMouseEvent release(QEvent::MouseButtonRelease, to, to, Qt::LeftButton, Qt::NoButton, Qt::ShiftModifier);
    router.mouseRelease(&release);
    ASSERT_EQ(box.active->size(), 1u);
    const auto& range = box.active->front();
    EXPECT_EQ(range.a.x(), open);
    EXPECT_EQ(range.z.x(), open);
    ASSERT_TRUE(box.ranges.contains(range.id));
    const auto& stats = box.ranges.at(range.id);
    EXPECT_EQ(stats.bars, chart::RangeStats::Bars::Complete);
    EXPECT_EQ(stats.fromMs, open);
    EXPECT_EQ(stats.toMs, open + tf);
    EXPECT_EQ(stats.traded, 1);
    EXPECT_DOUBLE_EQ(stats.volume, 2.5);
    EXPECT_DOUBLE_EQ(stats.elapsedMs, 0);
    EXPECT_FALSE(stats.ticks) << "the chart's price row is not an exchange tick";
}

TEST(DrawingInput, ShiftDragPreviewsThenPlacesOneRangeOnReleaseAndFocusLossCancels) {
    CrosshairApp app;
    CrosshairInput in;
    auto& router=*in.layers.input;
    auto& box=in.layers.drawings.mailbox;
    router.select("BTC-USD");
    auto& map=box.camera;
    map.valid=true;
    map.drawRect={0,0,400,300};
    map.srcRect={0,0,40,30};
    map.tickSize=2;
    map.appendMs=60000;
    map.dataStartMs=1.7e12;
    map.dataMaxPrice=100000;
    const auto send=[&](QEvent::Type type,QPointF at,Qt::KeyboardModifiers mods=Qt::ShiftModifier) {
        QMouseEvent event(type,at,at,type==QEvent::MouseMove ? Qt::NoButton : Qt::LeftButton,
                          type==QEvent::MouseButtonRelease ? Qt::NoButton : Qt::LeftButton,mods);
        if (type==QEvent::MouseButtonPress) router.mousePress(&event);
        else if (type==QEvent::MouseMove) router.mouseMove(&event);
        else router.mouseRelease(&event);
    };
    const QPointF from(100,200), to(260,80);
    send(QEvent::MouseButtonPress,from);
    send(QEvent::MouseMove,to);
    ASSERT_TRUE(box.ruler);
    EXPECT_TRUE(box.active->empty());
    EXPECT_FALSE(in.view.viewPtr()->isDragging());
    send(QEvent::MouseButtonRelease,to);
    EXPECT_FALSE(box.ruler);
    ASSERT_EQ(box.active->size(),1u) << "release must keep the measured range as a drawing";
    const auto placed=box.active->front();
    EXPECT_EQ(placed.a,chart::drawingWorld(map,from));
    EXPECT_EQ(placed.z,chart::drawingWorld(map,to));
    EXPECT_FALSE(box.draft);
    EXPECT_EQ(box.book->cursor,1u);
    send(QEvent::MouseButtonPress,from);
    send(QEvent::MouseMove,to);
    QEvent lost(QEvent::FocusOut);
    router.route(&lost);
    EXPECT_FALSE(box.ruler);
    send(QEvent::MouseButtonRelease,to);
    EXPECT_EQ(box.active->size(),1u);
    send(QEvent::MouseButtonPress,from);
    send(QEvent::MouseButtonRelease,from+QPointF(2,1)); // A Shift click is not a range.
    EXPECT_EQ(box.active->size(),1u);
    router.editor.invoke("visibility"); // Hidden: measure only.
    send(QEvent::MouseButtonPress,from);
    send(QEvent::MouseMove,to);
    EXPECT_TRUE(box.ruler);
    send(QEvent::MouseButtonRelease,to);
    EXPECT_FALSE(box.ruler);
    EXPECT_EQ(box.active->size(),1u);
    router.editor.invoke("visibility");
    ASSERT_TRUE(box.undo());
    EXPECT_TRUE(box.active->empty());
    ASSERT_TRUE(box.redo());
    EXPECT_EQ(box.active->front(),placed);
}

TEST(DrawingInput, ZoomKeepsLevelArmedUntilFocusLossOrSymbolChange) {
    CrosshairApp app;
    CrosshairInput in;
    auto& router=*in.layers.input;
    router.select("BTC-USD");
    in.view.viewPtr()->setViewport(1766068325000,1766068925000,1,2);
    router.editor.invoke("level");
    QWheelEvent wheel({80,60},{80,60},{0,30},{0,120},{},{},Qt::NoScrollPhase,false);
    router.wheel(&wheel);
    EXPECT_TRUE(router.editor.levelArmed());
    if (!router.editor.levelArmed()) router.editor.invoke("level");
    for (const auto kind:{Qt::BeginNativeGesture,Qt::ZoomNativeGesture,Qt::EndNativeGesture}) {
        QNativeGestureEvent gesture(kind,QPointingDevice::primaryPointingDevice(),2,
                                    {80,60},{80,60},{80,60},kind==Qt::ZoomNativeGesture ? .2 : 0.,{});
        router.route(&gesture);
    }
    EXPECT_TRUE(router.editor.levelArmed());
    QEvent lost(QEvent::FocusOut);
    router.route(&lost);
    EXPECT_FALSE(router.editor.levelArmed());
    router.editor.invoke("level");
    router.select("ETH-USD");
    EXPECT_FALSE(router.editor.levelArmed());
    EXPECT_TRUE(in.layers.drawings.mailbox.active->empty());
}

namespace {
// The router over separate candles: a column is 10 px, $1 is 5 px and $130 is the top edge.
// Candle i spans 100 + 10i to 110 + 10i px. Minute 2 has no candle and minute 4 no trades.
struct MagnetInput : CrosshairInput {
    static constexpr int64_t kOpen = 1'700'000'040'000;
    int64_t tf = 60'000;
    QString symbol = QStringLiteral("BTC-USD");
    CandleSeriesBuffer buffer;
    chart::CandleBufferSource source;
    chart::ChartInputRouter& router = *layers.input;
    chart::DrawingEditor& editor = router.editor;
    chart::DrawingMailbox& box = layers.drawings.mailbox;
    int64_t seq = 0;

    MagnetInput() {
        source.setBuffer(&buffer);
        view.setCandleSource(&source);
        buffer.applyHistory(symbol, tf, {bar(0, 100.123456789, 108.7654321, 95.25, 102.5), bar(1, 102.5, 112.3, 101.7, 110.9),
                                         bar(3, 104, 118.125, 103.3, 116.6), bar(4, 116.6, 116.6, 116.6, 116.6, 0),
                                         bar(5, 106, 109.4, 98.2, 99.1)});
        show(symbol, tf, kOpen);
    }
    ~MagnetInput() { view.setCandleSource(nullptr); }
    chart::CandleBar bar(int i, double open, double high, double low, double close, double volume = 1) const {
        return {kOpen + i * tf, kOpen + (i + 1) * tf, open, high, low, close, volume, false};
    }
    // The candle that starts at `first` is the one at 100 px.
    void show(const QString& name, int64_t interval, int64_t first) {
        symbol = name;
        tf = interval;
        view.session().setSymbol(symbol);
        view.session().timeframeMs = tf;
        router.select(symbol);
        editor.setCandleSymbol(symbol);
        auto& map = box.camera;
        map = {};
        map.valid = true;
        map.drawRect = {0, 0, 400, 300};
        map.srcRect = {0, 0, 40, 30};
        map.cellW = 10;
        map.tickSize = 2;
        map.appendMs = double(tf);
        map.dataStartMs = double(first - 10 * tf);
        map.dataMaxPrice = map.viewMaxPrice = 130;
        map.viewMinPrice = 70;
    }
    // The forming candle, minute 5, closes elsewhere.
    void close(double price) {
        buffer.applyUpdate(symbol, tf, bar(5, 106, 109.4, 98.2, price), ++seq, false);
        emit view.candlesChanged(symbol, tf);
    }
    double middle(int i) const { return double(kOpen + i * tf) + double(tf) * .5; }
    QPointF price(int i, double value) const { return chart::projectDrawing(box.camera, {middle(i), value}); }
    QPointF raw(QPointF at) const { return chart::drawingWorld(box.camera, at); }
    bool on() const { return editor.tools()["magnet"].toBool(); }
    void press(QPointF at, Qt::KeyboardModifiers mods = {}, quint64 stamp = 1000) { button(QEvent::MouseButtonPress, at, mods, stamp); }
    void move(QPointF at, Qt::KeyboardModifiers mods = {}, quint64 stamp = 1350) { button(QEvent::MouseMove, at, mods, stamp); }
    void release(QPointF at, Qt::KeyboardModifiers mods = {}, quint64 stamp = 1400) { button(QEvent::MouseButtonRelease, at, mods, stamp); }
    void button(QEvent::Type type, QPointF at, Qt::KeyboardModifiers mods, quint64 stamp) {
        QMouseEvent event(type, at, at, type == QEvent::MouseMove ? Qt::NoButton : Qt::LeftButton,
                          type == QEvent::MouseButtonRelease ? Qt::NoButton : Qt::LeftButton, mods);
        event.setTimestamp(stamp);
        if (type == QEvent::MouseButtonPress) router.mousePress(&event);
        else if (type == QEvent::MouseMove) router.mouseMove(&event);
        else router.mouseRelease(&event);
    }
    void range(QPointF from, QPointF to) {
        press(from, Qt::ShiftModifier);
        move(to, Qt::ShiftModifier);
        release(to, Qt::ShiftModifier);
    }
    // A held stroke; the draft it leaves.
    chart::Drawing stroke(const std::vector<QPointF>& points) {
        press(points.front());
        for (size_t i = 1; i < points.size(); ++i) move(points[i]);
        release(points.back());
        return box.draft.value_or(chart::Drawing{});
    }
};
// Exact: QPointF's own comparison allows a millisecond at epoch scale.
void expectAt(const std::optional<QPointF>& got, double time, double price) {
    ASSERT_TRUE(got);
    EXPECT_EQ(got->x(), time);
    EXPECT_EQ(got->y(), price);
}
void expectSame(QPointF got, QPointF want) { expectAt(got, want.x(), want.y()); }
constexpr QPointF kLow0{101, 180}, kHigh0{101, 100}, kHigh3{137, 62}, kClose5{157, 150};
} // namespace

TEST(PointerMagnet, StartsOffAndAToggleChangesNothingButTheMode) {
    CrosshairApp app;
    MagnetInput in;
    EXPECT_FALSE(in.on());
    in.hover(QEvent::HoverMove, kHigh0);
    EXPECT_FALSE(in.box.snap);
    in.range(kLow0, kHigh3);
    ASSERT_EQ(in.box.active->size(), 1u);
    const auto placed = in.box.active->front();
    expectSame(placed.a, in.raw(kLow0));
    expectSame(placed.z, in.raw(kHigh3));
    // With an edit open, and history on both sides of the cursor.
    ASSERT_TRUE(in.box.placeLevel(100));
    ASSERT_TRUE(in.box.undo());
    ASSERT_TRUE(in.box.edit(placed.id));
    const auto draft = *in.box.draft;
    const auto cursor = in.box.book->cursor, steps = in.box.book->history.size();
    in.editor.invoke("magnet");
    EXPECT_TRUE(in.on());
    EXPECT_EQ(*in.box.draft, draft);
    EXPECT_TRUE(in.editor.draftActive());
    EXPECT_EQ(in.box.active->front(), placed);
    EXPECT_EQ(in.box.book->cursor, cursor);
    EXPECT_EQ(in.box.book->history.size(), steps);
    in.editor.invoke("cancel");
    in.editor.invoke("level");
    ASSERT_TRUE(in.editor.levelArmed());
    in.editor.invoke("magnet");
    EXPECT_FALSE(in.on());
    EXPECT_TRUE(in.editor.levelArmed()) << "an armed level waits for its click";
    in.editor.invoke("visibility"); // hidden marks still measure
    in.editor.invoke("magnet");
    EXPECT_TRUE(in.on());
    in.show("ETH-USD", 60'000, MagnetInput::kOpen);
    EXPECT_TRUE(in.on()) << "the mode is the chart's, for every symbol";
}

TEST(PointerMagnet, AHoverShowsTheTargetAndKeepsAFreeRowInBothPointerModes) {
    CrosshairApp app;
    MagnetInput in;
    in.hover(QEvent::HoverMove, kHigh0);
    in.editor.invoke("magnet"); // under a still pointer
    expectAt(in.box.snap, in.middle(0), 108.7654321);
    EXPECT_EQ(in.pointer(), (chart::crosshair::Pointer{true, 101, 100}));
    in.hover(QEvent::HoverMove, {101, 96.6});
    EXPECT_FALSE(in.box.snap) << "9.57 px above the high";
    for (const QPointF empty : {QPointF(125, 100), QPointF(145, 67), QPointF(165, 150), QPointF(95, 150)}) {
        in.hover(QEvent::HoverMove, empty);
        EXPECT_FALSE(in.box.snap) << empty.x() << ": a gap, an interval without trades, past or before the candles";
    }
    in.hover(QEvent::HoverMove, kClose5);
    expectAt(in.box.snap, in.middle(5), 99.1);
    in.close(100.5);
    expectAt(in.box.snap, in.middle(5), 100.5); // the next press takes the price that shows
    in.hover(QEvent::HoverLeave, {-1, -1});
    EXPECT_FALSE(in.box.snap);
    in.setMode(false);
    in.router.arrowCursor(101, 100, true);
    expectAt(in.box.snap, in.middle(0), 108.7654321);
    EXPECT_FALSE(in.pointer().inside) << "the arrow has no guides";
    in.router.arrowCursor(0, 0, false);
    EXPECT_FALSE(in.box.snap);
    in.router.arrowCursor(101, 100, true);
    in.editor.invoke("magnet");
    EXPECT_FALSE(in.box.snap);
}

// Weak is the plain magnet. Its reach is under the ten pixels it had before the two strengths.
TEST(PointerMagnet, ThePlainMagnetStopsNineAndAHalfPixelsAway) {
    CrosshairApp app;
    for (const double away : {9.5, 9.75, 10.}) {
        SCOPED_TRACE(away);
        MagnetInput in;
        in.editor.invoke("magnet");
        const auto from = in.price(0, 95.25) + QPointF(0, away), to = in.price(3, 118.125) - QPointF(0, away);
        in.range(from, to);
        ASSERT_EQ(in.box.active->size(), 1u);
        const auto& placed = in.box.active->front();
        const bool hit = away == 9.5;
        expectSame(placed.a, hit ? QPointF(in.middle(0), 95.25) : in.raw(from));
        expectSame(placed.z, hit ? QPointF(in.middle(3), 118.125) : in.raw(to));
    }
}

// Both ends of a Shift drag, a level, both ends of a held line and a dragged corner.
TEST(PointerMagnet, EveryPointSharesTheStrengthsInclusiveReachAtAnyPixelRatio) {
    CrosshairApp app;
    struct Case { const char* strength; double away; bool hit; };
    for (const double dpr : {1., 1.5, 2.})
        for (const auto& c : {Case{"magnetWeak", 9.5, true}, Case{"magnetWeak", 9.51, false}, Case{"magnetWeak", 12, false},
                              Case{"magnetStrong", 9.51, true}, Case{"magnetStrong", 12, true},
                              Case{"magnetStrong", 14, true}, Case{"magnetStrong", 14.01, false}}) {
            SCOPED_TRACE(testing::Message() << c.strength << " " << c.away << " px, dpr " << dpr);
            const auto check = [&](QPointF got, QPointF target, QPointF free) {
                if (c.hit) return expectSame(got, target);
                EXPECT_NEAR(got.x(), free.x(), 1);
                EXPECT_NEAR(got.y(), free.y(), 1e-6);
            };
            const auto fresh = [&] {
                auto in = std::make_unique<MagnetInput>();
                in->box.camera.dpr = dpr;
                in->editor.invoke(c.strength);
                return in;
            };
            auto in = fresh();
            const QPointF low(in->middle(0), 95.25), high(in->middle(3), 118.125);
            const auto from = in->price(0, 95.25) + QPointF(0, c.away), to = in->price(3, 118.125) - QPointF(0, c.away);
            in->range(from, to);
            ASSERT_EQ(in->box.active->size(), 1u);
            check(in->box.active->front().a, low, in->raw(from));
            check(in->box.active->front().z, high, in->raw(to));

            in = fresh();
            in->editor.invoke("level");
            in->press(to);
            in->release(to);
            ASSERT_EQ(in->box.active->size(), 1u);
            EXPECT_NEAR(in->box.active->front().a.y(), c.hit ? 118.125 : in->raw(to).y(), 1e-9);

            in = fresh();
            const auto line = in->stroke({from, (from + to) / 2, to});
            ASSERT_EQ(line.tool, chart::DrawingTool::Line);
            check(line.a, low, in->raw(from));
            check(line.z, high, in->raw(to));

            in = fresh();
            ASSERT_TRUE(in->box.placeRange(low, {in->middle(1), 101.7}));
            ASSERT_TRUE(in->box.edit(in->box.active->front().id));
            in->press(in->price(1, 101.7));
            in->move(to);
            in->release(to);
            ASSERT_TRUE(in->box.draft);
            expectSame(in->box.draft->a, low);
            check(in->box.draft->z, high, in->raw(to));
        }
}

TEST(PointerMagnet, StrongStillTakesTheNearestPriceOfTheCandleUnderThePointer) {
    CrosshairApp app;
    MagnetInput in;
    in.editor.invoke("magnetStrong");
    // Minute 5: high 103 px, open 120, close 154.5, low 159.
    const std::pair<double, double> cases[] = {{157.5, 98.2}, {156, 99.1}, {141, 99.1}, {130, 106}, {112, 106}, {111, 109.4}, {90, 109.4}};
    for (const auto& [y, price] : cases) {
        SCOPED_TRACE(y);
        in.hover(QEvent::HoverMove, {157, y});
        expectAt(in.box.snap, in.middle(5), price);
    }
    for (const QPointF empty : {QPointF(121, 88.5), QPointF(129, 59.5), QPointF(145, 67), QPointF(161, 154.5),
                                QPointF(99, 173.5), QPointF(157, 137)}) {
        in.hover(QEvent::HoverMove, empty);
        EXPECT_FALSE(in.box.snap) << empty.x() << ", " << empty.y() << ": a gap, no trades, outside, or no price near";
    }
}

TEST(PointerMagnet, AStrengthTurnsTheMagnetOnAndIsTheChartsUntilItCloses) {
    CrosshairApp app;
    MagnetInput in;
    const auto strong = [&] { return in.editor.tools()["magnetStrong"].toBool(); };
    ASSERT_TRUE(in.editor.tools().contains("magnetStrong"));
    EXPECT_FALSE(in.on() || strong());
    in.editor.invoke("magnetWeak");
    EXPECT_TRUE(in.on() && !strong()) << "from off";
    // A still pointer 12 px above a high gets the target the new reach has, and loses it again.
    const auto at = in.price(0, 108.7654321) - QPointF(0, 12);
    in.hover(QEvent::HoverMove, at);
    EXPECT_FALSE(in.box.snap);
    in.editor.invoke("magnetStrong");
    EXPECT_TRUE(in.on() && strong());
    expectAt(in.box.snap, in.middle(0), 108.7654321);
    in.editor.invoke("magnetWeak");
    EXPECT_FALSE(in.box.snap);
    in.editor.invoke("magnetStrong");
    in.editor.invoke("magnet");
    EXPECT_FALSE(in.on());
    EXPECT_FALSE(in.box.snap);
    EXPECT_TRUE(strong()) << "kept for the next time";
    in.editor.invoke("magnet");
    EXPECT_TRUE(in.on() && strong());
    expectAt(in.box.snap, in.middle(0), 108.7654321);
    in.show("ETH-USD", 60'000, MagnetInput::kOpen);
    EXPECT_TRUE(in.on() && strong()) << "every symbol of the chart";
    MagnetInput other;
    EXPECT_FALSE(other.on() || other.editor.tools()["magnetStrong"].toBool()) << "another chart";

    // An open draft, history and an armed level stay. A measurement keeps the reach it began with.
    in.show("BTC-USD", 60'000, MagnetInput::kOpen);
    in.range(kLow0, kHigh3);
    ASSERT_EQ(in.box.active->size(), 1u);
    ASSERT_TRUE(in.box.edit(in.box.active->front().id));
    const auto draft = *in.box.draft;
    const auto cursor = in.box.book->cursor, steps = in.box.book->history.size();
    in.editor.invoke("magnetWeak");
    ASSERT_TRUE(in.box.draft);
    EXPECT_EQ(*in.box.draft, draft);
    EXPECT_EQ(in.box.book->cursor, cursor);
    EXPECT_EQ(in.box.book->history.size(), steps);
    in.editor.invoke("cancel");
    in.editor.invoke("level");
    in.editor.invoke("magnetStrong");
    EXPECT_TRUE(in.editor.levelArmed());
    in.editor.disarm();
    in.press(kLow0, Qt::ShiftModifier);
    in.editor.invoke("magnetWeak");
    EXPECT_TRUE(strong());
    in.release(kLow0, Qt::ShiftModifier);
}

// The drawn camera moves under a still pointer: the layer reports it and the GUI looks again.
TEST(PointerMagnet, AStillPointerTakesTheCandleTheCameraBringsUnderIt) {
    CrosshairApp app;
    MagnetInput in;
    in.editor.invoke("magnet");
    in.hover(QEvent::HoverMove, kHigh0);
    expectAt(in.box.snap, in.middle(0), 108.7654321);
    in.box.camera.dataStartMs += double(in.tf);
    ASSERT_TRUE(in.box.viewMoved);
    in.box.viewMoved();
    expectAt(in.box.snap, in.middle(0), 108.7654321); // queued: sync itself changes nothing
    QCoreApplication::processEvents();
    expectAt(in.box.snap, in.middle(1), 110.9);
}

TEST(PointerMagnet, AShiftDragPreviewsAndPlacesExactPricesBothWays) {
    CrosshairApp app;
    for (const bool reverse : {false, true}) {
        SCOPED_TRACE(reverse);
        MagnetInput in;
        in.editor.invoke("magnet");
        const auto from = reverse ? kHigh3 : kLow0, to = reverse ? kLow0 : kHigh3;
        const QPointF low(in.middle(0), 95.25), high(in.middle(3), 118.125);
        in.press(from, Qt::ShiftModifier);
        ASSERT_TRUE(in.box.ruler);
        expectSame(in.box.ruler->startWorld, reverse ? high : low);
        EXPECT_EQ(in.pointer().price, reverse ? 118.125 : 95.25) << "the row stands on the price from the press on";
        in.move(to, Qt::ShiftModifier);
        const auto end = reverse ? low : high;
        expectAt(in.box.ruler->snapped, end.x(), end.y());
        expectAt(in.box.snap, end.x(), end.y());
        EXPECT_EQ(in.pointer().price, end.y());
        EXPECT_NEAR(in.pointer().x, reverse ? 105 : 135, 1e-3);
        const auto stats = in.box.ruler->stats;
        EXPECT_EQ(stats.price, reverse ? 95.25 - 118.125 : 118.125 - 95.25);
        EXPECT_EQ(stats.elapsedMs, (reverse ? -3. : 3.) * double(in.tf));
        EXPECT_EQ(stats.fromMs, MagnetInput::kOpen);
        EXPECT_EQ(stats.toMs, MagnetInput::kOpen + 4 * in.tf);
        in.release(to, Qt::ShiftModifier);
        ASSERT_EQ(in.box.active->size(), 1u);
        const auto& placed = in.box.active->front();
        expectSame(placed.a, reverse ? high : low);
        expectSame(placed.z, end);
        EXPECT_EQ(in.box.ranges.at(placed.id), stats);
        EXPECT_EQ(in.box.book->cursor, 1u) << "one undo step";
        EXPECT_FALSE(in.pointer().price) << "the row is free again";
    }
}

TEST(PointerMagnet, AReleaseInPlaceCommitsTheShownPriceAfterTheCandleMoved) {
    CrosshairApp app;
    MagnetInput in;
    in.editor.invoke("magnet");
    in.press(kLow0, Qt::ShiftModifier);
    in.move(kClose5, Qt::ShiftModifier);
    expectAt(in.box.ruler->snapped, in.middle(5), 99.1);
    in.close(100.5);
    expectAt(in.box.ruler->snapped, in.middle(5), 99.1);
    expectAt(in.box.snap, in.middle(5), 99.1);
    in.release(kClose5, Qt::ShiftModifier);
    ASSERT_EQ(in.box.active->size(), 1u);
    expectSame(in.box.active->front().z, {in.middle(5), 99.1});
    // A price that comes within reach of a free end does not take it either.
    const QPointF free(157, 136);
    in.press(kLow0, Qt::ShiftModifier);
    in.move(free, Qt::ShiftModifier);
    ASSERT_FALSE(in.box.ruler->snapped);
    in.close(102.8);
    in.release(free, Qt::ShiftModifier);
    ASSERT_EQ(in.box.active->size(), 2u);
    expectSame(in.box.active->back().z, in.raw(free));
}

TEST(PointerMagnet, AShiftClickPlacesNothingAndHiddenMarksOnlyMeasure) {
    CrosshairApp app;
    MagnetInput in;
    in.editor.invoke("magnet");
    in.press(kHigh0, Qt::ShiftModifier);
    in.move({108, 98}, Qt::ShiftModifier);
    in.move({104, 102}, Qt::ShiftModifier);
    expectSame(in.box.ruler->end(in.box.camera), in.box.ruler->startWorld);
    in.release({104, 102}, Qt::ShiftModifier);
    EXPECT_TRUE(in.box.active->empty()) << "3.6 px from the press, however far the snap reached";
    in.editor.invoke("visibility");
    in.press(kLow0, Qt::ShiftModifier);
    in.move(kHigh3, Qt::ShiftModifier);
    ASSERT_TRUE(in.box.ruler);
    expectAt(in.box.ruler->snapped, in.middle(3), 118.125);
    in.release(kHigh3, Qt::ShiftModifier);
    EXPECT_FALSE(in.box.ruler);
    in.editor.invoke("visibility");
    EXPECT_TRUE(in.box.active->empty());
    EXPECT_EQ(in.box.book->history.size(), 0u);
}

TEST(PointerMagnet, ARangeOnOneCandleCountsItOnceAndItsEndsMoveAlone) {
    CrosshairApp app;
    MagnetInput in;
    in.editor.invoke("magnet");
    in.range(kLow0, {108, 100});
    ASSERT_EQ(in.box.active->size(), 1u);
    const auto placed = in.box.active->front();
    expectSame(placed.a, {in.middle(0), 95.25});
    expectSame(placed.z, {in.middle(0), 108.7654321});
    EXPECT_EQ(in.box.ranges.at(placed.id).traded, 1);
    EXPECT_EQ(in.box.ranges.at(placed.id).elapsedMs, 0);
    ASSERT_TRUE(in.box.edit(placed.id));
    in.press({105, 174});
    in.move({114, 142});
    expectSame(in.box.draft->a, {in.middle(1), 101.7});
    expectSame(in.box.draft->z, placed.z);
    expectAt(in.box.snap, in.middle(1), 101.7);
    in.release({114, 142});
    expectSame(in.box.draft->a, {in.middle(1), 101.7});
    in.editor.invoke("accept");
    ASSERT_TRUE(in.box.undo());
    EXPECT_EQ(in.box.active->front(), placed);
    // Moving the whole range keeps its shape and takes no price.
    ASSERT_TRUE(in.box.edit(placed.id));
    in.press({105, 140});
    in.move({125, 128});
    EXPECT_FALSE(in.box.snap);
    in.release({125, 128});
    EXPECT_NEAR(in.box.draft->z.y() - in.box.draft->a.y(), placed.z.y() - placed.a.y(), 1e-9);
    EXPECT_NEAR(in.box.draft->a.y(), placed.a.y() + 2.4, 1e-9);
}

TEST(PointerMagnet, ALevelTakesTheShownPriceWhenPlacedAndMovesFreely) {
    CrosshairApp app;
    MagnetInput in;
    in.editor.invoke("magnet");
    in.editor.invoke("level");
    in.hover(QEvent::HoverMove, kClose5);
    EXPECT_EQ(in.pointer().price, 99.1) << "the row shows the price a click would take";
    in.press(kClose5);
    in.close(100.5);
    in.release(kClose5);
    ASSERT_EQ(in.box.active->size(), 1u);
    const auto level = in.box.active->front();
    EXPECT_EQ(level.a.y(), 99.1);
    ASSERT_TRUE(in.box.edit(level.id));
    in.press({152, 154});
    in.move({152, 105}); // 2 px from the high
    EXPECT_FALSE(in.box.snap);
    in.release({152, 105});
    EXPECT_NEAR(in.box.draft->a.y(), 99.1 + 9.8, 1e-9);
}

TEST(PointerMagnet, AHeldLineSnapsItsEndsAndKeepsTheRawStroke) {
    CrosshairApp app;
    MagnetInput in;
    const std::vector<QPointF> path{{101, 178}, {119, 120}, kHigh3};
    const auto plain = in.stroke(path);
    ASSERT_EQ(plain.tool, chart::DrawingTool::Line);
    in.editor.invoke("cancel");
    in.editor.invoke("magnet");
    in.press(path[0]);
    in.move(path[1]);
    expectAt(in.box.strokeStart, in.middle(0), 95.25);
    in.release(path[2]);
    ASSERT_TRUE(in.box.draft);
    const auto held = *in.box.draft;
    ASSERT_EQ(held.tool, chart::DrawingTool::Line);
    expectSame(held.a, {in.middle(0), 95.25});
    expectSame(held.z, {in.middle(3), 118.125});
    EXPECT_EQ(held.source->options, plain.source->options);
    EXPECT_EQ(held.source->ink, plain.source->ink);
    EXPECT_FALSE(in.box.strokeStart);
    for (const auto tool : {chart::DrawingTool::Ink, chart::DrawingTool::Long, chart::DrawingTool::Short,
                            chart::DrawingTool::Vwap, chart::DrawingTool::Profile}) {
        SCOPED_TRACE(int(tool));
        auto off = plain, on = held;
        off.choose(tool);
        on.choose(tool);
        ASSERT_EQ(on.tool, tool);
        expectSame(on.a, off.a);
        expectSame(on.z, off.z);
        EXPECT_EQ(on.segments, off.segments);
    }
}

namespace {
// The amber lines the drawing layer inks now, item px. Two triangles make one line.
std::vector<std::pair<QPointF, QPointF>> amberLines(MagnetInput& in) {
    auto& layer = in.layers.drawings;
    chart::ChartFrame frame;
    frame.context.itemBounds = {0, 0, 400, 300};
    frame.context.mapping = in.box.camera;
    ChartTextRenderer text;
    ChartTextAtlas atlas;
    chart::LayerNodeContext context{nullptr, nullptr, text, atlas, false};
    std::unique_ptr<QSGNode> node(layer.createContainer());
    std::vector<std::pair<QPointF, QPointF>> lines;
    if (!node) return lines;
    layer.updateNodes(frame, context);
    const auto* geometry = static_cast<QSGGeometryNode*>(node.get())->geometry();
    const auto* v = geometry->vertexDataAsColoredPoint2D();
    const auto middle = [&](int a, int b) { return QPointF((v[a].x + v[b].x) * .5, (v[a].y + v[b].y) * .5); };
    for (int i = 0; i + 5 < geometry->vertexCount(); i += 6)
        if (v[i].a == 255 && v[i].r == 0xff && v[i].g == 0xc4 && v[i].b == 0x6a)
            lines.push_back({middle(i, i + 1), middle(i + 2, i + 5)});
    layer.onRootRebuilt();
    return lines;
}
void expectLines(MagnetInput& in, const std::vector<QPointF>& points) {
    const auto lines = amberLines(in);
    ASSERT_EQ(lines.size(), points.size() - 1);
    for (size_t i = 0; i < lines.size(); ++i) {
        SCOPED_TRACE(i);
        EXPECT_NEAR(lines[i].first.x(), points[i].x(), .01);
        EXPECT_NEAR(lines[i].first.y(), points[i].y(), .01);
        EXPECT_NEAR(lines[i].second.x(), points[i + 1].x(), .01);
        EXPECT_NEAR(lines[i].second.y(), points[i + 1].y(), .01);
    }
}
} // namespace

TEST(PointerMagnet, AStraightHeldStrokePreviewsTheLineItsReleaseLeaves) {
    CrosshairApp app;
    // Rings: minute 0's low at (105, 173.75), minute 3's high at (135, 59.375).
    struct Case { const char* name; std::vector<QPointF> path; QPointF from, to; };
    for (const auto& c : {Case{"both ends", {{101, 178}, {119, 120}, {137, 62}}, {105, 173.75}, {135, 59.375}},
                          Case{"an unsteady hand", {{101, 178}, {111, 150}, {117, 121}, {130, 89}, {137, 62}}, {105, 173.75}, {135, 59.375}},
                          Case{"the start only", {{101, 178}, {110, 149}, {119, 120}}, {105, 173.75}, {119, 120}},
                          Case{"the end only", {{101, 20}, {119, 41}, {137, 62}}, {101, 20}, {135, 59.375}}}) {
        SCOPED_TRACE(c.name);
        MagnetInput plain, in;
        in.editor.invoke("magnet");
        for (auto* chart : {&plain, &in}) {
            chart->press(c.path.front());
            for (size_t i = 1; i < c.path.size(); ++i) chart->move(c.path[i]);
        }
        expectLines(in, {c.from, c.to}); // one line, no ink beside it and no kink
        ASSERT_EQ(in.box.preview.size(), c.path.size());
        for (size_t i = 0; i < c.path.size(); ++i) {
            EXPECT_EQ(in.box.preview[i].pos.x, plain.box.preview[i].pos.x) << "the gesture stays raw";
            EXPECT_EQ(in.box.preview[i].pos.y, plain.box.preview[i].pos.y);
        }
        in.release(c.path.back());
        ASSERT_TRUE(in.box.draft);
        ASSERT_EQ(in.box.draft->tool, chart::DrawingTool::Line);
        const auto a = chart::projectDrawing(in.box.camera, in.box.draft->a);
        const auto z = chart::projectDrawing(in.box.camera, in.box.draft->z);
        EXPECT_NEAR(std::hypot(a.x() - c.from.x(), a.y() - c.from.y()), 0, .01) << "no jump on release";
        EXPECT_NEAR(std::hypot(z.x() - c.to.x(), z.y() - c.to.y()), 0, .01);
    }
}

TEST(PointerMagnet, OtherStrokesPreviewTheirInk) {
    CrosshairApp app;
    struct Case { const char* name; bool magnet; std::vector<QPointF> path; };
    for (const auto& c : {Case{"magnet off", false, {{101, 178}, {119, 120}, {137, 62}}},
                          Case{"no target", true, {{201, 178}, {219, 120}, {237, 62}}},
                          Case{"a bend", true, {{101, 178}, {101, 62}, {137, 62}}},
                          Case{"there and back", true, {{101, 178}, {137, 62}, {119, 120}}},
                          Case{"a loop", true, {{101, 100}, {137, 100}, {137, 180}, {101, 180}, {101, 100}}}}) {
        SCOPED_TRACE(c.name);
        MagnetInput in;
        if (c.magnet) in.editor.invoke("magnet");
        in.press(c.path.front());
        for (size_t i = 1; i < c.path.size(); ++i) in.move(c.path[i]);
        expectLines(in, c.path);
    }
}

TEST(PointerMagnet, AHoldCueOnATargetIsItsRingAlone) {
    CrosshairApp app;
    for (const bool magnet : {false, true}) {
        SCOPED_TRACE(magnet);
        MagnetInput in;
        if (magnet) in.editor.invoke("magnet");
        in.press({101, 178});
        in.box.preview.clear();
        in.box.preview.push_back({{101, 178}, 300}); // what the hold timer samples
        ++in.box.revision;
        EXPECT_EQ(amberLines(in).size(), magnet ? 0u : 2u) << "a cross on the free pointer only";
        EXPECT_EQ(in.box.strokeStart.has_value(), magnet);
    }
}

// Its corners come from the whole stroke, so no end of it is a corner. A handle can still snap.
TEST(PointerMagnet, AClosedShapeStaysAsDrawnUntilACornerIsDragged) {
    CrosshairApp app;
    MagnetInput in;
    const std::vector<QPointF> loop{{101, 100}, {137, 100}, {137, 180}, {101, 180}, {101, 100}};
    const auto plain = in.stroke(loop);
    ASSERT_EQ(plain.tool, chart::DrawingTool::Box);
    in.editor.invoke("cancel");
    in.editor.invoke("magnet");
    const auto shape = in.stroke(loop);
    ASSERT_EQ(shape.tool, plain.tool);
    expectSame(shape.a, plain.a);
    expectSame(shape.z, plain.z);
    EXPECT_FALSE(shape.resizedBounds);
    EXPECT_EQ(shape.segments, plain.segments);
    // The upper right corner to 3 px from minute 3's high.
    in.press({137, 100});
    in.move({134, 62});
    const auto corner = in.box.movedCorner();
    expectAt(corner, in.middle(3), 118.125);
    EXPECT_EQ(in.pointer().price, 118.125);
    in.release({134, 62});
    const auto handles = chart::drawingHandles(*in.box.draft, in.box.camera);
    const auto lowerLeft = chart::projectDrawing(in.box.camera, {plain.a.x(), plain.z.y()});
    EXPECT_TRUE(std::any_of(handles.points.begin(), handles.points.end(), [&](QPointF p) {
        return std::hypot(p.x() - lowerLeft.x(), p.y() - lowerLeft.y()) < 1e-3;
    })) << "the opposite corner stays";
}

TEST(PointerMagnet, ACancelledPressAndAPanOfferNoTarget) {
    CrosshairApp app;
    MagnetInput in;
    in.editor.invoke("magnet");
    in.press(kLow0, Qt::ShiftModifier);
    in.move(kHigh3, Qt::ShiftModifier);
    ASSERT_TRUE(in.box.snap);
    in.router.cancelDrawing();
    EXPECT_FALSE(in.box.ruler);
    EXPECT_FALSE(in.box.snap);
    EXPECT_FALSE(in.pointer().price);
    in.move(kHigh0, Qt::ShiftModifier);
    EXPECT_FALSE(in.box.snap) << "this press places nothing more";
    in.release(kHigh0, Qt::ShiftModifier);
    EXPECT_TRUE(in.box.active->empty());
    in.hover(QEvent::HoverMove, kHigh0);
    EXPECT_TRUE(in.box.snap);
    in.press(kHigh0);
    in.move({130, 62}, {}, 1020);
    ASSERT_TRUE(in.view.viewPtr()->isDragging());
    EXPECT_FALSE(in.box.snap);
    EXPECT_FALSE(in.box.strokeStart);
    EXPECT_FALSE(in.pointer().price);
    in.release({130, 62}, {}, 1040);
    in.hover(QEvent::HoverMove, kHigh0);
    ASSERT_TRUE(in.box.snap);
    QEvent deactivate(QEvent::WindowDeactivate);
    in.router.route(&deactivate);
    EXPECT_FALSE(in.box.snap);
}

// A target goes with the series it came from; the gesture goes on from the free pointer.
TEST(PointerMagnet, AnotherIntervalStyleOrSourceWithdrawsTheTarget) {
    CrosshairApp app;
    enum Change { Interval, Candles, Source };
    for (const auto change : {Interval, Candles, Source}) {
        SCOPED_TRACE(int(change));
        MagnetInput in;
        in.editor.invoke("magnet");
        const auto apply = [&] {
            if (change == Interval) {
                in.view.session().timeframeMs = 300'000;
                emit in.view.timeframeChanged(300'000);
            } else if (change == Candles) in.editor.setCandleSymbol({}); // line style, or hidden
            else {
                in.source.setBuffer(nullptr);
                in.router.repoint();
            }
        };
        in.press(kLow0, Qt::ShiftModifier);
        in.move(kHigh3, Qt::ShiftModifier);
        ASSERT_TRUE(in.box.ruler->snapped);
        apply();
        ASSERT_TRUE(in.box.ruler) << "the measurement goes on";
        EXPECT_FALSE(in.box.snap);
        EXPECT_FALSE(in.box.ruler->snapped);
        EXPECT_FALSE(in.pointer().price);
        in.release(kHigh3, Qt::ShiftModifier);
        ASSERT_EQ(in.box.active->size(), 1u);
        expectSame(in.box.active->front().a, {in.middle(0), 95.25});
        expectSame(in.box.active->front().z, in.raw(kHigh3));
        in.hover(QEvent::HoverMove, kHigh0);
        EXPECT_FALSE(in.box.snap);
    }
    MagnetInput in;
    in.editor.invoke("magnet");
    ASSERT_TRUE(in.box.placeRange({in.middle(0), 95.25}, {in.middle(1), 101.7}));
    ASSERT_TRUE(in.box.edit(in.box.active->front().id));
    in.press({115, 141});
    in.move({136, 62});
    expectSame(in.box.draft->z, {in.middle(3), 118.125});
    in.editor.setCandleSymbol({});
    EXPECT_FALSE(in.box.snap);
    const auto end = chart::projectDrawing(in.box.camera, in.box.draft->z);
    EXPECT_NEAR(end.x(), 136, 1e-3) << "the dragged end is back under the pointer";
    EXPECT_NEAR(end.y(), 62.5, 1e-6);
}

TEST(PointerMagnet, StockCandlesUseTheirOwnSessionAndCalendarBounds) {
    CrosshairApp app;
    MagnetInput in;
    in.editor.invoke("magnet");
    constexpr int64_t hour = 3'600'000, day = 24 * hour;
    struct Period { int64_t tf, start, duration; };
    for (const auto& [tf, start, duration] : {
             Period{4 * hour, 1795789800000LL, 7 * hour / 2}, // Nov 27 09:30 to 13:00 ET
             Period{4 * hour, 1795458600000LL, 5 * hour / 2},
             Period{7 * day, 1793246400000LL, 7 * day + hour}, // the week the clocks go back
             Period{30 * day, 1769922000000LL, 28 * day},
             Period{30 * day, 1772341200000LL, 31 * day - hour}}) {
        SCOPED_TRACE(start);
        in.buffer.replaceObserved("EQ:AAPL", tf, {chart::CandleBar{start, start + duration, 100, 101, 99, 100, 1}});
        in.show("EQ:AAPL", tf, start);
        const auto at = [&](double part) {
            in.hover(QEvent::HoverMove, {in.box.camera.timeToScreenX(double(start) + part * double(duration)), 150});
            return in.box.snap;
        };
        for (const double part : {.02, .5, .98}) expectAt(at(part), double(start) + double(duration) * .5, 100);
        EXPECT_FALSE(at(-.02));
        EXPECT_FALSE(at(1.02)) << "closed hours are not the candle's";
        in.box.camera.cellW = .5;
        EXPECT_FALSE(at(.5)) << "several candles share a pixel";
    }
    // Replayed executions are positions, not times.
    in.buffer.replaceObserved("TICK:BTC-USD", 100'000, {chart::CandleBar{0, 100'000, 100, 101, 99, 100, 1}});
    in.show("TICK:BTC-USD", 100'000, 0);
    in.hover(QEvent::HoverMove, {105, 150});
    EXPECT_FALSE(in.box.snap);
}

TEST(PointerMagnet, PausesOnlyOnCandlesDrawnBesideFootprintCells) {
    CrosshairApp app;
    MagnetInput in;
    in.editor.invoke("magnet");
    const auto coverage = std::make_unique<chart::FootprintCoverage>();
    coverage->bars[0] = {double(MagnetInput::kOpen), double(MagnetInput::kOpen + in.tf), 90, 110};
    coverage->barCount = 1;
    in.box.spines = coverage.get();
    in.hover(QEvent::HoverMove, kHigh0);
    EXPECT_FALSE(in.box.snap) << "that wick is not at the candle's middle";
    EXPECT_TRUE(in.editor.tools()["magnetPaused"].toBool());
    in.hover(QEvent::HoverMove, {113, 90});
    expectAt(in.box.snap, in.middle(1), 112.3);
    in.box.spines = nullptr;
    in.hover(QEvent::HoverMove, kHigh0);
    EXPECT_TRUE(in.box.snap);
    EXPECT_FALSE(in.editor.tools()["magnetPaused"].toBool());
}

TEST(DrawingLayer, RingsTheTargetWhileMarksAreHiddenAndReportsAMovedCamera) {
    chart::DrawingLayer layer;
    auto& box = layer.mailbox;
    const auto footprint = std::make_unique<chart::FootprintPresentation>();
    layer.footprint = footprint.get();
    box.select("BTC-USD");
    box.magnet = box.hidden = true;
    int moved = 0;
    box.viewMoved = [&] { ++moved; };
    chart::ChartFrame frame;
    frame.context.itemBounds = {0, 0, 400, 300};
    auto& map = frame.context.mapping;
    map.valid = true;
    map.drawRect = frame.context.itemBounds;
    map.srcRect = {0, 0, 40, 30};
    map.tickSize = 2;
    map.appendMs = 60000;
    map.dataStartMs = 1.7e12;
    map.dataMaxPrice = 130;
    ChartTextRenderer text;
    ChartTextAtlas atlas;
    chart::LayerNodeContext context{nullptr, nullptr, text, atlas, false};
    EXPECT_EQ(layer.createContainer(), nullptr);
    layer.updateNodes(frame, context);
    EXPECT_EQ(moved, 1);
    layer.updateNodes(frame, context);
    EXPECT_EQ(moved, 1) << "a still camera asks for nothing";
    box.snap = chart::drawingWorld(map, {200, 150});
    ++box.revision;
    std::unique_ptr<QSGNode> node(layer.createContainer());
    ASSERT_TRUE(node);
    layer.updateNodes(frame, context);
    const auto* geometry = static_cast<QSGGeometryNode*>(node.get())->geometry();
    const auto inked = [&] {
        int count = 0;
        const auto* v = geometry->vertexDataAsColoredPoint2D();
        for (int i = 0; i < geometry->vertexCount(); ++i) {
            if (!v[i].a) continue;
            ++count;
            const double radius = std::hypot(v[i].x - 200., v[i].y - 150.);
            EXPECT_GT(radius, 3) << "open in the middle: the wick shows through";
            EXPECT_LT(radius, 7.1);
        }
        return count;
    };
    EXPECT_GT(inked(), 0);
    box.snap.reset();
    ++box.revision;
    layer.updateNodes(frame, context);
    EXPECT_EQ(inked(), 0);
    // The candles move beside footprint cells without a new camera.
    auto& cam = frame.context.raster;
    cam.valid = true;
    cam.colPxF = 40;
    cam.rowPxF = 10;
    cam.tick = 2;
    cam.tfMs = 60000;
    footprint->enabled = true;
    footprint->coverage.tick = 2;
    footprint->coverage.timeframeMs = 60000;
    footprint->coverage.barCount = 1;
    layer.updateNodes(frame, context);
    EXPECT_EQ(box.spines, &footprint->coverage);
    EXPECT_EQ(moved, 2);
    footprint->enabled = false;
    layer.updateNodes(frame, context);
    EXPECT_EQ(box.spines, nullptr);
    EXPECT_EQ(moved, 3);
    box.magnet = false;
    map.dataStartMs += 60000;
    layer.updateNodes(frame, context);
    EXPECT_EQ(moved, 3) << "off: nothing to look up";
}

TEST(CrosshairInput, OnByDefaultHoverAndDragsFeedTheGuidesAndLeavingHidesThem) {
    CrosshairApp app;
    CrosshairInput in;
    EXPECT_TRUE(in.layers.crosshair.enabled());
    EXPECT_TRUE(in.look.crosshair());
    EXPECT_TRUE(in.item.acceptHoverEvents()) << "the router turns hover on over UGR's default";
    EXPECT_EQ(in.item.cursor().shape(), Qt::CrossCursor);
    EXPECT_FALSE(in.pointer().inside);
    EXPECT_TRUE(in.hover(QEvent::HoverEnter, {120, 80})) << "taken: the chart keeps getting hover moves";
    EXPECT_EQ(in.pointer(), (chart::crosshair::Pointer{true, 120, 80}));
    in.hover(QEvent::HoverMove, {121.5, 82.25});
    EXPECT_EQ(in.pointer(), (chart::crosshair::Pointer{true, 121.5, 82.25})) << "free: no snapping";
    in.hover(QEvent::HoverMove, {420, 82}); // over the price axis
    EXPECT_FALSE(in.pointer().inside);
    in.hover(QEvent::HoverMove, {10, 10});
    in.hover(QEvent::HoverLeave, {-1, -1});
    EXPECT_FALSE(in.pointer().inside);
    // A drag (pan or drawing) keeps the guides on the pointer; drawing is untouched. The press
    // itself paints nothing (the hover before it placed the guides).
    in.hover(QEvent::HoverMove, {50, 60});
    in.mouse(QEvent::MouseButtonPress, {50, 60}, Qt::LeftButton);
    EXPECT_EQ(in.pointer(), (chart::crosshair::Pointer{true, 50, 60}));
    in.mouse(QEvent::MouseMove, {70, 65}, Qt::LeftButton);
    EXPECT_EQ(in.pointer(), (chart::crosshair::Pointer{true, 70, 65}));
    in.mouse(QEvent::MouseButtonRelease, {70, 65}, Qt::NoButton);
    in.hover(QEvent::HoverMove, {30, 30});
    ASSERT_TRUE(in.pointer().inside);
    QEvent deactivate(QEvent::WindowDeactivate);
    in.layers.input->route(&deactivate);
    EXPECT_FALSE(in.pointer().inside) << "the window lost focus: no stale guides";
    in.hover(QEvent::HoverMove, {30, 30});
    QEvent hide(QEvent::Hide);
    in.layers.input->route(&hide);
    EXPECT_FALSE(in.pointer().inside);
}

TEST(CrosshairInput, TheArrowModeRestoresTheRegularPointerAndDropsTheGuidesAtOnce) {
    CrosshairApp app;
    CrosshairInput in;
    in.hover(QEvent::HoverMove, {100, 100});
    ASSERT_TRUE(in.pointer().inside);
    in.setMode(false);
    EXPECT_FALSE(in.look.crosshair());
    EXPECT_FALSE(in.layers.crosshair.enabled());
    EXPECT_FALSE(in.pointer().inside) << "applied immediately: the guides go with the mode";
    EXPECT_FALSE(in.item.acceptHoverEvents()) << "the arrow takes no hover moves";
    EXPECT_EQ(in.item.cursor().shape(), Qt::ArrowCursor);
    EXPECT_FALSE(in.hover(QEvent::HoverMove, {110, 100})) << "the arrow leaves hover to Qt";
    in.mouse(QEvent::MouseMove, {110, 100}, Qt::NoButton);
    EXPECT_FALSE(in.pointer().inside);
    in.setMode(true);
    EXPECT_TRUE(in.item.acceptHoverEvents());
    EXPECT_EQ(in.item.cursor().shape(), Qt::CrossCursor);
    in.hover(QEvent::HoverMove, {110, 100});
    EXPECT_TRUE(in.pointer().inside);
}

TEST(CrosshairInput, TheReadoutTakesTheSymbolsUnitAndTheChartZonesOffsetAtThePointer) {
    CrosshairApp app;
    CrosshairInput in;
    auto& display = DisplayTime::instance();
    ASSERT_TRUE(display.setZone("Asia/Kathmandu"));
    in.view.session().setSymbol("PEPE-USD");
    PriceUnits::instance().clearForTest();
    in.layers.input->select("PEPE-USD");
    in.view.viewPtr()->setViewport(1766068325000, 1766068925000, 1, 2);
    in.hover(QEvent::HoverMove, {200, 100});
    EXPECT_EQ(in.layers.crosshair.zone().offsetAt(1766068625000.0), 5 * 3600 + 45 * 60);
    EXPECT_EQ(in.layers.crosshair.format().unit.exponent, 0) << "no price yet: plain";
    PriceUnits::instance().observe("PEPE-USD", 0.00000504); // the unit decides: the still pointer re-reads it
    EXPECT_EQ(in.layers.crosshair.format().unit.exponent, 6);
    ASSERT_TRUE(display.setZone("UTC"));
    EXPECT_EQ(in.layers.crosshair.zone().offsetAt(1766068625000.0), 0) << "a zone change reaches the still pointer";
    PriceUnits::instance().clearForTest();
}

namespace {
// Both price badges as the chart wires them: the symbol reaches the crosshair through the
// router and the last-price label through the axis-label binding, in UGR::setActiveSymbol's order.
struct PriceBadges : CrosshairInput {
    chart::LayerVisibility visibility;
    PriceAxisModel axis;
    std::unique_ptr<QSGNode> pointerRoot{layers.crosshair.createContainer()}, lastRoot;
    ChartTextRenderer text;
    PriceBadges() {
        auto& panes = *layers.panes;
        panes.atlas = crosshairAtlas();
        layers.text.axes = std::make_unique<AxisTextService>(panes.atlas, nullptr, panes.timeText);
        layers.text.axes->setPriceAxisSource(&axis);
        panes.timeText->publish(std::vector<TimeAxisText::Tick>{}, 0.25f);
        panes.timeText->setPriceColumn(75);
        layers.bindAxisLabels(view, visibility, item);
        view.viewPtr()->setViewport(1'766'000'000'000, 1'766'086'400'000, 1, 2);
    }
    ~PriceBadges() { layers.text.axes.reset(); } // before the axis model it reads
    void show(const QString& symbol) {
        view.session().setSymbol(symbol);
        layers.input->select(symbol);
        view.symbolSwitched();
    }
    void draw(const chart::ChartFrame& frame) {
        if (view.linePrice() != frame.linePrice) { // as a trade or a candle brings it
            view.session().tradePrice = frame.linePrice;
            emit view.livePlacement().lineMayMove();
        }
        auto& last = layers.lastPriceLabel;
        last.sync(frame);
        if (!lastRoot) lastRoot.reset(last.createContainer()); // the registry's retry after sync
        layers.crosshair.sync(frame);
        const auto& atlas = layers.panes->atlas;
        if (lastRoot) {
            chart::LayerNodeContext context{nullptr, lastRoot.get(), text, atlas, true};
            last.updateNodes(frame, context);
        }
        chart::LayerNodeContext context{nullptr, pointerRoot.get(), text, atlas, true};
        layers.crosshair.updateNodes(frame, context);
    }
    std::string last() const { return layers.lastPriceLabel.priceText().toStdString(); }
    std::string pointed() const { return layers.crosshair.priceBadge().text().toStdString(); }
};
// A 400 x 300 px chart of `span` dollars with `price` a little above the middle. `tick` 0:
// nothing supplied one, so a row is one device pixel of the span.
chart::ChartFrame badgeFrame(double price, double span, double tick = 0, double dpr = 1, int64_t tf = 86'400'000) {
    chart_raster::RasterInputs in;
    in.itemWidthLogical = 400; in.itemHeightLogical = 300; in.dpr = dpr;
    in.tfMs = double(tf); in.tick = tick;
    in.timeStart = 1'766'016'000'000; in.timeEnd = in.timeStart + 40 * tf;
    in.minPrice = price - 0.55 * span; in.maxPrice = in.minPrice + span;
    chart::ChartFrame frame;
    frame.context.raster = chart_raster::computeRaster(in, {});
    frame.context.itemBounds = frame.context.surfaceBounds = QRectF(0, 0, 400, 300);
    frame.context.surfaceDpr = dpr;
    frame.context.time.activeTimeframeMs = tf;
    frame.linePrice = price;
    return frame;
}
std::string withDecimalsOf(double price, double tick) {
    char text[chart::crosshair::kTextCap];
    return {text, size_t(chart::crosshair::formatPrice(price, tick, {}, text))};
}
} // namespace

// Stocks have no heatmap, so nothing supplies a price tick and a row is one pixel of the
// span. That fraction ($11.53 / 300 px) is not the price's precision.
TEST(PriceBadges, AStocksLastPriceReadsTheSameAtEveryZoomIntervalAndPixelRatio) {
    CrosshairApp app;
    PriceBadges b;
    b.show("EQ:AAPL");
    const auto& label = b.layers.lastPriceLabel;
    uint64_t formats = 0;
    for (const auto& [price, text] : {std::pair{345.67001342773, "345.67"}, {345.53, "345.53"}, {342.2799987793, "342.28"}}) {
        ++formats;
        for (const int64_t tf : {14'400'000, 86'400'000}) for (const double dpr : {1., 2.})
            for (const double span : {0.73, 3.7, 11.53, 47.3, 211.9}) {
                SCOPED_TRACE(testing::Message() << price << " span " << span << " tf " << tf << " dpr " << dpr);
                const auto frame = badgeFrame(price, span, 0, dpr, tf);
                ASSERT_TRUE(frame.context.raster.valid);
                ASSERT_FALSE(frame.context.raster.tickSupplied);
                b.draw(frame);
                EXPECT_EQ(b.last(), text);
                EXPECT_GE(label.reserved().left(), 400) << "inside the price axis, clear of the plot";
                EXPECT_EQ(label.formats(), formats) << "a zoom does not write the same price again";
            }
    }
}

TEST(PriceBadges, AStocksLastPriceKeepsASmallPricesDigitsAndALargePricesCents) {
    CrosshairApp app;
    PriceBadges b;
    b.show("EQ:X");
    for (const auto& [price, text] : {std::pair{0.12441, "0.12441"}, {0.0123456, "0.012346"}, {3.4567, "3.4567"},
                                      {12.345, "12.345"}, {5432.1, "5,432.10"}, {712'345.67, "712,345.67"}}) {
        SCOPED_TRACE(price);
        for (const double span : {0.0333, 0.271}) {
            b.draw(badgeFrame(price, price * span));
            EXPECT_EQ(b.last(), text);
        }
    }
}

// An execution's price is known to the cent, whatever fraction of a dollar one pixel covers.
TEST(PriceBadges, ALiveExecutionCloseReadsToTheCentAtEveryZoomAndHidesWithoutAPrice) {
    CrosshairApp app;
    PriceBadges b;
    for (const auto& symbol : {instrument::liveBtc, instrument::liveBtcVolume}) {
        SCOPED_TRACE(symbol.toStdString());
        b.show(symbol);
        for (const double span : {0.73, 47.3, 2110.9}) {
            b.draw(badgeFrame(70'012.3, span, 0, 1, 1000));
            EXPECT_EQ(b.last(), "70,012.30");
        }
        auto gone = badgeFrame(70'012.3, 47.3, 0, 1, 1000);
        gone.linePrice = 0;
        b.draw(gone);
        EXPECT_EQ(b.last(), "");
        EXPECT_TRUE(b.layers.lastPriceLabel.reserved().isEmpty());
    }
}

// A pair's candles can be drawn before the heatmap supplies its tick, and an offline replay never
// gets one. Both badges keep the digits a price has, off the plot, in a column no wider than they
// need.
TEST(PriceBadges, BadgesFitASnugColumnBeforeAndAfterTheTick) {
    CrosshairApp app;
    PriceUnits::instance().clearForTest();
    struct Case { const char* symbol; double price, span, tick; const char *cold, *warm; };
    for (const int px : {13, 15}) for (const auto& c : {
             Case{"FARTCOIN-USD", .0715, .0892, .0002, "0.071500", "0.0715"},
             Case{"BTC-USD", 101'234.56, 512.3, 10, "101,234.56", "101,235"},
             Case{"TICK:BTC-USD", 101'234.56, 512.3, 0, "101,234.56", ""}}) {
        SCOPED_TRACE(testing::Message() << c.symbol << " at " << px << " px");
        PriceBadges b;
        b.show(c.symbol);
        b.axis.setProperty("symbol", c.symbol);
        b.axis.setViewportSize(400, 300); // badgeFrame's plot
        b.axis.setGridViewState(b.view.viewPtr());
        b.view.viewPtr()->setAutoPriceScale(false);
        auto& axes = *b.layers.text.axes;
        axes.setAxisLabelPxOverride(px);
        const auto draw = [&](double tick, double shift = 0) {
            const double lo = c.price + shift - .55 * c.span;
            b.view.viewPtr()->setViewport(1'766'016'000'000, 1'766'102'400'000, lo, lo + c.span);
            axes.refreshAxisLayout();
            auto frame = badgeFrame(c.price + shift, c.span, tick);
            frame.linePrice = c.price;
            b.layers.crosshair.executions().active = instrument::executionAxis(QString(c.symbol));
            b.draw(frame);
            EXPECT_TRUE(b.layers.crosshair.priceBadge().shown());
            const QRectF pointer = b.layers.crosshair.priceBadge().pill(), last = b.layers.lastPriceLabel.reserved();
            EXPECT_FALSE(pointer.intersects(last)) << "an overlap would move the pointer's aside";
            EXPECT_GE(pointer.left(), 400) << b.pointed();
            EXPECT_GE(last.left(), 400) << b.last();
            EXPECT_EQ(b.last(), tick > 0 ? c.warm : c.cold);
            EXPECT_NEAR(QString::fromStdString(b.pointed()).remove(',').toDouble(),
                        b.layers.crosshair.drawn().price, std::max(tick, c.span / 300)) << b.pointed();
            const int column = axes.priceAxisWidthPx();
            EXPECT_LE(column, b.last().size() * .61 * px + 20) << "no room beyond the text and its inset";
            return column;
        };
        b.hover(QEvent::HoverMove, {200, 40});
        const int cold = draw(0);
        for (const double shift : {.04, -.07, .11}) EXPECT_EQ(draw(0, shift * c.span), cold) << "a pan";
        b.hover(QEvent::HoverMove, {220, 260});
        EXPECT_EQ(draw(0), cold) << "another pointer row";
        if (!c.tick) continue;
        b.axis.setProperty("tickSize", c.tick);
        const int warm = axes.priceAxisWidthPx();
        EXPECT_LT(warm, cold - 10) << "as soon as the tick arrives";
        EXPECT_EQ(draw(c.tick), warm);
    }
}

// Zoomed out over a tall or signed history, the last price can lie far below the top of the view
// and be its longest text. The column follows the price itself and takes no room for it otherwise.
TEST(PriceBadges, ALowLastPriceFitsTheColumnOfATallSignedView) {
    CrosshairApp app;
    PriceUnits::instance().clearForTest();
    struct Case { double lo, hi, last; const char* text; };
    for (const char* symbol : {"FARTCOIN-USD", "EQ:PENNY"}) for (const int px : {13, 15}) {
        SCOPED_TRACE(testing::Message() << symbol << " at " << px << " px");
        PriceBadges b;
        b.show(symbol);
        b.axis.setProperty("symbol", symbol);
        b.axis.setViewportSize(400, 300);
        b.axis.setGridViewState(b.view.viewPtr());
        b.view.viewPtr()->setAutoPriceScale(false);
        auto& axes = *b.layers.text.axes;
        axes.setAxisLabelPxOverride(px);
        std::vector<int> columns;
        for (const auto& c : {Case{.0265, .1157, .0715, "0.071500"}, Case{-1.1, 2.3, .0715, "0.071500"},
                              Case{-1.1, 2.3, .00645, "0.0064500"}, Case{-2, 23, .0715, "0.071500"},
                              Case{.01, 2.45, .0715, "0.071500"}}) {
            SCOPED_TRACE(testing::Message() << c.lo << " to " << c.hi << " at " << c.last);
            b.view.viewPtr()->setViewport(1'766'016'000'000, 1'766'102'400'000, c.lo, c.hi);
            const double span = c.hi - c.lo;
            auto frame = badgeFrame(c.lo + .55 * span, span);
            frame.linePrice = c.last;
            b.draw(frame);
            EXPECT_EQ(b.last(), c.text);
            EXPECT_GE(b.layers.lastPriceLabel.reserved().left(), 400);
            columns.push_back(axes.priceAxisWidthPx());
        }
        EXPECT_EQ(columns[1], columns[0]) << "zooming out takes no more room";
        EXPECT_GT(columns[2], columns[1]) << "one more digit to show";
        EXPECT_EQ(columns[3], columns[0]) << "and back";
        EXPECT_EQ(columns[4], columns[0]);
    }
}

// Whatever the instrument, a price without a tick keeps its useful digits at every zoom, and a
// tiny one never reads as zero.
TEST(PriceBadges, APriceWithoutATickKeepsItsUsefulDigitsAtEveryZoom) {
    CrosshairApp app;
    PriceUnits::instance().clearForTest();
    struct Case { const char* symbol; double price; const char* text; };
    for (const auto& c : {Case{"FARTCOIN-USD", .0715, "0.071500"}, Case{"BTC-USD", 101'234.56, "101,234.56"},
                          Case{"TICK:BTC-USD", 101'234.56, "101,234.56"}, Case{"ETH-USD", 3.45678, "3.4568"},
                          Case{"PEPE-USD", .00000504, "0.0000050400"}, Case{"DUST-USD", 1.2345e-9, "0.000000001235"}}) {
        SCOPED_TRACE(c.symbol);
        PriceBadges b;
        b.show(c.symbol);
        for (const double share : {.0007, .0113, .31, .9}) {
            b.draw(badgeFrame(c.price, c.price * share));
            EXPECT_EQ(b.last(), c.text) << share;
        }
        EXPECT_EQ(b.layers.lastPriceLabel.formats(), 1u) << "a zoom does not write the same price again";
    }
    PriceUnits::instance().observe("PEPE-USD", .00000504);
    PriceBadges b;
    b.show("PEPE-USD");
    b.draw(badgeFrame(.00000504, .000001));
    EXPECT_EQ(b.last(), "5.0400") << "in its unit";
    PriceUnits::instance().clearForTest();
}

TEST(PriceBadges, APennyStocksPointerStillReadsItsPriceAtTheClosestZoom) {
    CrosshairApp app;
    PriceBadges b;
    b.show("EQ:PENNY");
    b.hover(QEvent::HoverMove, {200, 100});
    for (const double span : {6.4e-2, 1.43e-7, 1.43e-8, 1.43e-9}) {
        SCOPED_TRACE(span);
        b.draw(badgeFrame(0.0715, span));
        ASSERT_TRUE(b.layers.crosshair.priceBadge().shown());
        EXPECT_NEAR(QString::fromStdString(b.pointed()).toDouble(), b.layers.crosshair.drawn().price, span / 100)
            << b.pointed();
        EXPECT_EQ(b.last(), "0.071500");
    }
}

// The free pointer reads a position, not a trade: to the decimal place one pixel resolves.
TEST(PriceBadges, AStocksPointerReadsToTheDecimalPlaceAPixelResolves) {
    CrosshairApp app;
    PriceBadges b;
    b.show("EQ:AAPL");
    b.hover(QEvent::HoverMove, {200, 100});
    const auto capacity = b.layers.crosshair.priceBadge().capacityBytes();
    struct Case { double span; int decimals; };
    for (const auto& c : {Case{0.1, 4}, Case{2, 3}, Case{11.53, 2}, Case{47.3, 1}, Case{1000, 0}}) {
        SCOPED_TRACE(c.span);
        const auto frame = badgeFrame(1345.67001342773, c.span);
        b.draw(frame);
        const auto at = b.pointed();
        const double price = b.layers.crosshair.drawn().price;
        const auto dot = at.find('.');
        EXPECT_EQ(dot == at.npos ? 0 : int(at.size() - dot - 1), c.decimals) << at;
        EXPECT_NEAR(QString::fromStdString(at).remove(',').toDouble(), price, 0.5 * std::pow(10, -c.decimals) + 1e-9);
        EXPECT_EQ(at[1], ',') << at;
        b.hover(QEvent::HoverMove, {200, 101});
        b.draw(frame);
        EXPECT_NE(b.pointed(), at) << "the next pixel reads another price";
        b.hover(QEvent::HoverMove, {200, 100});
    }
    EXPECT_EQ(b.layers.crosshair.priceBadge().capacityBytes(), capacity) << "nothing allocated";
}

TEST(PriceBadges, ASuppliedTickDecidesAndWithoutOneEveryInstrumentReadsAlike) {
    CrosshairApp app;
    PriceBadges b;
    b.hover(QEvent::HoverMove, {200, 100});
    const auto pointer = [&] { return b.layers.crosshair.drawn().price; };
    // A real tick decides, whatever the instrument.
    for (const char* symbol : {"EQ:AAPL", "BTC-USD", "TICK:BTC-USD"}) {
        SCOPED_TRACE(symbol);
        b.show(symbol);
        for (const double tick : {0.0001, 0.05, 0.5, 1.}) {
            b.draw(badgeFrame(1345.67001342773, 300 * tick / 4, tick));
            EXPECT_EQ(b.last(), withDecimalsOf(1345.67001342773, tick));
            EXPECT_EQ(b.pointed(), withDecimalsOf(pointer(), tick));
        }
    }
    // No tick: a row is 0.0384... here, which is no price's precision.
    const auto frame = badgeFrame(345.67001342773, 11.53);
    for (const char* symbol : {"EQ:AAPL", "BTC-USD", "TICK:BTC-USD"}) {
        SCOPED_TRACE(symbol);
        b.show(symbol);
        b.draw(frame);
        EXPECT_EQ(b.last(), "345.67");
        EXPECT_EQ(b.pointed(), withDecimalsOf(pointer(), 0.01));
    }
    // A scaled pair keeps its unit.
    PriceUnits::instance().clearForTest();
    PriceUnits::instance().observe("PEPE-USD", 0.00000504);
    b.show("PEPE-USD");
    b.draw(badgeFrame(0.00000504, 300 * 1e-8 / 4, 1e-8));
    EXPECT_EQ(b.last(), "5.04");
    PriceUnits::instance().clearForTest();
}

// The pointer, the camera and the price all stay: only the instrument changes.
TEST(PriceBadges, SwitchingTheInstrumentRereadsBothBadgesUnderAStillPointer) {
    CrosshairApp app;
    PriceUnits::instance().clearForTest();
    PriceUnits::instance().observe("TINY-USD", 0.00504); // shown in thousandths
    PriceBadges b;
    b.show("TINY-USD");
    b.hover(QEvent::HoverMove, {200, 100}); // the only pointer event
    const auto frame = badgeFrame(0.00504, 0.001);
    b.draw(frame);
    const auto pointed = b.pointed();
    EXPECT_EQ(b.last(), "5.0400");
    EXPECT_TRUE(QString::fromStdString(pointed).startsWith("5.")) << pointed;
    const auto plain = withDecimalsOf(b.layers.crosshair.drawn().price, 1e-6);
    for (int round = 0; round < 2; ++round) {
        SCOPED_TRACE(round);
        for (const char* stock : {"EQ:AAPL", "EQ:DLTR"}) {
            b.show(stock);
            b.draw(frame);
            EXPECT_EQ(b.last(), "0.0050400") << stock;
            EXPECT_EQ(b.pointed(), plain) << stock;
        }
        b.show("TINY-USD");
        b.draw(frame);
        EXPECT_EQ(b.last(), "5.0400") << "back to the pair's own unit";
        EXPECT_EQ(b.pointed(), pointed);
    }
    PriceUnits::instance().clearForTest();
}

namespace {
// A 400 x 300 px 1m chart whose column x = 200 reads `timeMs`.
chart::ChartFrame zoneFrame(double timeMs) {
    chart::ChartFrame frame;
    auto& cam = frame.context.raster;
    cam.valid = true; cam.dpr = 1; cam.widthDev = 400; cam.heightDev = 300;
    cam.tfMs = 60000; cam.colPxF = 10; cam.tick = 1; cam.rowPxF = 2; cam.topF = 400;
    cam.leftF = timeMs * 10 / 60000 - 200;
    frame.context.itemBounds = QRectF(0, 0, 400, 300);
    frame.context.time.activeTimeframeMs = 60000;
    return frame;
}
std::string readout(const PaneRenderSource& panes) {
    char text[chart::crosshair::kTextCap];
    const auto& r = panes.crosshairTime;
    return {text, size_t(chart::crosshair::formatTime(r.timeMs, r.timeframeMs, r.offsetSeconds, text))};
}
} // namespace

// The pointer never moves: the drawn camera glides across New York's daylight-saving
// changes, and the time readout's wall clock follows each change both ways.
TEST(CrosshairInput, AStillPointerReadsTheRightWallClockAcrossDaylightSavingBothWays) {
    CrosshairApp app;
    CrosshairInput in;
    ASSERT_TRUE(DisplayTime::instance().setZone("America/New_York"));
    constexpr double spring = 1772953200000.0; // 2026-03-08 07:00 UTC: 02:00 EST -> 03:00 EDT
    constexpr double fall = 1793512800000.0;   // 2026-11-01 06:00 UTC: 02:00 EDT -> 01:00 EST
    constexpr double tenMin = 600000;
    in.view.viewPtr()->setViewport(qint64(spring - 3600000), qint64(spring + 3600000), 1, 2);
    in.hover(QEvent::HoverMove, {200, 100}); // the only pointer event
    auto& layer = in.layers.crosshair;
    const auto at = [&](double timeMs) { layer.sync(zoneFrame(timeMs)); return readout(*in.layers.panes); };
    EXPECT_EQ(at(spring - tenMin), "2026-03-08 01:50");
    EXPECT_EQ(at(spring + tenMin), "2026-03-08 03:10") << "forward into EDT";
    EXPECT_EQ(at(spring - tenMin), "2026-03-08 01:50") << "and back into EST";
    // A timeframe switch or follow moves the window far under the still pointer.
    in.view.viewPtr()->setViewport(qint64(fall - 3600000), qint64(fall + 3600000), 1, 2);
    EXPECT_EQ(at(fall - tenMin), "2026-11-01 01:50") << "EDT";
    EXPECT_EQ(at(fall + tenMin), "2026-11-01 01:10") << "EST: the repeated hour";
    EXPECT_EQ(at(fall - tenMin), "2026-11-01 01:50");
    ASSERT_TRUE(DisplayTime::instance().setZone("local"));
}

TEST(CrosshairLayer, AFinePriceWiderThanTheAxisExtendsInwardAndStaysAboveTheUnitTag) {
    CrosshairApp app;
    CrosshairHarness h;
    h.panes.timeText->setPriceColumn(30); // a narrow price axis
    auto frame = crosshairFrame();
    frame.context.raster.tick = 1e-4; // price = (200 - y) * 0.5e-4, four decimals
    h.layer.setPointer({true, 50, 41.2});
    h.draw(frame);
    EXPECT_EQ(h.price(), "0.0079") << "every digit";
    QRectF pill = h.layer.priceBadge().pill();
    EXPECT_GT(pill.width(), 30);
    EXPECT_LE(pill.right(), 100 + 30) << "inside the window: the badge grows over the plot";
    // A scaled symbol (x1M): the unit tag holds the axis' bottom.
    auto pepe = crosshairFrame();
    pepe.context.raster.tick = 1e-8;
    pepe.context.raster.topF = 0.00000600 / 1e-8 * 2;
    h.layer.setFormat({sentinel::PriceDisplayUnit{6}});
    h.layer.setPointer({true, 50, 79.9});
    h.draw(pepe);
    pill = h.layer.priceBadge().pill();
    ASSERT_TRUE(h.layer.priceBadge().shown());
    EXPECT_LE(pill.bottom(), 80 - chart::CrosshairLayer::kUnitTagReservePx);
    h.layer.setFormat({});
    h.draw(pepe);
    EXPECT_GT(h.layer.priceBadge().pill().bottom(), 80 - chart::CrosshairLayer::kUnitTagReservePx) << "plain: to the bottom";
}

// The badge is opaque and wider than a label. On a candle it can cut two of them, so a label it
// reaches goes whole. A free guide draws over the labels as before.
TEST(PaneFrames, ACandlesTimeLeavesOutWholeAxisLabelsItReachesAndRestoresThem) {
    CrosshairApp app;
    QQuickWindow window;
    PaneProvider provider;
    provider.source->mapping = footprintFrame();
    ChartTextAtlas::BuildParams params;
    params.fontPath = testpaths::qsource("resources/fonts/RobotoMono/RobotoMono-Regular.ttf");
    params.fontPx = 48; params.charset = " 0123456789.,:-";
    ASSERT_TRUE(provider.source->atlas.build(params));
    auto& axis = *provider.source->timeText;
    std::vector<TimeAxisText::Tick> ticks{{50, "04:00"}, {125, "08:00"}, {200, "12:00"}, {275, "16:00"}, {350, "20:00"}};
    axis.publish(ticks, .25f);
    PaneTestItem item;
    item.setParentItem(window.contentItem()); item.setKind(ChartPaneItem::TimeAxis);
    item.setSize({400, 24});
    item.setMappingProvider(&provider);
    std::unique_ptr<QSGNode> root(item.updatePaintNode(nullptr, nullptr));
    const auto pill = [&] {
        return quadRect(*static_cast<QSGGeometryNode*>(root->lastChild()->firstChild())->geometry(), 0);
    };
    // The characters the pane submitted for each tick, for the cursor it was given.
    const auto drawn = [&](const chart::crosshair::TimeReadout& cursor) {
        provider.source->crosshairTime = cursor;
        window.afterSynchronizing();
        std::vector<int> characters(ticks.size());
        for (const auto& glyph : axis.glyphs)
            for (size_t i = 0; i < ticks.size(); ++i)
                characters[i] += std::abs(glyph.rect.center().x() - ticks[i].position) < 25;
        return characters;
    };
    const auto cursor = [](double x, bool onBar) {
        return chart::crosshair::TimeReadout{true, x, 1766068320000.0, 14'400'000, 0, int(x), onBar};
    };
    const std::vector<int> all{5, 5, 5, 5, 5};
    EXPECT_EQ(drawn({}), all);
    EXPECT_EQ(drawn(cursor(200, false)), all) << "a free guide";
    for (const double dpr : {1., 1.5, 2.}) {
        SCOPED_TRACE(dpr);
        provider.source->mapping.surfaceDpr = provider.source->mapping.raster.dpr = dpr;
        EXPECT_EQ(drawn(cursor(200.3, true)), (std::vector<int>{5, 0, 0, 0, 5})) << "none cut at either edge";
        const QRectF badge = pill();
        EXPECT_GT(badge.left(), 125 - 18) << "the fixture's neighbours must reach under the badge";
        EXPECT_LT(badge.left(), 125 + 18);
        EXPECT_GT(badge.right(), 275 - 18);
        EXPECT_LT(badge.right(), 275 + 18);
        EXPECT_EQ(drawn(cursor(50, true)), (std::vector<int>{0, 0, 5, 5, 5})) << "the badge as clamped to the left edge";
        EXPECT_EQ(drawn(cursor(50, false)), all) << "the same place without a candle";
    }
    // One label just beside the painted badge, one with room to spare.
    drawn(cursor(200, true));
    ticks = {{pill().left() - 18.5, "08:00"}, {pill().right() + 30, "16:00"}};
    axis.publish(ticks, .25f);
    EXPECT_EQ(drawn(cursor(200, true)), (std::vector<int>{0, 5})) << "touching goes, clear stays";
    const auto draws = chart_panes::drawCount(root.get());
    window.afterSynchronizing();
    EXPECT_EQ(chart_panes::drawCount(root.get()), draws) << "a still guide redraws nothing";
    EXPECT_EQ(drawn({}), (std::vector<int>{5, 5})) << "the pointer left";
    item.setParentItem(nullptr);
}

// The corner buttons can cover the end of the time row. Labels and the badge stay clear of them,
// and everything else keeps its place.
TEST(PaneFrames, TimeTextStaysClearOfTheCornerAndKeepsItsPlace) {
    CrosshairApp app;
    QQuickWindow window;
    PaneProvider provider;
    provider.source->mapping = footprintFrame();
    ChartTextAtlas::BuildParams params;
    params.fontPath = testpaths::qsource("resources/fonts/RobotoMono/RobotoMono-Regular.ttf");
    params.fontPx = 48; params.charset = " 0123456789.,:-";
    ASSERT_TRUE(provider.source->atlas.build(params));
    auto& axis = *provider.source->timeText;
    axis.publish(std::vector<TimeAxisText::Tick>{{50, "04:00"}, {200, "12:00"}, {365, "20:00"}}, .25f);
    PaneTestItem item;
    item.setParentItem(window.contentItem()); item.setKind(ChartPaneItem::TimeAxis);
    item.setSize({400, 24});
    item.setMappingProvider(&provider);
    std::unique_ptr<QSGNode> root;
    const auto draw = [&](double corner) {
        item.setGutterWidth(corner);
        root.reset(item.updatePaintNode(root.release(), nullptr));
        window.afterSynchronizing();
        std::vector<QRectF> rects;
        for (const auto& glyph : axis.glyphs) rects.push_back(glyph.rect);
        return rects;
    };
    const auto pill = [&] {
        return quadRect(*static_cast<QSGGeometryNode*>(root->lastChild()->firstChild())->geometry(), 0);
    };
    provider.source->crosshairTime = {true, 395, 1766068320000.0, 60'000, 0, 395, false};
    const auto open = draw(0);
    ASSERT_EQ(open.size(), 15u);
    EXPECT_GT(pill().right(), 390);
    const auto covered = draw(24);
    ASSERT_EQ(covered.size(), 10u) << "the label that reaches the corner goes whole";
    for (size_t i = 0; i < covered.size(); ++i) EXPECT_EQ(covered[i], open[i]);
    EXPECT_LE(pill().right(), 376);
    EXPECT_EQ(draw(0), open) << "and returns";
    item.setParentItem(nullptr);
}

TEST(PaneFrames, ANarrowTimeAxisShowsTheTimeWithoutTheDate) {
    CrosshairApp app;
    QQuickWindow window;
    PaneProvider provider;
    provider.source->mapping = footprintFrame();
    ChartTextAtlas::BuildParams params;
    params.fontPath = testpaths::qsource("resources/fonts/RobotoMono/RobotoMono-Regular.ttf");
    params.fontPx = 48; params.charset = " 0123456789.,:-";
    ASSERT_TRUE(provider.source->atlas.build(params));
    provider.source->timeText->publish(std::vector<TimeAxisText::Tick>{}, .25f);
    PaneTestItem item;
    item.setParentItem(window.contentItem()); item.setKind(ChartPaneItem::TimeAxis);
    item.setSize({90, 24});
    item.setMappingProvider(&provider);
    std::unique_ptr<QSGNode> root(item.updatePaintNode(nullptr, nullptr));
    provider.source->crosshairTime = {true, 45, 1766068325987.0, 60000, 0};
    window.afterSynchronizing();
    const QRectF pill = quadRect(*static_cast<QSGGeometryNode*>(root->lastChild()->firstChild())->geometry(), 0);
    ASSERT_FALSE(pill.isNull());
    EXPECT_GE(pill.left(), 0);
    EXPECT_LE(pill.right(), 90) << "every character inside the clipped pane";
    EXPECT_LT(pill.width(), 60) << "14:32, not 2025-12-18 14:32";
    item.setParentItem(nullptr);
}

// A five-year New York 1D chart (1,826 bars, inside the surface's column limit) holds every
// daylight-saving change, so its last December reads the right date; repeated pointer
// moves inside the covered window build the table once.
TEST(CrosshairInput, AFiveYearWindowKeepsEveryZoneChangeAndBuildsItsTableOnce) {
    CrosshairApp app;
    CrosshairInput in;
    ASSERT_TRUE(DisplayTime::instance().setZone("America/New_York"));
    constexpr qint64 jan2021 = 1609459200000, jan2026 = 1767225600000;
    in.view.viewPtr()->setViewport(jan2021, jan2026, 1, 2);
    const auto [start, end] = in.view.viewPtr()->displayedTimeWindow();
    ASSERT_LE(start, jan2021);
    ASSERT_GE(end, jan2026);
    in.hover(QEvent::HoverMove, {200, 100});
    auto& layer = in.layers.crosshair;
    const auto builds = layer.zone().builds;
    for (int i = 0; i < 20; ++i) in.hover(QEvent::HoverMove, {200.0 + i, 100.0 + i});
    in.view.viewPtr()->setViewport(jan2021 + 86400000, jan2026 + 86400000, 1, 2); // a one-day pan
    in.hover(QEvent::HoverMove, {200, 100}); // back on the column the frames below read
    EXPECT_EQ(layer.zone().builds, builds) << "the cover holds: no transition queries";
    const auto at = [&](double timeMs) { layer.sync(zoneFrame(timeMs)); return readout(*in.layers.panes); };
    EXPECT_EQ(at(1765513800000.0), "2025-12-11 23:30") << "2025-12-12 04:30 UTC is still Dec 11 in EST";
    constexpr double lastChange = 1762063200000.0; // 2025-11-02 06:00 UTC: 02:00 EDT -> 01:00 EST
    EXPECT_EQ(at(lastChange - 600000), "2025-11-02 01:50") << "EDT";
    EXPECT_EQ(at(lastChange + 600000), "2025-11-02 01:10") << "EST";
    EXPECT_EQ(at(1615705200000.0 - 600000), "2021-03-14 01:50") << "the window's first change, EST";
    EXPECT_EQ(at(1615705200000.0 + 600000), "2021-03-14 03:10") << "EDT";
    ASSERT_TRUE(DisplayTime::instance().setZone("local"));
}
