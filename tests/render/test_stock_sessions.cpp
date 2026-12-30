// Stock session shading: where each announced boundary lands, the hours a candle snapshot carries, and
// the one retained mesh a chart surface draws from them. The schedule is synthetic, on real New York clocks.
#include "chart/core/ChartFrame.hpp"
#include "chart/layers/ChartLayers.hpp"
#include "chart/layers/StockSessionLayer.hpp"
#include "datasources/CandleSeriesBuffer.hpp"
#include "render/CandlePixelGeometry.hpp"
#include <QSGGeometryNode>
#include <gtest/gtest.h>
#include <array>
#include <cmath>
#include <limits>
#include <memory>
#include <vector>

namespace {
using Kind = StockSession::Kind;
constexpr int64_t kHour = 3'600'000, k15m = 900'000, k4h = 4 * kHour;
constexpr int64_t kOpen = 1'797'843'600'000; // Mon 2026-12-21 04:00 New York, the first 4h candle's start
constexpr int64_t at(double hours) { return kOpen + int64_t(hours * kHour); }
// Two full days in a row, as equity_feed.py sends them. 5.5 h after 04:00 is the 09:30 open.
std::vector<StockSession> twoDays() {
    return {{at(0), at(5.5), Kind::Premarket}, {at(12), at(16), Kind::AfterHours}, {at(16), at(24), Kind::Overnight},
            {at(24), at(29.5), Kind::Premarket}, {at(36), at(40), Kind::AfterHours}};
}
chart::StockSessionStyle colours(int alpha = 20) {
    chart::StockSessionStyle style;
    style.fill = {QColor(255, 152, 0, alpha), QColor(38, 100, 255, alpha), QColor(213, 0, 255, alpha)};
    return style;
}
chart::ChartFrame frameAt(int64_t start, int64_t end, int64_t tf, double width, double dpr) {
    chart::ChartFrame out;
    auto& f = out.context;
    f.surfaceDpr = dpr;
    f.itemBounds = f.surfaceBounds = {0, 0, width, 200};
    f.time.activeTimeframeMs = tf;
    f.viewport.valid = true;
    f.viewport.timeStart = start;
    f.viewport.timeEnd = end;
    f.raster = chart_raster::computeRaster({start, end, 95, 105, {}, double(tf), 1, width, 200, dpr}, {});
    f.mapping = chart_raster::toMapping(f.raster);
    return out;
}
struct Band {
    Kind kind;
    double left, right;
};
std::vector<Band> bandsIn(const chart::ChartFrame& frame, const std::vector<StockSession>& sessions) {
    const auto& f = frame.context;
    std::vector<Band> out;
    chart::forEachSessionBand(sessions, f.mapping,
                              {0, f.surfaceBounds.right(), f.surfaceDpr, candle_pixels::axisSnap(f.raster).x},
                              [&](const StockSession& s, double left, double right) { out.push_back({s.kind, left, right}); });
    return out;
}
// The rectangles a mesh really paints. Transparent and degenerate quads are leftovers.
struct Quad {
    float left, right, top, bottom;
    std::array<int, 4> rgba;
};
std::vector<Quad> painted(const QSGGeometryNode* mesh) {
    std::vector<Quad> out;
    const auto* geometry = mesh->geometry();
    const auto* v = geometry->vertexDataAsColoredPoint2D();
    for (int i = 0; i + 5 < geometry->vertexCount(); i += 6)
        if (v[i].a && v[i].x != v[i + 5].x)
            out.push_back({v[i].x, v[i + 5].x, v[i].y, v[i + 5].y, {v[i].r, v[i].g, v[i].b, v[i].a}});
    return out;
}
struct LayerRig {
    std::shared_ptr<chart::StockSessionState> state = std::make_shared<chart::StockSessionState>();
    chart::StockSessionLayer layer{state};
    std::unique_ptr<QSGNode> root;
    void draw(const chart::ChartFrame& frame) {
        layer.sync(frame);
        if (!root) root.reset(layer.createContainer());
        layer.render(frame);
    }
};
} // namespace

