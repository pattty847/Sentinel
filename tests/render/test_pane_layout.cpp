#include "chart/core/PaneLayout.hpp"
#include "chart/core/PaneArrangement.hpp"
#include "chart/core/PaneCamera.hpp"
#include <gtest/gtest.h>
#include <limits>

using namespace chart;
namespace {
PaneLayout standard() {
    PaneLayout layout;
    EXPECT_TRUE(layout.setPanes({{1, 0, 80, true, true}, {2, 96, 24, false, true}, {3, 55, 55, false, false}}));
    return layout;
}
}
TEST(PaneLayout, StoredLogicalHeightsAndDividersLeaveThePriceRemainder) {
    const auto layout = standard();
    for (double height : {300., 900., 1200.}) {
        const auto panes = layout.layout(height);
        ASSERT_EQ(panes.size(), 3u);
        EXPECT_EQ(panes[0].top, 0);
        EXPECT_EQ(panes[0].height, height - 153);
        EXPECT_EQ(panes[1].top, height - 152);
        EXPECT_EQ(panes[1].height, 96);
        EXPECT_EQ(panes[2].top, height - 55);
        EXPECT_EQ(panes[2].height, 55);
    }
}
TEST(PaneLayout, SmallHostRespectsEveryMinimumAndRetainsPreferredHeights) {
    const auto layout = standard();
    const auto small = layout.layout(180);
    EXPECT_EQ(small[0].height, 80);
    EXPECT_EQ(small[1].height, 43);
    EXPECT_EQ(small[2].height, 55);
    const auto tiny = layout.layout(1);
    EXPECT_EQ(tiny[0].height, 80);
    EXPECT_EQ(tiny[1].height, 24);
    EXPECT_EQ(tiny[2].height, 55);
    EXPECT_EQ(layout.layout(900)[1].height, 96);
}
TEST(PaneLayout, DividerStopsAtPriceAndIndicatorMinimumAndFooterCannotResize) {
    auto layout = standard();
    EXPECT_EQ(layout.resizeDivider(0, -1000, 300), -67);
    EXPECT_EQ(layout.layout(300)[0].height, 80);
    EXPECT_EQ(layout.layout(300)[1].height, 163);
    EXPECT_EQ(layout.resizeDivider(0, -1, 300), 0);
    EXPECT_EQ(layout.resizeDivider(0, 1000, 300), 139);
    EXPECT_EQ(layout.layout(300)[1].height, 24);
    const auto saved = layout.serialize();
    EXPECT_EQ(layout.resizeDivider(1, 10, 300), 0);
    EXPECT_EQ(layout.serialize(), saved);
}
TEST(PaneLayout, ReorderingAndAddingPreserveIdentityAndFlexiblePrice) {
    auto layout = standard();
    ASSERT_TRUE(layout.move(2, 0));
    EXPECT_EQ(layout.layout(300)[0].id, 2u);
    EXPECT_EQ(layout.resizeDivider(0, 1000, 300), 67);
    EXPECT_EQ(layout.layout(300)[1].height, 80);
    ASSERT_TRUE(layout.add({4, 45, 20, false, true}, 1));
    EXPECT_EQ(layout.panes()[1].id, 4u);
    EXPECT_FALSE(layout.add({4, 50, 10, false, true}, 0));
    EXPECT_FALSE(layout.remove(1));
    EXPECT_TRUE(layout.remove(4));
}
TEST(PaneLayout, SerializationRoundTripsOrderLogicalPixelsAndResizePolicy) {
    auto layout = standard();
    layout.move(2, 0);
    layout.resizeDivider(0, 0.125, 900);
    const auto restored = PaneLayout::deserialize(layout.serialize());
    ASSERT_TRUE(restored);
    EXPECT_EQ(restored->panes(), layout.panes());
    EXPECT_EQ(restored->serialize(), layout.serialize());
    EXPECT_FALSE(PaneLayout::deserialize("2 1 1 1 0 80 1 1"));
    EXPECT_FALSE(PaneLayout::deserialize("1 -1 1 1 0 80 1 1"));
    EXPECT_FALSE(PaneLayout::deserialize(layout.serialize() + " garbage"));
}
TEST(PaneCamera, AutoRangeIsContinuousAndRevisionBelongsToPublishedRange) {
    PaneCamera camera;
    camera.fit(100.25, 100.75);
    const auto first = camera.snapshot();
    EXPECT_DOUBLE_EQ(first.min, 100.25);
    EXPECT_DOUBLE_EQ(first.max, 100.75);
    EXPECT_EQ(first.revision, 1u);
    camera.fit(100.25, 100.75);
    EXPECT_EQ(camera.snapshot().revision, first.revision);
    camera.fit(-0.75, -0.25);
    EXPECT_EQ(camera.snapshot().revision, first.revision + 1);
    EXPECT_DOUBLE_EQ(first.min, 100.25);
    camera.fit(0, 0);
    EXPECT_LT(camera.snapshot().min, 0);
    EXPECT_GT(camera.snapshot().max, 0);
}

