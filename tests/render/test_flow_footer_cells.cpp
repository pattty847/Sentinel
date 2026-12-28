#include <QObject> // Qt defines the word emit as empty: the visitors must still call back
// Synthetic, deterministic: hand-built snapshots and cameras. No live data.
#include "chart/core/FlowFooterCells.hpp"
#include <gtest/gtest.h>
#include <cstring>
#include <memory>
#include <random>
#include <vector>
using namespace chart;
namespace {
constexpr int64_t kT0 = 1798329600000; // 2026-12-27T00:00:00Z
constexpr double kLabel = 56;
struct Snap {
    std::vector<CvdPoint> points; std::vector<FlowFooterTotals> totals;
    int64_t tf = 60000; CvdReset reset = CvdReset::Day; double sum = 0;
    void bar(int64_t i, double delta, double volume) {
        sum += delta; points.push_back({kT0 + i * tf, kT0, sum, kT0}); totals.push_back({delta, volume, true});
    }
    void quiet(int64_t i) { points.push_back({kT0 + i * tf, kT0, sum, kT0}); totals.push_back({}); }
    FooterData data() const { return {points.data(), totals.data(), int(points.size()), tf, reset}; }
};
// A camera whose left edge is at startMs (any fraction of a bar).
FooterView view(double startMs, double colPxDev, double tfMs, double dpr = 2, double widthPx = 800, double gutter = 100, double left = 0) {
    return {{colPxDev, tfMs, startMs * colPxDev / tfMs, dpr, startMs, left, left + widthPx}, 10, left + gutter};
}
std::string text(const FooterCell& c, int row) { char out[40]; footerCellText(c, row, out); return out; }
std::vector<FooterSpan> cells(const FooterData& d, const FooterView& v) {
    std::vector<FooterSpan> out; visitFooterCells(d, v, kLabel, [&](const FooterSpan& s) { out.push_back(s); }); return out;
}
} // namespace

