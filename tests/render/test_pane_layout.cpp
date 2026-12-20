#include "chart/core/PaneLayout.hpp"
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

TEST(PaneLayout, FixedFooterMovesWithPriceWhenDraggingFirstIndicator) {
    auto layout = PaneLayout::flowLayout(320, 96, true, 64);
    EXPECT_FALSE(layout.dividerAt(102, 320));
    EXPECT_EQ(layout.dividerAt(158.5, 320), 1u);
    EXPECT_FALSE(layout.dividerAt(159, 320));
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