TEST(PaneLayout, BlockedDividerDoesNotOverwriteTheStoredHeightOnASmallHost) {
    auto layout = standard();
    const auto saved = layout.serialize();
    EXPECT_EQ(layout.resizeDivider(0, -100, 180), 0);
    EXPECT_EQ(layout.serialize(), saved);
}

TEST(PaneLayout, ResizingCompressedNeighboursKeepsEveryOtherPaneInPlace) {
    PaneLayout layout;
    ASSERT_TRUE(layout.setPanes({{1, 0, 80, true, true}, {2, 96, 24, false, true},
        {4, 96, 24, false, true}, {5, 96, 24, false, true}, {3, 55, 55, false, false}}));
    const auto before = layout.layout(300);
    ASSERT_EQ(layout.resizeDivider(1, 5, 300), 5);
    const auto after = layout.layout(300);
    EXPECT_NEAR(after[1].height, before[1].height + 5, 1e-10);
    EXPECT_NEAR(after[2].height, before[2].height - 5, 1e-10);
    for (const int i : {0, 3, 4}) {
        EXPECT_NEAR(after[i].top, before[i].top, 1e-10);
        EXPECT_NEAR(after[i].height, before[i].height, 1e-10);
    }
}

TEST(PaneLayout, FlowCompositionDropsFooterBeforeClampingCvdAndNeverCoversTimeAxis) {
    const auto full = PaneLayout::flowPanes(300, 96, true);
    ASSERT_EQ(full.size(), 3u);
    EXPECT_EQ(full[0].id, 1u); EXPECT_EQ(full[1].id, 3u); EXPECT_EQ(full[2].id, 2u);
    EXPECT_EQ(full[1].height, 55);
    for (const double height : {232., 200., 160., 100., 80.}) {
        const auto panes = PaneLayout::flowPanes(height, 96, true);
        EXPECT_GE(panes.front().height, 80);
        EXPECT_LE(panes.back().top + panes.back().height, height);
        EXPECT_EQ(panes.size(), height > 81 ? 2u : 1u);
        for (const auto& pane : panes) EXPECT_NE(pane.id, 3u);
    }
    const auto footerOnly = PaneLayout::flowPanes(136, 0, true);
    ASSERT_EQ(footerOnly.size(), 2u);
    EXPECT_EQ(footerOnly[1].height, 55);
    EXPECT_EQ(PaneLayout::flowPanes(135, 0, true).size(), 1u);
}

TEST(PaneLayout, BelowThePriceMinimumOnlyPriceUsesAllRemainingSpace) {
    for (double height : {79.5, 64., 1., 0., -1.}) {
        const auto panes = PaneLayout::flowPanes(height, 96, true);
        ASSERT_EQ(panes.size(), 1u);
        EXPECT_EQ(panes[0].id, 1u);
        EXPECT_EQ(panes[0].top, 0);
        EXPECT_EQ(panes[0].height, std::max(0.0, height));
    }
}

