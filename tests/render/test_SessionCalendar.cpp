#include "models/SessionCalendar.hpp"
#include <QDateTime>
#include <gtest/gtest.h>

namespace {
using Unit = SessionCalendar::Unit;
constexpr qint64 hour = 3'600'000;
qint64 utc(int y, int m, int d, int h = 0, int minute = 0) {
    return QDateTime(QDate(y, m, d), QTime(h, minute), QTimeZone::UTC).toMSecsSinceEpoch();
}
void expectRange(const SessionCalendar& calendar, qint64 instant, Unit unit, qint64 start, qint64 end) {
    const auto ranges = calendar.neighbours(instant, unit);
    EXPECT_EQ(ranges[1], (SessionCalendar::Range{start, end}));
    EXPECT_TRUE(ranges[0].isValid());
    EXPECT_TRUE(ranges[2].isValid());
    EXPECT_EQ(ranges[0].endMs, start);
    EXPECT_EQ(ranges[2].startMs, end);
    EXPECT_EQ(calendar.containing(start, unit), ranges[1]);
    EXPECT_EQ(calendar.containing(end - 1, unit), ranges[1]);
    EXPECT_EQ(calendar.containing(end, unit), ranges[2]);
}
}

TEST(SessionCalendar, NewYorkSpringDayHas23Hours) {
    const SessionCalendar calendar(QTimeZone("America/New_York"));
    expectRange(calendar, utc(2026, 3, 8, 12), Unit::Day, utc(2026, 3, 8, 5), utc(2026, 3, 9, 4));
    const auto day = calendar.containing(utc(2026, 3, 8, 12), Unit::Day);
    EXPECT_EQ(day.endMs - day.startMs, 23 * hour);
}

TEST(SessionCalendar, NewYorkAutumnDayHas25Hours) {
    const SessionCalendar calendar(QTimeZone("America/New_York"));
    expectRange(calendar, utc(2026, 11, 1, 12), Unit::Day, utc(2026, 11, 1, 4), utc(2026, 11, 2, 5));
    const auto day = calendar.containing(utc(2026, 11, 1, 12), Unit::Day);
    EXPECT_EQ(day.endMs - day.startMs, 25 * hour);
    EXPECT_EQ(calendar.containing(utc(2026, 11, 1, 5, 30), Unit::Day),
              calendar.containing(utc(2026, 11, 1, 6, 30), Unit::Day)); // both 01:30
}

TEST(SessionCalendar, KathmanduDayStartsAtQuarterHour) {
    const SessionCalendar calendar(QTimeZone("Asia/Kathmandu"));
    expectRange(calendar, utc(2026, 3, 8, 12), Unit::Day, utc(2026, 3, 7, 18, 15), utc(2026, 3, 8, 18, 15));
}

TEST(SessionCalendar, MondayWeeksCrossBothDstChanges) {
    const SessionCalendar calendar(QTimeZone("America/New_York"));
    expectRange(calendar, utc(2026, 3, 8, 12), Unit::Week, utc(2026, 3, 2, 5), utc(2026, 3, 9, 4));
    expectRange(calendar, utc(2026, 11, 1, 12), Unit::Week, utc(2026, 10, 26, 4), utc(2026, 11, 2, 5));
}

TEST(SessionCalendar, MonthsCrossBothDstChanges) {
    const SessionCalendar calendar(QTimeZone("America/New_York"));
    expectRange(calendar, utc(2026, 3, 8, 12), Unit::Month, utc(2026, 3, 1, 5), utc(2026, 4, 1, 4));
    expectRange(calendar, utc(2026, 11, 1, 12), Unit::Month, utc(2026, 11, 1, 4), utc(2026, 12, 1, 5));
}

TEST(SessionCalendar, RuntimeZoneChangeRecomputesAllPeriods) {
    SessionCalendar calendar(QTimeZone("America/New_York"));
    const auto instant = utc(2026, 3, 1, 2); // February in NY, March in Kathmandu
    const auto nyMonth = calendar.containing(instant, Unit::Month);
    ASSERT_TRUE(calendar.setZone(QTimeZone("Asia/Kathmandu")));
    expectRange(calendar, instant, Unit::Day, utc(2026, 2, 28, 18, 15), utc(2026, 3, 1, 18, 15));
    expectRange(calendar, instant, Unit::Week, utc(2026, 2, 22, 18, 15), utc(2026, 3, 1, 18, 15));
    expectRange(calendar, instant, Unit::Month, utc(2026, 2, 28, 18, 15), utc(2026, 3, 31, 18, 15));
    EXPECT_NE(calendar.containing(instant, Unit::Month), nyMonth);
    EXPECT_FALSE(calendar.setZone(QTimeZone("Not/A_Zone")));
    EXPECT_EQ(calendar.zone().id(), "Asia/Kathmandu");
}

TEST(SessionCalendar, SkippedMidnightAndSkippedDateHaveNoPhantomSession) {
    const SessionCalendar havana(QTimeZone("America/Havana"));
    expectRange(havana, utc(2026, 3, 8, 12), Unit::Day, utc(2026, 3, 8, 5), utc(2026, 3, 9, 4));
    const SessionCalendar santiago(QTimeZone("America/Santiago"));
    expectRange(santiago, utc(2026, 9, 6, 12), Unit::Day, utc(2026, 9, 6, 4), utc(2026, 9, 7, 3));
    const SessionCalendar apia(QTimeZone("Pacific/Apia"));
    expectRange(apia, utc(2011, 12, 30, 9), Unit::Day, utc(2011, 12, 29, 10), utc(2011, 12, 30, 10));
    EXPECT_EQ(QDateTime::fromMSecsSinceEpoch(apia.neighbours(utc(2011, 12, 30, 9), Unit::Day)[2].startMs,
                                           apia.zone()).date(), QDate(2011, 12, 31));
}

TEST(SessionCalendar, HavanaMidnightFoldAnd2026RulesUseTheFirstMidnight) {
    const QTimeZone zone("America/Havana");
    const SessionCalendar calendar(zone);
    // 2020 pins a historical midnight fold. New tzdata keeps Cuba on UTC-4 in
    // November 2026; older backends still predict a fold on 2026-11-01.
    for (const int year : {2020, 2026}) {
        const auto offset = year == 2020 ? -5 * 3600 :
            zone.offsetFromUtc(QDateTime::fromMSecsSinceEpoch(utc(year, 11, 2, 12), QTimeZone::UTC));
        ASSERT_TRUE(offset == -5 * 3600 || offset == -4 * 3600);
        for (const auto instant : {utc(year, 11, 1, 4, 30), utc(year, 11, 1, 5, 30)}) {
            expectRange(calendar, instant, Unit::Day, utc(year, 11, 1, 4), utc(year, 11, 2) - offset * 1000LL);
            expectRange(calendar, instant, Unit::Month, utc(year, 11, 1, 4), utc(year, 12, 1) - offset * 1000LL);
        }
    }
}