TEST(StockSessionBands, NineThirtyFallsInsideTheUnsplitEightToNoonCandle) {
    for (const double dpr : {1., 1.5, 2.}) {
        for (const int column : {8, 12, 24, 80}) { // device px per 4h candle. 09:30 is half a pixel off at 12.
            SCOPED_TRACE(::testing::Message() << "dpr=" << dpr << " column=" << column);
            const auto frame = frameAt(at(0), at(48), k4h, 12 * column / dpr, dpr);
            ASSERT_TRUE(candle_pixels::axisSnap(frame.context.raster).x);
            ASSERT_EQ(frame.context.raster.colPx, column);
            const auto& map = frame.context.mapping;
            const auto bands = bandsIn(frame, twoDays());
            ASSERT_EQ(bands.size(), 5u);
            const auto sessions = twoDays();
            for (size_t i = 0; i < bands.size(); ++i) {
                EXPECT_EQ(bands[i].kind, sessions[i].kind);
                // The true time, to the nearest whole device pixel. Never the candle's own edge.
                EXPECT_NEAR(bands[i].left * dpr, std::round(map.timeToScreenX(double(sessions[i].startMs)) * dpr), 1e-6);
                EXPECT_NEAR(bands[i].right * dpr, std::round(map.timeToScreenX(double(sessions[i].endMs)) * dpr), 1e-6);
            }
            const double eight = map.timeToScreenX(double(at(4))), noon = map.timeToScreenX(double(at(8)));
            EXPECT_GT(bands[0].right, eight);
            EXPECT_LT(bands[0].right, noon);
            EXPECT_NEAR((bands[0].right - eight) / (noon - eight), 1.5 / 4, 0.5 / column + 1e-9);
        }
    }
}

TEST(StockSessionBands, NeighboursShareOneEdgeAtRestAndWhileZooming) {
    for (const double dpr : {1., 1.5, 2.}) {
        for (const bool moving : {false, true}) {
            SCOPED_TRACE(::testing::Message() << "dpr=" << dpr << " moving=" << moving);
            auto frame = frameAt(at(0), at(48), k15m, 192 * 7 / dpr, dpr);
            auto& f = frame.context;
            if (moving) { // a zoom glide's fractional columns
                f.raster.free = true;
                f.raster.colPxF = 6.37;
                f.raster.leftF = double(at(0)) * f.raster.colPxF / double(k15m) + 0.4;
                f.mapping = chart_raster::toMapping(f.raster);
            }
            ASSERT_EQ(candle_pixels::axisSnap(f.raster).x, !moving);
            const auto bands = bandsIn(frame, twoDays());
            ASSERT_EQ(bands.size(), 5u);
            EXPECT_EQ(bands[1].right, bands[2].left); // 20:00
            EXPECT_EQ(bands[2].right, bands[3].left); // 04:00
            EXPECT_GT(bands[1].left, bands[0].right) << "regular hours keep their background";
            if (moving) EXPECT_EQ(bands[0].right, f.mapping.timeToScreenX(double(at(5.5)))) << "a moving axis is not snapped";
        }
    }
}

TEST(StockSessionBands, PanningCutsAtThePlotAndSkipsWhatIsOutside) {
    const auto frame = frameAt(at(14), at(26), k15m, 480, 1);
    const auto bands = bandsIn(frame, twoDays());
    ASSERT_EQ(bands.size(), 3u);
    EXPECT_EQ(bands[0].kind, Kind::AfterHours);
    EXPECT_EQ(bands[1].kind, Kind::Overnight);
    EXPECT_EQ(bands[2].kind, Kind::Premarket);
    EXPECT_EQ(bands[0].left, 0);
    EXPECT_EQ(bands[2].right, 480);
    EXPECT_TRUE(bandsIn(frameAt(at(6), at(11), k15m, 480, 1), twoDays()).empty()) << "regular hours only";
    EXPECT_TRUE(bandsIn(frameAt(at(41), at(47), k15m, 480, 1), twoDays()).empty()) << "nothing announced after the last close";
}

TEST(StockSessionBands, UnusableMappingsDrawNothing) {
    const auto good = frameAt(at(0), at(48), k4h, 480, 1);
    ASSERT_FALSE(bandsIn(good, twoDays()).empty());
    for (const double bad : {std::nan(""), std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity()}) {
        for (double TimeAxisMapping::* field : {&TimeAxisMapping::dataStartMs, &TimeAxisMapping::appendMs}) {
            auto frame = good;
            frame.context.mapping.*field = bad;
            EXPECT_TRUE(bandsIn(frame, twoDays()).empty()) << bad;
        }
        auto frame = good;
        frame.context.surfaceDpr = bad;
        EXPECT_TRUE(bandsIn(frame, twoDays()).empty()) << "dpr " << bad;
    }
    auto invalid = good;
    invalid.context.mapping.valid = false;
    EXPECT_TRUE(bandsIn(invalid, twoDays()).empty());
}