TEST(PaneLayout, VolumeGetsItsOwnSpaceAboveCvdAndBothRecoverAfterCompression) {
    double lastVolume = 0, lastCvd = 0;
    for (int i = 0; i <= 800; ++i) {
        const double height = i * .5;
        const auto panes = PaneLayout::flowPanes(height, 96, true, 64);
        ASSERT_FALSE(panes.empty());
        EXPECT_EQ(panes.front().id, 1u);
        EXPECT_GE(panes.front().height, std::min(80., height));
        EXPECT_NEAR(panes.back().top + panes.back().height, height, 1e-9);
        const bool footer = height >= 298;
        ASSERT_EQ(panes.size(), height <= 82 ? 1u : footer ? 4u : 3u) << height;
        if (height <= 82) continue;
        if (footer) {
            EXPECT_EQ(panes[1].id, 3u);
            EXPECT_EQ(panes[1].height, 55);
        }
        const auto& vol = panes[panes.size() - 2];
        const auto& cvd = panes.back();
        EXPECT_EQ(vol.id, 4u);
        EXPECT_EQ(cvd.id, 2u);
        EXPECT_NEAR(vol.top + vol.height + 1, cvd.top, 1e-9);
        EXPECT_GE(vol.height, lastVolume);
        EXPECT_GE(cvd.height, lastCvd);
        EXPECT_LE(vol.height, 64);
        EXPECT_LE(cvd.height, 96);
        if (height >= 130) {
            EXPECT_GE(vol.height, 24);
            EXPECT_GE(cvd.height, 24);
        }
        if (height >= 242) {
            EXPECT_EQ(vol.height, 64);
            EXPECT_EQ(cvd.height, 96);
        }
        lastVolume = vol.height;
        lastCvd = cvd.height;
    }
    const auto only = PaneLayout::flowPanes(99, 0, false, 64);
    ASSERT_EQ(only.size(), 2u);
    EXPECT_EQ(only[1].id, 4u);
    EXPECT_EQ(only[1].height, 18);
}

TEST(PaneLayout, CellsFooterTakesOneReadoutRowFromPriceOnly) {
    const auto table = PaneLayout::flowLayout(600, 96, true, 0, 80).layout(600);
    const auto cells = PaneLayout::flowLayout(600, 96, true, 0, 80, PaneLayout::kFooterCellsHeight).layout(600);
    ASSERT_EQ(table.size(), 4u); ASSERT_EQ(cells.size(), 4u);
    EXPECT_EQ(cells[1].height, 72);
    EXPECT_EQ(cells[0].height, table[0].height - 17);
    for (size_t i = 2; i < 4; ++i) { EXPECT_EQ(cells[i].top, table[i].top); EXPECT_EQ(cells[i].height, table[i].height); }
}

TEST(PaneLayout, FixedFooterMovesWithPriceWhenDraggingFirstIndicator) {
    auto layout = PaneLayout::flowLayout(320, 96, true, 64);
    EXPECT_FALSE(layout.dividerAt(102, 320));
    EXPECT_EQ(layout.dividerAt(158.5, 320), 1u);
    EXPECT_EQ(layout.dividerAt(159, 320), 1u);
    EXPECT_EQ(layout.dividerAt(223, 320), 2u);
    EXPECT_FALSE(layout.dividerAt(320, 320));
    EXPECT_EQ(layout.resizeDivider(0, 10, 320), 0);
    EXPECT_EQ(layout.resizeDivider(1, -100, 320), -22);
    const auto panes = layout.layout(320);
    EXPECT_EQ(panes[0].height, 80);
    EXPECT_EQ(panes[1].height, 55);
    EXPECT_EQ(panes[2].height, 86);
    EXPECT_EQ(panes[3].height, 96);
    EXPECT_EQ(layout.resizeDivider(2, -100, 320), -62);
    EXPECT_EQ(layout.resizeDivider(1, 1, 320), 0);
}

