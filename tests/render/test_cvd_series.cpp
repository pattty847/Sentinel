#include "chart/core/CvdSeries.hpp"
#include <gtest/gtest.h>
using namespace chart;
TEST(CvdSeries, ExplicitBoundaryResetsAccumulation) {
    CvdSeries series;
    constexpr int64_t boundary = 3600000;
    for (int i = -1; i < 2; ++i)
        ASSERT_TRUE(series.push(boundary + i * 1000, 3, i < 0 ? 0 : boundary, true));
    EXPECT_EQ(series.points[0].value, 3); EXPECT_EQ(series.points[1].value, 3);
    EXPECT_EQ(series.points[2].value, 6);
}
TEST(CvdSeries, VisibleAnchorsAtZeroAndReplacesTheFormingBar) {
    CvdSeries series;
    EXPECT_FALSE(series.pushVisible(1000, 100, 1500, 5000));
    ASSERT_TRUE(series.pushVisible(2000, 9, 1500, 5000));
    EXPECT_EQ(series.points[0].timeMs, 2000); EXPECT_EQ(series.points[0].value, 0);
    series.pushVisible(2000, 12, 1500, 5000);
    ASSERT_EQ(series.count, 1); EXPECT_EQ(series.points[0].value, 0);
    series.pushVisible(3000, 4, 1500, 5000);
    series.pushVisible(3000, -2, 1500, 5000);
    ASSERT_EQ(series.count, 2); EXPECT_EQ(series.points[1].value, -2);
    series.pushVisible(4000, 3, 1500, 5000);
    EXPECT_EQ(series.points[2].value, 1);
    EXPECT_FALSE(series.pushVisible(5000, 99, 1500, 5000));
    EXPECT_EQ(series.count, 3);
}
TEST(CvdSeries, PanningVisibleAnchorPreservesOverlappingDifferences) {
    CvdSeries original, panned;
    for (int i = 0; i < 8; ++i) {
        original.pushVisible(i * 1000, i - 1, 0, 8000);
        panned.pushVisible(i * 1000, i - 1, 3000, 8000);
    }
    ASSERT_EQ(panned.count, 5); EXPECT_EQ(panned.points[0].value, 0);
    const auto offset = original.points[3].value;
    EXPECT_NE(offset, 0);
    for (int i = 0; i < panned.count; ++i) {
        EXPECT_EQ(original.points[size_t(i + 3)].value - panned.points[size_t(i)].value, offset);
        for (int j = 0; j < panned.count; ++j)
            EXPECT_EQ(original.points[size_t(i + 3)].value - original.points[size_t(j + 3)].value,
                      panned.points[size_t(i)].value - panned.points[size_t(j)].value);
    }
}
TEST(CvdSeries, PagingDoesNotChangeValuesAfterResetBoundary) {
    CvdSeries series;
    for (int older : {0, 1}) {
        series.clear();
        if (older) series.push(1000, 500, 0, false);
        series.push(86400000, 2, 86400000, true);
        series.push(86401000, -3, 86400000, true);
        ASSERT_EQ(series.count, 2); EXPECT_EQ(series.points[1].value, -1);
    }
}
TEST(CvdSeries, FormingBarReplacesAndNextBarUsesReplacement) {
    CvdSeries series;
    series.push(0, 5, 0, true); series.push(1000, 3, 0, true);
    series.push(1000, -2, 0, true);
    ASSERT_EQ(series.count, 2); EXPECT_EQ(series.points[1].value, 3);
    series.push(2000, 1, 0, true); EXPECT_EQ(series.points[2].value, 4);
}
TEST(CvdSeries, AutoscaleIncludesZeroAndFlatIsFinite) {
    CvdSeries series;
    EXPECT_TRUE(std::isfinite(series.scale().fraction(0)));
    series.push(0, 0, 0, true); EXPECT_DOUBLE_EQ(series.scale().fraction(0), 0.5);
    series.push(0, 8, 0, true); EXPECT_EQ(series.scale().min, 0); EXPECT_EQ(series.scale().max, 8);
    series.push(0, -8, 0, true); EXPECT_EQ(series.scale().min, -8); EXPECT_EQ(series.scale().max, 0);
    EXPECT_FALSE(series.push(1, std::numeric_limits<double>::infinity(), 0, true));
    EXPECT_EQ(series.count, 1);
}
TEST(CvdSeries, AutoscaleExcludesPointsOutsideTheCurrentCamera) {
    CvdSeries series;
    series.push(0, 100, 0, true); series.push(1000, -95, 0, true);
    const auto scale = series.scale(1000, 2000, 1000);
    EXPECT_EQ(scale.min, 0); EXPECT_EQ(scale.max, 5);
}

