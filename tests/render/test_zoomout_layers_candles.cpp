#include "TimeZoomOutFixture.hpp"
#include "chart/core/FrameProducer.hpp"
#include "chart/core/FrameAck.hpp"
#include "mainwindow/ChartAgentPort.hpp"
#include "chart/shell/LayerVisibility.hpp"
#include "chart/feeds/FlowFeed.hpp"
#include "chart/feeds/CvdFeed.hpp"
#include "chart/layers/ProfileLayer.hpp"
#include "render/CandlestickOverlayItem.hpp"
#include "render/CandlePixelGeometry.hpp"
#include "render/ChartTextRenderer.hpp"
#include "render/ChartTextAtlas.hpp"
#include "ProfileRenderFixture.hpp"
#include <QGuiApplication>
#include <QSGGeometryNode>

namespace {
TEST_F(ZoomOut, AgentViewportReportsTheActualSubpixelColumnScale) {
    chart::FrameAck ack;
    ChartAgentPort port(controller, published, ack, [] {});
    for (double dpr : {1., 1.1, 2.}) {
        reset(1920, dpr);
        view.setViewport(0, 8192LL * env.tf, 50, 150);
        MappingFrameContext frame;
        frame.raster = controller.camera().restCameraNow(false);
        ASSERT_LT(frame.raster.colPxF, 1);
        published.publish(frame);
        const auto snapshot = port.snapshot();
        ASSERT_TRUE(snapshot.drawn);
        EXPECT_DOUBLE_EQ(snapshot.drawn->colPx, frame.raster.colPxF);
        const auto drawn = AgentApi::viewportJson(snapshot)["data"].toObject()["drawn"].toObject();
        EXPECT_DOUBLE_EQ(drawn["colPx"].toDouble(), frame.raster.colPxF);
    }
}

// The real heatmap still exports its old density clamp until it can suspend requests
// and rendering. This matrix exercises the camera after that clamp is released.
TEST_F(ZoomOut, AllEightLayerCombinationsShareTheCameraMaximum) {
    chart::LayerVisibility layers;
    for (int mask = 0; mask < 8; ++mask) {
        layers.setHeatmapEnabled(mask & 1);
        layers.setFootprintEnabled(mask & 2);
        layers.setProfilesEnabled(mask & 4);
        ASSERT_EQ(layers.heatmapEnabled(), bool(mask & 1));
        ASSERT_EQ(layers.footprintEnabled(), bool(mask & 2));
        ASSERT_EQ(layers.profilesEnabled(), bool(mask & 4));
        for (double width : {1920., 2560.}) for (double dpr : {1., 1.1, 2.}) for (int64_t tf : {60000, 3600000}) {
            SCOPED_TRACE(testing::Message() << mask << '/' << width << '/' << dpr << '/' << tf);
            reset(width, dpr, tf);
            controller.zoom().zoomTimeClicks(-100, width / 2);
            controller.zoomGlide().land();
            expectCap();
            struct Tick : chart::ITickAuthority {
                void chooseTickForView(const heatmap::gpu::ViewWindow&) override {}
                double tickPrice() const override { return 1; }
                void noteRaster(int, int, double) override {}
            } tick;
            chart::FrameProducer producer;
            const auto inputs = controller.frameInputs({0, 0, width, 400}, dpr, tf, [] { return 0; },
                {layers.heatmapEnabled(), layers.footprintEnabled(), 0});
            const auto& frame = producer.produce(inputs, tick, published);
            ASSERT_TRUE(frame.context.raster.valid);
            EXPECT_NEAR(frame.context.mapping.viewEndMs - frame.context.mapping.viewStartMs, 8192.0 * tf, .01);
        }
    }
}

class CandleFrameProvider final : public QObject, public ITimeAxisMappingProvider {
    Q_OBJECT
    Q_INTERFACES(ITimeAxisMappingProvider)
public:
    MappingFrameContext frame;
    QObject* viewNotifications() override { return this; }
    MappingFrameContext currentFrameContext() const override { return frame; }
    TimeAxisMapping currentTimeAxisMapping() const override { return frame.mapping; }
signals:
    void viewportChanged();
    void panVisualOffsetChanged();
    void timeframeChanged();
};
class CandleGeometry final : public CandlestickOverlayItem {
public:
    using CandlestickOverlayItem::updatePaintNode;
};

TEST(ZoomOutCandles, SubpixelGeometryMergesEveryBarIntoOnePixelOhlc) {
    constexpr int64_t tf = 60000, start = 600000000;
    for (double dpr : {1., 1.1, 2.}) for (int style : {0, 1}) {
        CandleFrameProvider provider;
        auto& frame = provider.frame;
        frame.surfaceDpr = dpr;
        frame.activeTimeframeMs = tf;
        frame.viewportValid = true;
        frame.viewportTimeStart = start;
        frame.viewportTimeEnd = start + 16 * tf;
        frame.raster = chart_raster::continuousRaster({start, start + 16 * tf, 0, 120, {}, double(tf), 1, 4 / dpr, 120, dpr});
        frame.mapping = chart_raster::toMapping(frame.raster);
        CandleSeriesBuffer buffer;
        for (int i = 0; i < 16; ++i)
            buffer.applyUpdate("BTC-USD", tf, {start + i * tf, start + (i + 1) * tf,
                20.0 + i, 80.0 + i, 5.0 + i, 30.0 + i, double(i + 1)}, i + 1, true);
        CandleGeometry item;
        item.setSize({4 / dpr, 120}); item.setSymbol("BTC-USD"); item.setTimeframeMs(tf);
        item.setCandleBuffer(&buffer); item.setMappingProvider(&provider); item.setCandleStyle(style);
        item.setWickWidth(3); // compressed OHLC still owns exactly one pixel
        std::unique_ptr<QSGNode> root(item.updatePaintNode(nullptr, nullptr));
        auto* wicks = static_cast<QSGGeometryNode*>(root->childAtIndex(0))->geometry();
        auto* bodies = static_cast<QSGGeometryNode*>(root->childAtIndex(1))->geometry();
        ASSERT_EQ(wicks->vertexCount(), 4 * 6);
        ASSERT_EQ(bodies->vertexCount(), 4 * 6);
        const auto* w = wicks->vertexDataAsColoredPoint2D();
        const auto* b = bodies->vertexDataAsColoredPoint2D();
        for (int pixel = 0; pixel < 4; ++pixel) {
            const int first = pixel * 4, last = first + 3;
            const auto expected = candle_pixels::body(0, 1 / dpr,
                frame.mapping.priceToScreenY(20 + first), frame.mapping.priceToScreenY(30 + last),
                dpr, false, candle_pixels::axisSnap(frame.raster).y);
            EXPECT_FLOAT_EQ(b[pixel * 6].x, float(pixel / dpr));
            EXPECT_FLOAT_EQ(b[pixel * 6 + 2].x, float((pixel + 1) / dpr));
            EXPECT_FLOAT_EQ(b[pixel * 6].y, expected.y.lo);
            EXPECT_FLOAT_EQ(b[pixel * 6 + 1].y, expected.y.hi);
            EXPECT_FLOAT_EQ(w[pixel * 6].y, float(frame.mapping.priceToScreenY(80 + last)));
            EXPECT_FLOAT_EQ(w[pixel * 6 + 1].y, float(frame.mapping.priceToScreenY(5 + first)));
            EXPECT_FLOAT_EQ(w[pixel * 6].x, b[pixel * 6].x);
            EXPECT_FLOAT_EQ(w[pixel * 6 + 2].x, b[pixel * 6 + 2].x);
        }
    }
}

TEST(ZoomOutCandles, AggregationPreservesPartialEdgesGapsVolumeAndChronologicalOhlc) {
    const auto cam = chart_raster::continuousRaster({150, 1750, 0, 120, {}, 100, 1, 4, 120, 1});
    const auto mapping = chart_raster::toMapping(cam);
    const std::vector<CandleOverlayBar> source{
        {100, 200, 40, 80, 10, 50, 1}, {200, 300, 50, 70, 5, 30, 2},
        {900, 1000, 60, 90, 20, 70, 4}, {1700, 1800, 70, 95, 15, 45, 8}};
    std::vector<CandleOverlayBar> merged;
    candle_pixels::aggregateColumns(source, mapping, 1, merged);
    ASSERT_EQ(merged.size(), 3u);
    EXPECT_EQ(merged[0].open, 40); EXPECT_EQ(merged[0].close, 30);
    EXPECT_EQ(merged[0].high, 80); EXPECT_EQ(merged[0].low, 5);
    EXPECT_EQ(merged[0].volume, 3); EXPECT_EQ(merged[0].timeEndMs, 300);
    EXPECT_EQ(merged[1].timeStartMs, 900); EXPECT_EQ(merged[2].timeStartMs, 1700);
    const auto* storage = merged.data();
    candle_pixels::aggregateColumns(source, mapping, 1, merged);
    EXPECT_EQ(merged.data(), storage) << "reuse allocation after warmup";
}

TEST(ZoomOutLayers, FootprintCvdAndProfilesKeepTheirLodAt8192Intervals) {
    for (int64_t tf : {60000, 3600000}) for (double dpr : {1., 1.1, 2.}) {
        const int64_t start = profile_scene::Start;
        MappingFrameContext frame;
        frame.activeTimeframeMs = tf;
        frame.raster = chart_raster::computeRaster({start, start + 8192 * tf, 99960, 100360,
            {}, double(tf), 10, 1920, 400, dpr}, {});
        ASSERT_NEAR(frame.raster.drawnEndMs - frame.raster.drawnStartMs, 8192.0 * tf, .01);
        frame.mapping = chart_raster::toMapping(frame.raster);
        FlowSeriesBuffer::Series series;
        for (int i = -1; i <= 8192; ++i) {
            const int64_t at = start + i * tf;
            auto& bar = series.bars[at].bar;
            bar.startMs = at; bar.timeframeMs = tf; bar.nativeTick = 10; bar.baseScale = 1;
            bar.lowRow = 10000; bar.delta = 1; bar.rows.push_back({0, 2, 3});
        }
        auto flow = std::make_unique<chart::FlowSnapshot>();
        const auto stage = chart::footprintLod(frame.raster.colPxF / dpr, frame.raster.rowPxF / dpr);
        EXPECT_EQ(stage, chart::FootprintStage::Strip);
        ASSERT_TRUE(chart::FlowFeed::bin(*flow, series, frame, stage));
        EXPECT_EQ(flow->truncatedBars, 0);
        EXPECT_GE(flow->barCount, 8192);
        EXPECT_LE(flow->cellCount, chart::FlowSnapshot::kMaxCells);
        auto cvd = std::make_unique<chart::CvdSnapshot>();
        for (auto reset : {chart::CvdReset::Visible, chart::CvdReset::Day, chart::CvdReset::Session}) {
            chart::CvdFeed::build(*cvd, series, frame, reset, SessionCalendar::Unit::Day);
            EXPECT_EQ(cvd->series.overflow, 0);
            EXPECT_GE(cvd->series.count, 8192);
            EXPECT_LE(cvd->series.count, heatmap::kMaxChartSurfaceBars);
        }
        chart::ProfileLayer profiles;
        profiles.presentation().enabled = true;
        profiles.mailbox().post(profile_scene::snapshot());
        chart::ChartFrame chartFrame;
        chartFrame.context.raster = frame.raster;
        chartFrame.context.surfaceBounds = {0, 0, 1920, 400};
        chartFrame.context.itemBounds = chartFrame.context.surfaceBounds;
        profiles.sync(chartFrame);
        std::unique_ptr<QSGNode> root(profiles.createContainer());
        ChartTextRenderer text; ChartTextAtlas atlas;
        chart::LayerNodeContext context{nullptr, root.get(), text, atlas, false};
        profiles.updateNodes(chartFrame, context);
        // Even subpixel periods keep the selected TPO palette at the column limit.
        EXPECT_TRUE(profiles.squares());
        profiles.presentation().look = profile_render::Look::Blocks;
        profiles.sync(chartFrame);
        profiles.updateNodes(chartFrame, context);
        EXPECT_FALSE(profiles.squares());
    }
}
} // namespace
int main(int argc, char** argv) {
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QGuiApplication app(argc, argv);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
#include "test_zoomout_layers_candles.moc"