TEST(StockSessionBuffer, HoursLiveAndDieWithTheirSnapshot) {
    using Bar = CandleSeriesBuffer::CandleBar;
    CandleSeriesBuffer buffer;
    const Bar first{at(4), at(8), 1, 2, 1, 2, 3}, next{at(8), at(12), 2, 3, 1, 2, 3};
    const auto held = [&](const char* symbol, int64_t tf) {
        const auto hours = buffer.sessions(symbol, tf);
        return std::vector<StockSession>(hours.begin(), hours.end());
    };
    buffer.replaceObserved("EQ:AAPL", k4h, {first}, twoDays());
    EXPECT_EQ(held("EQ:AAPL", k4h), twoDays());
    EXPECT_TRUE(held("EQ:AAPL", k15m).empty());
    EXPECT_TRUE(held("EQ:MSFT", k4h).empty());
    ASSERT_TRUE(buffer.extendObserved("EQ:AAPL", k4h, {next}));
    EXPECT_EQ(held("EQ:AAPL", k4h), twoDays()) << "a new candle does not end the schedule";
    buffer.replaceObserved("EQ:AAPL", k4h, {first});
    EXPECT_TRUE(held("EQ:AAPL", k4h).empty()) << "a page without hours takes the old ones away";
    buffer.replaceObserved("EQ:AAPL", k4h, {first}, twoDays());
    buffer.replaceObserved("EQ:AAPL", k4h, {}, twoDays());
    EXPECT_TRUE(held("EQ:AAPL", k4h).empty()) << "no candles, no hours";
    buffer.replaceObserved("EQ:AAPL", k4h, {first}, twoDays());
    buffer.discardSeries("EQ:AAPL", k4h);
    EXPECT_TRUE(held("EQ:AAPL", k4h).empty());
}

TEST(StockSessionState, OnePublicationReachesBothSurfacesOnce) {
    chart::StockSessionState state;
    EXPECT_FALSE(state.publish({}, 0)) << "nothing selected, nothing changed";
    EXPECT_TRUE(state.publish(twoDays(), k4h));
    EXPECT_FALSE(state.publish(twoDays(), k4h)) << "the same page again asks for no frame";
    EXPECT_TRUE(state.setStyle(colours()));
    EXPECT_FALSE(state.setStyle(colours()));
    EXPECT_TRUE(state.current().sessions.empty()) << "the render side changes only in sync";
    state.sync(); // the price plot, or the Volume pane
    state.sync(); // the other one, in the same frame
    EXPECT_EQ(state.revision(), 1u);
    EXPECT_EQ(state.current().sessions, twoDays());
    EXPECT_TRUE(state.publish(twoDays(), k15m)) << "the same hours for another interval";
    EXPECT_TRUE(state.publish({}, 0));
    state.sync();
    EXPECT_EQ(state.revision(), 2u);
    EXPECT_TRUE(state.current().sessions.empty());
}

TEST(StockSessionLayer, SitsWithTheFieldsBehindVolumeAndCandles) {
    chart::ChartLayers layers;
    EXPECT_TRUE(layers.registry.precedes("heatmap", "stockSessions"));
    EXPECT_TRUE(layers.registry.precedes("stockSessions", "footprintCells"));
    EXPECT_LT(chart::depth(chart::ChartDepth::Fields), chart::depth(chart::ChartDepth::Volume));
}

TEST(StockSessionLayer, PaintsEachBandOnceInItsOwnColourOverTheWholePlotHeight) {
    LayerRig rig;
    const auto frame = frameAt(at(0), at(48), k4h, 480, 1);
    rig.draw(frame);
    EXPECT_FALSE(rig.root) << "no node before there are hours";
    rig.state->setStyle(colours());
    rig.state->publish(twoDays(), k4h);
    rig.draw(frame);
    ASSERT_TRUE(rig.root);
    const auto quads = painted(rig.layer.mesh());
    ASSERT_EQ(quads.size(), 5u);
    // Premultiplied #FF9800, #2664FF and #D500FF at alpha 20.
    const std::array<int, 4> pre{20, 11, 0, 20}, post{2, 7, 20, 20}, night{16, 0, 20, 20};
    const std::array expected{pre, post, night, pre, post};
    for (size_t i = 0; i < quads.size(); ++i) {
        EXPECT_EQ(quads[i].rgba, expected[i]) << i;
        EXPECT_EQ(quads[i].top, 0);
        EXPECT_EQ(quads[i].bottom, 200);
        if (i) EXPECT_GE(quads[i].left, quads[i - 1].right) << "never two coats";
    }
    EXPECT_FLOAT_EQ(quads[0].right, 55); // 5.5 h at 40 px per 4 h
    EXPECT_FLOAT_EQ(quads[1].left, 120);
    EXPECT_FLOAT_EQ(quads[4].right, 400);
}