#include "chart/core/CvdHistory.hpp"
#include <QDateTime>
namespace {
int64_t utcMs(int month, int day, int hour = 0, int year = 2026) {
    return QDateTime(QDate(year, month, day), QTime(hour, 0), QTimeZone::UTC).toMSecsSinceEpoch();
}
}
TEST(CvdHistory, ResetAnchorsUseEarliestVisibleBarAndOffLeavesWindowAlone) {
    constexpr int64_t hour = 3600000;
    EXPECT_EQ(cvdHistoryAnchor(12 * hour, 60000, 96, CvdReset::Day, SessionCalendar::Unit::Day, QTimeZone::utc()), 0);
    EXPECT_EQ(cvdHistoryAnchor(86400000 + 14 * hour, 60000, 96, CvdReset::Session, SessionCalendar::Unit::Day, QTimeZone::utc()), 86400000);
    EXPECT_EQ(cvdHistoryAnchor(12 * hour, 60000, 0, CvdReset::Day, SessionCalendar::Unit::Day, QTimeZone::utc()), -1);
    EXPECT_EQ(cvdHistoryAnchor(12 * hour, 60000, 96, CvdReset::Visible, SessionCalendar::Unit::Day, QTimeZone::utc()), -1);
    EXPECT_EQ(cvdHistoryAnchor(86400000 + 5, 100, 96, CvdReset::Day, SessionCalendar::Unit::Day, QTimeZone::utc()), 86400000);
}
TEST(CvdHistory, CalendarDayResetsAtNewYorkMidnight) {
    const QTimeZone zone("America/New_York");
    CvdResetBoundary boundary(CvdReset::Session, SessionCalendar::Unit::Day, zone);
    const auto start = utcMs(2, 10, 5), end = utcMs(2, 11, 5);
    EXPECT_EQ(boundary.at(start - 1), utcMs(2, 9, 5));
    EXPECT_EQ(boundary.at(start), start);
    EXPECT_EQ(boundary.at(end - 1), start);
    EXPECT_EQ(boundary.at(end), end);
    EXPECT_EQ(cvdHistoryAnchor(utcMs(2, 10, 18) + 99, 60000, 96, CvdReset::Session, SessionCalendar::Unit::Day, zone), start);
}
TEST(CvdHistory, CalendarDayResetsAfter23HoursAtSpringForward) {
    const QTimeZone zone("America/New_York");
    CvdResetBoundary boundary(CvdReset::Session, SessionCalendar::Unit::Day, zone);
    const auto start = utcMs(3, 8, 5), end = utcMs(3, 9, 4);
    EXPECT_EQ(boundary.at(start), start);
    EXPECT_EQ(boundary.at(end - 1), start);
    EXPECT_EQ(boundary.at(end), end);
    EXPECT_EQ(end - start, 23 * 3600000);
    EXPECT_EQ(cvdHistoryAnchor(utcMs(3, 8, 18), 60000, 96, CvdReset::Session, SessionCalendar::Unit::Day, zone), start);
}
TEST(CvdHistory, CalendarWeekAndMonthUseLocalStartsAcrossDst) {
    const QTimeZone zone("America/New_York");
    CvdResetBoundary week(CvdReset::Session, SessionCalendar::Unit::Week, zone), month(CvdReset::Session, SessionCalendar::Unit::Month, zone);
    EXPECT_EQ(week.at(utcMs(3, 9, 4) - 1), utcMs(3, 2, 5));
    EXPECT_EQ(week.at(utcMs(3, 9, 4)), utcMs(3, 9, 4));
    EXPECT_EQ(month.at(utcMs(4, 1, 4) - 1), utcMs(3, 1, 5));
    EXPECT_EQ(month.at(utcMs(4, 1, 4)), utcMs(4, 1, 4));
    EXPECT_EQ(cvdHistoryAnchor(utcMs(3, 8, 18), 60000, 96, CvdReset::Session, SessionCalendar::Unit::Week, zone), utcMs(3, 2, 5));
    EXPECT_EQ(cvdHistoryAnchor(utcMs(3, 8, 18), 60000, 96, CvdReset::Session, SessionCalendar::Unit::Month, zone), utcMs(3, 1, 5));
}
TEST(CvdHistory, VisibleResetAnchorsEveryBarAtItsOwnTime) {
    for (const auto& zone : {QTimeZone("America/New_York"), QTimeZone("Asia/Kathmandu")})
        EXPECT_EQ(CvdResetBoundary(CvdReset::Visible, SessionCalendar::Unit::Day, zone).at(utcMs(7, 1, 12)), utcMs(7, 1, 12));
}