TEST(PaneLayout, DividerHitRoomIsThreePixelsPerSideAndStopsAtTheNextSurface) {
    auto layout = PaneLayout::flowLayout(320, 96, true, 64);
    EXPECT_FALSE(layout.dividerAt(102.5, 320)) << "the footer has no upper handle";
    EXPECT_FALSE(layout.dividerAt(154.99, 320));
    for (const auto y : {155., 158., 159., 161.99}) EXPECT_EQ(layout.dividerAt(y, 320), 1u) << y;
    EXPECT_FALSE(layout.dividerAt(162, 320));
    EXPECT_FALSE(layout.dividerAt(220.99, 320));
    for (const auto y : {221., 223., 224., 227.99}) EXPECT_EQ(layout.dividerAt(y, 320), 2u) << y;
    EXPECT_FALSE(layout.dividerAt(228, 320));
    EXPECT_FALSE(layout.dividerAt(320, 320));
    auto tiny = PaneLayout::flowLayout(300, 1, false, 64);
    EXPECT_EQ(tiny.dividerAt(299.9, 300), 1u);
    EXPECT_FALSE(tiny.dividerAt(300, 300));
    auto compressed = PaneLayout::flowLayout(84, 96, false, 64);
    EXPECT_EQ(compressed.dividerAt(80.75, 84), 0u);
    EXPECT_EQ(compressed.dividerAt(82.25, 84), 1u);
    EXPECT_FALSE(compressed.dividerAt(84, 84));
    EXPECT_FALSE(PaneLayout::flowLayout(82, 96, true, 64).dividerAt(80, 82));
    for (int quarter = 1; quarter < 48; ++quarter) {
        const double height = 82 + quarter * .25;
        const auto tiny = PaneLayout::flowLayout(height, 96, true, 64);
        const auto panes = tiny.layout(height);
        const auto upper = tiny.dividerHit(0, panes), lower = tiny.dividerHit(1, panes);
        EXPECT_LE(upper.top + upper.height, lower.top);
        EXPECT_LE(upper.top + upper.height, panes[1].top + panes[1].height);
        EXPECT_GE(lower.top, panes[1].top);
        EXPECT_LE(lower.top + lower.height, height);
        EXPECT_EQ(tiny.dividerAt(panes[2].top - .95, height), 1u);
    }
}

TEST(PaneLayout, IndicatorLimitsClampBothSidesAndReverseImmediately) {
    auto layout = PaneLayout::flowLayout(1000, 395, false, 396);
    EXPECT_EQ(layout.resizeDivider(0, -25, 1000), -4);
    EXPECT_EQ(layout.layout(1000)[1].height, 400);
    EXPECT_EQ(layout.resizeDivider(1, 35, 1000), 0);
    EXPECT_EQ(layout.resizeDivider(1, -47, 1000), -5);
    EXPECT_EQ(layout.layout(1000)[2].height, 400);
    EXPECT_EQ(layout.resizeDivider(1, 2, 1000), 2);
    EXPECT_EQ(layout.layout(1000)[1].height, 397);
    EXPECT_EQ(layout.layout(1000)[2].height, 398);
    auto thin = PaneLayout::flowLayout(500, 7, true, 64);
    EXPECT_EQ(thin.resizeDivider(2, 4, 500), 0);
    EXPECT_EQ(thin.resizeDivider(2, -30, 500), -30);
    EXPECT_EQ(thin.resizeDivider(2, 80, 500), 30);
    EXPECT_EQ(thin.layout(500).back().height, 7);
}

TEST(PaneLayout, OnlyIntentionalResizesCommitBothDisplayedHeightsWhileCompressed) {
    auto layout = PaneLayout::flowLayout(186, 96, true, 64);
    ASSERT_EQ(layout.layout(186).size(), 3u);
    EXPECT_EQ(layout.layout(186)[1].height, 44);
    EXPECT_EQ(layout.layout(186)[2].height, 60);
    PaneResize drag{0, 80};
    EXPECT_FALSE(drag.move(layout, -120, 186));
    EXPECT_EQ(drag.result(layout).volume, 0);
    EXPECT_EQ(drag.result(layout).cvd, 0);
    ASSERT_TRUE(drag.move(layout, -110, 186)); // Reverse immediately, still outside.
    EXPECT_EQ(layout.layout(186)[0].height, 90);
    EXPECT_EQ(drag.result(layout).volume, 34);
    EXPECT_EQ(drag.result(layout).cvd, 60);
    ASSERT_TRUE(drag.move(layout, -120, 186));
    EXPECT_EQ(drag.result(layout).volume, 0) << "returned to the original displayed sizes";
    EXPECT_EQ(drag.result(layout).cvd, 0);
}

