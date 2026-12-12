// Wall radar badges and edge pills (LadderBadges through LadderLayer): layout in
// logical pixels on the drawn rows, edge pills by real price against the drawn window,
// the badge node outside the ladder zone's clip, the text stage, the text renderer's
// reservation (zero tail, no allocation through endFrame on a real window).
#include "chart/layers/ChartLayers.hpp"
#include "chart/feeds/BookLadderFeed.hpp"
#include "marketdata/model/TradeData.h"
#include "chart/layers/LadderBadges.hpp"
#include "chart/layers/LadderGrid.hpp"
#include "chart/layers/LadderLayer.hpp"
#include "chart/core/ChartFrame.hpp"
#include "lab/OffscreenQuick.hpp"
#include "lab/RhiBackend.hpp"
#include "render/ChartTextNode.hpp"
#include "render/ChartTextRenderer.hpp"
#include "render/heatmap/HeatmapLabelLayout.hpp"
#include <QGuiApplication>
#include <QQuickWindow>
#include <QSGClipNode>
#include <QSGGeometryNode>
#include <QSGOpacityNode>
#include <gtest/gtest.h>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <vector>

// Allocation counter (test binary only).
namespace {
std::atomic<bool> gCounting{false};
std::atomic<size_t> gAllocations{0};
void* counted(std::size_t n) {
    if (gCounting.load(std::memory_order_relaxed)) gAllocations.fetch_add(1, std::memory_order_relaxed);
    if (void* p = std::malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}
} // namespace
void* operator new(std::size_t n) { return counted(n); }
void* operator new[](std::size_t n) { return counted(n); }
void* operator new(std::size_t n, const std::nothrow_t&) noexcept { return gCounting ? (gAllocations++, std::malloc(n ? n : 1)) : std::malloc(n ? n : 1); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }

namespace {
using chart::BadgePill;
using chart::LadderRow;
using chart::LadderSnapshot;
using S = LadderSnapshot;
constexpr int64_t kTf = 60'000;
constexpr double kLadderPx = 120; // the ladder zone: x 520..640 of the 640 px pane
constexpr double kPillRight = 640 - kLadderPx - chart::kBadgeInsetPx;

const ChartTextAtlas& atlas() {
    static ChartTextAtlas a = [] {
        ChartTextAtlas out;
        ChartTextAtlas::BuildParams p; // as ChartTextLayer::buildMsdfAtlas
        p.fontFamily = "Roboto Mono";
        p.fontPx = 64;
        p.pxRange = 4.0f;
        p.charset = QStringLiteral(" 0123456789.+-,:/$%kMBABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz");
        p.resourceFont = QStringLiteral(":/fonts/RobotoMono/RobotoMono-Regular.ttf");
        out.build(p);
        return out;
    }();
    return a;
}

chart_raster::RasterInputs inputs(double lo, double hi, double tick, double dpr, double height) {
    chart_raster::RasterInputs in;
    in.timeStart = 0;
    in.timeEnd = 60 * kTf;
    in.minPrice = lo;
    in.maxPrice = hi;
    in.tfMs = double(kTf);
    in.tick = tick;
    in.itemWidthLogical = 640;
    in.itemHeightLogical = height;
    in.dpr = dpr;
    return in;
}

chart_raster::RasterCamera camera(double lo, double hi, double tick = 1, double dpr = 1, double height = 320) {
    return chart_raster::computeRaster(inputs(lo, hi, tick, dpr, height), {});
}

std::string text(const BadgePill& p) { return std::string(p.text, size_t(p.length)); }
int inkChars(const BadgePill& p) {
    int n = 0;
    for (int i = 0; i < p.length; ++i) n += p.text[i] != ' ';
    return n;
}
double sizeTextWidth(const BadgePill& p) {
    double advance = 0;
    for (int i = 0; i < p.length && p.text[i] != ' '; ++i)
        advance += atlas().glyph(QChar(p.text[i])).advance;
    return advance * chart::kBadgeFontPx / atlas().fontPx();
}

struct BadgeRig {
    chart::LadderLayer layer;
    QSGNode root;
    ChartTextRenderer text;
    chart_raster::RasterCamera cam;
    QQuickWindow* window = nullptr;
    bool atlasReady = true;
    double paneWidth = 640;
    uint64_t serial = 0;
    explicit BadgeRig(const chart_raster::RasterCamera& c) : cam(c) { root.appendChildNode(layer.createContainer()); }
    // A fresh valid, complete radar snapshot covering bins [lo, lo + count) at bin 1.
    LadderSnapshot& snapshot(int64_t lo = 0, int count = 4096, double serverTick = 1, int64_t group = 1) {
        auto& s = layer.mailbox().back();
        s.valid = s.complete = s.radar = true;
        s.serverTick = serverTick;
        s.group = group;
        s.binLo = lo;
        s.rowCount = count;
        s.wallMultiple = 4;
        s.walls = {};
        for (auto& row : s.rows) row = LadderRow{};
        s.serial = ++serial; // the mailbox alternates two buffers: one counter for both
        return s;
    }
    LadderRow& row(int64_t k) { return layer.mailbox().back().rows[size_t(k - layer.mailbox().back().binLo)]; }
    void wall(int64_t k, int side, float size, uint32_t seenMs = 60'000, uint16_t flickers = 0, bool hot = false) {
        auto& r = row(k);
        (side == S::kBid ? r.bid : r.ask) = size;
        (side == S::kBid ? r.bidWallMs : r.askWallMs) = seenMs;
        (side == S::kBid ? r.bidFlickers : r.askFlickers) = flickers;
        r.flags |= side == S::kBid ? LadderRow::kBidLarge : LadderRow::kAskLarge;
        if (hot) r.flags |= side == S::kBid ? LadderRow::kBidHot : LadderRow::kAskHot;
    }
    void candidate(int side, int direction, double price, float size, bool capped = false) {
        layer.mailbox().back().walls[size_t(side)][size_t(direction)] = {price, size, true, capped};
    }
    chart::ChartFrame frame() const {
        chart::ChartFrame f;
        f.context.raster = cam;
        f.context.time.activeTimeframeMs = int64_t(cam.tfMs);
        f.context.overlays.ladderPx = kLadderPx;
        f.context.itemBounds = QRectF(0, 0, paneWidth, cam.heightDev / cam.dpr);
        f.context.surfaceBounds = f.context.itemBounds;
        f.context.surfaceDpr = cam.dpr;
        return f;
    }
    // One frame as the registry runs it: sync, the layer's nodes, then the text stage.
    void draw() {
        const auto f = frame();
        chart::LayerNodeContext context{window, &root, text, atlas(), atlasReady};
        layer.sync(f);
        layer.updateNodes(f, context);
        text.beginFrame(&root, window, atlas());
        layer.submitLabels(f, context);
        text.endFrame();
    }
    void post() {
        layer.mailbox().post();
        draw();
    }

