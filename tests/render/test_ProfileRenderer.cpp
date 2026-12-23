#include "ProfileRenderFixture.hpp"
#include "ProfileFixtures.hpp"
#include "datasources/ProfileDataCache.hpp"
#include "render/FrameContextBuilder.hpp"
#include "render/CandlePixelGeometry.hpp"
#include "chart/layers/ChartLayers.hpp"
#include "chart/shell/ChartLookSettings.hpp"
#include "chart/shell/LayerVisibility.hpp"
#include "chart/core/ChartFrame.hpp"
#include "chart/core/ProfilePixelRow.hpp"
#include <QSGGeometryNode>
#include <QSGTransformNode>
#include "chart/core/PublishedFrame.hpp"
#include "chart/core/FrameAck.hpp"
#include "chart/core/ChartViewController.hpp"
#include "mainwindow/ChartAgentPort.hpp"
#include "render/profile/ProfileNode.hpp"
#include "render/profile/ProfileLevelNode.hpp"
#include <QApplication>
#include <QMenu>
#include "widgets/HeaderStripModel.hpp"
#include <QSignalSpy>
#include <QTest>
#include <QQuickWindow>
#include <QSGClipNode>
#include <set>
#include <gtest/gtest.h>

using namespace profile_scene;
namespace pr = profile_render;
namespace {
struct Ports final : chart::IChartEnvironment, chart::ITickOracle, chart::IHeatmapViewSink {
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
chart::ChartFrame frame(const chart_raster::RasterCamera& cam = camera()) {
    chart::ChartFrame f; f.context.raster = cam;
    f.context.surfaceBounds = {0, 0, 640, 240}; f.context.itemBounds = f.context.surfaceBounds;
    return f;
}
TEST(ProfileGeometry, StatisticsClassesStayFixedAtThreeZooms) {
    const auto result = profile_scene::result();
    for (const auto measure : {pr::Measure::Time, pr::Measure::Volume}) {
        const auto& va = (measure == pr::Measure::Time ? result.time : result.volume).valueArea;
        ASSERT_TRUE(va);
        pr::VisibleProfiles cache; pr::Presentation look; look.enabled = true; look.measure = measure;
        const auto publication = snapshot();
        double lastBlock = 0, lastRow = 0;
        for (const auto& cam : {camera(), camera(640, 240, 1, 4, 4000), camera(640, 240, 2, 12, 16000)}) {
            // Same zoom-dependent entry point as ProfileNode, including cached rows.
            cache.update(publication, look, frame(cam).context);
            ASSERT_EQ(cache.entries().size(), 1u);
            const auto& data = cache.entries()[0].rows;
            const auto& projection = cache.entries()[0].projection;
            EXPECT_NE(projection.blockPx, lastBlock); EXPECT_NE(projection.rowPx, lastRow);
            lastBlock = projection.blockPx; lastRow = projection.rowPx;
            ASSERT_TRUE(projection.valid());
            for (size_t r = 0; r < data.values.size(); ++r) {
                const auto absolute = result.profile->data().extent->highRow - int64_t(r);
                const auto want = absolute == va->poc ? pr::RowClass::Poc :
                    absolute >= va->lowRow && absolute <= va->highRow ? pr::RowClass::ValueArea : pr::RowClass::Outside;
                EXPECT_EQ(data.values[r].category, uint32_t(want));
            }
        }
    }
}
TEST(ProfileGeometry, SubpixelRowsConserveEveryRowsCoverage) {
    // Thousands of rows per pixel, uneven phases, distinct classes; no sampling cap.
    for (const double height : {0.4, 0.07, 0.0004}) {
        std::vector<pr::Row> rows(101);
        for (size_t r = 0; r < rows.size(); ++r) rows[r] = {2, uint32_t(r % 3)};
        std::array<double, 3> total{};
        for (int pixel = -1; pixel <= int(std::ceil(rows.size() * height + 0.37)); ++pixel) {
            const double lo = (pixel - 0.37) / height;
            const auto actual = pr::coverage(rows, pr::Measure::Time, 0, {0, lo, 1, 1 / height});
            std::array<double, 3> expected{};
            for (size_t r = 0; r < rows.size(); ++r) {
                const double top = 0.37 + r * height;
                expected[r % 3] += std::max(0.0, std::min(double(pixel + 1), top + height) - std::max(double(pixel), top));
            }
            for (size_t c = 0; c < 3; ++c) { EXPECT_NEAR(actual[c], expected[c], 1e-10); total[c] += actual[c]; }
        }
        for (size_t c = 0; c < 3; ++c) EXPECT_NEAR(total[c], (c < 2 ? 34 : 33) * height, 1e-10);
    }
}
TEST(ProfileGeometry, PeriodGapFadesAndVolumeStaysContinuous) {
    EXPECT_DOUBLE_EQ(pr::gapPixels(8), 1); EXPECT_DOUBLE_EQ(pr::gapPixels(6), 1);
    EXPECT_DOUBLE_EQ(pr::gapPixels(4), .5); EXPECT_DOUBLE_EQ(pr::gapPixels(2), 0);
    EXPECT_DOUBLE_EQ(pr::gapPixels(.1), 0);
    const pr::Row row{3, 0};
    EXPECT_NEAR(pr::coverage({&row, 1}, pr::Measure::Time, 1. / 6, {0, 0, 3, 1})[0], 5. / 6, 1e-12);
    EXPECT_DOUBLE_EQ(pr::coverage({&row, 1}, pr::Measure::Volume, 1. / 6, {0, 0, 3, 1})[0], 1);
}
TEST(ProfileGeometry, SubpixelPocOccupiesOneFullColourPixel) {
    pr::Rows rows; rows.values.assign(11, {4, uint32_t(pr::RowClass::ValueArea)});
    rows.poc = 5; rows.values[4].category = uint32_t(pr::RowClass::Poc);
    for (const double height : {0.8, 0.07, 0.0004, 1.0, 2.0}) {
        for (const double phase : {0.0, 0.37, 0.99}) {
            int promoted = 0;
            for (int pixel = -1; pixel < int(std::ceil(phase + rows.values.size() * height)) + 1; ++pixel) {
                const QRectF box(0, (pixel - phase) / height, 1, 1 / height);
                const auto base = pr::coverage(rows.values, pr::Measure::Time, 0, box);
                const auto actual = pr::pixelCoverage(rows, pr::Measure::Time, 0, box);
                const double centre = phase + 4.5 * height;
                if (height < 1 && pixel <= centre && centre < pixel + 1) {
                    EXPECT_DOUBLE_EQ(actual[2], 1); EXPECT_DOUBLE_EQ(actual[1], 0); ++promoted;
                } else EXPECT_EQ(actual, base);
            }
            EXPECT_EQ(promoted, height < 1 ? 1 : 0);
        }
    }
    // The readability rule does not extend the POC horizontally past its row bar.
    EXPECT_DOUBLE_EQ(pr::pixelCoverage(rows, pr::Measure::Volume, 0, {5, 0, 1, 10})[2], 0);
}
TEST(ProfileGeometry, OnlyRecordedBuildingSessionMarksItsLiveRightEdge) {
    const auto scene = snapshot(true);
    pr::VisibleProfiles cache; pr::Presentation look; look.enabled = true;
    auto f = frame();
    f.context.presentationTimeMs = Start + Day / 2; // the captured wall clock is inside the building day
    f.context.raster = chart_raster::continuousRaster({Start - Day, Start + 2 * Day, 99960, 100360,
        {}, double(p::DefaultPeriodLen), 10, 640, 240, 2});
    cache.update(scene, look, f.context);
    ASSERT_EQ(cache.entries().size(), 3u);
    const auto& hole = cache.entries()[0]; const auto& live = cache.entries()[1]; const auto& empty = cache.entries()[2];
    EXPECT_TRUE(hole.source->data().coverage.hasHoles()); EXPECT_FALSE(hole.rows.building);
    EXPECT_TRUE(hole.projection.valid()); EXPECT_LT(hole.projection.liveEdge, 0);
    EXPECT_TRUE(live.rows.building); EXPECT_TRUE(live.source->data().coverage.hasHoles());
    EXPECT_DOUBLE_EQ(live.projection.liveEdge, 47 + 1. / 15); // last fixture bar: 11:45, ends at 11:46
    EXPECT_TRUE(empty.rows.values.empty()); EXPECT_FALSE(empty.projection.valid());
    EXPECT_LT(empty.projection.liveEdge, 0);
    EXPECT_EQ(chart::ProfileFeed::resultJson({hole.source, {}, {}})["coverage"].toObject()["state"].toString(), "hole");
    f.context.presentationTimeMs = Start + 3 * Day / 4;
    cache.update(scene, look, f.context);
    EXPECT_DOUBLE_EQ(cache.entries()[1].projection.liveEdge, 47 + 1. / 15); // clock cannot move data
    auto advanced = std::make_shared<ProfileSnapshot>(*scene);
    advanced->profiles[1].lastDataMinuteEndMs = Start + 3 * Day / 4;
    cache.update(advanced, look, f.context);
    EXPECT_DOUBLE_EQ(cache.entries()[1].projection.liveEdge, 72);
    EXPECT_EQ(cache.rebuilds(), 3u); // metadata-only publication changes uniforms, not row arrays
}
namespace {
// Yesterday and today as calendar sessions; both read as building with trades (a cold load or a
// reconnect while yesterday's history chunks still arrive). Marks per session for a wall clock.
std::vector<double> liveMarks(int64_t now, bool todayTraded) {
    auto scene = std::make_shared<ProfileSnapshot>(); scene->symbol = "BTC-USD";
    scene->profiles.push_back(profile_scene::result(Start - Day, Coverage::Building));
    scene->profiles.push_back(profile_scene::result(Start, todayTraded ? Coverage::Building : Coverage::Empty));
    pr::VisibleProfiles cache; pr::Presentation look; look.enabled = true;
    auto f = frame();
    f.context.presentationTimeMs = now;
    f.context.raster = chart_raster::continuousRaster({Start - Day, Start + Day, 99960, 100360,
        {}, double(p::DefaultPeriodLen), 10, 640, 240, 1});
    cache.update(scene, look, f.context);
    std::vector<double> out;
    for (const auto& entry : cache.entries()) out.push_back(entry.projection.liveEdge);
    return out;
}
}
TEST(ProfileRenderer, OnlyTheSessionHoldingTheWallClockCarriesTheLiveMark) {
    // 01:10 into today (the data layer's live-from may sit six hours back, in yesterday): only
    // today may be marked; yesterday never, though it holds trades and reads as building.
    const auto earlyToday = Start + 70 * p::MinuteMs;
    auto marks = liveMarks(earlyToday, true);
    ASSERT_EQ(marks.size(), 2u);
    EXPECT_LT(marks[0], 0) << "yesterday is never live after midnight";
    EXPECT_GE(marks[1], 0) << "today, which holds the wall clock, keeps its mark";
    // Reconnect with live state cleared, or today without a trade yet: no mark anywhere.
    marks = liveMarks(earlyToday, false);
    ASSERT_EQ(marks.size(), 2u);
    EXPECT_LT(marks[0], 0);
    EXPECT_LT(marks[1], 0) << "no trade today: nothing to mark";
    // The clock crossing midnight moves eligibility to the new day.
    marks = liveMarks(Start - p::MinuteMs, true);
    EXPECT_GE(marks[0], 0); EXPECT_LT(marks[1], 0);
    marks = liveMarks(Start + p::MinuteMs, true);
    EXPECT_LT(marks[0], 0); EXPECT_GE(marks[1], 0);
}
TEST(ProfileLayer, DataMinuteEdgeWithEpochFrameClock) {
    namespace pf = profile_fixture;
    ProfileDataCache producer; pf::f::FlowChunkCache chunks;
    const auto latest = Start + 3 * p::HourMs + 7 * p::MinuteMs;
    producer.live("BTC-USD", {pf::bar(latest, 3, 2, 100120), 1, false, false});
    auto publication = std::make_shared<const ProfileSnapshot>(producer.compose(pf::Grid, {{Start, Start + Day}}, chunks));
    ASSERT_EQ(publication->profiles.size(), 1u);
    ASSERT_EQ(publication->profiles[0].lastDataMinuteEndMs, latest + p::MinuteMs);
    chart::ProfileLayer layer;
    int clockReads = 0;
    layer.presentation().clock = [latest, &clockReads] {
        return ++clockReads == 1 ? latest + 2 * p::MinuteMs + 123 : Start + Day + 123;
    };
    GridViewState view; view.setViewport(Start, Start + Day, 99960, 100360);
    chart::ChartFrame f;
    f.context = FrameContextBuilder::build({0, 0, 640, 240}, 1, p::DefaultPeriodLen, layer.presentation().clock, &view, {});
    ASSERT_EQ(clockReads, 1);
    ASSERT_EQ(f.context.presentationTimeMs, latest + 2 * p::MinuteMs + 123);
    f.context.raster = camera(); // the shell supplies the raster after FrameContextBuilder
    layer.presentation().enabled = true; layer.mailbox().post(publication);
    layer.presentation().look = pr::Look::Blocks; // the GPU block path; the TPO look has its own tests
    layer.sync(f);
    std::unique_ptr<QSGNode> root(layer.createContainer());
    ChartTextRenderer text; ChartTextAtlas atlas;
    chart::LayerNodeContext context{nullptr, root.get(), text, atlas, false};
    for (const auto measure : {pr::Measure::Time, pr::Measure::Volume}) {
        layer.presentation().measure = measure; layer.sync(f); layer.updateNodes(f, context);
        ASSERT_EQ(layer.node()->profiles().entries().size(), 1u);
        EXPECT_DOUBLE_EQ(layer.node()->profiles().entries()[0].projection.liveEdge,
                         double(latest + p::MinuteMs - Start) / p::DefaultPeriodLen);
        EXPECT_EQ(clockReads, 1) << "rendering must not sample the clock again, even across midnight";
    }
    f.context.presentationTimeMs = Start + Day + 123;
    layer.sync(f); layer.updateNodes(f, context);
    EXPECT_LT(layer.node()->profiles().entries()[0].projection.liveEdge, 0);
    EXPECT_EQ(clockReads, 1) << "the captured frame, not a new clock read, clears yesterday's mark";
}
TEST(ProfileGeometry, CommonBlockUnitAndPartialCoverage) {
    auto complete = profile_scene::result(), partial = profile_scene::result(Start, Coverage::Building);
    auto rows = pr::buildRows(complete, pr::Measure::Time), building = pr::buildRows(partial, pr::Measure::Time);
    EXPECT_FALSE(rows.building); EXPECT_TRUE(building.building);
    const auto cam = camera(640, 240, 2, 2);
    auto first = pr::project(rows, complete.profile->data().spec, frame(cam).context, complete.lastDataMinuteEndMs);
    auto spec = complete.profile->data().spec; spec.t0 += Day; spec.t1 += Day;
    auto second = pr::project(rows, spec, frame(cam).context, complete.lastDataMinuteEndMs);
    EXPECT_DOUBLE_EQ(first.blockPx, second.blockPx);
    EXPECT_NEAR(second.rect.left() - first.rect.left(), 320, 1e-6);
}
TEST(ProfileLayer, ClipsQuadAndSceneGraphToPricePane) {
    chart::ProfileLayer layer; layer.presentation().enabled = true;
    layer.presentation().look = pr::Look::Blocks;
    layer.mailbox().post(snapshot());
    auto f = frame(camera(640, 240, 2));
    f.context.surfaceBounds = {15, 20, 640, 240}; f.context.itemBounds = {35, 45, 580, 215};
    layer.sync(f);
    std::unique_ptr<QSGNode> root(layer.createContainer());
    ChartTextRenderer text; ChartTextAtlas atlas;
    chart::LayerNodeContext context{nullptr, root.get(), text, atlas, false};
    layer.updateNodes(f, context);
    auto* clip = static_cast<QSGClipNode*>(root->firstChild());
    EXPECT_TRUE(clip->isRectangular()); EXPECT_EQ(clip->clipRect(), QRectF(35, 45, 580, 215));
    ASSERT_EQ(layer.node()->profiles().entries().size(), 1u);
    const auto& rect = layer.node()->profiles().entries()[0].projection.rect;
    EXPECT_TRUE(clip->clipRect().contains(rect));
    EXPECT_LE(rect.right(), 615); EXPECT_LE(rect.bottom(), 260);
    const auto& entry = layer.node()->profiles().entries()[0];
    const auto& projection = entry.projection;
    const auto& cam = f.context.raster;
    const double sourceX = f.context.surfaceBounds.left() + cam.xDev(Start) / cam.dpr;
    const double sourceY = f.context.surfaceBounds.top() + cam.yDev(entry.rows.highPrice) / cam.dpr;
    EXPECT_NEAR(projection.column, (rect.left() - sourceX) * cam.dpr / projection.blockPx, 1e-10);
    EXPECT_NEAR(projection.row, (rect.top() - sourceY) * cam.dpr / projection.rowPx, 1e-10);
    EXPECT_FALSE(rect.intersects(QRectF(0, 260, 700, 55))); // footer
    EXPECT_FALSE(rect.intersects(QRectF(0, 315, 700, 80))); // CVD
    EXPECT_FALSE(rect.intersects(QRectF(615, 20, 60, 240))); // price axis
}
namespace {
struct TpoRun {
    chart::ProfileLayer layer;
    QQuickWindow window;
    std::unique_ptr<QSGNode> root;
    ChartTextRenderer text; ChartTextAtlas atlas;
    explicit TpoRun(ProfileSnapshotPtr snapshot, pr::Measure measure = pr::Measure::Time) {
        layer.presentation().enabled = true; layer.presentation().measure = measure;
        layer.mailbox().post(std::move(snapshot));
    }
    void draw(const chart::ChartFrame& f) {
        layer.sync(f);
        if (!root) root.reset(layer.createContainer());
        chart::LayerNodeContext context{&window, root.get(), text, atlas, false};
        layer.updateNodes(f, context);
    }
};
}
TEST(ProfileLayer, TpoLookKeepsEngineStatisticsAtThreeZooms) {
    const auto result = profile_scene::result();
    for (const auto measure : {pr::Measure::Time, pr::Measure::Volume}) {
        const auto& va = *(measure == pr::Measure::Time ? result.time : result.volume).valueArea;
        const auto& ib = *result.time.initialBalance;
        TpoRun run(snapshot(), measure);
        std::set<int> groups;
        for (const auto& cam : {camera(), camera(1280, 240, 1, 1, 4000), camera(640, 480, 2, 1, 160)}) {
            run.draw(frame(cam));
            ASSERT_TRUE(run.layer.squares());
            EXPECT_TRUE(run.layer.node()->profiles().entries().empty()) << "no blocks under the squares";
            const auto view = run.layer.tpo().sessionViewForTest(Start);
            ASSERT_TRUE(view);
            groups.insert(view->group);
            const auto& lines = view->lines;
            ASSERT_EQ(lines.count, 5);
            EXPECT_DOUBLE_EQ(lines.lines[0].ticks, double(va.poc) + 0.5);
            EXPECT_DOUBLE_EQ(lines.lines[1].ticks, double(va.highRow + 1));
            EXPECT_DOUBLE_EQ(lines.lines[2].ticks, double(va.lowRow));
            EXPECT_DOUBLE_EQ(lines.lines[3].ticks, double(ib.highRow + 1));
            EXPECT_DOUBLE_EQ(lines.lines[4].ticks, double(ib.lowRow));
            EXPECT_GT(view->histogramBars, 0);
        }
        EXPECT_GT(groups.size(), 1u) << "the zooms must exercise different row groupings";
    }
}
TEST(ProfileLayer, SquaresArePeriodWideAndSqueezeOnlyToKeepTheHistogramSlot) {
    const auto cam = camera(); // one day over 640 px: a 15-minute period is 6.67 px
    const double periodPx = 640.0 / 96;
    const double tpoPx = 640.0 * pr::kTpoShare - tpo::ProfileSplit::innerPeriods * periodPx;
    auto partial = std::make_shared<ProfileSnapshot>(); partial->symbol = "BTC-USD";
    partial->profiles.push_back(profile_scene::result(Start, Coverage::Building)); // 48 periods so far
    TpoRun shortRun(partial); shortRun.draw(frame(cam));
    auto view = shortRun.layer.tpo().sessionViewForTest(Start);
    ASSERT_TRUE(view);
    ASSERT_LE(view->maxCount * periodPx, tpoPx);
    EXPECT_DOUBLE_EQ(view->cellW, periodPx);
    TpoRun fullRun(snapshot()); fullRun.draw(frame(cam));
    view = fullRun.layer.tpo().sessionViewForTest(Start);
    ASSERT_TRUE(view);
    ASSERT_GT(view->maxCount * periodPx, tpoPx);
    EXPECT_LT(view->cellW, periodPx);
    EXPECT_NEAR(view->cellW * view->maxCount, tpoPx, 1e-9) << "the longest row ends where the histogram slot begins";
    // Mirrored histogram: bars hang from the right anchor, four squares before the session end,
    // and the longest reaches the slot's left edge, 2.5 squares after the widest TPO row.
    EXPECT_NEAR(view->slotRight, 640 - tpo::ProfileSplit::outerPeriods * periodPx, 0.5);
    EXPECT_NEAR(view->slotLeft, 640 * pr::kTpoShare, 0.5);
    EXPECT_DOUBLE_EQ(view->barsRight, view->slotRight) << "every bar ends at the right anchor";
    EXPECT_DOUBLE_EQ(view->barsLeft, view->slotLeft) << "the session's longest bar fills the slot";
    EXPECT_GE(view->slotLeft - view->cellW * view->maxCount, 2 * periodPx);
    EXPECT_GT(tpo::ProfileSplit::outerPeriods, tpo::ProfileSplit::innerPeriods)
        << "the gap to the next session reads clearly larger than the TPO-histogram gap";
    // Thirty-minute squares: twice as wide, statistics unchanged.
    TpoRun wide(partial); wide.layer.presentation().periodMs = 30 * p::MinuteMs; wide.draw(frame(cam));
    const auto wideView = wide.layer.tpo().sessionViewForTest(Start);
    ASSERT_TRUE(wideView);
    EXPECT_DOUBLE_EQ(wideView->cellW, 2 * periodPx);
    EXPECT_EQ(wideView->lines, shortRun.layer.tpo().sessionViewForTest(Start)->lines);
}
TEST(ProfileLayer, OnlyExplicitBlocksUseBlocksAndTpoStaysInsideThePricePane) {
    TpoRun run(snapshot());
    auto far = frame(camera(640, 240, 1, 12)); // 12 days: a period is 0.56 px
    far.context.surfaceBounds = {15, 20, 640, 240}; far.context.itemBounds = {35, 45, 580, 215};
    run.draw(far);
    EXPECT_TRUE(run.layer.squares());
    run.layer.presentation().look = pr::Look::Blocks;
    run.draw(far);
    EXPECT_FALSE(run.layer.squares());
    run.layer.presentation().look = pr::Look::Tpo;
    EXPECT_EQ(run.layer.node()->profiles().entries().size(), 1u);
    auto near = frame(camera());
    near.context.surfaceBounds = far.context.surfaceBounds; near.context.itemBounds = far.context.itemBounds;
    run.draw(near);
    EXPECT_TRUE(run.layer.squares());
    EXPECT_TRUE(run.layer.node()->profiles().entries().empty());
    // Squares, letters, histogram and stats all hang below the layer's pane clip.
    auto* clip = static_cast<QSGClipNode*>(run.root->firstChild());
    EXPECT_EQ(clip->clipRect(), QRectF(35, 45, 580, 215));
    ASSERT_EQ(clip->childCount(), 3); // blocks node, the TPO subtree, then the naked levels
    EXPECT_EQ(run.root->childCount(), 1);
}
TEST(ProfileLayer, VolumeWithoutEngineValueAreaDrawsNoPocOrValueArea) {
    // Unknown-side prints only: the engine has a Time POC/VA but no Volume one.
    const auto grid = *p::productGrid("BTC-USD");
    std::vector<p::Slab> slabs;
    std::vector<sentinel::flow::FlowBar> bars(96);
    for (int period = 0; period < 96; ++period) {
        auto& bar = bars[size_t(period)];
        const auto t = Start + period * p::DefaultPeriodLen;
        bar.startMs = t; bar.timeframeMs = p::MinuteMs; bar.nativeTick = 10;
        bar.priceScale = grid.priceScale; bar.baseScale = grid.baseScale;
        const int low = period % 5, high = 8 + period % 7;
        bar.lowRow = 10000 + low; bar.low = double(bar.lowRow) * 10; bar.high = (10000 + high) * 10.;
        bar.count = 2; bar.baseVolume = 7;
        for (int row = low; row <= high; ++row) bar.rows.push_back({uint16_t(row - low), 0, 0, 1, 1});
        std::vector<p::MinuteInput> minutes;
        for (int m = 0; m < 15; ++m) minutes.push_back({t + m * p::MinuteMs, p::MinuteState::Complete, m == 0 ? &bar : nullptr});
        slabs.push_back(p::buildSlab({grid, t, p::DefaultPeriodLen}, minutes, 1));
    }
    std::vector<const p::Slab*> borrowed;
    for (const auto& slab : slabs) borrowed.push_back(&slab);
    auto profile = std::make_shared<const p::Profile>(p::fold(grid, {Start, Start + Day, p::DefaultPeriodLen}, borrowed));
    ProfileResult result{profile, p::statistics(*profile, p::Measure::Time), p::statistics(*profile, p::Measure::Volume),
                         Start + Day, profilePeriods(borrowed)};
    ASSERT_TRUE(result.time.valueArea); ASSERT_FALSE(result.volume.valueArea);
    auto snapshot = std::make_shared<ProfileSnapshot>(); snapshot->symbol = "BTC-USD";
    snapshot->profiles.push_back(result);
    TpoRun volume(snapshot, pr::Measure::Volume); volume.draw(frame(camera(640, 240, 1, 1, 200)));
    const auto view = volume.layer.tpo().sessionViewForTest(Start);
    ASSERT_TRUE(view);
    ASSERT_EQ(view->lines.count, 2) << "only the engine IB; no POC/VAH/VAL from the display model";
    EXPECT_EQ(view->lines.lines[0].level, tpo::Level::Ibh);
    TpoRun time(snapshot, pr::Measure::Time); time.draw(frame(camera(640, 240, 1, 1, 200)));
    EXPECT_EQ(time.layer.tpo().sessionViewForTest(Start)->lines.count, 5);
}
TEST(ProfilePixelRow, StraightOutputAccountsForPartialCoverageAndDifferentOpacities) {
    tpo::ProfilePixelRow row;
    std::vector<tpo::Rgba> pixels;
    const auto write = [&](double left, double right, tpo::Rgba c) {
        EXPECT_EQ(left, pixels.size());
        EXPECT_EQ(right, left + 1);
        pixels.push_back(c);
    };
    row.flush(write);
    EXPECT_TRUE(pixels.empty());
    row.through(0.4, {255, 0, 0, 100}, write);
    row.through(0.8, {0, 255, 0, 200}, write);
    row.through(1.2, {0, 0, 255, 250}, write);
    row.flush(write);
    ASSERT_EQ(pixels.size(), 2u);
    EXPECT_EQ(pixels[0], (tpo::Rgba{60, 120, 75, 170}));
    EXPECT_EQ(pixels[1], (tpo::Rgba{0, 0, 255, 50}));
}

TEST(ProfileLayer, SubpixelRowsUseOriginalOccupiedPeriodsAndReuseStorageOnPan) {
    auto input = std::make_shared<TpoOverlayRenderer::SessionInput>();
    input->startMs = Start; input->endMs = Start + Day; input->periodMs = p::DefaultPeriodLen;
    input->version = 1;
    input->rowsByPeriod.resize(96);
    for (int period : {0, 7, 95}) input->rowsByPeriod[period] = {0, 2, 3};
    input->levels = tpo::FixedLevels{true, 10001, 10001, 10003, {}};
    input->volumeLowAbs = 10000;
    input->buy = {1, 1, 0, 0};
    input->sell = {0, 2, 0, 1};
    QQuickWindow window;
    QSGNode root;
    ChartTextAtlas atlas;
    TpoOverlayRenderer renderer;
    renderer.setScene({10, 10004, {input}});
    TpoOverlayRenderer::Style style;
    style.look.cells.opacity = 1;
    renderer.setStyle(style);
    for (int dpr : {1, 2}) {
        const auto draw = [&](double deviceW, int tfHours, int64_t shift) {
            // Five days put 0.4 physical pixels per period on an integer-width surface.
            const double width = 5 * 96 * deviceW / dpr;
            const auto cam = chart_raster::continuousRaster({Start + shift, Start + 5 * Day + shift, 99960, 100100,
                {}, tfHours ? double(tfHours * p::HourMs) : double(p::DefaultPeriodLen), 10, width, 280, double(dpr)});
            renderer.render(&window, &root, true, atlas, false, cam, dpr, true, true, {0, 0, width, 280});
        };
        draw(.4, 0, 0);
        const auto nodes = renderer.sessionNodesForTest(Start);
        ASSERT_TRUE(nodes.cellGeometry);
        const auto* geometry = nodes.cellGeometry->geometry();
        const auto* v = geometry->vertexDataAsColoredPoint2D();
        ASSERT_GE(geometry->vertexCount(), 36);
        for (int i : {0, 1, 2}) {
            const auto color = [&](int period) { return tpo::cellColor(style.look, period, 96, i != 0, i == 1); };
            const auto a = color(0), b = color(7), c = color(95);
            const auto& first = v[i * 12];
            const auto& last = v[i * 12 + 6];
            EXPECT_NEAR(first.r, (2 * a.r + 2 * b.r + c.r) / 5., .51);
            EXPECT_NEAR(first.g, (2 * a.g + 2 * b.g + c.g) / 5., .51);
            EXPECT_NEAR(first.b, (2 * a.b + 2 * b.b + c.b) / 5., .51);
            EXPECT_EQ(first.a, 255);
            EXPECT_EQ(last.x * dpr, 1);
            EXPECT_EQ(last.a, 51);
            EXPECT_EQ(last.b, c.b / 5);
        }
        const auto before = nodes.cells->matrix();
        draw(.4, 4, p::HourMs * 2);
        EXPECT_NE(before, nodes.cells->matrix());
        EXPECT_EQ(v, geometry->vertexDataAsColoredPoint2D());
        // Four physical pixels across the day leave a one-pixel histogram slot.
        // One-sided rows cover one third. The POC mixes one buy with two sells.
        draw(4. / 96., 4, 0);
        ASSERT_TRUE(nodes.histogram);
        const auto* bars = nodes.histogram->geometry()->vertexDataAsColoredPoint2D();
        ASSERT_GE(nodes.histogram->geometry()->vertexCount(), 30);
        for (int i : {0, 6, 24}) {
            EXPECT_EQ(bars[i].x * dpr, 2);
            EXPECT_EQ(bars[i + 1].x * dpr, 3);
        }
        EXPECT_NEAR(bars[0].a, 255 * .62 / 3, 1);
        EXPECT_GT(bars[0].g, bars[0].r);
        EXPECT_EQ(bars[6].a, 255);
        EXPECT_NEAR(bars[6].r, (style.buyColor.r + 2 * style.sellColor.r) / 3., .51);
        EXPECT_NEAR(bars[24].a, 255 * .62 / 3, 1);
        EXPECT_GT(bars[24].r, bars[24].g);
        draw(2. / 96., 4, 0);
        EXPECT_EQ(nodes.histogram->geometry()->vertexCount(), 0) << "slot narrower than one device pixel";
        for (double width : {.99, 1., 1.01}) {
            draw(width, 4, 0);
            const auto* cells = geometry->vertexDataAsColoredPoint2D();
            EXPECT_EQ(cells[13].x * dpr, 3);
        }
    }
}

TEST(ProfileLayer, DenseMonthEmitsOnlyOccupiedPixelsAndNoSeamsAtHalfPixelEdges) {
    auto session = std::make_shared<TpoOverlayRenderer::SessionInput>();
    session->startMs = Start; session->periodMs = p::DefaultPeriodLen;
    session->version = 1;
    QQuickWindow window;
    QSGNode root;
    ChartTextAtlas atlas;
    TpoOverlayRenderer renderer;
    for (int days : {30, 7}) {
        session = std::make_shared<TpoOverlayRenderer::SessionInput>(*session);
        session->endMs = Start + days * Day;
        session->periodMs = days == 30 ? p::DefaultPeriodLen : 30 * p::MinuteMs;
        ++session->version;
        session->rowsByPeriod.assign(days * Day / session->periodMs, {0});
        renderer.setScene({10, 10001, {session}});
        const auto cam = chart_raster::continuousRaster({Start, Start + days * Day, 99960, 100100,
            {}, double(4 * p::HourMs), 10, 584, 280, 2});
        renderer.render(&window, &root, true, atlas, false, cam, 2, true, true, {0, 0, 584, 280});
        const auto nodes = renderer.sessionNodesForTest(Start);
        ASSERT_TRUE(nodes.cellGeometry);
        const auto* geometry = nodes.cellGeometry->geometry();
        const auto* v = geometry->vertexDataAsColoredPoint2D();
        const auto view = renderer.sessionViewForTest(Start);
        ASSERT_TRUE(view);
        ASSERT_EQ(view->maxCount, session->rowsByPeriod.size());
        const double projected = view->maxCount * view->cellW * 2;
        const int quads = days == 30 ? int(std::ceil(projected)) : view->maxCount;
        ASSERT_EQ(geometry->vertexCount(), quads * 6);
        EXPECT_EQ(v[0].x, 0);
        for (int k = 1; k < quads; ++k)
            EXPECT_EQ(v[6 * k - 5].x, v[6 * k].x) << "shared edge " << k;
        EXPECT_NEAR(v[6 * quads - 5].x * 2, projected, 1);
    }
}

TEST(ProfileLayer, FarTpoPreservesAllNakedLineEnds) {
    TpoRun run(nakedSnapshot());
    run.layer.presentation().naked = pr::Naked::All;
    run.draw(frame(chart_raster::continuousRaster({Start - 5 * Day, Start + Day, 99960, 100760,
        {}, double(p::HourMs), 10, 640, 240, 1})));
    ASSERT_TRUE(run.layer.squares());
    ASSERT_TRUE(run.layer.levels());
    std::set<p::LevelEnd> ends;
    for (const auto& mark : run.layer.levels()->marks()) ends.insert(mark.end);
    EXPECT_EQ(ends, (std::set<p::LevelEnd>{p::LevelEnd::Touched, p::LevelEnd::Open, p::LevelEnd::Unresolved}));
}

TEST(ProfileLayer, TpoAndHistogramSurviveZoomInBothDirections) {
    TpoRun run(snapshot());
    for (double px : {3.1, 2.9, 2.6, 2.4, 0.5, 0.05, 0.5, 2.4, 2.6, 2.9, 3.1}) {
        run.draw(frame(camera(px * 96, 240)));
        ASSERT_TRUE(run.layer.squares()) << px;
        auto view = run.layer.tpo().sessionViewForTest(Start);
        ASSERT_TRUE(view);
        EXPECT_GT(view->histogramBars, 0);
        EXPECT_LE(view->maxCount * view->cellW, view->slotLeft + 0.5);
    }
}
TEST(ProfileSplit, BothShapesGrowContinuouslyAndExplicitSharesStayFixed) {
    using Split = tpo::ProfileSplit;
    EXPECT_EQ(Split::layout(0, 1), Split{});
    EXPECT_EQ(Split::layout(1, 0), Split{});
    EXPECT_DOUBLE_EQ(Split::layout(89, .2, .4).left, 89 * .4);
    for (int periods : {11, 13, 15, 20, 22, 23, 24, 25, 26, 27, 28, 29, 30, 32, 36, 40, 44, 48, 96, 336, 672, 2880}) {
        SCOPED_TRACE(periods);
        Split last;
        for (int i = 1; i <= 4800; ++i) {
            const double width = i * .25;
            const auto split = Split::layout(width, width / periods);
            const auto vol = split.right - split.left;
            EXPECT_GE(split.cells, last.cells);
            ASSERT_GE(vol + 1e-9, last.right - last.left) << "at width " << width;
            EXPECT_LE(split.cells - last.cells, .25);
            EXPECT_LE(vol - (last.right - last.left), .25);
            EXPECT_NEAR(split.endGap + split.right, width, 1e-9);
            last = split;
        }
    }
}

TEST(ProfileSplit, AdjacentTradingSessionsLeaveOneClearPixelBeforeTheIbMarker) {
    // Asia, London and New York can have different lengths, especially
    // between the US and UK clock changes. Exercise both period settings.
    struct Pair { int previous, current; };
    for (const Pair pair : {Pair{15, 22}, {22, 11}, {11, 15}, {15, 20}, {20, 13}, {13, 15}}) {
        for (int factor : {1, 2}) for (double dpr : {1., 1.25, 1.5, 2.}) {
            for (int width = 15; width <= 120; ++width) {
                const double period = double(width) / (pair.current * factor);
                const double previous = pair.previous * factor * period;
                const auto last = tpo::ProfileSplit::layout(previous, period).ink(period, dpr, true);
                const auto now = tpo::ProfileSplit::layout(width, period).ink(period, dpr, true);
                // The anchors snap independently. Test the shortest possible separation.
                const auto room = std::floor(previous * dpr) / dpr - last.right - last.side;
                ASSERT_LE(now.leftRoom, room + 1e-9) << "available label space";
                if (now.ib <= 0) continue;
                const auto gap = room - now.ib - 1 / dpr;
                ASSERT_GE(gap * dpr, 1 - 1e-9) << pair.previous << " to " << pair.current
                    << " at width " << width << ", DPR " << dpr << ", factor " << factor;
            }
        }
    }
}

TEST(ProfileSplit, DropOnlyDecorationThatNoLongerFits) {
    for (const auto dpr : {1., 1.25, 1.5, 2.}) for (bool snap : {false, true}) {
        const auto ref = tpo::ProfileSplit::layout(89, 89. / 336);
        const auto ink = ref.ink(.25, dpr, snap);
        EXPECT_EQ(ink.side, 1);
        EXPECT_EQ(ink.ib, 2);
        EXPECT_GE(ink.left - ink.side - std::ceil(ref.cells * dpr) / dpr, 1 / dpr);
        EXPECT_GE(89 - ink.right - ink.side - ink.ib - 1 / dpr, 1 / dpr);
        const auto tiny = tpo::ProfileSplit::layout(4 / dpr, 4 / dpr / 336).ink(.01, dpr, snap);
        EXPECT_EQ(tiny.side, 0);
        EXPECT_EQ(tiny.ib, 0);
        EXPECT_GE(tiny.right - tiny.left, 1 / dpr - 1e-9);
        const auto smaller = tpo::ProfileSplit::layout(2 / dpr, 2 / dpr / 336).ink(.01, dpr, snap);
        EXPECT_EQ(smaller.left, smaller.right);
    }
}

TEST(ProfileLayer, CompactSessionsKeepTheSameFacingWidthsAcrossChartIntervals) {
    for (const int days : {1, 7, 30}) {
        auto data = std::make_shared<ProfileSnapshot>();
        data->profiles.push_back(result(Start, Coverage::Complete, 1, false, Start + days * Day));
        TpoRun run(data);
        for (const int period : {15, 30}) {
            run.layer.presentation().periodMs = period * p::MinuteMs;
            for (const auto tf : {p::DefaultPeriodLen, 4 * p::HourMs}) {
                const auto cam = chart_raster::continuousRaster({Start, Start + days * Day, 99960, 100360,
                    {}, double(tf), 10, 89, 240, 2});
                auto f = frame(cam);
                f.context.surfaceDpr = 2;
                f.context.itemBounds = f.context.surfaceBounds = QRectF(0, 0, 89, 240);
                run.draw(f);
                const auto v = run.layer.tpo().sessionViewForTest(Start);
                ASSERT_TRUE(v);
                EXPECT_NEAR(v->maxCount * v->cellW, 33, 1e-6);
                EXPECT_NEAR(v->slotLeft, 41, .25);
                EXPECT_NEAR(v->slotRight, 72, .25);
            }
        }
    }
}

TEST(ProfileSplit, BoundOnlyOversizedSlotsAndRetainCalendarDecorations) {
    using Split = tpo::ProfileSplit;
    const auto wide = Split::layout(2400, 25);
    const auto compact = Split::layout(89, 89. / 336);
    for (const double dpr : {1., 1.25, 1.5, 2.}) for (const bool snap : {false, true}) {
        const auto natural = wide.ink(25, dpr, snap);
        for (const double pane : {0., 1., 2., 10., 299., 600., 2100., 2400.}) {
            const auto ink = wide.boundedInk(25, dpr, snap, pane);
            EXPECT_GE(ink.left, natural.left);
            EXPECT_LE(ink.left, ink.right);
            EXPECT_DOUBLE_EQ(ink.right, natural.right);
            const auto fit = Split::layout(pane, pane / 96).ink(pane / 96, dpr, snap);
            EXPECT_LE(ink.right - ink.left, std::max(pane / 3, fit.right - fit.left) + 1e-9);
            EXPECT_DOUBLE_EQ(ink.ib, natural.ib);
            EXPECT_DOUBLE_EQ(ink.leftRoom, natural.leftRoom);
            if (pane >= 2100) EXPECT_EQ(ink, natural);
            if (pane < 3 / dpr) EXPECT_EQ(ink.left, ink.right);
        }
        EXPECT_EQ(compact.boundedInk(.1, dpr, snap, 640), compact.ink(.1, dpr, snap));
    }
    // An 11 h trading session at 2 px per 4 h candle. Holding the two-pixel fitted
    // width here would overlap the last occupied pixel of the TPO.
    const auto tiny = Split::layout(5.5, 5.5 / 44);
    const auto ink = tiny.boundedInk(tiny.cells / 44, 1, true, 5);
    EXPECT_EQ(ink.right - ink.left, 1);
    EXPECT_GE(ink.left, std::ceil(tiny.cells));
}

TEST(ProfileLayer, OverflowKeepsOneDevicePixelAndHidesNarrowerSlots) {
    // A 5.5 h session has eleven half-hours. Its fitted bar is narrower than a third.
    auto data = std::make_shared<ProfileSnapshot>();
    data->profiles.push_back(result(Start, Coverage::Complete, 1, false, Start + 330 * p::MinuteMs));
    TpoRun run(data);
    run.layer.presentation().periodMs = 30 * p::MinuteMs;
    for (double dpr : {1., 1.25, 1.5, 2.}) for (double surface : {750., 768.}) {
        auto f = frame(camera(surface / dpr, 240, dpr));
        ASSERT_EQ(candle_pixels::axisSnap(f.context.raster).x, surface == 768);
        f.context.surfaceDpr = dpr;
        f.context.surfaceBounds = {0, 0, surface / dpr, 240};
        for (double pixels : {2.9, 3., 2.9}) {
            f.context.itemBounds = {0, 0, pixels / dpr, 240};
            run.draw(f);
            const auto v = run.layer.tpo().sessionViewForTest(Start);
            ASSERT_TRUE(v);
            EXPECT_NEAR((v->slotRight - v->slotLeft) * dpr, pixels == 3 ? 1 : 0, 1e-9);
            EXPECT_EQ(v->histogramBars > 0, pixels == 3) << dpr << "x on " << surface << " px";
        }
    }
}

TEST(ProfileSplit, CompactSlotDoesNotJumpWhenSessionBeginsToExceedThePane) {
    using Split = tpo::ProfileSplit;
    const auto slot = [](double width) {
        return Split::layout(width, width / 336).boundedInk(width / 336, 1, false, 89);
    };
    const auto fit = slot(89);
    EXPECT_DOUBLE_EQ(fit.right - fit.left, 31);
    const auto wider = slot(89.00001);
    EXPECT_NEAR(wider.left, fit.left, .0001);
    EXPECT_NEAR(wider.right, fit.right, .0001);
    const auto twice = slot(178);
    EXPECT_NEAR(twice.right - twice.left, 31, 1e-9);
    for (double dpr : {1., 1.25, 1.5, 2.}) {
        const auto snapped = Split::layout(89, 89. / 336).ink(89. / 336, dpr, true);
        const auto capped = Split::layout(178, 178. / 336).boundedInk(178. / 336, dpr, true, 89);
        EXPECT_NEAR(capped.right - capped.left, snapped.right - snapped.left, 1e-9);
    }
}

TEST(ProfileSplit, OverflowCannotShrinkTheCompactHistogramAsZoomIncreases) {
    using Split = tpo::ProfileSplit;
    for (double pane : {63., 89., 112.5, 150., 204., 300., 600., 1000.}) {
        for (int periods : {11, 24, 48, 336, 2880}) {
            const auto fit = Split::layout(pane, pane / periods);
            const auto limit = std::max(pane / 3, fit.right - fit.left);
            double last = 0;
            for (int step = 0; step <= 400; ++step) {
                const auto w = pane * (1 + step / 100.);
                const auto split = Split::layout(w, w / periods);
                const auto ink = split.boundedInk(split.cellWidth(w / periods, periods / 3), 1, false, pane);
                const auto width = ink.right - ink.left;
                ASSERT_GE(width + 1e-9, last) << pane << " px, " << periods << " periods, width " << w;
                ASSERT_LE(width, limit + 1e-9);
                last = width;
            }
        }
    }
}

TEST(ProfileLayer, SnappedOverflowKeepsTheWiderFittedHistogramAtFractionalDpr) {
    // At 270 device pixels the day's compact histogram spans 91, one more than a third.
    // Moving the two edges independently at 271–273 px would narrow it to 90.
    constexpr double dpr = 1.25, pane = 216;
    TpoRun run(snapshot());
    run.layer.presentation().periodMs = 30 * p::MinuteMs;
    for (int pixels : {270, 271, 272, 273, 274, 300, 272, 270}) {
        auto f = frame(chart_raster::computeRaster({Start, Start + Day * 270 / pixels, 99960, 100360,
            {}, double(Day), 10, pane, 240, dpr}, {}));
        ASSERT_TRUE(candle_pixels::axisSnap(f.context.raster).x);
        ASSERT_EQ(f.context.raster.colPx, pixels);
        f.context.surfaceDpr = dpr;
        f.context.itemBounds = f.context.surfaceBounds = {0, 0, pane, 240};
        run.draw(f);
        const auto v = run.layer.tpo().sessionViewForTest(Start);
        ASSERT_TRUE(v);
        EXPECT_NEAR((v->slotRight - v->slotLeft) * dpr, 91, 1e-9) << pixels;
        EXPECT_NEAR(v->slotRight * dpr, std::round(pixels * 44. / 48), 1e-9);
        EXPECT_GT(v->histogramBars, 0);
    }
}

TEST(ProfileLayer, WideHistogramEndsAtSessionAnchorAndFitsResizedPaneWhilePanning) {
    TpoRun run(snapshot());
    for (double dpr : {1., 1.25, 1.5, 2.}) {
        for (double pane : {600., 493.25, 300., 493.25, 600.}) {
            const QSGGeometry::ColoredPoint2D* bars = nullptr;
            for (auto offset : {0LL, 18LL * p::HourMs}) {
                // A quarter day fills the surface. See the session start, then its end.
                auto f = frame(chart_raster::continuousRaster({Start + offset, Start + offset + Day / 4,
                    99960, 100360, {}, double(p::DefaultPeriodLen), 10, 600, 240, dpr}));
                f.context.surfaceDpr = dpr;
                f.context.surfaceBounds = {0, 0, 600, 240};
                f.context.itemBounds = {0, 0, pane, 240};
                run.draw(f);
                const auto view = run.layer.tpo().sessionViewForTest(Start);
                ASSERT_TRUE(view);
                EXPECT_NEAR(view->slotRight, 2400 - 4 * 25, .5 / dpr);
                const bool snapped = candle_pixels::axisSnap(f.context.raster).x;
                const double limit = snapped ? std::floor((pane / 3) * dpr) / dpr : pane / 3;
                EXPECT_NEAR(view->slotRight - view->slotLeft, limit, 1e-6);
                EXPECT_DOUBLE_EQ(view->barsLeft, view->slotLeft);
                EXPECT_DOUBLE_EQ(view->barsRight, view->slotRight);
                EXPECT_GT(view->histogramBars, 0);
                EXPECT_NEAR(view->cellW * view->maxCount, 1600 - 2.5 * 25, 1e-6);
                const auto nodes = run.layer.tpo().sessionNodesForTest(Start);
                ASSERT_TRUE(nodes.cells && nodes.histogram && nodes.levelGeometry);
                EXPECT_EQ(nodes.histogram->parent(), nodes.cells);
                EXPECT_NEAR(nodes.cells->matrix()(0, 3), offset ? -1800 : 0, .5 / dpr);
                ASSERT_GE(nodes.levelGeometry->geometry()->vertexCount(), 6);
                EXPECT_EQ(nodes.levelGeometry->geometry()->vertexDataAsColoredPoint2D()[1].x, 2400);
                const auto* vertices = nodes.histogram->geometry()->vertexDataAsColoredPoint2D();
                if (offset) EXPECT_EQ(vertices, bars);
                bars = vertices;
            }
        }
    }
}

TEST(ProfileLayer, WeeklySessionsKeepTheirOwnHistogramAndLevelsAtBothDprs) {
    auto all = std::make_shared<ProfileSnapshot>();
    all->symbol = "BTC-USD";
    constexpr auto week = Day * 7;
    for (int i = 0; i < 8; ++i)
        all->profiles.push_back(result(Start + i * week, i == 7 ? Coverage::Building : Coverage::Complete,
                                       1, false, Start + (i + 1) * week));
    TpoRun run(all);
    for (int period : {30, 15}) for (int dpr : {1, 2}) {
        run.layer.presentation().periodMs = period * p::MinuteMs;
        run.layer.presentation().tpoLook.theme = period == 30 ? tpo::Theme::Rainbow : tpo::Theme::Indigo;
        for (int count : {1, 2, 4, 8, 4, 2, 1}) {
            auto f = frame(camera(1176, 240, dpr, count * 7));
            f.context.surfaceDpr = dpr;
            f.context.itemBounds = f.context.surfaceBounds = QRectF(0, 0, 1176, 240);
            run.draw(f);
            for (int i = 0; i < count; ++i) {
                auto v = run.layer.tpo().sessionViewForTest(Start + i * week);
                ASSERT_TRUE(v) << count << " weeks, session " << i;
                EXPECT_GT(v->histogramBars, 0);
                // The final week is developing, with twelve recorded hours.
                EXPECT_EQ(v->maxCount, (i == 7 ? 12 : 7 * 24) * 60 / period);
                EXPECT_LE(v->cellW * v->maxCount + 7, v->slotLeft);
                EXPECT_LE(v->slotRight + 16, 1176. / count);
                EXPECT_LE(v->barsRight, 1176. / count);
                EXPECT_DOUBLE_EQ(v->lines.lines[0].ticks, all->profiles[i].time.valueArea->poc + 0.5);
            }
        }
        // Both outside sessions are partly offscreen. The pan changes no
        // session membership, duration, histogram scale or calendar anchor.
        for (const auto offset : {week / 2, week / 4}) {
            auto f = frame(chart_raster::continuousRaster({Start + offset, Start + offset + 7 * week,
                99960, 100360, {}, double(4 * p::HourMs), 10, 1176, 240, double(dpr)}));
            f.context.surfaceDpr = dpr;
            f.context.itemBounds = f.context.surfaceBounds = QRectF(0, 0, 1176, 240);
            run.draw(f);
            for (int i = 0; i < 8; ++i) {
                const auto nodes = run.layer.tpo().sessionNodesForTest(Start + i * week);
                ASSERT_TRUE(nodes.cells);
                EXPECT_NEAR(nodes.cells->matrix()(0, 3), (i - double(offset) / week) * 168, .5 / dpr);
                ASSERT_TRUE(nodes.histogram);
                EXPECT_GT(nodes.histogram->geometry()->vertexCount(), 0);
            }
        }
    }
}
TEST(ProfileScene, UnchangedFramesDoNotReconcileAndCachedConversionsOwnTheirSource) {
    auto all = std::make_shared<ProfileSnapshot>(); all->symbol = "BTC-USD";
    for (int i = 0; i < 5; ++i) all->profiles.push_back(profile_scene::result(Start + (i - 2) * Day));
    std::weak_ptr<const p::Profile> held = all->profiles[2].profile;
    pr::TpoScene scene;
    ASSERT_TRUE(scene.update(all, Start + 1, Start + Day - 1, pr::Measure::Time, p::DefaultPeriodLen));
    const auto reconciles = scene.reconciles(), conversions = scene.conversions();
    for (int pan = 0; pan < 10; ++pan) // pans inside one session: nothing to reconcile
        EXPECT_FALSE(scene.update(all, Start + pan * p::HourMs, Start + pan * p::HourMs + 6 * p::HourMs,
                                  pr::Measure::Time, p::DefaultPeriodLen));
    EXPECT_EQ(scene.reconciles(), reconciles);
    EXPECT_TRUE(scene.update(all, Start + 1, Start + 2 * Day - 1, pr::Measure::Time, p::DefaultPeriodLen));
    EXPECT_EQ(scene.conversions(), conversions + 1) << "only the session that entered converts";
    // Publications that arrive while the squares are inactive (blocks, layer off) never reach the
    // scene; the cached conversion keeps its source alive, so no new profile can take its address.
    all.reset();
    EXPECT_FALSE(held.expired());
}
namespace {
// Parses a title value such as "+1.2K", "-35.50" or "315" back to a number.
double titleNumber(const std::string& text) {
    double multiplier = 1;
    std::string digits = text;
    if (!digits.empty() && std::string("KMB").find(digits.back()) != std::string::npos) {
        multiplier = digits.back() == 'K' ? 1e3 : digits.back() == 'M' ? 1e6 : 1e9;
        digits.pop_back();
    }
    return std::stod(digits) * multiplier;
}
// Half the last printed digit: four decimals under 1, two under 1000, then one of K/M/B.
double printed(double v) {
    v = std::abs(v);
    return v < 1 ? 0.00005 : v < 1000 ? 0.005 : v < 1e6 ? 50 : v < 1e9 ? 5e4 : 5e7;
}
}
TEST(ProfileScene, TitleCarriesNameTpoCountVolumeDeltaAndRotationFromTheEngineResult) {
    auto result = profile_scene::result();
    result.title = "London";
    const auto& d = result.profile->data();
    const double base = double(d.grid.baseScale);
    // Independent of the title code: squares from the period runs, delta from the rows,
    // rotation by hand over each period's low and high.
    size_t squares = 0;
    int rotation = 0;
    std::optional<std::pair<int64_t, int64_t>> last;
    for (const auto& period : *result.periods) {
        for (const auto& run : period.rows) squares += size_t(run.highRow - run.lowRow + 1);
        if (period.rows.empty()) continue;
        const std::pair range{period.rows.front().lowRow, period.rows.back().highRow};
        if (last) rotation += (range.second > last->second) - (range.second < last->second) +
                              (range.first > last->first) - (range.first < last->first);
        last = range;
    }
    double buy = 0, sell = 0;
    for (size_t i = 0; i < d.buy.size(); ++i) { buy += double(d.buy[i]); sell += double(d.sell[i]); }
    ASSERT_GT(buy, sell) << "the fixture's buyers trade twice the sellers' volume";
    const auto input = pr::tpoSession(result, pr::Measure::Time, p::DefaultPeriodLen, 20000, 1);
    const auto& title = input->title;
    EXPECT_EQ(title.name, "London");
    ASSERT_EQ(title.lines.size(), 4u);
    EXPECT_EQ(title.lines[0].label, "TPO");
    EXPECT_EQ(title.lines[0].value, std::to_string(squares));
    EXPECT_EQ(title.lines[1].label, "V");
    EXPECT_NEAR(titleNumber(title.lines[1].value), double(result.volume.total) / base,
                printed(double(result.volume.total) / base));
    EXPECT_EQ(title.lines[2].label, "D");
    EXPECT_EQ(title.lines[2].value.front(), '+');
    EXPECT_EQ(title.lines[2].tone, 1) << "buyers' delta takes the buy colour";
    EXPECT_NEAR(titleNumber(title.lines[2].value), (buy - sell) / base, printed((buy - sell) / base));
    EXPECT_GT(titleNumber(title.lines[2].value), 0) << "never rounded to a bare zero";
    EXPECT_EQ(title.lines[3].label, "R/F");
    EXPECT_EQ(titleNumber(title.lines[3].value), rotation);
    EXPECT_EQ(title.lines[0].tone + title.lines[1].tone + title.lines[3].tone, 0);
    // Thirty-minute squares count the squares drawn, not the engine's 15-minute cells.
    const auto wide = pr::tpoSession(result, pr::Measure::Time, 30 * p::MinuteMs, 20000, 2);
    size_t drawn = 0;
    for (const auto& rows : wide->rowsByPeriod) drawn += rows.size();
    EXPECT_EQ(wide->title.lines[0].value, std::to_string(drawn));
    EXPECT_LT(drawn, squares);
}
TEST(ProfileLayer, TitleStaysWholeInsideThePaneAndOffThePocRow) {
    const auto top = [](double natural, double pocTop = 500, double pocBottom = 510) {
        return TpoOverlayRenderer::titleTop(natural, 80, 20, 200, pocTop, pocBottom);
    };
    EXPECT_EQ(top(50), 50.0) << "above its profile when the pane has room";
    EXPECT_EQ(top(-40), 20.0) << "profile near the top: the block holds to the pane top";
    EXPECT_EQ(top(-40, 60, 70), 76.0) << "the pane top would cover the POC row: just under it";
    EXPECT_EQ(top(-40, 150, 160), 20.0) << "the POC row is below the block";
    EXPECT_EQ(top(-40, 90, 130), 20.0) << "no room under a tall POC row: the pane top";
    EXPECT_EQ(top(170), 120.0) << "profile below the pane: held to the pane bottom";
    const auto none = std::numeric_limits<double>::quiet_NaN();
    EXPECT_EQ(top(-40, none, none), 20.0) << "no value area: nothing to keep clear";
    EXPECT_FALSE(TpoOverlayRenderer::titleTop(0, 80, 20, 90, 0, 0)) << "a pane shorter than the block hides it";
}
TEST(ProfileLayer, IdleChartRedrawsWhenTheClockLeavesTheLiveSession) {
    chart::ChartLayers layers; chart::LayerVisibility visibility;
    int updates = 0;
    visibility.requestUpdate = [&updates] { ++updates; };
    auto& layer = layers.profiles;
    int64_t now = Start + Day - 30; // 30 ms before midnight, nothing else happens
    layer.presentation().clock = [&now] { return now; };
    layer.presentation().look = pr::Look::Blocks;
    layer.bind(layers.profileFeed, visibility);
    visibility.setProfilesEnabled(true);
    auto scene = std::make_shared<ProfileSnapshot>(); scene->symbol = "BTC-USD";
    scene->profiles.push_back(profile_scene::result(Start, Coverage::Building));
    layer.mailbox().post(scene);
    layer.armLiveBoundary(scene);
    ASSERT_TRUE(layer.liveBoundaryArmed());
    auto f = frame();
    f.context.presentationTimeMs = now;
    layer.sync(f);
    std::unique_ptr<QSGNode> root(layer.createContainer());
    ChartTextRenderer text; ChartTextAtlas atlas;
    chart::LayerNodeContext context{nullptr, root.get(), text, atlas, false};
    layer.updateNodes(f, context);
    ASSERT_EQ(layer.node()->profiles().entries().size(), 1u);
    EXPECT_GE(layer.node()->profiles().entries()[0].projection.liveEdge, 0);
    const int before = updates;
    now = Start + Day + 1; // midnight passes with no publication and no input
    ASSERT_TRUE(QTest::qWaitFor([&] { return updates > before; }, 2000));
    f.context.presentationTimeMs = now; // the requested redraw captures a new frame
    layer.sync(f); layer.updateNodes(f, context);
    EXPECT_LT(layer.node()->profiles().entries()[0].projection.liveEdge, 0) << "yesterday's mark is gone";
}
TEST(ProfileControls, HeaderToggleEnablesTheFeed) {
    HeaderStripModel header; header.setChartAttached(true);
    chart::ChartLayers layers; chart::LayerVisibility visibility;
    layers.profiles.bind(layers.profileFeed, visibility);
    // HeatmapChartControls::setHeader forwards the toggle to the layer set.
    QObject::connect(&header, &HeaderStripModel::profilesToggled, &visibility, &chart::LayerVisibility::setProfilesEnabled);
    QSignalSpy changed(&header, &HeaderStripModel::profilesChanged);
    header.toggleLayer("profiles", true);
    EXPECT_TRUE(header.profiles()); EXPECT_EQ(changed.count(), 1);
    EXPECT_TRUE(visibility.profilesEnabled()); EXPECT_TRUE(layers.profileFeed.enabled());
    EXPECT_EQ(header.modeState(), chartheader::ModeState{}) << "profiles never change the primary layer modes";
    header.toggleLayer("profiles", false);
    EXPECT_FALSE(layers.profileFeed.enabled());
    header.setChartAttached(false); header.toggleLayer("profiles", true);
    EXPECT_FALSE(layers.profileFeed.enabled()) << "no chart, no toggle";
}
TEST(ProfileLayer, DefaultOffToggleOwnsFeedAndLazyContainer) {
    chart::ChartLayers layers;
    chart::LayerVisibility visibility;
    chart::ChartLookSettings look(layers);
    EXPECT_FALSE(visibility.profilesEnabled()); EXPECT_FALSE(layers.profileFeed.enabled());
    layers.profiles.bind(layers.profileFeed, visibility);
    layers.profiles.sync(frame());
    EXPECT_EQ(layers.profiles.createContainer(), nullptr);
    visibility.setProfilesEnabled(true);
    EXPECT_TRUE(layers.profileFeed.enabled());
    layers.profiles.sync(frame());
    std::unique_ptr<QSGNode> root(layers.profiles.createContainer()); ASSERT_NE(root, nullptr);
    visibility.setProfilesEnabled(false); EXPECT_FALSE(layers.profileFeed.enabled());
    EXPECT_TRUE(layers.registry.precedes("footprintCells", "profiles"));
    EXPECT_TRUE(layers.registry.precedes("profiles", "priceLine"));
}
TEST(ProfileLayer, ViewDiesBeforeFeedWithLayerStillAlive) {
    class Transport final : public protocol::chunks::Transport {
    public:
        using protocol::chunks::Transport::Transport;
        quint64 request(const protocol::chunks::Key&, std::vector<int64_t>, std::vector<std::optional<uint64_t>>) override { return 0; }
        void subscribe(const std::vector<std::string>&) override {}
        void forget(quint64) override {}
    };
    sentinel::flow::FlowChunkClient service{[](QObject* parent) { return new Transport(parent); }};
    ProfileStreamController controller{service, {[](const QString&) { return false; }, [] { return false; }, {}, {}}};
    Ports ports; chart::PublishedFrame published; chart::LayerVisibility visibility; QObject observer;
    bool viewDestroyed = false; int lateReads = 0, lateRelays = 0;
    {
        // Real shell order: view dies first; ChartLayers then destroys feed before layer.
        chart::ChartLayers layers;
        chart::ChartViewController view(ports, ports, ports, published);
        auto& feed = layers.profileFeed;
        view.session().symbol = "BTC-USD";
        feed.setController(&controller); feed.bind(view); layers.profiles.bind(feed, visibility);
        visibility.setProfilesEnabled(true);
        QObject::connect(&feed, &chart::ProfileFeed::profilesChanged, &observer, [&] { if (viewDestroyed) ++lateRelays; });
        QObject::connect(&view, &QObject::destroyed, &observer, [&] {
            viewDestroyed = true;
            // Tombstone the dead view port: detect the exact unsafe read deterministically,
            // without requiring freed QString storage to crash on every allocator.
            feed.setPorts({[&] { ++lateReads; return QStringLiteral("BTC-USD"); }, {}, {}});
        });
    }
    EXPECT_TRUE(viewDestroyed); EXPECT_EQ(lateRelays, 0); EXPECT_EQ(lateReads, 0);
    EXPECT_TRUE(controller.snapshot()->profiles.empty());
}
TEST(ProfileRenderer, VisibleOnlyAndRevisionCacheSurvivePanZoom) {
    auto all = std::make_shared<ProfileSnapshot>();
    // Sorted history much larger than the visible window. No render-time fold.
    for (int i = 0; i < 120; ++i) all->profiles.push_back(profile_scene::result(Start + (i - 60) * Day));
    pr::VisibleProfiles cache; pr::Presentation look; look.enabled = true;
    auto cam = camera(); cache.update(all, look, frame(cam).context);
    EXPECT_EQ(cache.visited(), 1u); EXPECT_EQ(cache.rebuilds(), 1u);
    const auto* rows = cache.entries()[0].rows.values.data();
    for (int i = 0; i < 3; ++i) {
        cam = camera(640, 240, 1, 1, 400 * (i + 1));
        cache.update(all, look, frame(cam).context);
        EXPECT_EQ(cache.rebuilds(), 1u); EXPECT_EQ(cache.entries()[0].rows.values.data(), rows);
    }
    all->profiles[60] = profile_scene::result(Start, Coverage::Building, 2);
    cache.update(all, look, frame(cam).context); EXPECT_EQ(cache.rebuilds(), 2u);
    EXPECT_TRUE(cache.entries()[0].rows.building);
    look.measure = pr::Measure::Volume;
    cache.update(all, look, frame(cam).context); EXPECT_EQ(cache.rebuilds(), 3u);
    look.enabled = false; cache.update(all, look, frame(cam).context); EXPECT_TRUE(cache.entries().empty());
}
TEST(ProfileSettings, AgentPortSwitchesMeasureAndReportsWithoutEnablingFeed) {
    chart::ChartLayers layers; chart::ChartLookSettings look(layers); chart::LayerVisibility visibility;
    Ports ports; chart::PublishedFrame published; chart::FrameAck ack;
    chart::ChartViewController view(ports, ports, ports, published);
    ChartAgentPort port(view, published, ack, [] {}, nullptr, &visibility, nullptr, nullptr, &layers.profileFeed);
    EXPECT_EQ(port.profileLook()["profileMeasure"].toString(), "time");
    const auto result = profile_scene::result();
    const auto time = pr::buildRows(result, pr::Measure::Time);
    port.applyProfileLook({{"profileMeasure", "volume"}});
    EXPECT_EQ(look.profiles.measure(), "volume"); EXPECT_FALSE(layers.profileFeed.enabled());
    const auto volume = pr::buildRows(result, layers.profiles.presentation().measure);
    ASSERT_EQ(time.values.size(), volume.values.size());
    EXPECT_NE(time.values[21].width, volume.values[21].width);
    EXPECT_EQ(port.profileLook()["profileMeasure"].toString(), "volume");
    port.applyProfileLook({{"profileMeasure", "invalid"}}); EXPECT_EQ(look.profiles.measure(), "volume");
    port.applyProfileLook({{"profileMeasure", "time"}}); EXPECT_EQ(look.profiles.measure(), "time");
    EXPECT_EQ(port.profileLook()["profileSquares"].toString(), "15m");
    EXPECT_EQ(port.profileLook()["profileSession"].toString(), "day");
    look.profiles.setSquares("30m"); look.profiles.setSession("month");
    EXPECT_EQ(layers.profiles.presentation().periodMs, 30 * 60'000) << "30-minute squares fold the engine periods";
    EXPECT_EQ(port.profileLook()["profileSquares"].toString(), "30m");
    EXPECT_EQ(port.profileLook()["profileSession"].toString(), "month");
    look.profiles.setSquares("20m"); look.profiles.setSession("london");
    EXPECT_EQ(look.profiles.squares(), "30m"); EXPECT_EQ(look.profiles.session(), "month");
    look.profiles.setSession("sessions");
    EXPECT_EQ(look.profiles.unit(), SessionCalendar::Unit::Sessions);
    EXPECT_EQ(port.profileLook()["profileSession"].toString(), "sessions");
}
TEST(ProfileControls, MenuOffersIndependentToggleAndBothMeasuresAfterThePrimaryLayers) {
    HeaderStripModel header;
    header.setChartAttached(true);
    auto* menu = header.controlsMenu();
    auto* toggle = menu->findChild<QAction*>("controlsProfiles");
    auto* measure = menu->findChild<QMenu*>("controlsProfileMeasure");
    ASSERT_NE(toggle, nullptr); ASSERT_NE(measure, nullptr);
    EXPECT_EQ(toggle->text(), "Profiles (new)"); EXPECT_FALSE(toggle->isChecked());
    const auto actions = menu->actions();
    EXPECT_EQ(actions[actions.indexOf(toggle) - 1]->objectName(), "controlsFootprint");
    for (const char* retired : {"controlsTpo", "controlsVolumeProfile", "controlsTpoSession", "controlsTpoLayout"})
        EXPECT_EQ(menu->findChild<QObject*>(retired), nullptr) << retired;
    QSignalSpy enabled(&header, &HeaderStripModel::profilesToggled);
    QSignalSpy selected(&header, &HeaderStripModel::profileMeasureSelected);
    toggle->trigger(); ASSERT_EQ(enabled.count(), 1); EXPECT_TRUE(enabled[0][0].toBool());
    ASSERT_EQ(measure->actions().size(), 2);
    measure->actions()[1]->trigger(); ASSERT_EQ(selected.count(), 1); EXPECT_EQ(selected[0][0].toString(), "volume");
    header.setProfileState(true, "volume");
    EXPECT_TRUE(toggle->isChecked()); EXPECT_TRUE(measure->actions()[1]->isChecked());
    EXPECT_FALSE(measure->actions()[0]->isChecked());
    header.setChartAttached(false); EXPECT_FALSE(toggle->isEnabled()); EXPECT_FALSE(measure->isEnabled());
}

TEST(ProfileLevels, PriceTextIsTheScannedPriceWithTheTickDecimals) {
    using L = p::Level;
    const auto text = [](L level, int64_t row, const char* symbol) {
        const auto grid = *p::productGrid(symbol);
        return pr::levelPrice(p::levelPrice2(level, row, grid.profileTick), grid);
    };
    EXPECT_EQ(text(L::Poc, 4765, "BTC-USD"), "47,655") << "the row centre, as drawn";
    EXPECT_EQ(text(L::Vah, 4765, "BTC-USD"), "47,660") << "the row's top edge";
    EXPECT_EQ(text(L::Val, 4765, "BTC-USD"), "47,650") << "the row's bottom edge";
    EXPECT_EQ(text(L::Poc, 12345, "ETH-USD"), "2,469.1");
    EXPECT_EQ(text(L::Poc, 12345, "SOL-USD"), "123.455") << "a centre between two ticks takes one more decimal";
    EXPECT_EQ(text(L::Val, 7, "DOGE-USD"), "0.00007");
    EXPECT_EQ(text(L::Poc, 7, "PEPE-USD"), "0.000000075");
    EXPECT_EQ(text(L::Poc, 5'000'000'000, "PEPE-USD"), "50.000000005") << "twice * 10^9 passes INT64_MAX";
}
TEST(ProfileLevels, LinesEndWhereTheScanEndedAndOpenOnesReachThePaneEdge) {
    using E = p::LevelEnd; using L = p::Level;
    const auto R = [](L level, int64_t row, int64_t from, int64_t to, E end) {
        return p::LevelRun{row, p::levelPrice2(level, row, 1000), from, to, end};
    };
    auto snapshot = std::make_shared<ProfileSnapshot>(); snapshot->symbol = "BTC-USD";
    for (int i = 0; i < 3; ++i) snapshot->profiles.push_back(result(Start + (i - 2) * Day));
    // Day -2: touched six hours into the next day; Day -1: open; Day 0 (developing): none.
    // Volume carries other rows, so the measure picks its own lines.
    snapshot->profiles[0].nakedTime.poc = R(L::Poc, 10011, Start - Day, Start - Day + 6 * p::HourMs, E::Touched);
    snapshot->profiles[0].nakedTime.vah = R(L::Vah, 10025, Start - Day, Start - Day / 2, E::Unresolved);
    snapshot->profiles[1].nakedTime.poc = R(L::Poc, 10020, Start, Start + Day / 2, E::Open);
    snapshot->profiles[1].nakedVolume.poc = R(L::Poc, 10005, Start, Start + Day / 2, E::Open);
    const auto cam = chart_raster::continuousRaster({Start - 2 * Day, Start + Day, 99960, 100360,
        {}, double(p::DefaultPeriodLen), 10, 640, 240, 1});
    const QRectF pane(0, 0, 640, 240);
    const pr::LevelFrame frame{&cam, pane, pane, 0};
    const auto width = [](const std::string& text) { return 6.0 * double(text.size()); };
    pr::Presentation look;
    EXPECT_TRUE(pr::layoutLevels(*snapshot, look, frame, width).empty()) << "off by default";
    look.naked = pr::Naked::Poc;
    const auto x = [&](int64_t t) { return cam.xDev(double(t)) / cam.dpr; };
    const auto y = [&](double price) { return std::round(cam.yDev(price)); };
    auto marks = pr::layoutLevels(*snapshot, look, frame, width);
    ASSERT_EQ(marks.size(), 2u);
    EXPECT_EQ(marks[0].profileEndMs, Start); // newest first
    EXPECT_EQ(marks[0].end, E::Open);
    EXPECT_DOUBLE_EQ(marks[0].x0, x(Start));
    EXPECT_DOUBLE_EQ(marks[0].x1, 640);
    EXPECT_DOUBLE_EQ(marks[0].y, y(100205)); // the POC row's centre
    EXPECT_EQ(marks[0].text, "nPOC 100,205");
    EXPECT_FALSE(marks[0].tag.isEmpty());
    EXPECT_DOUBLE_EQ(marks[0].tag.right(), 640 - 2);
    EXPECT_EQ(marks[1].end, E::Touched);
    EXPECT_DOUBLE_EQ(marks[1].x1, x(Start - Day + 6 * p::HourMs)) << "ends at the touching minute";
    EXPECT_TRUE(marks[1].tag.isEmpty()) << "a revisited line carries no tag";
    look.naked = pr::Naked::All;
    marks = pr::layoutLevels(*snapshot, look, frame, width);
    ASSERT_EQ(marks.size(), 3u);
    EXPECT_EQ(marks[2].level, tpo::Level::Vah);
    EXPECT_EQ(marks[2].end, E::Unresolved);
    EXPECT_DOUBLE_EQ(marks[2].y, y(100260)); // VAH on its row's top edge
    // Every tag names the price its line is drawn at.
    for (const auto& mark : marks) {
        if (mark.text.empty()) continue; // a touched line carries no text
        auto number = QString::fromStdString(mark.text).section(' ', 1).remove(',');
        EXPECT_DOUBLE_EQ(mark.y, y(number.toDouble())) << mark.text;
    }
    EXPECT_DOUBLE_EQ(marks[2].tag.right(), x(Start - Day / 2)) << "an unresolved tag sits where the data ends";
    look.measure = pr::Measure::Volume;
    marks = pr::layoutLevels(*snapshot, look, frame, width);
    ASSERT_EQ(marks.size(), 1u);
    EXPECT_EQ(marks[0].text, "nPOC 100,055");
    // Two open lines a row apart: the older one keeps its line but loses its overlapping tag.
    look.measure = pr::Measure::Time; look.naked = pr::Naked::Poc;
    snapshot->profiles[0].nakedTime.poc = R(L::Poc, 10021, Start - Day, Start, E::Open);
    marks = pr::layoutLevels(*snapshot, look, frame, width);
    ASSERT_EQ(marks.size(), 2u);
    EXPECT_FALSE(marks[0].tag.isEmpty());
    EXPECT_TRUE(marks[1].tag.isEmpty());
    EXPECT_DOUBLE_EQ(marks[1].x1, 640);
    // The squares' own tags keep the pane's right edge.
    marks = pr::layoutLevels(*snapshot, look, {&cam, pane, pane, 44}, width);
    EXPECT_DOUBLE_EQ(marks[0].tag.right(), 640 - 44 - 2);
}
TEST(ProfileSettings, NakedLevelsAreOffByDefaultAndSwitchWithoutRefolding) {
    chart::ChartLayers layers; chart::ChartLookSettings look(layers); chart::LayerVisibility visibility;
    Ports ports; chart::PublishedFrame published; chart::FrameAck ack;
    chart::ChartViewController view(ports, ports, ports, published);
    ChartAgentPort port(view, published, ack, [] {}, nullptr, &visibility, nullptr, nullptr, &layers.profileFeed);
    EXPECT_EQ(port.profileLook()["profileNaked"].toString(), "off");
    EXPECT_EQ(layers.profiles.presentation().naked, pr::Naked::Off);
    QSignalSpy changed(&look.profiles, &chart::ProfileLookSettings::changed);
    QSignalSpy session(&look.profiles, &chart::ProfileLookSettings::sessionChanged);
    look.profiles.setNaked("all");
    EXPECT_EQ(layers.profiles.presentation().naked, pr::Naked::All);
    EXPECT_EQ(port.profileLook()["profileNaked"].toString(), "all");
    look.profiles.setNaked("vah"); EXPECT_EQ(look.profiles.naked(), "all");
    look.profiles.setNaked("poc"); EXPECT_EQ(look.profiles.naked(), "poc");
    EXPECT_EQ(changed.count(), 2); EXPECT_EQ(session.count(), 0) << "no new sessions, no fetch";
}
TEST(ProfileControls, NakedLevelsMenuFollowsTheSessionMenu) {
    HeaderStripModel header;
    header.setChartAttached(true);
    auto* menu = header.controlsMenu()->findChild<QMenu*>("controlsProfileNaked");
    ASSERT_NE(menu, nullptr);
    ASSERT_EQ(menu->actions().size(), 3);
    EXPECT_EQ(header.profileNakedText(), "Off");
    EXPECT_TRUE(menu->actions()[0]->isChecked());
    QSignalSpy selected(&header, &HeaderStripModel::profileNakedSelected);
    menu->actions()[1]->trigger();
    ASSERT_EQ(selected.count(), 1); EXPECT_EQ(selected[0][0].toString(), "poc");
    header.setProfileNaked("all");
    EXPECT_EQ(header.profileNakedText(), "nPOC+VA");
    EXPECT_TRUE(menu->actions()[2]->isChecked());
    const auto actions = header.controlsMenu()->actions();
    const auto session = header.controlsMenu()->findChild<QMenu*>("controlsProfileSession")->menuAction();
    EXPECT_EQ(actions[actions.indexOf(session) + 1], menu->menuAction());
}

}
int main(int argc, char** argv) {
    qputenv("QT_QPA_PLATFORM", "offscreen"); qunsetenv("SENTINEL_PROFILE_DATA");
    QApplication app(argc, argv);
    ::testing::InitGoogleTest(&argc, argv); return RUN_ALL_TESTS();
}