TEST(StockSessionLayer, OpacityZeroHidesOnlyThatBandAndTheSwitchHidesAll) {
    LayerRig rig;
    const auto frame = frameAt(at(0), at(48), k4h, 480, 1);
    auto style = colours();
    style.fill[size_t(Kind::Overnight)].setAlpha(0);
    rig.state->setStyle(style);
    rig.state->publish(twoDays(), k4h);
    rig.draw(frame);
    ASSERT_TRUE(rig.root);
    EXPECT_EQ(painted(rig.layer.mesh()).size(), 4u);
    rig.state->setStyle({}); // the master switch: every fill transparent
    rig.draw(frame);
    EXPECT_TRUE(painted(rig.layer.mesh()).empty());
    rig.state->setStyle(colours());
    rig.draw(frame);
    EXPECT_EQ(painted(rig.layer.mesh()).size(), 5u);
    LayerRig off;
    off.state->publish(twoDays(), k4h);
    off.draw(frame);
    EXPECT_FALSE(off.root) << "switched off from the start: no node at all";
}

TEST(StockSessionLayer, AnotherIntervalOrAnInvalidFrameShowsNoStaleBand) {
    LayerRig rig;
    rig.state->setStyle(colours());
    rig.state->publish(twoDays(), k4h);
    const auto good = frameAt(at(0), at(48), k4h, 480, 1);
    rig.draw(good);
    ASSERT_EQ(painted(rig.layer.mesh()).size(), 5u);
    rig.draw(frameAt(at(0), at(48), k15m, 1920, 1));
    EXPECT_TRUE(painted(rig.layer.mesh()).empty()) << "the chart switched first";
    rig.draw(good);
    ASSERT_EQ(painted(rig.layer.mesh()).size(), 5u);
    auto blind = good;
    blind.context.viewport.valid = false;
    rig.draw(blind);
    EXPECT_TRUE(painted(rig.layer.mesh()).empty());
    rig.draw(good);
    rig.state->publish({}, 0);
    rig.draw(good);
    EXPECT_TRUE(painted(rig.layer.mesh()).empty()) << "another symbol took over";
}

TEST(StockSessionLayer, PansRewriteOneRetainedMeshAndPriceMovesNothing) {
    LayerRig rig;
    rig.state->setStyle(colours());
    rig.state->publish(twoDays(), k15m);
    const auto frame = frameAt(at(0), at(48), k15m, 1920, 1);
    rig.draw(frame);
    ASSERT_TRUE(rig.root);
    const void* storage = rig.layer.mesh()->geometry()->vertexData();
    const auto rebuilds = rig.layer.rebuilds();
    for (int i = 0; i < 10; ++i) rig.draw(frame);
    EXPECT_EQ(rig.layer.rebuilds(), rebuilds) << "a still chart does no work";
    auto price = frame;
    price.context.mapping.dataMaxPrice += 3;
    price.context.mapping.srcRect.moveTop(2);
    rig.draw(price);
    EXPECT_EQ(rig.layer.rebuilds(), rebuilds) << "only time moves a session";
    for (int step = 1; step <= 40; ++step) {
        const auto shift = step * k15m;
        rig.draw(frameAt(at(0) + shift, at(48) + shift, k15m, 1920, 1));
        ASSERT_EQ(rig.layer.rebuilds(), rebuilds + uint64_t(step));
        ASSERT_EQ(rig.layer.mesh()->geometry()->vertexData(), storage) << "step " << step;
    }
}

TEST(StockSessionLayer, StopsAtTheValueAxisAndSurvivesARebuiltScene) {
    LayerRig rig;
    rig.state->setStyle(colours());
    rig.state->publish(twoDays(), k4h);
    auto frame = frameAt(at(0), at(39), k4h, 480, 1);
    frame.context.itemBounds.setWidth(470); // the plot ends here, the gutter follows
    rig.draw(frame);
    ASSERT_TRUE(rig.root);
    auto quads = painted(rig.layer.mesh());
    ASSERT_EQ(quads.size(), 5u);
    EXPECT_EQ(quads.back().right, 470);
    rig.root.reset();
    rig.layer.onRootRebuilt();
    EXPECT_EQ(rig.layer.mesh(), nullptr);
    rig.draw(frame);
    ASSERT_TRUE(rig.root);
    EXPECT_EQ(painted(rig.layer.mesh()).size(), 5u) << "the next root draws without a new publication";
}
