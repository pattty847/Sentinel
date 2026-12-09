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

namespace {
using Market = SessionCalendar::Market;
// The three sessions owned by a New York date, as UTC instants.
struct Split { qint64 asia, london, open, close; };
void expectSplit(const SessionCalendar& calendar, const Split& s) {
    const auto at = [&](qint64 ms) { return SessionCalendar::tradingSession(ms, SessionCalendar::Cities::standard()); };
    EXPECT_EQ(at(s.asia), (SessionCalendar::TradingSession{{s.asia, s.london}, Market::Asia}));
    EXPECT_EQ(at(s.london - 1), (SessionCalendar::TradingSession{{s.asia, s.london}, Market::Asia}));
    EXPECT_EQ(at(s.london), (SessionCalendar::TradingSession{{s.london, s.open}, Market::London}));
    EXPECT_EQ(at(s.open - 1).market, Market::London);
    EXPECT_EQ(at(s.open), (SessionCalendar::TradingSession{{s.open, s.close}, Market::NewYork}));
    EXPECT_EQ(at(s.close - 1).market, Market::NewYork);
    EXPECT_EQ(at(s.close).market, Market::Asia);
    expectRange(calendar, s.asia, Unit::Sessions, s.asia, s.london);
    expectRange(calendar, s.london, Unit::Sessions, s.london, s.open);
    expectRange(calendar, s.open, Unit::Sessions, s.open, s.close);
}
// Walks the sessions forward from `from` and checks they tile time: each starts where the
// previous ended, holds every instant in it, and the markets rotate Asia, London, New York.
void expectTiling(const SessionCalendar& calendar, qint64 from, qint64 to) {
    auto range = calendar.containing(from, Unit::Sessions);
    ASSERT_TRUE(range.isValid());
    auto market = SessionCalendar::tradingSession(range.startMs, SessionCalendar::Cities::standard()).market;
    int count = 0;
    while (range.startMs < to) {
        for (qint64 t = range.startMs; t < range.endMs; t += 15 * 60'000)
            ASSERT_EQ(calendar.containing(t, Unit::Sessions), range) << t;
        EXPECT_EQ(range.startMs % (30 * 60'000), 0) << "boundaries are on whole or half hours";
        const auto next = calendar.containing(range.endMs, Unit::Sessions);
        ASSERT_EQ(next.startMs, range.endMs) << "gap or overlap after " << range.startMs;
        const auto nextMarket = SessionCalendar::tradingSession(next.startMs, SessionCalendar::Cities::standard()).market;
        EXPECT_EQ(int(nextMarket), (int(market) + 1) % 3) << next.startMs;
        range = next; market = nextMarket; ++count;
    }
    EXPECT_GT(count, 3);
}
}

TEST(SessionCalendar, SessionsWinterAndSummerDays) {
    const SessionCalendar calendar(QTimeZone::utc());
    // Winter: New York UTC-5, London UTC+0.
    expectSplit(calendar, {utc(2026, 1, 14, 22), utc(2026, 1, 15, 8), utc(2026, 1, 15, 14, 30), utc(2026, 1, 15, 22)});
    // Summer: New York UTC-4, London UTC+1.
    expectSplit(calendar, {utc(2026, 7, 14, 21), utc(2026, 7, 15, 7), utc(2026, 7, 15, 13, 30), utc(2026, 7, 15, 21)});
    // Weekends split too.
    expectSplit(calendar, {utc(2026, 1, 16, 22), utc(2026, 1, 17, 8), utc(2026, 1, 17, 14, 30), utc(2026, 1, 17, 22)});
}

TEST(SessionCalendar, SessionsFollowEachCitysDstInTheSpringGapWeeks) {
    const SessionCalendar calendar(QTimeZone::utc());
    // 2026-03-08: New York springs forward at 02:00; Asia began at the winter close.
    expectSplit(calendar, {utc(2026, 3, 7, 22), utc(2026, 3, 8, 8), utc(2026, 3, 8, 13, 30), utc(2026, 3, 8, 21)});
    // Between the changes London opens at 08:00 UTC, New York at 13:30 UTC: Asia 11 h, London 5.5 h.
    expectSplit(calendar, {utc(2026, 3, 8, 21), utc(2026, 3, 9, 8), utc(2026, 3, 9, 13, 30), utc(2026, 3, 9, 21)});
    expectSplit(calendar, {utc(2026, 3, 27, 21), utc(2026, 3, 28, 8), utc(2026, 3, 28, 13, 30), utc(2026, 3, 28, 21)});
    // 2026-03-29: London springs forward at 01:00 UTC; London opens at 07:00 UTC from then on.
    expectSplit(calendar, {utc(2026, 3, 28, 21), utc(2026, 3, 29, 7), utc(2026, 3, 29, 13, 30), utc(2026, 3, 29, 21)});
    const auto asia = [&](int d) { const auto r = calendar.containing(utc(2026, 3, d, 3), Unit::Sessions); return r.endMs - r.startMs; };
    const auto london = [&](int d) { const auto r = calendar.containing(utc(2026, 3, d, 9), Unit::Sessions); return r.endMs - r.startMs; };
    EXPECT_EQ(asia(2), 10 * hour); EXPECT_EQ(london(2), 13 * hour / 2);
    EXPECT_EQ(asia(10), 11 * hour); EXPECT_EQ(london(10), 11 * hour / 2);
    EXPECT_EQ(asia(30), 10 * hour); EXPECT_EQ(london(30), 13 * hour / 2);
    expectTiling(calendar, utc(2026, 3, 1), utc(2026, 4, 5));
}

TEST(SessionCalendar, SessionsFollowEachCitysDstInTheAutumnGapWeek) {
    const SessionCalendar calendar(QTimeZone::utc());
    // 2026-10-24: still summer time in both cities.
    expectSplit(calendar, {utc(2026, 10, 23, 21), utc(2026, 10, 24, 7), utc(2026, 10, 24, 13, 30), utc(2026, 10, 24, 21)});
    // 2026-10-25: London falls back at 01:00 UTC; Asia runs 11 h to the 08:00 UTC open.
    expectSplit(calendar, {utc(2026, 10, 24, 21), utc(2026, 10, 25, 8), utc(2026, 10, 25, 13, 30), utc(2026, 10, 25, 21)});
    // 2026-11-01: New York falls back at 06:00 UTC; its open and close move an hour later.
    expectSplit(calendar, {utc(2026, 10, 31, 21), utc(2026, 11, 1, 8), utc(2026, 11, 1, 14, 30), utc(2026, 11, 1, 22)});
    expectSplit(calendar, {utc(2026, 11, 1, 22), utc(2026, 11, 2, 8), utc(2026, 11, 2, 14, 30), utc(2026, 11, 2, 22)});
    expectTiling(calendar, utc(2026, 10, 18), utc(2026, 11, 9));
}

TEST(SessionCalendar, SessionBoundariesIgnoreTheChartZoneButDayTitlesFollowIt) {
    const auto instant = utc(2026, 3, 10, 12);
    const SessionCalendar utcCalendar(QTimeZone::utc());
    const auto expected = utcCalendar.neighbours(instant, Unit::Sessions);
    ASSERT_TRUE(expected[1].isValid());
    for (const char* id : {"Asia/Kathmandu", "America/Los_Angeles", "Australia/Sydney", "Asia/Tokyo"}) {
        const SessionCalendar calendar{QTimeZone(id)};
        EXPECT_EQ(calendar.neighbours(instant, Unit::Sessions), expected) << id;
        EXPECT_EQ(calendar.title(expected[1], Unit::Sessions), "London") << id;
    }
    EXPECT_EQ(utcCalendar.title(expected[0], Unit::Sessions), "Asia");
    EXPECT_EQ(utcCalendar.title(expected[2], Unit::Sessions), "New York");
    // Day, week and month titles are dates in the chart zone.
    const SessionCalendar tokyo(QTimeZone("Asia/Tokyo"));
    const auto late = utc(2026, 3, 10, 20); // Tuesday in UTC, Wednesday in Tokyo
    EXPECT_EQ(utcCalendar.title(utcCalendar.containing(late, Unit::Day), Unit::Day), "Tue 10 Mar");
    EXPECT_EQ(tokyo.title(tokyo.containing(late, Unit::Day), Unit::Day), "Wed 11 Mar");
    EXPECT_EQ(utcCalendar.title(utcCalendar.containing(late, Unit::Week), Unit::Week), "Week 9 Mar");
    EXPECT_EQ(utcCalendar.title(utcCalendar.containing(late, Unit::Month), Unit::Month), "Mar 2026");
}

TEST(SessionCalendar, InjectedCityZonesDecideTheSplit) {
    // Fixed offsets (no DST): the split never moves, even across the real DST weeks.
    const SessionCalendar::Cities fixed{QTimeZone(-5 * 3600), QTimeZone(0)};
    for (const int day : {8, 10, 29, 30}) {
        const auto s = SessionCalendar::tradingSession(utc(2026, 3, day, 9), fixed);
        EXPECT_EQ(s, (SessionCalendar::TradingSession{{utc(2026, 3, day, 8), utc(2026, 3, day, 14, 30)}, Market::London}));
    }
    const SessionCalendar calendar(QTimeZone::utc(), fixed);
    EXPECT_EQ(calendar.containing(utc(2026, 3, 10, 3), Unit::Sessions),
              (SessionCalendar::Range{utc(2026, 3, 9, 22), utc(2026, 3, 10, 8)}));
    // A missing city zone yields no session rather than a guess.
    EXPECT_FALSE(SessionCalendar::tradingSession(utc(2026, 3, 10, 3), {QTimeZone("Not/A_Zone"), QTimeZone(0)}).range.isValid());
    EXPECT_FALSE(SessionCalendar(QTimeZone::utc(), {QTimeZone(0), QTimeZone()}).containing(utc(2026, 3, 10), Unit::Sessions).isValid());
}

TEST(SessionCalendar, UnitNamesRoundTrip) {
    for (const auto unit : {Unit::Day, Unit::Week, Unit::Month, Unit::Sessions})
        EXPECT_EQ(SessionCalendar::unitFromName(QString::fromLatin1(SessionCalendar::unitName(unit))), unit);
    EXPECT_STREQ(SessionCalendar::unitName(Unit::Sessions), "sessions");
    EXPECT_FALSE(SessionCalendar::unitFromName("london").has_value());
    EXPECT_FALSE(SessionCalendar::unitFromName("Day").has_value());
}