TEST(PaneLayout, FractionalDividerMovementRoundsTheCombinedHeightOnce) {
    auto layout = PaneLayout::flowLayout(186, 96, false, 64);
    PaneResize drag{1, 126};
    ASSERT_TRUE(drag.move(layout, 136.5, 186));
    const auto panes = layout.layout(186);
    EXPECT_EQ(panes[1].height, 54.5);
    EXPECT_EQ(panes[2].height, 49.5);
    const auto saved = drag.result(layout);
    EXPECT_EQ(saved.volume, 55);
    EXPECT_EQ(saved.cvd, 49);
    const auto next = PaneLayout::flowPanes(186, saved.cvd, false, saved.volume);
    EXPECT_EQ(next.front().height, 80);
    EXPECT_EQ(next[1].height, 55);
    EXPECT_EQ(next[2].height, 49);
    ASSERT_TRUE(drag.move(layout, 126.1, 186));
    EXPECT_EQ(drag.result(layout).volume, 0);
    EXPECT_EQ(drag.result(layout).cvd, 0);
}

TEST(PaneLayout, NonfinitePreferencesCannotRemovePriceOrTheOtherIndicator) {
    const double inf = std::numeric_limits<double>::infinity();
    for (const auto& panes : {PaneLayout::flowPanes(300, inf, false, 64),
                              PaneLayout::flowPanes(300, 96, false, inf)}) {
        ASSERT_EQ(panes.size(), 2u);
        EXPECT_EQ(panes.front().id, PaneLayout::kPrice);
        EXPECT_DOUBLE_EQ(panes.back().top + panes.back().height, 300);
    }
    const auto compressed = PaneLayout::flowPanes(99, 96, false, 10);
    ASSERT_EQ(compressed.size(), 3u);
    EXPECT_DOUBLE_EQ(compressed[1].height, 5);
    EXPECT_DOUBLE_EQ(compressed[2].height, 12);
    EXPECT_EQ(PaneLayout::flowPanes(200, 0, true, 64).size(), 2u);
    EXPECT_EQ(PaneLayout::flowPanes(201, 0, true, 64).size(), 3u);
}

TEST(PaneLayout, RsiStacksUnderCvdAndItsDividerMovesOnlyThoseTwo) {
    const auto panes = PaneLayout::flowPanes(800, 130, true, 0, 110);
    ASSERT_EQ(panes.size(), 4u);
    EXPECT_EQ(panes[2].id, PaneLayout::kCvd);
    EXPECT_EQ(panes[3].id, PaneLayout::kRsi);
    EXPECT_EQ(panes[3].height, 110);
    EXPECT_EQ(panes[3].top, panes[2].top + 131);
    auto layout = PaneLayout::flowLayout(800, 130, true, 0, 110);
    const double price = layout.layout(800)[0].height;
    PaneResize drag{2, 0};
    drag.move(layout, 20, 800);
    EXPECT_EQ(layout.layout(800)[0].height, price);
    const auto sizes = drag.result(layout);
    EXPECT_EQ(sizes.cvd, 150);
    EXPECT_EQ(sizes.rsi, 90);
}
TEST(PaneLayout, WithoutRsiTheStackIsTheOneBefore) {
    for (double height = 60; height < 900; height += 7.5)
        EXPECT_EQ(PaneLayout::flowLayout(height, 96, true, 64, 0).panes(), PaneLayout::flowLayout(height, 96, true, 64).panes());
}

TEST(PaneArrangement, MoveTradesOnlyVisibleSlotsAndPreservesSizesAndFooter) {
    const PaneArrangement start;
    auto layout = PaneLayout::flowLayout(800, 0, true, 64, 120);
    EXPECT_FALSE(start.moved(layout, PaneLayout::kCvd, -1));
    EXPECT_FALSE(start.moved(layout, PaneLayout::kVolume, -1));
    EXPECT_FALSE(start.moved(layout, PaneLayout::kFooter, 1));
    EXPECT_FALSE(start.moved(layout, PaneLayout::kPrice, 1));
    const auto moved = start.moved(layout, PaneLayout::kRsi, -1);
    ASSERT_TRUE(moved);
    EXPECT_EQ(moved->encoded(), "rsi,cvd,volume");
    EXPECT_FALSE(moved->apply(layout, 800));
    const auto panes = layout.layout(800);
    ASSERT_EQ(panes.size(), 4u);
    EXPECT_EQ(panes[0].id, PaneLayout::kPrice);
    EXPECT_EQ(panes[1].id, PaneLayout::kFooter);
    EXPECT_EQ(panes[2].id, PaneLayout::kRsi);
    EXPECT_EQ(panes[2].height, 120);
    EXPECT_EQ(panes[3].id, PaneLayout::kVolume);
    EXPECT_EQ(panes[3].height, 64);
    EXPECT_EQ(layout.resizeDivider(1, 8, 800), 8);
    EXPECT_EQ(layout.layout(800)[2].height, 112);
    EXPECT_EQ(layout.layout(800)[3].height, 64);
    const auto restored = moved->moved(layout, PaneLayout::kRsi, 1);
    ASSERT_TRUE(restored);
    EXPECT_EQ(restored->encoded(), start.encoded());
}