TEST(CvdHistory, InvalidCalendarFallsBackToUtcPeriodsInsteadOfResettingEveryBar) {
    const QTimeZone invalid("Not/A_Zone");
    for (const auto reset : {CvdReset::Day, CvdReset::Week, CvdReset::Session}) {
        CvdResetBoundary boundary(reset, SessionCalendar::Unit::Month, invalid);
        const auto expected = reset == CvdReset::Day ? utcMs(3, 8) :
            reset == CvdReset::Week ? utcMs(3, 2) : utcMs(3, 1);
        EXPECT_EQ(boundary.at(utcMs(3, 8, 12)), expected);
        EXPECT_EQ(boundary.at(utcMs(3, 8, 12) + 60000), expected);
    }
}

TEST(CvdHistory, HavanaFoldAnd2026RulesKeepBothMidnightsInOneDay) {
    const QTimeZone zone("America/Havana");
    for (const auto reset : {CvdReset::Day, CvdReset::Session}) {
        CvdResetBoundary boundary(reset, SessionCalendar::Unit::Day, zone);
        for (const int year : {2020, 2026}) {
            const auto offset = year == 2020 ? -5 * 3600 :
                zone.offsetFromUtc(QDateTime::fromMSecsSinceEpoch(utcMs(11, 2, 12, year), QTimeZone::UTC));
            const auto end = utcMs(11, 2, 0, year) - offset * 1000LL;
            for (const auto at : {utcMs(11, 1, 4, year), utcMs(11, 1, 5, year), int64_t(end - 1)})
                EXPECT_EQ(boundary.at(at), utcMs(11, 1, 4, year));
            EXPECT_EQ(boundary.at(end), end);
        }
    }
}

