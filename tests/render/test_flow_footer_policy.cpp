#include "chart/core/FlowFooter.hpp"
#include <gtest/gtest.h>
#include <set>
using namespace chart;
TEST(FlowFooterPolicy, SignedAndUnsignedUseTheSharedMagnitudeFormat) {
    char value[24];
    footerNumber(1250, value, true); EXPECT_STREQ(value, "+1.25k");
    footerNumber(-1250, value, true); EXPECT_STREQ(value, "-1.25k");
    footerNumber(1250, value, false); EXPECT_STREQ(value, "1.25k");
    footerNumber(0, value, true); EXPECT_STREQ(value, "0");
    footerNumber(0, value, false); EXPECT_STREQ(value, "0");
    footerNumber(std::numeric_limits<double>::infinity(), value, true); EXPECT_STREQ(value, "");
}
TEST(FlowFooterPolicy, OneLeadingZeroRuleForEveryRow) {
    char value[24];
    footerNumber(.09, value, true); EXPECT_STREQ(value, "+0.09");
    footerNumber(-.72, value, true); EXPECT_STREQ(value, "-0.72");
    footerNumber(.5, value, false); EXPECT_STREQ(value, "0.5");
    footerNumber(.004, value, false); EXPECT_STREQ(value, "0.004");
    footerNumber(-.004, value, false); EXPECT_STREQ(value, "-0.004");
    footerNumber(.0004, value, false); EXPECT_STREQ(value, "<0.001");
    footerNumber(3.6, value, false); EXPECT_STREQ(value, "3.6");
    footerNumber(-11.3, value, true); EXPECT_STREQ(value, "-11.3");
}
TEST(FlowFooterPolicy, ThinningIsNonOverlappingAndAnchoredAcrossOneBarPan) {
    for (double barWidth : {1., 7., 30., 80.}) {
        const auto k = FlowFooterLayout::stride(barWidth, 48);
        EXPECT_GE(k * barWidth, 52);
        std::set<int64_t> first, panned;
        for (int64_t i = -20; i <= 40; ++i) {
            if (FlowFooterLayout::selected(i * 1000, 1000, k)) {
                if (i < 40) first.insert(i);
                if (i > -20) panned.insert(i);
            }
        }
        first.erase(-20); panned.erase(40);
        EXPECT_EQ(first, panned);
    }
    EXPECT_FALSE(FlowFooterLayout::selected(0, 0, 1));
}
TEST(FlowFooterPolicy, ThreeRowsOccupyTheirOwnPaneAndTooSmallSurfacesSuppressFooter) {
    const auto layout = FlowFooterLayout::place(10, 65);
    ASSERT_TRUE(layout.fits);
    EXPECT_EQ(layout.top, 10);
    EXPECT_EQ(layout.bottom, 65);
    EXPECT_EQ(layout.bottom - layout.top, 55);
    for (int row = 0; row < 3; ++row) {
        EXPECT_GE(layout.rowTop(row), layout.top);
        EXPECT_LE(layout.rowTop(row) + FlowFooterLayout::textPx, layout.bottom);
    }
    EXPECT_FALSE(FlowFooterLayout::place(10, 64).fits);
}

// Principle 8: a nonzero delta never reads as zero; below a cent it has no pill.
TEST(FlowFooterPolicy, SubcentDeltasKeepTheirValueWithoutAPill) {
    const std::pair<double, const char*> cases[] = {{-.009, "-0.009"}, {0., "0"}, {.009, "+0.009"}, {.0001, "+<0.001"}};
    for (const auto& [delta, text] : cases) {
        char value[24]; footerNumber(delta, value, true);
        EXPECT_STREQ(value, text); EXPECT_FALSE(footerPill(delta));
    }
    EXPECT_TRUE(footerPill(.01)); EXPECT_TRUE(footerPill(-.01));
}
TEST(FlowFooterPolicy, WidthBoundCoversFormatterTransitionsIndependentlyOfValues) {
    const auto width = footerLabelWidth([](char) { return 8.; });
    EXPECT_EQ(width, 56); // "-<0.001": a sign, '<' and five characters
    for (double value : {0., .0001, .001, .0123, .01, 9.99, 99.9, 999., 1000., 99999., 1e12, -1e12, 1e18, -1e18, -.0001}) {
        for (bool signedValue : {false, true}) {
            char text[24]; const int count = footerNumber(value, text, signedValue);
            EXPECT_LE(count * 8., width);
        }
    }
}