TEST(PaneArrangement, EveryOrderSurvivesCompressionAndRestorationWithoutMovingTime) {
    for (const auto* order : {"volume,cvd,rsi", "volume,rsi,cvd", "rsi,volume,cvd",
                             "rsi,cvd,volume", "cvd,volume,rsi", "cvd,rsi,volume"}) {
        const PaneArrangement saved(order);
        SCOPED_TRACE(order);
        ASSERT_EQ(saved.encoded(), order);
        for (double height : {900., 295., 184.5, 108., 79., 900.}) {
            auto layout = PaneLayout::flowLayout(height, 120, true, 80, 140);
            const auto price = layout.layout(height).front().height;
            EXPECT_FALSE(saved.apply(layout, height));
            const auto visible = layout.layout(height);
            EXPECT_EQ(visible.front().id, PaneLayout::kPrice);
            EXPECT_NEAR(visible.front().height, price, 1e-9);
            EXPECT_NEAR(visible.back().top + visible.back().height, height, 1e-9);
            if (height < 900) continue;
            const auto id = [](uint64_t id) {
                return id == PaneLayout::kVolume ? "volume" : id == PaneLayout::kCvd ? "cvd" : "rsi";
            };
            ASSERT_EQ(visible.size(), 5u);
            EXPECT_EQ(std::string(id(visible[2].id)) + ',' + id(visible[3].id) + ',' + id(visible[4].id), order);
        }
    }
    EXPECT_EQ(PaneArrangement("cvd,volume,volume").encoded(), "volume,cvd,rsi");
    EXPECT_EQ(PaneArrangement("footer,rsi,cvd").encoded(), "volume,cvd,rsi");
}

TEST(PaneArrangement, MaximizeTemporarilyUsesAllSpaceBelowPriceAndCannotCommitItsSize) {
    const PaneArrangement order("cvd,rsi,volume");
    for (const auto id : PaneArrangement::kDefault) {
        auto layout = PaneLayout::flowLayout(900, 110, true, 70, 90);
        ASSERT_TRUE(order.apply(layout, 900, id));
        auto enlarged = layout.layout(900);
        ASSERT_EQ(enlarged.size(), 2u);
        EXPECT_EQ(enlarged[0].height, PaneLayout::kPriceMinimum);
        EXPECT_EQ(enlarged[1].id, id);
        EXPECT_EQ(enlarged[1].height, 819);
        EXPECT_FALSE(layout.dividerAt(80, 900));
        EXPECT_EQ(layout.resizeDivider(0, -1, 900), 0);
        auto shortHost = PaneLayout::flowLayout(85, 110, true, 70, 90);
        EXPECT_FALSE(order.apply(shortHost, 85, id));
        EXPECT_EQ(shortHost.layout(85).front().height, 80);
    }
    auto layout = PaneLayout::flowLayout(900, 0, true, 70, 90);
    EXPECT_FALSE(order.apply(layout, 900, PaneLayout::kCvd));
    EXPECT_FALSE(order.apply(layout, 900, PaneLayout::kFooter));
}

TEST(PaneArrangement, FractionalResizesRoundDividersInTheirCurrentVisualOrder) {
    const double height = 264.47;
    auto layout = PaneLayout::flowLayout(height, 96, false, 96, 96);
    const PaneArrangement order("rsi,volume,cvd");
    order.apply(layout, height);
    PaneResize drag{1, 0};
    ASSERT_TRUE(drag.move(layout, 1, height));
    const auto extents = layout.layout(height);
    ASSERT_EQ(extents.size(), 4u);
    const auto result = drag.result(layout);
    EXPECT_EQ(result.rsi, std::round(extents[1].height));
    EXPECT_EQ(result.rsi + result.volume, std::round(extents[1].height + extents[2].height));
    EXPECT_EQ(result.rsi + result.volume + result.cvd, 181);
}