TEST(CvdHistory, DayAndWeekIgnoreProfileSessionAndUseNewYorkCalendar) {
    const QTimeZone zone("America/New_York");
    for (const auto type : {SessionCalendar::Unit::Day, SessionCalendar::Unit::Week, SessionCalendar::Unit::Month}) {
        CvdResetBoundary day(CvdReset::Day, type, zone), week(CvdReset::Week, type, zone);
        EXPECT_EQ(day.at(utcMs(2, 10, 5) - 1), utcMs(2, 9, 5));
        EXPECT_EQ(day.at(utcMs(2, 10, 5)), utcMs(2, 10, 5));
        EXPECT_EQ(day.at(utcMs(3, 8, 5)), utcMs(3, 8, 5));
        EXPECT_EQ(day.at(utcMs(3, 9, 4) - 1), utcMs(3, 8, 5));
        EXPECT_EQ(day.at(utcMs(3, 9, 4)), utcMs(3, 9, 4)); // 23-hour day
        EXPECT_EQ(week.at(utcMs(3, 2, 5) - 1), utcMs(2, 23, 5));
        EXPECT_EQ(week.at(utcMs(3, 2, 5)), utcMs(3, 2, 5));
        EXPECT_EQ(week.at(utcMs(3, 9, 4) - 1), utcMs(3, 2, 5));
        EXPECT_EQ(week.at(utcMs(3, 9, 4)), utcMs(3, 9, 4));
        EXPECT_EQ(cvdHistoryAnchor(utcMs(3, 8, 18), 60000, 96, CvdReset::Day, type, zone), utcMs(3, 8, 5));
        EXPECT_EQ(cvdHistoryAnchor(utcMs(3, 8, 18), 60000, 96, CvdReset::Week, type, zone), utcMs(3, 2, 5));
        EXPECT_EQ(cvdHistoryAnchor(utcMs(3, 8, 18), 60000, 96, CvdReset::Visible, type, zone), -1);
    }
}
TEST(CvdHistory, SessionResetWithTradingSessionsStartsAtEachSessionWhateverTheChartZone) {
    // 2026-03-10 sits between the US and UK DST changes: Asia from 21:00 UTC (17:00 New York),
    // London from 08:00 UTC, New York from 13:30 UTC.
    const auto at = [](int day, int hour, int minute = 0) { return utcMs(3, day, hour) + minute * 60000LL; };
    for (const char* id : {"UTC", "America/New_York", "Asia/Kathmandu"}) {
        const QTimeZone zone(id);
        CvdResetBoundary boundary(CvdReset::Session, SessionCalendar::Unit::Sessions, zone);
        int64_t previous = -1; int resets = 0;
        for (int64_t t = at(9, 20); t < at(10, 22); t += 60000) { // one cursor across bars, as the fold does
            const auto start = boundary.at(t);
            if (start != previous) { ++resets; previous = start; }
        }
        EXPECT_EQ(resets, 5) << id << ": New York (from 13:30), Asia, London, New York, Asia";
        for (const auto& [t, start] : {std::pair{at(10, 7, 59), at(9, 21)}, {at(10, 8), at(10, 8)},
                                       {at(10, 13, 29), at(10, 8)}, {at(10, 13, 30), at(10, 13, 30)},
                                       {at(10, 20, 59), at(10, 13, 30)}, {at(10, 21), at(10, 21)}})
            EXPECT_EQ(CvdResetBoundary(CvdReset::Session, SessionCalendar::Unit::Sessions, zone).at(t), start) << id << " " << t;
        EXPECT_EQ(cvdHistoryAnchor(at(10, 15), 60000, 96, CvdReset::Session, SessionCalendar::Unit::Sessions, zone), at(10, 13, 30)) << id;
        // Day and Week resets ignore the profile's split.
        EXPECT_EQ(CvdResetBoundary(CvdReset::Day, SessionCalendar::Unit::Sessions, QTimeZone::utc()).at(at(10, 15)), at(10, 0));
    }
}
TEST(CvdHistory, EveryPeriodResetFollowsTheChartZone) {
    EXPECT_TRUE(cvdFollowsChartZone(CvdReset::Day));
    EXPECT_TRUE(cvdFollowsChartZone(CvdReset::Week));
    EXPECT_TRUE(cvdFollowsChartZone(CvdReset::Session));
    EXPECT_FALSE(cvdFollowsChartZone(CvdReset::Visible));
}
TEST(CvdSeries, EveryVisibleResetPeriodTracksItsOwnLoadedStart) {
    CvdSeries series;
    series.push(9 * 3600000, 4, 0, true);
    series.push(86400000, 2, 86400000, true);
    EXPECT_EQ(series.incompleteStart(), 9 * 3600000);
    EXPECT_EQ(series.points[1].loadedFromMs, 86400000);
    series.clear();
    series.push(9 * 3600000, 4, 0, true, 0); // complete coverage proves earlier empty bars
    EXPECT_EQ(series.incompleteStart(), -1);
}