TEST(FooterCells, EveryCellIsDrawnOnceWithoutHolesAndHitsAgreeWithItsEdges) {
    Snap s; for (int i = 0; i < 400; ++i) s.bar(i, i % 2 ? -1.5 : 2, 3);
    // Whole and fractional starts, fractional widths, both densities, an offset surface.
    for (double fraction : {0., .25, .3333333, .999}) for (double col : {1., 1.37, 7.3, 24., 131.7, 240.}) for (double dpr : {1., 1.5, 2.}) {
        SCOPED_TRACE(testing::Message() << fraction << " col=" << col << " dpr=" << dpr);
        const auto v = view(kT0 + (20 + fraction) * s.tf, col, s.tf, dpr, 800, 100, 7);
        const auto spans = cells(s.data(), v);
        ASSERT_FALSE(spans.empty());
        EXPECT_EQ(spans.front().x0, v.gutterRight); EXPECT_EQ(spans.back().x1, v.axis.right);
        for (size_t i = 0; i < spans.size(); ++i) {
            const auto& c = spans[i];
            ASSERT_LT(c.x0, c.x1);
            if (i) { ASSERT_EQ(c.x0, spans[i - 1].x1); ASSERT_EQ(c.cell.startMs, spans[i - 1].cell.endMs); }
            // Half-open: the first px of a cell is its own, the last double before its end too.
            for (double px : {c.x0, (c.x0 + c.x1) / 2, std::nextafter(c.x1, c.x0)})
                ASSERT_EQ(footerHit(s.data(), v, px, 20).cell.startMs, c.cell.startMs) << i << " px=" << px;
        }
    }
}
TEST(FooterCells, HitRoundTripsAtEveryEdgeOverRandomCameras) {
    std::mt19937_64 rng(593);
    std::uniform_real_distribution<double> frac(0, 1), logCol(-3, 8);
    int inverseWouldMiss = 0;
    for (int n = 0; n < 20000; ++n) {
        const int64_t tf = std::array<int64_t, 5>{1000, 5000, 60000, 3600000, 86400000}[n % 5];
        const auto v = view(double(kT0) + frac(rng) * 1e9, std::exp2(logCol(rng)), double(tf), n % 2 ? 2 : 1.25, 1600, 0);
        const auto index = footer_cells::indexAt(v.axis, tf, v.axis.left + frac(rng) * 1600);
        ASSERT_TRUE(index);
        const double edge = v.axis.x(double(*index * tf));
        const double next = v.axis.x(double((*index + 1) * tf));
        ASSERT_EQ(*footer_cells::indexAt(v.axis, tf, edge), *index);
        ASSERT_EQ(*footer_cells::indexAt(v.axis, tf, std::nextafter(next, edge)), *index);
        ASSERT_EQ(*footer_cells::indexAt(v.axis, tf, next), *index + 1);
        inverseWouldMiss += int64_t(std::floor(v.axis.timeAt(edge) / double(tf))) != *index;
    }
    EXPECT_GT(inverseWouldMiss, 100) << "the settling step is needed: a bare inverse map lands on the neighbour";
    RecordProperty("bareInverseMissesOf20000", inverseWouldMiss);
    std::printf("bare inverse mapping misses %d of 20000 edges\n", inverseWouldMiss);
}
TEST(FooterCells, FractionalStartKeepsThePartialFirstCellAndDropsOnlyItsClippedText) {
    Snap s; for (int i = 0; i < 20; ++i) s.bar(i, 1, 2);
    auto v = view(kT0 + 2.5 * s.tf, 200, s.tf, 2, 800, 0); // 100 px cells, the first one half visible
    const auto spans = cells(s.data(), v);
    EXPECT_EQ(spans[0].cell.startMs, kT0 + 2 * s.tf); EXPECT_EQ(spans[0].x1 - spans[0].x0, 50);
    EXPECT_FALSE(spans[0].text); EXPECT_TRUE(spans[1].text);
    EXPECT_EQ(footerHit(s.data(), v, 0, 12).cell.startMs, kT0 + 2 * s.tf);
    EXPECT_EQ(footerHit(s.data(), v, 0, 12).cell.volume, 2);
}
TEST(FooterCells, NegativeDeltaAndCumulativeKeepSignInEveryReadout) {
    Snap s; s.bar(0, 1.25, 4); s.bar(1, -3.12345678, 5.5);
    const auto v = view(kT0, 200, s.tf, 2, 800, 0);
    const auto hit = footerHit(s.data(), v, 150, 12);
    ASSERT_EQ(hit.cell.state, FooterCellState::Bar);
    EXPECT_EQ(hit.cell.delta, -3.12345678);
    EXPECT_EQ(text(hit.cell, 0), "-3.12345678"); EXPECT_EQ(text(hit.cell, 1), "-1.87345678"); EXPECT_EQ(text(hit.cell, 2), "5.5");
    EXPECT_EQ(text(footerHit(s.data(), v, 50, 12).cell, 0), "+1.25");
}
TEST(FooterCells, TimesBeforeTheEpochFloorTowardThePast) {
    Snap s; s.tf = 60000;
    s.points = {{-120000, -120000, -1, -120000}, {-60000, -120000, -3, -120000}}; s.totals = {{-1, 1, true}, {-2, 2, true}};
    const auto v = view(-150000, 200, s.tf, 2, 800, 0);
    EXPECT_EQ(footerHit(s.data(), v, 49, 12).cell.startMs, -180000);
    EXPECT_EQ(footerHit(s.data(), v, 50, 12).cell.delta, -1);
    EXPECT_EQ(footerHit(s.data(), v, 249, 12).cell.delta, -2);
    EXPECT_EQ(footerHit(s.data(), v, 250, 12).cell.startMs, 0);
}
TEST(FooterCells, GapQuietAndZeroDeltaAreThreeDifferentAnswers) {
    Snap s; s.tf = 1000; s.bar(0, 2, 2); s.quiet(1); /* 2: gap */ s.bar(3, 0, 6);
    const auto v = view(kT0, 200, 1000, 2, 800, 0);
    const auto at = [&](double px) { return footerHit(s.data(), v, px, 12).cell; };
    EXPECT_EQ(at(150).state, FooterCellState::Quiet);
    EXPECT_EQ(text(at(150), 0), "0, no trades"); EXPECT_EQ(text(at(150), 2), "0, no trades");
    EXPECT_EQ(text(at(150), 1), "+2") << "the total holds level through a proven quiet second";
    EXPECT_EQ(at(250).state, FooterCellState::NoData); EXPECT_FALSE(at(250).known());
    for (int row = 0; row < 3; ++row) EXPECT_EQ(text(at(250), row), "no data");
    EXPECT_EQ(at(350).state, FooterCellState::Bar);
    EXPECT_EQ(text(at(350), 0), "0"); EXPECT_EQ(text(at(350), 2), "6");
    EXPECT_EQ(at(450).state, FooterCellState::NoData) << "right of the last bucket";
    // A minute chart never gets quiet points; a point without totals there proves nothing.
    Snap m; m.bar(0, 1, 1); m.quiet(1);
    EXPECT_EQ(footerHit(m.data(), view(kT0, 200, 60000, 2, 800, 0), 150, 12).cell.state, FooterCellState::NoData);
}
TEST(FooterCells, SubSecondChartsShareOneSecondTotalAndNeverSplitIt) {
    Snap s; s.tf = 1000; for (int i = 0; i < 5; ++i) s.bar(i, i == 1 ? -7 : 1, 10);
    // 100 ms candles 16 device px wide: a 1 s cell is 160 device px, 80 logical.
    const auto v = view(kT0 + 300, 16, 100, 2, 400, 0);
    const auto spans = cells(s.data(), v);
    ASSERT_EQ(spans.size(), 6u); // 56 px of the first second, four whole, the rest unknown
    double volume = 0; for (const auto& c : spans) if (c.cell.known()) volume += c.cell.volume;
    EXPECT_EQ(volume, 50) << "each second counted once";
    std::vector<int64_t> candles;
    for (int k = 0; k < 10; ++k) { // the ten candles of second 1
        const auto hit = footerHit(s.data(), v, 56 + 8 * k + 4, 12);
        EXPECT_EQ(hit.cell.startMs, kT0 + 1000); EXPECT_EQ(hit.cell.endMs, kT0 + 2000);
        EXPECT_EQ(hit.cell.delta, -7); EXPECT_EQ(hit.candlesPerCell, 10);
        EXPECT_EQ(hit.candleStartMs, kT0 + 1000 + 100 * k);
    }
    EXPECT_EQ(footerHit(s.data(), view(kT0, 16, 300, 2, 400, 0), 1, 12).candlesPerCell, 0) << "300 ms candles straddle seconds";
    EXPECT_EQ(footerHit(s.data(), view(kT0, 16, 1000, 2, 400, 0), 1, 12).candlesPerCell, 1);
}
TEST(FooterCells, VisibleResetNamesTheBucketThatStartsBeforeTheView) {
    Snap s; s.reset = CvdReset::Visible; for (int i = 3; i < 8; ++i) s.bar(i, 1, 1);
    const auto v = view(kT0 + 2.5 * s.tf, 200, s.tf, 2, 800, 0);
    EXPECT_EQ(footerHit(s.data(), v, 10, 12).cell.state, FooterCellState::BeforeView);
    EXPECT_EQ(footerHit(s.data(), v, 50, 12).cell.state, FooterCellState::Bar);
    s.reset = CvdReset::Day;
    EXPECT_EQ(footerHit(s.data(), v, 10, 12).cell.state, FooterCellState::NoData);
}
TEST(FooterCells, PartialHistoryBeforeTheResetIsFlaggedOnTheCumulative) {
    Snap s; s.bar(0, 1, 1); s.points[0].loadedFromMs = kT0 + 30000;
    const auto v = view(kT0, 200, s.tf, 2, 800, 0);
    EXPECT_TRUE(footerHit(s.data(), v, 1, 12).cell.cumulativePartial());
    s.points[0].loadedFromMs = kT0;
    EXPECT_FALSE(footerHit(s.data(), v, 1, 12).cell.cumulativePartial());
}
TEST(FooterCells, ZoomStepsThroughTextColourAndSampledWithoutChangingAnyValue) {
    Snap s; for (int i = 0; i < 8000; ++i) s.bar(i, i % 3 - 1.25, 1 + i % 7);
    const auto density = [&](double col) { return footerDensity(view(kT0, col, s.tf).axis, s.tf, kLabel); };
    // 56 px label + 4 + padding 4 = 64 logical = 128 device px at dpr 2.
    EXPECT_EQ(density(128), FooterDensity::Text); EXPECT_EQ(density(127.9), FooterDensity::Color);
    EXPECT_EQ(density(1), FooterDensity::Color); EXPECT_EQ(density(.999), FooterDensity::Sampled);
    for (double col : {240., 128., 40., 1., .5, .1}) {
        SCOPED_TRACE(col);
        const auto v = view(kT0 + 1000.25 * s.tf, col, s.tf);
        const auto spans = cells(s.data(), v);
        EXPECT_LE(spans.size(), size_t(1402));
        for (const auto& c : spans) {
            const auto i = (c.cell.startMs - kT0) / s.tf;
            if (i >= 8000) { ASSERT_FALSE(c.cell.known()); continue; }
            ASSERT_EQ(c.cell.delta, i % 3 - 1.25); ASSERT_EQ(c.cell.volume, 1 + i % 7);
            if (col < 128) ASSERT_FALSE(c.text);
        }
    }
    const auto v = view(kT0, .1, s.tf);
    const auto spans = cells(s.data(), v);
    EXPECT_EQ(spans.size(), 1400u); EXPECT_EQ(spans.back().x1, v.axis.right);
    for (const auto& c : spans) ASSERT_EQ(footerHit(s.data(), v, c.centre, 12).cell.startMs, c.cell.startMs);
    EXPECT_EQ(footerHit(s.data(), v, 300, 12).cellsPerPixel, 10);
}
TEST(FooterCells, RowsAndFixedGutterMapToTheExistingPaneLayout) {
    Snap s; s.bar(0, 1, 1);
    const auto v = view(kT0, 400, s.tf);
    const auto layout = FlowFooterLayout::place(10, 65);
    for (int row = 0; row < 3; ++row) for (double dy : {0., FlowFooterLayout::textPx})
        EXPECT_EQ(footerHit(s.data(), v, 150, layout.rowTop(row) + dy).row, row);
    EXPECT_EQ(footerHit(s.data(), v, 150, 10).row, 0);
    EXPECT_EQ(footerHit(s.data(), v, 150, 62).row, -1); EXPECT_TRUE(footerHit(s.data(), v, 150, 62).inside);
    for (double y : {9.999, 65.}) EXPECT_FALSE(footerHit(s.data(), v, 150, y).inside);
    const auto gutter = footerHit(s.data(), v, 99.9, 30);
    EXPECT_TRUE(gutter.gutter); EXPECT_EQ(gutter.row, 1); EXPECT_FALSE(gutter.cell.known());
    EXPECT_FALSE(footerHit(s.data(), v, 100, 30).gutter);
    EXPECT_FALSE(footerHit(s.data(), v, 800, 30).inside); EXPECT_FALSE(footerHit(s.data(), v, -0.1, 30).inside);
    // Panning moves cells, never the names' area.
    const auto panned = view(kT0 + 12345, 400, s.tf);
    EXPECT_EQ(cells(s.data(), panned).front().x0, cells(s.data(), v).front().x0);
}
TEST(FooterCells, AdaptiveModeStillMatchesTheBaseSelection) {
    Snap s; s.tf = 1000; for (int i = 0; i < 600; ++i) i % 11 == 5 ? s.quiet(i) : i % 17 == 3 ? void() : s.bar(i, 1, 1);
    for (double col : {3., 17.3, 64., 128., 200.}) for (double shift : {0., 37.4}) {
        const auto v = view(kT0 + shift * 1000, col, 1000, 2, 800, 100, 7);
        std::vector<double> got, want;
        const int n = visitAdaptiveColumns(s.data(), v, kLabel, [&](const FooterSpan& c) {
            got.push_back(c.centre); ASSERT_EQ(c.cell.state, FooterCellState::Bar); ASSERT_TRUE(c.text); });
        // FlowFooterLayer::drawColumns at 45086c16, transcribed.
        const auto& a = v.axis;
        const auto stride = FlowFooterLayout::stride(a.colPxF / a.dpr * s.tf / a.tfMs, kLabel + 4);
        for (size_t i = 0; i < s.points.size() && want.size() < 1024; ++i) {
            const auto time = s.points[i].timeMs;
            if (!s.totals[i].valid || !FlowFooterLayout::selected(time, s.tf, stride)) continue;
            const double x = a.left + ((double(time) + s.tf * .5) * a.colPxF / a.tfMs - a.leftF) / a.dpr;
            if (x - kLabel * .5 - 2 < v.gutterRight || x + kLabel * .5 + 2 > a.right) continue;
            want.push_back(x);
        }
        EXPECT_EQ(got, want); EXPECT_EQ(n, int(want.size())); EXPECT_FALSE(want.empty());
    }
}
TEST(FooterCells, ExactNumbersKeepWhatTheThreeDigitCellRounds) {
    const auto exact = [](double v, bool sign, int digits = 15) { char out[40]; footerExactNumber(v, out, sign, digits); return std::string(out); };
    char cell[24]; footerNumber(1234.56789012, cell, true); EXPECT_STREQ(cell, "+1.23k");
    EXPECT_EQ(exact(1234.56789012, true), "+1234.56789012");
    EXPECT_EQ(exact(.1 + .2, false), "0.3"); EXPECT_EQ(exact(.00000001, true), "+0.00000001");
    EXPECT_EQ(exact(100, false), "100"); EXPECT_EQ(exact(0, true), "0"); EXPECT_EQ(exact(-0., true), "0");
    EXPECT_EQ(exact(-1e-10, true), "-<0.00000001") << "a nonzero total never reads as zero";
    EXPECT_EQ(exact(.1 + .2 - .3, true, 12), "0") << "CUM rounding residue";
    EXPECT_EQ(exact(1e20, true), "+>999T"); EXPECT_EQ(exact(NAN, true), "");
    EXPECT_EQ(exact(999999999999999., false), "999999999999999");
}
TEST(FooterCells, UnusableInputsYieldNothing) {
    Snap s; s.bar(0, 1, 1);
    for (int bad = 0; bad < 6; ++bad) {
        auto v = view(kT0, 40, s.tf);
        if (bad == 0) v.axis.colPxF = 0; if (bad == 1) v.axis.dpr = 0; if (bad == 2) v.axis.leftF = NAN;
        if (bad == 3) v.axis.right = v.axis.left; if (bad == 4) v.axis.tfMs = -1; if (bad == 5) v.axis.colPxF = INFINITY;
        EXPECT_TRUE(cells(s.data(), v).empty()) << bad; EXPECT_FALSE(footerHit(s.data(), v, 200, 12).inside) << bad;
    }
    const auto v = view(kT0, 40, s.tf);
    EXPECT_FALSE(footerHit(s.data(), v, NAN, 12).inside);
    auto none = s.data(); none.timeframeMs = 0;
    EXPECT_TRUE(cells(none, v).empty()); EXPECT_FALSE(footerHit(none, v, 200, 12).inside);
    for (const auto& c : cells(FooterData{nullptr, nullptr, 0, 60000}, v)) ASSERT_FALSE(c.cell.known());
}