    const std::vector<BadgePill>& pills() const { return layer.badges().pills(); }
    int rowBadges() const { return layer.badges().stats().rowBadges; }
    QSGOpacityNode* gate() { return static_cast<QSGOpacityNode*>(root.firstChild()); }
};

// --------------------------------------------------------------- formatting
TEST(LadderBadges, FormatsMoneyInFixedBuffers) {
    char b[chart::kBadgeChars];
    const auto money = [&](double v) { return std::string(b, size_t(chart::formatMoney(v, b))); };
    // The chart number format with '$' (formatChartNumber), as heatmap labels print USD.
    EXPECT_EQ(money(0), "$0");
    EXPECT_EQ(money(0.5), "$0.5");
    EXPECT_EQ(money(61.26), "$61.3");
    EXPECT_EQ(money(999), "$999");
    EXPECT_EQ(money(999.6), "$1k");
    EXPECT_EQ(money(12'345), "$12.3k");
    EXPECT_EQ(money(999'900), "$1M");
    EXPECT_EQ(money(1'070'000), "$1.07M");
    EXPECT_EQ(money(2.1e9), "$2.1B");
    EXPECT_EQ(money(5e12), "$5T");
    EXPECT_EQ(money(5e15), ">$999T");
    EXPECT_EQ(money(std::nan("")), "$0");
}

// ------------------------------------------------------------ (16) layout
TEST(LadderBadges, RowsShorterThanAPillKeepTheirBadgeAndWallColour) {
    for (const double dpr : {1.0, 2.0}) {
        SCOPED_TRACE(dpr);
        BadgeRig rig(camera(80, 110, 1, dpr)); // 30 rows in 320 px: 10.7 px each
        rig.snapshot();
        rig.wall(95, S::kBid, 10);
        rig.post();
        ASSERT_TRUE(rig.layer.drawing());
        EXPECT_EQ(rig.rowBadges(), 1);
        EXPECT_GT(rig.text.submittedGlyphs(), 0);
        EXPECT_EQ(rig.layer.badgeVertexCount(), 6);
        EXPECT_EQ(rig.layer.vertexCount(), 6) << "the wall bar still draws";
    }
}

TEST(LadderBadges, AGlideFrameAtDpr2NeedsTheDrawnRowHeight) {
    for (const double height : {319.0, 321.0}) { // 20 rows: 15.95 and 16.05 logical px
        SCOPED_TRACE(height);
        BadgeRig rig(chart_raster::continuousRaster(inputs(90, 110, 1, 2.0, height)));
        ASSERT_TRUE(rig.cam.free);
        ASSERT_NE(rig.cam.rowPxF, std::round(rig.cam.rowPxF)) << "fractional rows";
        rig.snapshot();
        rig.wall(100, S::kBid, 10);
        rig.post();
        ASSERT_TRUE(rig.layer.drawing());
        EXPECT_EQ(rig.rowBadges(), 1);
        for (const auto& p : rig.pills()) {
            EXPECT_NE(rig.cam.yDev(100.5) / 2.0 - chart::kPillH / 2, p.rect.top()) << "the centred top is fractional";
            EXPECT_DOUBLE_EQ(p.rect.top() * 2.0, std::round(p.rect.top() * 2.0)) << "snapped to device pixels";
            EXPECT_DOUBLE_EQ(p.textTop * 2.0, std::round(p.textTop * 2.0));
        }
    }
}

// At four logical pixels per row, each 16-pixel band contains four row centres.
TEST(LadderBadges, ThinBandsChooseTheLargestWallNotionalAndKeepItsRowAndSide) {
    for (const double dpr : {1.0, 1.5, 2.0}) {
        SCOPED_TRACE(dpr);
        BadgeRig rig(chart_raster::continuousRaster(inputs(100, 180, 1, dpr, 320)));
        rig.snapshot();
        rig.wall(171, S::kBid, 12); // the first wall in the band is not the winner
        rig.wall(170, S::kAsk, 13); // $2216.5 beats row 168 at the same quantity
        rig.wall(168, S::kAsk, 13);
        rig.row(169).ask = 1000; // unflagged liquidity is not a wall
        rig.wall(164, S::kBid, 32);
        rig.wall(164, S::kAsk, 32, 60'000, 3, true); // side tie: hot ask
        rig.post();
        ASSERT_EQ(rig.rowBadges(), 2);
        EXPECT_EQ(text(rig.pills()[0]), "$2.22k");
        EXPECT_EQ(rig.pills()[0].colour, BadgePill::Ask);
        EXPECT_EQ(text(rig.pills()[1]), "$5.26k");
        EXPECT_EQ(rig.pills()[1].colour, BadgePill::AskHot);
        EXPECT_NEAR(rig.pills()[0].rect.center().y(), rig.cam.yDev(170.5) / dpr, 0.5 / dpr);
        EXPECT_NEAR(rig.pills()[1].rect.center().y(), rig.cam.yDev(164.5) / dpr, 0.5 / dpr);
        EXPECT_FALSE(rig.pills()[0].rect.intersects(rig.pills()[1].rect));
        EXPECT_EQ(rig.layer.badges().stats().dropped, 0);
    }
}

TEST(LadderBadges, ThinBandWinnersRespectRowCollisionsEdgePillsAndSurfaceBounds) {
    for (const double dpr : {1.0, 1.5, 2.0}) {
        BadgeRig rig(chart_raster::continuousRaster(inputs(100, 180, 1, dpr, 320)));
        rig.snapshot();
        rig.wall(179, S::kAsk, 20); // centre at 2: outside the surface
        rig.wall(175, S::kAsk, 20); // centre at 18: under the top edge pill
        rig.wall(172, S::kAsk, 30); // same band, larger: centre at 30, clear of edge
        rig.wall(171, S::kBid, 40); // next band: larger wall wins the collision with 172
        rig.wall(163, S::kBid, 20); // centre at 66: clear
        rig.wall(102, S::kBid, 20); // centre at 310: under the bottom edge pill
        rig.candidate(S::kAsk, S::kAbove, 185, 100);
        rig.candidate(S::kBid, S::kBelow, 95, 100);
        rig.post();
        ASSERT_EQ(rig.layer.badges().stats().edgePills, 2);
        ASSERT_EQ(rig.rowBadges(), 2);
        EXPECT_EQ(text(rig.pills()[2]), "$6.86k");
        EXPECT_EQ(text(rig.pills()[3]), "$3.27k");
        for (size_t i = 0; i < rig.pills().size(); ++i) {
            EXPECT_TRUE(rig.frame().context.surfaceBounds.contains(rig.pills()[i].rect));
            for (size_t j = 0; j < i; ++j)
                EXPECT_FALSE(rig.pills()[i].rect.intersects(rig.pills()[j].rect));
        }
    }
}

TEST(LadderBadges, ThinRowsSurviveCoarseAndFractionalTicksAndRedraws) {
    for (const double tick : {0.01, 1.0, 10.0}) {
        SCOPED_TRACE(tick);
        BadgeRig rig(camera(100 * tick, 180 * tick, tick, 2));
        rig.snapshot(0, 4096, tick / 10, 10);
        rig.wall(150, S::kBid, 10);
        rig.post();
        ASSERT_TRUE(rig.layer.drawing());
        ASSERT_EQ(rig.rowBadges(), 1);
        const QRectF rect = rig.pills()[0].rect;
        const auto label = text(rig.pills()[0]);
        EXPECT_EQ(label.find('$'), 0u);
        rig.draw();
        ASSERT_EQ(rig.rowBadges(), 1);
        EXPECT_EQ(text(rig.pills()[0]), label);
        EXPECT_EQ(rig.pills()[0].rect, rect);
        EXPECT_DOUBLE_EQ(rig.pills()[0].rect.top(), rect.top());
        rig.cam = camera(145 * tick, 155 * tick, tick, 2); // tall rows, same snapshot
        rig.draw();
        ASSERT_EQ(rig.rowBadges(), 1);
        rig.cam = camera(100 * tick, 180 * tick, tick, 2);
        rig.draw();
        ASSERT_EQ(rig.rowBadges(), 1);
        EXPECT_EQ(rig.pills()[0].rect, rect);
    }
}

TEST(LadderBadges, PriceBandsKeepTheSameWinnerAcrossSmallPans) {
    for (const double dpr : {1.0, 1.5, 2.0}) {
        BadgeRig rig(chart_raster::continuousRaster(inputs(100, 180, 1, dpr, 320)));
        const auto base = rig.cam;
        rig.snapshot();
        rig.wall(171, S::kAsk, 10);
        rig.wall(168, S::kBid, 100); // same absolute band, larger but lower
        rig.post();
        ASSERT_EQ(rig.rowBadges(), 1);
        const auto winner = text(rig.pills()[0]);
        const double top = rig.pills()[0].rect.top();
        for (const double dy : {-3.0, -2.0, 0.0, 2.0, 3.0, 6.0}) {
            SCOPED_TRACE(testing::Message() << "dpr=" << dpr << " pan=" << dy);
            rig.cam = chart_raster::shiftedRaster(base, 0, dy * dpr);
            rig.draw();
            ASSERT_EQ(rig.rowBadges(), 1);
            EXPECT_EQ(text(rig.pills()[0]), winner);
            EXPECT_EQ(rig.pills()[0].colour, BadgePill::Bid);
            EXPECT_NEAR(rig.pills()[0].rect.top(), top + dy, 1 / dpr);
        }
    }
}

TEST(LadderBadges, TheLargerWallWinsAcrossCollidingBands) {
    BadgeRig rig(camera(100, 180));
    rig.snapshot();
    rig.wall(172, S::kAsk, 10);
    rig.wall(171, S::kBid, 100);
    rig.post();
    ASSERT_EQ(rig.rowBadges(), 1);
    EXPECT_EQ(rig.pills()[0].colour, BadgePill::Bid);
    EXPECT_NEAR(rig.pills()[0].rect.center().y(), rig.cam.yDev(171.5), 0.5);
}

TEST(LadderBadges, AClippedBandWinnerFallsBackToTheNextWall) {
    BadgeRig rig(camera(100, 180));
    rig.snapshot();
    rig.wall(179, S::kAsk, 100); // largest, but centre at 2 is clipped
    rig.wall(176, S::kBid, 10); // same band, fits at centre 14
    rig.post();
    ASSERT_EQ(rig.rowBadges(), 1);
    EXPECT_EQ(rig.pills()[0].colour, BadgePill::Bid);
    EXPECT_NEAR(rig.pills()[0].rect.center().y(), rig.cam.yDev(176.5), 0.5);
}

TEST(LadderBadges, AnEdgeCollisionFallsBackWithinTheBand) {
    BadgeRig rig(camera(100, 180));
    rig.snapshot();
    rig.wall(175, S::kAsk, 100); // centre at 18 under the edge pill
    rig.wall(172, S::kBid, 10); // same band, centre at 30 is clear
    rig.candidate(S::kAsk, S::kAbove, 185, 100);
    rig.post();
    ASSERT_EQ(rig.layer.badges().stats().edgePills, 1);
    ASSERT_EQ(rig.rowBadges(), 1);
    EXPECT_EQ(rig.pills()[1].colour, BadgePill::Bid);
    EXPECT_FALSE(rig.pills()[0].rect.intersects(rig.pills()[1].rect));
}

TEST(LadderBadges, ARowCollisionFallsBackWithinTheBand) {
    BadgeRig rig(camera(100, 180));
    rig.snapshot();
    rig.wall(172, S::kAsk, 1000); // wins first
    rig.wall(171, S::kAsk, 100); // next band's largest collides with 172
    rig.wall(168, S::kBid, 50); // next in the same band, clear of 172
    rig.post();
    ASSERT_EQ(rig.rowBadges(), 2);
    EXPECT_EQ(rig.pills()[1].colour, BadgePill::Bid);
    EXPECT_NEAR(rig.pills()[1].rect.center().y(), rig.cam.yDev(168.5), 0.5);
    EXPECT_FALSE(rig.pills()[0].rect.intersects(rig.pills()[1].rect));
}

TEST(LadderBadges, TheFrameCapKeepsTheLargestWallsIncludingLowerBands) {
    BadgeRig rig(camera(1000, 1360, 1, 1, 1440)); // 90 four-row bands
    rig.snapshot();
    for (int band = 0; band < 90; ++band)
        rig.wall(1002 + 4 * band, S::kBid, float((90 - band) * 1000));
    rig.post();
    ASSERT_EQ(rig.rowBadges(), chart::kMaxBadges);
    EXPECT_EQ(rig.layer.badges().stats().dropped, 90 - chart::kMaxBadges);
    EXPECT_NEAR(rig.pills().front().rect.center().y(), rig.cam.yDev(1254.5), 0.5);
    EXPECT_NEAR(rig.pills().back().rect.center().y(), rig.cam.yDev(1002.5), 0.5);
    for (size_t i = 1; i < rig.pills().size(); ++i)
        EXPECT_FALSE(rig.pills()[i - 1].rect.intersects(rig.pills()[i].rect));
}

TEST(LadderBadges, ACappedCaptureDrawsOnlyKnownRowsAndNoUnobservedAges) {
    for (const int mode : {0, 1, 2}) { // level cap, word budget, book band
        SCOPED_TRACE(mode);
        BadgeRig rig(camera(88, 152)); // 5 px rows
        chart::BookLadderFeed feed(rig.layer.mailbox());
        feed.setPorts({[&] { MappingFrameContext f; f.raster = rig.cam; return f; }, {}, {}, {}, {}});
        feed.setEnabled(true);
        feed.setRadar(true, 4);
        feed.setScanBudget(mode == 1 ? 1 : chart::BookLadderFeed::kMaxScanWords,
                          mode == 0 ? 12 : chart::BookLadderFeed::kMaxLevels);
        LiveOrderBook book("TEST");
        book.initialize(mode == 2 ? 100 : 0, mode == 0 ? 400 : mode == 1 ? 191 : 139, 1);
        std::vector<BookLevelUpdate> levels;
        for (int k = 100; k < 140; ++k)
            levels.push_back({k < 120, double(k), k == 110 || k == 129 ? 100.0 : 1.0});
        book.applyUpdates(levels, {}, nullptr);
        feed.publish(book);
        feed.publishRows();
        rig.draw();
        const auto& snapshot = rig.layer.current();
        ASSERT_TRUE(snapshot.valid);
        ASSERT_FALSE(snapshot.complete);
        const int knownLo[] = {108, 72, 100}, knownEnd[] = {132, 128, 140};
        const int populated[] = {24, 28, 40}, badges[] = {2, 1, 2};
        const char* reasons[] = {"levels", "scan", "band"};
        EXPECT_STREQ(feed.lastReason(), reasons[mode]);
        EXPECT_EQ(snapshot.binLo, knownLo[mode]);
        EXPECT_EQ(snapshot.rowCount, knownEnd[mode] - knownLo[mode]);
        ASSERT_TRUE(rig.layer.drawing());
        EXPECT_EQ(rig.layer.vertexCount(), populated[mode] * 6);
        ASSERT_EQ(rig.rowBadges(), badges[mode]);
        for (const auto& pill : rig.pills()) {
            EXPECT_EQ(text(pill).find('$'), 0u);
            EXPECT_EQ(text(pill).find(' '), std::string::npos) << "no invented age/new status";
        }
        EXPECT_EQ(feed.tracker().acceptedUpdates(), 0u);
        EXPECT_EQ(feed.tracker().rejectedUpdates(), 0u);
        auto* clip = static_cast<QSGClipNode*>(rig.gate()->firstChild());
        const auto* bars = static_cast<QSGGeometryNode*>(clip->firstChild())->geometry()->vertexDataAsColoredPoint2D();
        for (int i = 0; i < rig.layer.vertexCount(); ++i) {
            EXPECT_GE(bars[i].y, rig.cam.yDev(knownEnd[mode]));
            EXPECT_LE(bars[i].y, rig.cam.yDev(knownLo[mode]));
        }
        rig.cam = camera(150, 170); // no overlap, even before the next publication
        rig.draw();
        EXPECT_FALSE(rig.layer.drawing());
        EXPECT_EQ(rig.gate()->opacity(), 0);
        EXPECT_EQ(rig.text.submittedGlyphs(), 0);
        feed.publishRows();
        rig.draw();
        EXPECT_EQ(rig.layer.current().rowCount, 0);
        EXPECT_FALSE(rig.layer.drawing());
    }
}

TEST(LadderBadges, APartiallyOverlappingViewClipsTheKnownRowsAndRequestsAPublish) {
    BadgeRig rig(camera(100, 180));
    auto& snapshot = rig.snapshot(120, 20);
    snapshot.complete = false;
    snapshot.evalTick = 1;
    snapshot.evalLo = 100;
    snapshot.evalHi = 180;
    rig.wall(125, S::kBid, 10);
    rig.wall(135, S::kAsk, 20);
    int requests = 0;
    rig.layer.setRepublishRequest([&] { ++requests; });
    rig.post();
    ASSERT_TRUE(rig.layer.drawing());
    ASSERT_EQ(rig.rowBadges(), 2);
    rig.layer.afterRendering();
    EXPECT_EQ(requests, 0);
    rig.cam = camera(130, 190); // only row 135 is in view, still overlaps known rows
    rig.draw();
    EXPECT_TRUE(rig.layer.drawing());
    EXPECT_EQ(rig.layer.vertexCount(), 6);
    EXPECT_EQ(rig.rowBadges(), 1);
    rig.layer.afterRendering();
    EXPECT_EQ(requests, 1);
    rig.cam = camera(100, 120); // touches the first known bin, but contains none of it
    rig.draw();
    EXPECT_FALSE(rig.layer.drawing());
    EXPECT_EQ(rig.text.submittedGlyphs(), 0);
}

TEST(LadderBadges, ThinLayoutReusesReservedStorageWithoutAllocating) {
    gAllocations = 0;
    gCounting = true;
    { chart::LadderMailbox probe; }
    gCounting = false;
    ASSERT_GE(gAllocations.load(), 1u) << "the counter sees library allocations";
    BadgeRig rig(camera(100, 180));
    auto& s = rig.snapshot();
    for (int k = 100; k < 180; ++k) rig.wall(k, S::kBid, float(k));
    rig.candidate(S::kAsk, S::kAbove, 185, 100);
    chart::LadderBadges badges;
    const auto& a = atlas();
    auto frame = rig.frame();
    badges.layout(s, frame.context, &a);
    ASSERT_GT(badges.stats().rowBadges, 0);
    const auto bytes = badges.capacityBytes();
    const auto* pills = badges.pills().data();
    const auto* glyphs = badges.glyphs().data();
    gAllocations = 0;
    gCounting = true;
    for (int i = 0; i < 120; ++i) {
        frame.context.raster = chart_raster::continuousRaster(inputs(100.0 + i * 0.01, 180.0, 1, 2, 320));
        s.rows[100].bidWallMs = i % 2 ? 59'000 : 60'000;
        s.rows[100].bidFlickers = uint16_t(i);
        badges.layout(s, frame.context, &a);
    }
    gCounting = false;
    EXPECT_EQ(gAllocations.load(), 0u);
    EXPECT_EQ(badges.capacityBytes(), bytes);
    EXPECT_EQ(badges.pills().data(), pills);
    EXPECT_EQ(badges.glyphs().data(), glyphs);
    EXPECT_GT(badges.stats().rowBadges, 0);
}

TEST(LadderBadges, AdjacentWallRowsGetSeparatePillsRightAlignedLeftOfTheLadderZone) {
    for (const double dpr : {1.0, 2.0}) {
        SCOPED_TRACE(dpr);
        BadgeRig rig(camera(90, 110, 1, dpr)); // 16 px rows
        rig.snapshot();
        rig.wall(100, S::kBid, 12);
        rig.wall(99, S::kBid, 10);
        rig.post();
        ASSERT_EQ(rig.pills().size(), 2u);
        const QRectF a = rig.pills()[0].rect, b = rig.pills()[1].rect;
        EXPECT_FALSE(a.intersects(b));
        EXPECT_DOUBLE_EQ(a.right(), kPillRight);
        EXPECT_DOUBLE_EQ(b.right(), kPillRight);
        EXPECT_LT(a.top(), b.top()) << "from the top: bin 100 first";
        EXPECT_NEAR(a.top() * dpr, std::round(a.top() * dpr), 1e-9) << "on device pixels";
        EXPECT_NEAR(rig.cam.yDev(100.5) / dpr, a.center().y(), 0.5) << "centred on its row";
        EXPECT_EQ(text(rig.pills()[0]), "$1.21k");
        EXPECT_EQ(rig.layer.badgeVertexCount(), 2 * 6);
    }
}

TEST(LadderBadges, RowNotionalsEndAtTheSameXAcrossHistoryAndDpr) {
    for (const double dpr : {1.0, 1.5, 2.0}) {
        SCOPED_TRACE(dpr);
        BadgeRig rig(camera(90, 110, 1, dpr));
        const auto fill = [&](uint32_t age, uint16_t flickers) {
            rig.snapshot();
            rig.wall(104, S::kAsk, 47'942, 14'000);
            rig.wall(102, S::kBid, 12, 60'000);
            rig.wall(100, S::kAsk, 7, age, flickers);
            rig.wall(98, S::kBid, 50, 120'000, 65'535);
        };
        fill(59'000, 3);
        rig.post();
        ASSERT_EQ(rig.pills().size(), 4u);
        EXPECT_EQ(text(rig.pills()[0]), "$5.01M");
        EXPECT_EQ(text(rig.pills()[1]), "$1.23k");
        EXPECT_EQ(text(rig.pills()[2]), "$704");
        EXPECT_EQ(text(rig.pills()[3]), "$4.93k");
        const auto& glyphs = rig.layer.badges().glyphs();
        size_t offset = 0;
        double right = 0;
        std::vector<QRectF> original;
        for (size_t i = 0; i < rig.pills().size(); ++i) {
            const auto& pill = rig.pills()[i];
            const size_t count = size_t(inkChars(pill));
            ASSERT_GT(count, 0u);
            ASSERT_LE(offset + count, glyphs.size());
            const double glyphRight = glyphs[offset + count - 1].rect.right();
            if (i) EXPECT_NEAR(glyphRight, right, 1.0 / dpr);
            else right = glyphRight;
            EXPECT_DOUBLE_EQ(pill.rect.right(), kPillRight);
            EXPECT_LE(std::abs(pill.textLeft + sizeTextWidth(pill) -
                               (pill.rect.right() - chart::kBadgePadX)),
                      0.5 / dpr + 1e-9);
            EXPECT_NEAR(pill.textLeft * dpr, std::round(pill.textLeft * dpr), 1e-9);
            offset += count;
        }
        ASSERT_EQ(offset, glyphs.size());
        for (const auto& glyph : glyphs) original.push_back(glyph.rect);
        fill(60'000, 0);
        rig.post();
        ASSERT_EQ(rig.layer.badges().glyphs().size(), original.size());
        for (size_t i = 0; i < original.size(); ++i)
            EXPECT_EQ(rig.layer.badges().glyphs()[i].rect, original[i]);
    }
}

TEST(LadderBadges, ABinWithBothSidesLargeGetsOneBadgeForTheLargerNotional) {
    BadgeRig rig(camera(90, 110));
    rig.snapshot();
    rig.wall(100, S::kBid, 10);
    rig.wall(100, S::kAsk, 11);
    rig.wall(102, S::kBid, 12, 5'000);
    rig.wall(102, S::kAsk, 9, 60'000, 3, true);
    rig.wall(104, S::kBid, 7);
    rig.wall(104, S::kAsk, 7, 60'000, 3, true); // tie: ask (hot)
    rig.post();
    ASSERT_EQ(rig.pills().size(), 3u);
    EXPECT_EQ(rig.pills()[0].colour, BadgePill::AskHot) << "bin 104: tie -> ask";
    EXPECT_EQ(text(rig.pills()[0]), "$732");
    EXPECT_EQ(rig.pills()[1].colour, BadgePill::Bid) << "bin 102: bid larger";
    EXPECT_EQ(text(rig.pills()[1]), "$1.23k");
    EXPECT_EQ(rig.pills()[2].colour, BadgePill::Ask) << "bin 100: ask larger";
}

// Principle 1: cyan/amber is liquidity only. A hot wall keeps its side's hue and is
// brighter, never the other side's colour.
TEST(LadderBadges, AHotWallKeepsItsSideColourAndIsBrighter) {
    BadgeRig rig(camera(90, 110));
    rig.snapshot();
    rig.wall(108, S::kBid, 10);
    rig.wall(104, S::kBid, 10, 60'000, 3, true);
    rig.wall(100, S::kAsk, 10);
    rig.wall(96, S::kAsk, 10, 60'000, 3, true);
    rig.post();
    ASSERT_EQ(rig.pills().size(), 4u);
    const BadgePill::Colour want[] = {BadgePill::Bid, BadgePill::BidHot, BadgePill::Ask, BadgePill::AskHot};
    const QRgb text[] = {chart::kBidText, chart::kBidHotText, chart::kAskText, chart::kAskHotText};
    size_t glyph = 0;
    for (size_t i = 0; i < 4; ++i) {
        SCOPED_TRACE(i);
        EXPECT_EQ(rig.pills()[i].colour, want[i]);
        for (int c = 0; c < inkChars(rig.pills()[i]); ++c, ++glyph)
            EXPECT_EQ(rig.layer.badges().glyphs()[glyph].color.rgba(), text[i]);
    }
    const auto luma = [](QRgb c) { return 0.2126 * qRed(c) + 0.7152 * qGreen(c) + 0.0722 * qBlue(c); };
    EXPECT_GT(luma(chart::kBidHotText), luma(chart::kBidText));
    EXPECT_GT(luma(chart::kAskHotText), luma(chart::kAskText));
    EXPECT_GT(qBlue(chart::kBidHotText), qRed(chart::kBidHotText)) << "cyan family";
    EXPECT_GT(qRed(chart::kAskHotText), qBlue(chart::kAskHotText)) << "amber family";
}

TEST(LadderBadges, ARowCutByTheEdgeOrUnderAnEdgePillHasNoBadge) {
    { // bin 110 is half above the top edge
        BadgeRig rig(camera(90.5, 110.5));
        rig.snapshot();
        rig.wall(110, S::kAsk, 10);
        rig.wall(105, S::kAsk, 10);
        rig.post();
        ASSERT_EQ(rig.pills().size(), 1u);
        EXPECT_GE(rig.pills()[0].rect.top(), 64.0) << "only bin 105";
    }
    { // a top-edge pill over bin 109's badge
        BadgeRig rig(camera(90, 110));
        rig.snapshot();
        rig.wall(109, S::kAsk, 10);
        rig.wall(105, S::kAsk, 10);
        rig.candidate(S::kAsk, S::kAbove, 115, 100);
        rig.post();
        EXPECT_EQ(rig.layer.badges().stats().edgePills, 1);
        EXPECT_EQ(rig.rowBadges(), 1) << "bin 109 suppressed, bin 105 drawn";
    }
}

// The wall radar text moves with the ladder: right-aligned at the zone's left edge, so a
// wall's longest bar ends where its badge begins, and wholly inside the price pane; a pane
// too narrow to hold a pill left of the zone shows none (rather than text off the pane).
TEST(LadderBadges, PillsStayInsideThePaneLeftOfTheLadderZone) {
    for (const double width : {640.0, 140.0}) {
        SCOPED_TRACE(width);
        BadgeRig rig(camera(90, 110));
        rig.paneWidth = width;
        rig.snapshot();
        rig.wall(100, S::kBid, 1'000);
        rig.wall(96, S::kAsk, 12);
        rig.candidate(S::kAsk, S::kAbove, 115, 100);
        rig.candidate(S::kBid, S::kBelow, 80, 100);
        rig.post();
        ASSERT_TRUE(rig.layer.drawing());
        const double zoneLeft = width - kLadderPx;
        for (const auto& pill : rig.pills()) {
            EXPECT_DOUBLE_EQ(pill.rect.right(), zoneLeft - chart::kBadgeInsetPx);
            EXPECT_GE(pill.rect.left(), 0.0) << "inside the pane";
            EXPECT_LE(pill.textLeft + sizeTextWidth(pill), zoneLeft);
        }
        if (width == 640.0) {
            EXPECT_EQ(rig.rowBadges(), 2);
            EXPECT_EQ(rig.layer.badges().stats().edgePills, 2);
        } else {
            EXPECT_TRUE(rig.pills().empty()) << "20 px left of the zone holds no pill";
            EXPECT_EQ(rig.layer.badgeVertexCount(), 0);
        }
    }
}

TEST(LadderBadges, AtMost64RowBadgesFromTheTopTheRestCounted) {
    BadgeRig rig(camera(0, 80, 1, 1, 1280)); // 80 rows of 16 px
    rig.snapshot();
    for (int64_t k = 0; k < 80; ++k) rig.wall(k, S::kBid, 10);
    rig.post();
    EXPECT_EQ(rig.rowBadges(), chart::kMaxBadges);
    EXPECT_EQ(rig.layer.badges().stats().dropped, 80 - chart::kMaxBadges);
    EXPECT_LT(rig.pills().front().rect.top(), 16.0) << "the top row first";
}

TEST(LadderBadges, RadarOffOrNoAtlasDrawsNoBadges) {
    for (const bool radar : {false, true}) {
        BadgeRig rig(camera(90, 110));
        rig.atlasReady = radar ? false : true;
        rig.snapshot().radar = radar;
        rig.wall(100, S::kBid, 10);
        rig.post();
        ASSERT_TRUE(rig.layer.drawing());
        EXPECT_TRUE(rig.pills().empty());
        EXPECT_EQ(rig.layer.badgeVertexCount(), 0);
    }
}

// ------------------------------------------------------------ (17) arrows
TEST(LadderBadges, EdgePillsStackAskNearestTheEdgeAndFollowTheCurrentWindow) {
    using chart::kEdgeInsetPx;
    using chart::kPillGapPx;
    using chart::kPillH;
    BadgeRig rig(camera(90, 110));
    rig.snapshot();
    rig.candidate(S::kAsk, S::kAbove, 120, 50);
    rig.candidate(S::kBid, S::kAbove, 115, 40);
    rig.candidate(S::kAsk, S::kBelow, 80, 30, true);
    rig.candidate(S::kBid, S::kBelow, 85, 20);
    rig.post();
    const auto& p = rig.pills();
    ASSERT_EQ(p.size(), 4u);
    EXPECT_EQ(p[0].colour, BadgePill::Ask);
    EXPECT_EQ(p[0].arrow, 1);
    EXPECT_DOUBLE_EQ(p[0].rect.top(), kEdgeInsetPx);
    EXPECT_EQ(p[1].colour, BadgePill::Bid);
    EXPECT_DOUBLE_EQ(p[1].rect.top(), kEdgeInsetPx + kPillH + kPillGapPx);
    EXPECT_EQ(p[2].colour, BadgePill::Ask);
    EXPECT_EQ(p[2].arrow, -1);
    EXPECT_DOUBLE_EQ(p[2].rect.top(), 320 - kEdgeInsetPx - kPillH);
    EXPECT_EQ(p[3].colour, BadgePill::Bid);
    EXPECT_DOUBLE_EQ(p[3].rect.top(), 320 - kEdgeInsetPx - 2 * kPillH - kPillGapPx);
    EXPECT_EQ(text(p[0]), "$6k  +$10");
    EXPECT_EQ(text(p[2]), "$2.4k  -$10");
    EXPECT_TRUE(p[2].hollow);
    {
        // A scaled display unit (x1K here) shows the distance in it; the notional stays USD.
        BadgeRig scaled(camera(90, 110));
        scaled.snapshot();
        scaled.layer.mailbox().back().priceExponent = 3;
        scaled.candidate(S::kAsk, S::kAbove, 120, 50);
        scaled.candidate(S::kBid, S::kAbove, 115, 40);
        scaled.post();
        ASSERT_FALSE(scaled.pills().empty());
        EXPECT_EQ(text(scaled.pills()[0]), "$6k  +10k x1K");
    }
    {
        // A scaled distance below 0.001 keeps its '<' and gains no '$' (no leading '$' dropped).
        BadgeRig tiny(camera(90, 110));
        tiny.snapshot();
        tiny.layer.mailbox().back().priceExponent = 3;
        tiny.candidate(S::kAsk, S::kAbove, 110.0000001, 50);
        tiny.candidate(S::kBid, S::kAbove, 115, 40);
        tiny.post();
        ASSERT_FALSE(tiny.pills().empty());
        EXPECT_EQ(text(tiny.pills()[0]), "$5.5k  +<0.001 x1K");
    }
    for (const auto& pill : p) EXPECT_DOUBLE_EQ(pill.rect.right(), kPillRight);
    // Three filled pills (6 + 3) and one capped (6 + 18 outline).
    EXPECT_EQ(rig.layer.badgeVertexCount(), 3 * (6 + 3) + 6 + 18);

    // The camera moves down after the publish: the bid "above" at 115 is on screen now.
    rig.cam = camera(100, 120);
    rig.draw();
    ASSERT_TRUE(rig.layer.drawing());
    ASSERT_EQ(rig.layer.badges().stats().edgePills, 3);
    EXPECT_EQ(rig.pills()[0].colour, BadgePill::Ask) << "120 is at the drawn top: above";
    EXPECT_EQ(rig.pills()[0].arrow, 1);
    EXPECT_EQ(rig.pills()[1].arrow, -1);
    EXPECT_EQ(rig.pills()[2].arrow, -1);
    EXPECT_EQ(text(rig.pills()[2]).substr(0, 7), "$1.7k  ") << "the bid below (85 x 20), not the on-screen 115";

    // An on-screen candidate with no rival on its side draws no pill at all.
    rig.snapshot();
    rig.candidate(S::kBid, S::kAbove, 115, 40);
    rig.post();
    EXPECT_EQ(rig.layer.badges().stats().edgePills, 0);
    EXPECT_EQ(rig.layer.badgeVertexCount(), 0);
}

// OVL-9: the notional reads first; the distance after it is dimmed, not a second value
// in the same weight.
TEST(LadderBadges, AnEdgePillDimsItsDistance) {
    BadgeRig rig(camera(90, 110));
    rig.snapshot();
    rig.candidate(S::kAsk, S::kAbove, 120, 50);
    rig.candidate(S::kBid, S::kBelow, 85, 20);
    rig.wall(100, S::kBid, 10);
    rig.post();
    ASSERT_EQ(rig.pills().size(), 3u);
    ASSERT_EQ(text(rig.pills()[0]), "$6k  +$10");
    ASSERT_EQ(text(rig.pills()[1]), "$1.7k  -$5");
    const auto& glyphs = rig.layer.badges().glyphs();
    std::string colours;
    for (const auto& glyph : glyphs) {
        const QRgb c = glyph.color.rgba();
        colours += c == chart::kDistanceText ? 'd' : c == chart::kAskText ? 'a' : c == chart::kBidText ? 'b' : '?';
    }
    EXPECT_EQ(colours, "aaadddd" "bbbbbddd" "bbbbbb") << "row badges are never dimmed";
    const auto luma = [](QRgb c) { return 0.2126 * qRed(c) + 0.7152 * qGreen(c) + 0.0722 * qBlue(c); };
    EXPECT_LT(luma(chart::kDistanceText), luma(chart::kAskText));
    EXPECT_LT(luma(chart::kDistanceText), luma(chart::kBidText));
}

TEST(LadderBadges, ABidAboveTheWindowPointsUpAndAnEdgeKeepsTheNearerOfASide) {
    BadgeRig rig(camera(90, 110));
    rig.snapshot();
    rig.candidate(S::kBid, S::kAbove, 112, 5);
    rig.post();
    ASSERT_EQ(rig.pills().size(), 1u);
    EXPECT_EQ(rig.pills()[0].colour, BadgePill::Bid);
    EXPECT_EQ(rig.pills()[0].arrow, 1);
    EXPECT_DOUBLE_EQ(rig.pills()[0].rect.top(), chart::kEdgeInsetPx) << "alone: at the edge";
    // Both bid candidates above after a pan: one pill, the nearer (not the larger).
    rig.snapshot();
    rig.candidate(S::kBid, S::kAbove, 112, 5);
    rig.candidate(S::kBid, S::kBelow, 89, 4);
    rig.post();
    rig.cam = camera(70, 88);
    rig.draw();
    ASSERT_EQ(rig.pills().size(), 1u);
    EXPECT_EQ(text(rig.pills()[0]).substr(0, 6), "$356  ") << "89 x 4, not 112 x 5";
    // Both below after a pan the other way: the nearer is the higher price.
    rig.cam = camera(120, 140);
    rig.draw();
    ASSERT_EQ(rig.pills().size(), 1u);
    EXPECT_EQ(rig.pills()[0].arrow, -1);
    EXPECT_EQ(text(rig.pills()[0]).substr(0, 6), "$560  ") << "112 x 5";
}

// ------------------------------------------------------------ (18) nodes
TEST(LadderBadges, TheBadgeNodeIsOutsideTheZoneClipAndRecreatedWithTheRoot) {
    BadgeRig rig(camera(90, 110));
    auto* gate = rig.gate();
    ASSERT_EQ(gate->childCount(), 2);
    EXPECT_EQ(gate->firstChild()->type(), QSGNode::ClipNodeType);
    EXPECT_EQ(gate->lastChild()->type(), QSGNode::GeometryNodeType);
    EXPECT_EQ(gate->firstChild()->childCount(), 1) << "only the bars under the clip";
    const auto creations = rig.layer.nodeCreations();
    rig.layer.onRootRebuilt();
    QSGNode root2;
    root2.appendChildNode(rig.layer.createContainer());
    EXPECT_EQ(rig.layer.nodeCreations(), creations + 1);
    EXPECT_EQ(root2.firstChild()->childCount(), 2);
}

// ------------------------------------------------------------ (14) text stage
TEST(LadderBadges, TheTextStageSubmitsTheBadgeGlyphsAndUpdateNodesNone) {
    chart::ChartLayers layers;
    BadgeRig rig(camera(90, 110)); // for its frame and snapshot helpers
    auto& s = layers.ladder.mailbox().back();
    s = LadderSnapshot{};
    s.valid = s.complete = s.radar = true;
    s.serverTick = 1;
    s.group = 1;
    s.binLo = 0;
    s.rowCount = 4096;
    s.serial = 1;
    for (const int64_t k : {100, 103}) {
        s.rows[size_t(k)].bid = 10;
        s.rows[size_t(k)].bidWallMs = 61'000;
        s.rows[size_t(k)].flags = LadderRow::kBidLarge;
    }
    s.walls[S::kAsk][S::kAbove] = {130, 2, true, false};
    layers.ladder.mailbox().post();
    QSGNode root;
    root.appendChildNode(layers.ladder.createContainer());
    auto& text = layers.text.renderer;
    chart::LayerNodeContext context{nullptr, &root, text, atlas(), true};
    const auto f = rig.frame();
    layers.ladder.sync(f);
    text.beginFrame(&root, nullptr, atlas());
    layers.ladder.updateNodes(f, context);
    EXPECT_EQ(text.submittedGlyphs(), 0) << "updateNodes submits no text";
    ASSERT_TRUE(layers.ladder.drawing());
    layers.text.updateNodes(f, context); // begin, axes, labels (heatmap, ladder), end
    int ink = 0;
    for (const auto& p : layers.ladder.badges().pills()) ink += inkChars(p);
    ASSERT_EQ(layers.ladder.badges().pills().size(), 3u);
    EXPECT_EQ(::text(layers.ladder.badges().pills()[1]).find('$'), 0u)
        << "the heatmap drew no cell labels: the badge keeps its notional";
    EXPECT_GT(ink, 0);
    EXPECT_EQ(text.submittedGlyphs(), ink);
    EXPECT_EQ(int(layers.ladder.badges().glyphs().size()), ink);
    EXPECT_EQ(text.droppedGlyphs(), 0);
}

TEST(LadderBadges, PartialCaptureSubmitsOneNotionalWhereHeatmapAndBadgeMeet) {
    for (const bool complete : {false, true}) {
        SCOPED_TRACE(complete ? "full capture" : "partial capture");
        chart::ChartLayers layers;
        BadgeRig rig(camera(90, 110));
        auto& s = layers.ladder.mailbox().back();
        s = LadderSnapshot{};
        s.valid = s.radar = true;
        s.complete = complete;
        s.serverTick = 1;
        s.group = 1;
        s.binLo = 90;
        s.rowCount = 21;
        s.serial = 1;
        s.rows[10].bid = 10;
        s.rows[10].flags = LadderRow::kBidLarge;
        layers.ladder.mailbox().post();

        QSGNode root;
        root.appendChildNode(layers.ladder.createContainer());
        const auto f = rig.frame();
        auto& submitted = layers.text.renderer;
        chart::LayerNodeContext context{nullptr, &root, submitted, atlas(), true};
        layers.ladder.sync(f);
        layers.ladder.updateNodes(f, context);
        layers.text.updateNodes(f, context);
        ASSERT_EQ(layers.ladder.badges().pills().size(), 1u);
        const auto& pill = layers.ladder.badges().pills().front();
        ASSERT_EQ(text(pill), "$1.01k");

        auto cells = std::make_shared<heatmap::LabelCells>();
        cells->key.serial = 1;
        cells->key.tfMs = kTf;
        cells->key.tickUnits = 100;
        cells->key.firstBucket = 0;
        cells->key.firstBin = 100;
        cells->key.columns = cells->key.rows = 1;
        cells->grid = {kTf, 0, 0, 1, 100, 1.0, 100, 100, 1};
        cells->cells.resize(1);
        cells->cells[0].word = heatmap::tiles::cellWord(heatmap::tiles::kCellValid, 20000);
        cells->cells[0].value = 10;
        heatmap::formatLabelCell(cells->cells[0], 100.5);
        ASSERT_EQ(std::string(cells->cells[0].usd[0]), text(pill));

        TimeAxisMapping mapping;
        mapping.viewStartMs = mapping.dataStartMs = 0;
        mapping.viewEndMs = mapping.dataEndMs = kTf;
        mapping.viewMinPrice = mapping.dataMinPrice = 100;
        mapping.viewMaxPrice = mapping.dataMaxPrice = 101;
        mapping.appendMs = kTf;
        mapping.tickSize = 1;
        mapping.drawRect = QRectF(pill.rect.center().x() - 60, pill.rect.center().y() - 20, 120, 40);
        mapping.srcRect = QRectF(0, 0, 1, 1);
        mapping.valid = true;
        heatmap::gpu::HeatmapLabelLayout labelLayout;
        heatmap::gpu::LabelStyle style;
        style.window = {6000, 24000};
        style.occlusion = layers.text.heatmapOcclusion();
        std::vector<ChartGlyphInstance> heatmapGlyphs;
        labelLayout.layout(cells, atlas(), mapping, 1.0, style, heatmapGlyphs);

        const int badgeInk = inkChars(pill);
        ASSERT_EQ(submitted.submittedGlyphs(), badgeInk);
        submitted.beginFrame(&root, nullptr, atlas());
        submitted.submitGlyphs(layers.ladder.badges().glyphs(), ChartTextRenderer::Priority::Low);
        submitted.submitGlyphs(heatmapGlyphs, ChartTextRenderer::Priority::Low);
        submitted.endFrame();
        EXPECT_EQ(submitted.submittedGlyphs(), badgeInk + int(heatmapGlyphs.size()));
        EXPECT_EQ(1 + int(!heatmapGlyphs.empty()), complete ? 2 : 1)
            << "one submitted badge text, plus a heatmap text only for the full capture";
    }
}

// ------------------------------------------------------------ (15b) zero tail
void poison(ChartTextNode& node) {
    auto* g = node.geometry();
    std::memset(g->vertexData(), 0x7f, size_t(g->vertexCount()) * size_t(g->sizeOfVertex()));
}
std::vector<ChartGlyphInstance> glyphs(int n) {
    std::vector<ChartGlyphInstance> out(static_cast<size_t>(n));
    for (int i = 0; i < n; ++i) out[size_t(i)].rect = QRectF(i, 1, 2, 3), out[size_t(i)].uv = QRectF(0.1, 0.1, 0.2, 0.2);
    return out;
}
bool zeroFrom(const ChartTextNode& node, int first, int end) {
    for (int g = first; g < end; ++g)
        if (!node.vertexIsZero(g)) return false;
    return true;
}

TEST(ChartTextNodeReserve, TheFirstUpdateAfterAReserveZeroesTheWholeTail) {
    {
        ChartTextNode node;
        node.reserve(1000);
        poison(node); // what an uninitialised allocation may hold
        node.updateGeometry({});
        EXPECT_TRUE(zeroFrom(node, 0, 1000));
    }
    {
        ChartTextNode node;
        node.reserve(1000);
        poison(node);
        node.updateGeometry(glyphs(1));
        EXPECT_FALSE(node.vertexIsZero(0));
        EXPECT_TRUE(zeroFrom(node, 1, 1000));
    }
    {
        ChartTextNode node;
        node.reserve(100);
        node.updateGeometry(glyphs(100));
        node.reserve(1000);
        EXPECT_EQ(node.capacityGlyphs(), 1000);
        poison(node);
        node.updateGeometry(glyphs(10));
        EXPECT_TRUE(zeroFrom(node, 10, 1000));
        node.reserve(500); // not larger: a no-op
        EXPECT_EQ(node.capacityGlyphs(), 1000);
    }
}

// --------------------------------------------- (15) allocation through endFrame
struct ColourNodes {
    ChartTextNode* bid = nullptr;
    ChartTextNode* ask = nullptr;
    ChartTextNode* hot = nullptr;
};
ColourNodes colourNodes(QSGNode& root) {
    ColourNodes out;
    const auto same = [](const QVector4D& a, QRgb b) { return std::abs(a.x() - qRed(b) / 255.0f) < 1e-3f && std::abs(a.y() - qGreen(b) / 255.0f) < 1e-3f && std::abs(a.z() - qBlue(b) / 255.0f) < 1e-3f; };
    for (QSGNode* top = root.firstChild(); top; top = top->nextSibling())
        for (QSGNode* n = top->firstChild(); n; n = n->nextSibling()) {
            auto* node = dynamic_cast<ChartTextNode*>(n);
            if (!node) continue;
            const auto& colour = static_cast<ChartTextMaterial*>(node->material())->color();
            if (same(colour, chart::kBidText)) out.bid = node;
            if (same(colour, chart::kAskText)) out.ask = node;
            if (same(colour, chart::kAskHotText)) out.hot = node;
        }
    return out;
}

// Frame f (1-based): min(f, 70) wall rows from the top (at most 64 badges); asks from frame 30, the hot
// colour from frame 45, the four edge pills from frame 60; history and size
// still cross digit boundaries, though only the size is rendered.
void fillFrame(BadgeRig& rig, int f) {
    auto& s = rig.snapshot(1000, 200);
    for (int64_t k = 1000; k < 1200; ++k) rig.row(k).bid = 1;
    const int walls = std::min(f, 70);
    for (int j = 0; j < walls; ++j) {
        const int64_t k = 1074 - j;
        const int side = f >= 30 && j % 2 ? S::kAsk : S::kBid;
        const float size = float((995'000.0 + f * 1000.0) * (j == 5 ? 1.1 : 1.0) / (double(k) + 0.5));
        rig.wall(k, side, size, uint32_t((f + 50) * 1000), uint16_t(j == 1 ? f : 0), f >= 45 && j == 5);
    }
    if (f >= 60) {
        rig.candidate(S::kAsk, S::kAbove, 1090, 5, true);
        rig.candidate(S::kBid, S::kAbove, 1080, 4);
        rig.candidate(S::kAsk, S::kBelow, 990, 3);
        rig.candidate(S::kBid, S::kBelow, 995, 2);
    }
    (void)s;
}

TEST(LadderBadgesGpu, WarmedFramesAllocateNothingThroughEndFrame) {
    if (const QString why = lab::gpuUnavailableReason(); !why.isEmpty())
        GTEST_SKIP() << "GPU case skipped: " << why.toStdString();
    gAllocations = 0;
    gCounting = true;
    { chart::LadderMailbox probe; } // library allocations (a local new/delete pair can be elided)
    gCounting = false;
    ASSERT_GE(gAllocations.load(), 1u) << "the counter sees allocations";

    lab::OffscreenQuick scene;
    QString error;
    ASSERT_TRUE(scene.create(QSize(640, 1200), &error)) << error.toStdString();
    ASSERT_TRUE(atlas().isBuilt());
    BadgeRig rig(camera(1000, 1075, 1, 1, 1200)); // 75 rows of 16 px
    rig.window = scene.window();

    fillFrame(rig, 1);
    rig.post();
    ASSERT_TRUE(rig.layer.drawing());
    EXPECT_EQ(rig.text.textureCount(), 5) << "every badge colour reserved with its texture";
    const size_t bytes = rig.text.capacityBytes();
    const int capacity = rig.text.nodeCapacityGlyphs();
    EXPECT_GE(capacity, 4 * chart::kMaxBadgeGlyphs);
    const size_t layoutBytes = rig.layer.badges().capacityBytes();
    std::vector<std::string> seen;
    size_t allocations = 0;
    int maxBadges = 0;
    for (int f = 2; f <= 120; ++f) {
        SCOPED_TRACE(f);
        fillFrame(rig, f);
        rig.layer.mailbox().post();
        gAllocations = 0;
        gCounting = true;
        rig.draw();
        gCounting = false;
        allocations += gAllocations.load();
        EXPECT_EQ(gAllocations.load(), 0u);
        ASSERT_TRUE(rig.layer.drawing());
        maxBadges = std::max(maxBadges, rig.rowBadges());
        for (const auto& p : rig.pills()) seen.push_back(text(p));
        const auto nodes = colourNodes(rig.root);
        ASSERT_TRUE(nodes.bid && nodes.ask && nodes.hot);
        EXPECT_FALSE(nodes.bid->vertexIsZero(0)) << "bid text drawn";
        EXPECT_EQ(!nodes.ask->vertexIsZero(0), f >= 30) << "ask text from frame 30";
        EXPECT_EQ(!nodes.hot->vertexIsZero(0), f >= 45) << "hot text from frame 45";
        EXPECT_EQ(rig.layer.badges().stats().edgePills, f >= 60 ? 4 : 0);
    }
    EXPECT_EQ(allocations, 0u);
    EXPECT_EQ(rig.text.textureCount(), 5);
    EXPECT_EQ(rig.text.capacityBytes(), bytes);
    EXPECT_EQ(rig.text.nodeCapacityGlyphs(), capacity);
    EXPECT_EQ(rig.layer.badges().capacityBytes(), layoutBytes);
    EXPECT_EQ(maxBadges, chart::kMaxBadges);
    const auto has = [&](const char* needle) {
        for (const auto& t : seen)
            if (t.find(needle) != std::string::npos) return true;
        return false;
    };
    EXPECT_TRUE(has("$999k") || has("$998k")) << "below a million";
    EXPECT_TRUE(has("$1M"));
    for (const auto& label : seen) {
        if (label.find("  +") == std::string::npos && label.find("  -") == std::string::npos)
            EXPECT_EQ(label.find(' '), std::string::npos);
    }

    // A second reservation allocates nothing.
    rig.text.beginFrame(&rig.root, rig.window, atlas());
    gAllocations = 0;
    gCounting = true;
    EXPECT_TRUE(rig.text.reserve(QColor::fromRgba(chart::kBidText), chart::kMaxBadgeGlyphs));
    gCounting = false;
    rig.text.endFrame();
    EXPECT_EQ(gAllocations.load(), 0u);
    EXPECT_EQ(rig.text.nodeCapacityGlyphs(), capacity);

    // A new root: the first frame reserves again (and allocates), then nothing.
    rig.layer.onRootRebuilt();
    rig.text.onRootRebuilt();
    QSGNode root2;
    root2.appendChildNode(rig.layer.createContainer());
    const auto drawOn = [&](QSGNode& root) {
        const auto frame = rig.frame();
        chart::LayerNodeContext context{rig.window, &root, rig.text, atlas(), true};
        rig.layer.sync(frame);
        rig.layer.updateNodes(frame, context);
        rig.text.beginFrame(&root, rig.window, atlas());
        rig.layer.submitLabels(frame, context);
        rig.text.endFrame();
    };
    gAllocations = 0;
    gCounting = true;
    drawOn(root2);
    gCounting = false;
    EXPECT_GT(gAllocations.load(), 0u) << "the new root's nodes and textures";
    EXPECT_EQ(rig.text.textureCount(), 5);
    const auto fresh = colourNodes(root2);
    ASSERT_TRUE(fresh.bid && fresh.ask && fresh.hot);
    for (auto* node : {fresh.bid, fresh.ask, fresh.hot}) {
        int used = 0;
        while (used < node->capacityGlyphs() && !node->vertexIsZero(used)) ++used;
        EXPECT_TRUE(zeroFrom(*node, used, node->capacityGlyphs())) << "the new node's unused tail";
    }
    for (int i = 0; i < 3; ++i) {
        gAllocations = 0;
        gCounting = true;
        drawOn(root2);
        gCounting = false;
        EXPECT_EQ(gAllocations.load(), 0u) << "frame " << i + 2 << " of the new root";
    }
}

TEST(LadderBadgesGpu, AReservedNodeZeroesItsTailThroughTheRenderer) {
    if (const QString why = lab::gpuUnavailableReason(); !why.isEmpty())
        GTEST_SKIP() << "GPU case skipped: " << why.toStdString();
    lab::OffscreenQuick scene;
    QString error;
    ASSERT_TRUE(scene.create(QSize(64, 64), &error)) << error.toStdString();
    ChartTextRenderer text;
    QSGNode root;
    EXPECT_FALSE(text.reserve(QColor(Qt::red), 1000)) << "outside a frame";
    text.beginFrame(&root, scene.window(), atlas());
    ASSERT_TRUE(text.reserve(QColor(Qt::red), 1000));
    EXPECT_EQ(text.textureCount(), 1);
    auto* node = dynamic_cast<ChartTextNode*>(root.firstChild()->firstChild());
    ASSERT_TRUE(node);
    poison(*node);
    text.endFrame(); // the colour is unused this frame
    EXPECT_TRUE(zeroFrom(*node, 0, 1000));

    // Outside a frame (after endFrame, after a root recreation before the next
    // beginFrame) reserve refuses and changes nothing.
    const auto unchanged = [&](const char* when) {
        SCOPED_TRACE(when);
        const int capacity = text.nodeCapacityGlyphs(), textures = text.textureCount();
        const size_t bytes = text.capacityBytes();
        const int children = root.firstChild()->childCount();
        EXPECT_FALSE(text.reserve(QColor(Qt::blue), 2000));
        EXPECT_FALSE(text.reserve(QColor(Qt::red), 4000));
        EXPECT_EQ(text.nodeCapacityGlyphs(), capacity);
        EXPECT_EQ(text.textureCount(), textures);
        EXPECT_EQ(text.capacityBytes(), bytes);
        EXPECT_EQ(root.firstChild()->childCount(), children);
    };
    unchanged("after endFrame");
    text.beginFrame(&root, scene.window(), atlas());
    text.endFrame();
    unchanged("after a second frame");
    text.onRootRebuilt();
    QSGNode root2;
    root2.appendChildNode(text.createRoot());
    EXPECT_FALSE(text.reserve(QColor(Qt::blue), 2000)) << "a new root before beginFrame";
    EXPECT_EQ(root2.firstChild()->childCount(), 0);
    EXPECT_EQ(text.nodeCapacityGlyphs(), 0);
    text.beginFrame(&root2, scene.window(), atlas());
    EXPECT_TRUE(text.reserve(QColor(Qt::blue), 2000)) << "inside the next frame";
    text.endFrame();
}
} // namespace

int main(int argc, char** argv) {
    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")) qputenv("QT_QPA_PLATFORM", "offscreen");
    QGuiApplication app(argc, argv);
    lab::selectQuickSceneGraph(); // before any QQuickWindow: Qt fixes the backend at the first one
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}

TEST(LadderBadges, BottomPillsFollowThePricePaneHeight) {
    BadgeRig rig(camera(100, 180));
    rig.snapshot(); rig.candidate(S::kAsk, S::kBelow, 90, 10); rig.post();
    ASSERT_EQ(rig.pills().size(), 1u);
    const double original = rig.pills()[0].rect.bottom();
    rig.cam = camera(100, 180, 1, 1, 224);
    rig.draw();
    EXPECT_EQ(rig.pills()[0].rect.bottom(), original - 96);
    rig.cam = camera(100, 180);
    rig.draw();
    EXPECT_EQ(rig.pills()[0].rect.bottom(), original);
}

TEST(LadderBadges, TinyRemainderDropsBottomPillsButKeepsFittingRows) {
    BadgeRig rig(camera(100, 180));
    auto& snapshot = rig.snapshot();
    rig.candidate(S::kAsk, S::kBelow, 90, 10); rig.wall(177, S::kAsk, 20);
    chart::LadderBadges badges;
    auto frame = rig.frame();
    frame.context.surfaceBounds.setHeight(20);
    badges.layout(snapshot, frame.context, &atlas());
    EXPECT_EQ(badges.stats().edgePills, 0);
    ASSERT_EQ(badges.stats().rowBadges, 1);
    EXPECT_LE(badges.pills()[0].rect.bottom(), 20);
    // Top pills still exist: only the bottom edge loses its unavailable space.
    rig.candidate(S::kAsk, S::kAbove, 190, 10);
    badges.layout(snapshot, frame.context, &atlas());
    ASSERT_EQ(badges.stats().edgePills, 1);
    EXPECT_EQ(badges.pills()[0].arrow, 1);
}

TEST(LadderBadges, BottomPillsUseAllOfThePriceSurface) {
    BadgeRig rig(camera(100, 180));
    rig.snapshot(); rig.candidate(S::kAsk, S::kBelow, 90, 10); rig.post();
    ASSERT_EQ(rig.pills().size(), 1u);
    EXPECT_GT(rig.pills()[0].rect.bottom(), 300);
}