#include "chart/layers/CvdLayerLayout.hpp"
TEST(CvdGutter, VisibleExtremaAndLastExcludeOffscreenHistoryAndIncludePartialBars) {
    CvdSeries series;
    for (const auto [time, value] : {std::pair{0, 9000.0}, {1000, 1200.0}, {2000, -5.0}, {3000, 7.5}, {4000, -9000.0}})
        series.push(time, value, time, true);
    const auto values = CvdGutterValues::visible(series, 1500, 4000, 1000);
    ASSERT_TRUE(values.valid);
    EXPECT_EQ(values.max, 1200); EXPECT_EQ(values.min, -5); EXPECT_EQ(values.last, 7.5);
    char text[24];
    CvdGutterValues::format(values.max, text); EXPECT_STREQ(text, "1.2k");
    CvdGutterValues::format(values.min, text); EXPECT_STREQ(text, "-5");
    CvdGutterValues::format(values.last, text); EXPECT_STREQ(text, "7.5");
    EXPECT_FALSE(CvdGutterValues::visible(series, 5000, 6000, 1000).valid);
}
TEST(CvdGutter, FlatPositiveNegativeAndZeroSamplesAreNotPaddedScaleEndpoints) {
    for (double value : {8.0, -8.0, 0.0}) {
        CvdSeries series; series.push(1000, value, 0, true);
        const auto values = CvdGutterValues::visible(series, 1000, 2000, 1000);
        ASSERT_TRUE(values.valid);
        EXPECT_EQ(values.min, value); EXPECT_EQ(values.max, value); EXPECT_EQ(values.last, value);
    }
    char text[24];
    CvdGutterValues::format(0, text); EXPECT_STREQ(text, "0");
    CvdGutterValues::format(-.001, text); EXPECT_STREQ(text, "-0.001");
    CvdGutterValues::format(-.0001, text); EXPECT_STREQ(text, "-<0.001");
}

TEST(CvdStripLayout, ValuesTakePriorityAtEveryRowThreshold) {
    for (const auto [height, rows] : {std::pair{20., 0}, {21., 1}, {39., 1},
                                    {40., 2}, {58., 2}, {59., 3}, {77., 3}, {78., 3}}) {
        const CvdStripLayout layout{height, {}};
        EXPECT_EQ(layout.valueRows(), rows) << height;
        EXPECT_EQ(layout.titleFits(), height >= 78) << height;
    }
}
TEST(CvdStripLayout, LastUsesCurveMappingAndClampsClearOfOtherRows) {
    const CvdStripLayout titled{100, {}};
    EXPECT_DOUBLE_EQ(titled.lineY(.6), 52.28); // 1.8 px stroke
    EXPECT_DOUBLE_EQ(titled.lastTop(.6) + 8.5, titled.lineY(.6));
    EXPECT_DOUBLE_EQ(titled.lastTop(1), 21); // max row plus its gap
    EXPECT_DOUBLE_EQ(titled.lastTop(0), 62); // stop above min row and its gap
    const CvdStripLayout single{39, {}};
    EXPECT_FALSE(single.titleFits());
    EXPECT_DOUBLE_EQ(single.lastTop(.5) + 8.5, single.lineY(.5));
    EXPECT_DOUBLE_EQ(single.lastTop(1), 2);
    EXPECT_DOUBLE_EQ(single.lastTop(0), 20);
}
