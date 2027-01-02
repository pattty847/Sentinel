// The time axis in the chart's display zone (DisplayTime): UTC labels and grid stay
// as they were; Local mode labels local clock times and puts 1h/4h/1d ticks on local
// hours and midnights, across a daylight-saving change and in a 30-minute-offset
// zone. The zone is injected, never the machine's.
#include "../support/FixedDisplayTime.hpp"
#include "models/DisplayTime.hpp"
#include "models/SessionCalendar.hpp"
#include "models/TimeAxisModel.hpp"
#include "render/GridViewState.hpp"
#include "render/AxisLabelFit.hpp"

#include <gtest/gtest.h>

#include <QDateTime>
#include <QElapsedTimer>
#include <QTimeZone>

#include <algorithm>
#include <iostream>
#include <string>
#include <vector>

namespace {
constexpr qint64 kMinute = 60'000, kHour = 60 * kMinute, kDay = 24 * kHour;

qint64 utcMs(int y, int m, int d, int h, int min = 0) {
    return QDateTime(QDate(y, m, d), QTime(h, min), QTimeZone::UTC).toMSecsSinceEpoch();
}

class TimeAxisModelZone : public ::testing::Test {
protected:
    void SetUp() override { DisplayTime::instance().setZone("UTC"); }
    void TearDown() override {
        DisplayTime::instance().setZone("UTC");
        DisplayTime::instance().setSystemZoneIdSource({});
        DisplayTime::instance().setLocalZone(QTimeZone());
    }
    static void local(const char* zone) {
        DisplayTime::instance().setLocalZone(QTimeZone(zone));
        DisplayTime::instance().setZone("local");
    }
    // 880 px: 11 labels at 80 px, so a 10-step range picks that step.
    std::vector<AxisModel::TickSnapshot> ticks(qint64 from, qint64 to) {
        axis.setViewportSize(width, 400.0);
        axis.setGridViewState(&view);
        view.setViewport(from, to, 100.0, 200.0);
        return current();
    }
    std::vector<AxisModel::TickSnapshot> current() const {
        std::vector<AxisModel::TickSnapshot> out;
        axis.copyTicks(out);
        return out;
    }
    static QStringList labels(const std::vector<AxisModel::TickSnapshot>& list) {
        QStringList out;
        for (const auto& t : list) out << t.label;
        return out;
    }
    static void expectLocalGrid(const std::vector<AxisModel::TickSnapshot>& list, const char* zone, qint64 stepMs) {
        ASSERT_GE(list.size(), 3u);
        for (const auto& t : list) {
            const auto wall = QDateTime::fromMSecsSinceEpoch(qint64(t.value), QTimeZone(zone));
            const qint64 sinceMidnight = wall.time().msecsSinceStartOfDay();
            EXPECT_EQ(sinceMidnight % stepMs, 0) << wall.toString(Qt::ISODate).toStdString();
        }
    }
    double width = 880.0;
    GridViewState view;
    TimeAxisModel axis;
};
} // namespace

TEST_F(TimeAxisModelZone, UtcGridAndLabelsAreUtc) {
    const auto list = ticks(utcMs(2026, 3, 7, 20), utcMs(2026, 3, 8, 6));
    ASSERT_GE(list.size(), 9u);
    for (const auto& t : list) EXPECT_EQ(qint64(t.value) % kHour, 0);
    EXPECT_TRUE(labels(list).contains("8 Mar")); // the date label at UTC midnight
    EXPECT_TRUE(labels(list).contains("21:00"));
}

TEST_F(TimeAxisModelZone, DaySteppingMatchesUncachedCalendarAcrossZonesAndTransitions) {
    auto& time = DisplayTime::instance();
    for (const auto* zone : {"America/New_York", "Asia/Kathmandu", "UTC", "Australia/Lord_Howe"}) {
        ASSERT_TRUE(time.setZone(zone));
        const SessionCalendar calendar{QTimeZone(zone)};
        std::vector<qint64> instants, expected;
        for (auto at = utcMs(2026, 1, 1, 0); at < utcMs(2027, 1, 1, 0); at += 6 * kHour)
            instants.push_back(at);
        QElapsedTimer timer; timer.start();
        for (const auto at : instants) expected.push_back(calendar.containing(at, SessionCalendar::Unit::Day).endMs);
        const auto uncachedNs = timer.nsecsElapsed();
        timer.restart();
        std::vector<qint64> actual;
        for (const auto at : instants) actual.push_back(time.nextBoundary(at, kDay));
        const auto steppedNs = timer.nsecsElapsed();
        EXPECT_EQ(actual, expected) << zone;
        // Evidence only: machine speed is not a pass/fail threshold.
        std::cout << "day-step zone=" << zone << " calls=" << instants.size()
                  << " uncached_ns=" << uncachedNs << " stepped_ns=" << steppedNs << '\n';
        for (size_t i = instants.size(); i-- > 0;) // reverse pan and exact boundaries
            EXPECT_EQ(time.nextBoundary(expected[i] - 1, kDay), expected[i]);
    }
}

TEST_F(TimeAxisModelZone, FoldAndSkippedMidnightDoNotStopOrDuplicateDayTicks) {
    auto& time = DisplayTime::instance();
    ASSERT_TRUE(time.setZone("America/Havana"));
    for (const int year : {2020, 2026}) {
        const auto offset = year == 2020 ? -5 * 3600 :
            time.timeZone().offsetFromUtc(QDateTime::fromMSecsSinceEpoch(utcMs(year, 11, 2, 12), QTimeZone::UTC));
        const auto first = utcMs(year, 11, 1, 4), next = utcMs(year, 11, 2, 0) - offset * 1000LL;
        EXPECT_EQ(time.nextBoundary(first - 1, kDay), first);
        for (const auto at : {first, first + kHour / 2, first + kHour, first + 3 * kHour / 2})
            EXPECT_EQ(time.nextBoundary(at, kDay), next);
    }
    ASSERT_TRUE(time.setZone("America/Santiago"));
    const auto skipped = utcMs(2026, 9, 6, 4);
    EXPECT_EQ(time.nextBoundary(skipped - 1, kDay), skipped);
    EXPECT_EQ(time.nextBoundary(skipped, kDay), utcMs(2026, 9, 7, 3));
}

TEST_F(TimeAxisModelZone, CachedCalendarPeriodsMatchUncachedAfterZoneChanges) {
    auto& time = DisplayTime::instance();
    const auto at = utcMs(2026, 3, 1, 2); // different month/day across these zones
    for (const auto* zone : {"America/New_York", "Asia/Kathmandu", "UTC", "America/New_York"}) {
        ASSERT_TRUE(time.setZone(zone));
        const SessionCalendar calendar{QTimeZone(zone)};
        for (const auto& [unit, period] : {
                 std::pair{DisplayTime::Calendar::Days, SessionCalendar::Unit::Day},
                 {DisplayTime::Calendar::Weeks, SessionCalendar::Unit::Week},
                 {DisplayTime::Calendar::Months, SessionCalendar::Unit::Month}}) {
            const auto expected = calendar.containing(at, period).endMs;
            for (const auto instant : {at, at + 1000, at - 1000})
                EXPECT_EQ(time.nextCalendarBoundary(instant, unit, 1), expected);
        }
    }
    time.setLocalZone(QTimeZone("America/New_York"));
    ASSERT_TRUE(time.setZone("local"));
    EXPECT_EQ(time.nextCalendarBoundary(at, DisplayTime::Calendar::Months, 1), utcMs(2026, 3, 1, 5));
    time.setLocalZone(QTimeZone("Asia/Kathmandu"));
    EXPECT_EQ(time.nextCalendarBoundary(at, DisplayTime::Calendar::Months, 1), utcMs(2026, 3, 31, 18, 15));
}

TEST_F(TimeAxisModelZone, CalendarSteppingMakesProgressAcrossPeriods) {
    auto& time = DisplayTime::instance();
    ASSERT_TRUE(time.setZone("America/New_York"));
    const auto at = utcMs(2026, 3, 8, 12);
    EXPECT_EQ(time.nextCalendarBoundary(at, DisplayTime::Calendar::Days, 1), utcMs(2026, 3, 9, 4));
    EXPECT_EQ(time.nextCalendarBoundary(at, DisplayTime::Calendar::Weeks, 1), utcMs(2026, 3, 9, 4));
    EXPECT_EQ(time.nextCalendarBoundary(at, DisplayTime::Calendar::Months, 1), utcMs(2026, 4, 1, 4));
}

TEST_F(TimeAxisModelZone, LocalHoursSkipTheSpringForwardHourInNewYork) {
    local("America/New_York"); // 2026-03-08 02:00 EST -> 03:00 EDT (07:00Z)
    const auto list = ticks(utcMs(2026, 3, 8, 2), utcMs(2026, 3, 8, 12));
    expectLocalGrid(list, "America/New_York", kHour);
    const QStringList text = labels(list);
    const int before = int(text.indexOf("01:00"));
    ASSERT_GE(before, 0) << text.join(' ').toStdString();
    EXPECT_EQ(text.value(before + 1), "03:00") << text.join(' ').toStdString();
    EXPECT_FALSE(text.contains("02:00"));
    EXPECT_TRUE(text.contains("8 Mar")) << "the date label at local midnight (05:00Z)";
    for (const auto& t : list)
        if (t.label == "8 Mar") EXPECT_EQ(qint64(t.value), utcMs(2026, 3, 8, 5));
}

TEST_F(TimeAxisModelZone, FourHourTicksLandOnLocalHoursAcrossBothNewYorkChanges) {
    local("America/New_York");
    auto spring = ticks(utcMs(2026, 3, 7, 12), utcMs(2026, 3, 9, 4));
    expectLocalGrid(spring, "America/New_York", 4 * kHour);
    bool sawShortGap = false;
    for (size_t i = 1; i < spring.size(); ++i)
        sawShortGap = sawShortGap || qint64(spring[i].value - spring[i - 1].value) == 3 * kHour;
    EXPECT_TRUE(sawShortGap) << "00:00 EST to 04:00 EDT is 3 hours";

    // 2026-11-01 02:00 EDT -> 01:00 EST (06:00Z): 00:00 EDT (04Z) to 04:00 EST (09Z).
    auto fall = ticks(utcMs(2026, 10, 31, 12), utcMs(2026, 11, 2, 4));
    expectLocalGrid(fall, "America/New_York", 4 * kHour);
    bool sawLongGap = false;
    for (size_t i = 1; i < fall.size(); ++i)
        if (qint64(fall[i].value) == utcMs(2026, 11, 1, 9))
            sawLongGap = qint64(fall[i - 1].value) == utcMs(2026, 11, 1, 4);
    EXPECT_TRUE(sawLongGap) << labels(fall).join(' ').toStdString();
}

TEST_F(TimeAxisModelZone, FallBackRepeatsTheLocalHour) {
    local("America/New_York");
    const auto list = ticks(utcMs(2026, 11, 1, 1), utcMs(2026, 11, 1, 11));
    expectLocalGrid(list, "America/New_York", kHour);
    EXPECT_EQ(labels(list).count("01:00"), 2) << labels(list).join(' ').toStdString();
}

TEST_F(TimeAxisModelZone, DayTicksAreLocalMidnights) {
    local("America/New_York");
    const auto list = ticks(utcMs(2026, 3, 3, 12), utcMs(2026, 3, 13, 12));
    expectLocalGrid(list, "America/New_York", kDay);
    for (size_t i = 1; i < list.size(); ++i) {
        const auto day = QDateTime::fromMSecsSinceEpoch(qint64(list[i].value), QTimeZone("America/New_York")).date();
        EXPECT_EQ(list[i].label, QString::number(day.day()));
        if (day == QDate(2026, 3, 9)) EXPECT_EQ(qint64(list[i].value - list[i - 1].value), 23 * kHour);
    }
}

TEST_F(TimeAxisModelZone, KolkataHalfHourOffsetTicksAndDate) {
    local("Asia/Kolkata"); // UTC+5:30, no DST
    const auto hours = ticks(utcMs(2026, 3, 7, 14), utcMs(2026, 3, 8, 0));
    expectLocalGrid(hours, "Asia/Kolkata", kHour);
    for (const auto& t : hours) EXPECT_EQ(qint64(t.value) % kHour, 30 * kMinute);
    EXPECT_TRUE(labels(hours).contains("8 Mar")) << labels(hours).join(' ').toStdString();
    for (const auto& t : hours)
        if (t.label == "8 Mar") EXPECT_EQ(qint64(t.value), utcMs(2026, 3, 7, 18, 30));
    expectLocalGrid(ticks(utcMs(2026, 3, 3, 0), utcMs(2026, 3, 13, 0)), "Asia/Kolkata", kDay);
}

TEST_F(TimeAxisModelZone, ToggleRelabelsWithoutAnythingElseChanging) {
    const auto utc = ticks(utcMs(2026, 3, 7, 20), utcMs(2026, 3, 8, 6));
    local("Asia/Kolkata");
    const auto kolkata = current();
    ASSERT_FALSE(kolkata.empty());
    EXPECT_NE(labels(kolkata), labels(utc));
    for (const auto& t : kolkata) EXPECT_EQ(qint64(t.value) % kHour, 30 * kMinute);
    DisplayTime::instance().setZone("UTC");
    EXPECT_EQ(labels(current()), labels(utc));
}

TEST_F(TimeAxisModelZone, NamedZoneLabelGoldenAndRuntimeChange) {
    auto& time = DisplayTime::instance();
    // Deliberately different from the selected named zone and the host's zone.
    time.setLocalZone(QTimeZone("Asia/Tokyo"));
    ASSERT_TRUE(time.setZone("America/New_York"));
    const auto ny = ticks(utcMs(2026, 3, 8, 2), utcMs(2026, 3, 8, 12));
    EXPECT_EQ(labels(ny), (QStringList{"21:00", "22:00", "23:00", "8 Mar", "01:00",
                                      "03:00", "04:00", "05:00", "06:00", "07:00", "08:00"}));
    EXPECT_EQ(time.zoneLabel(utcMs(2026, 3, 8, 6)), "UTC-5");
    EXPECT_EQ(time.zoneLabel(utcMs(2026, 3, 8, 7)), "UTC-4");
    ASSERT_TRUE(time.setZone("Asia/Kathmandu"));
    EXPECT_EQ(time.format(utcMs(2026, 3, 8, 12), "yyyy-MM-dd HH:mm"), "2026-03-08 17:45");
    EXPECT_EQ(time.zoneLabel(utcMs(2026, 3, 8, 12)), "UTC+5:45");
    const auto kathmandu = current(); // same axis, no viewport or explicit recalculation
    expectLocalGrid(kathmandu, "Asia/Kathmandu", kHour);
    EXPECT_NE(labels(kathmandu), labels(ny));
    for (const auto& tick : kathmandu) EXPECT_EQ(qint64(tick.value) % kHour, 15 * kMinute);
    EXPECT_FALSE(time.setZone("Not/A_Zone"));
    EXPECT_EQ(time.zoneId(), "Asia/Kathmandu");
    EXPECT_EQ(labels(current()), labels(kathmandu));
}

TEST(DisplayTimeZone, LabelsStateTheActiveZone) {
    auto& time = DisplayTime::instance();
    time.setZone("UTC");
    const qint64 winter = utcMs(2026, 1, 15, 12), summer = utcMs(2026, 7, 15, 12);
    EXPECT_EQ(time.zoneLabel(winter), "UTC");
    time.setLocalZone(QTimeZone("America/New_York"));
    EXPECT_EQ(time.zoneLabel(winter), "UTC") << "the local zone is unused in UTC mode";
    time.setZone("local");
    EXPECT_EQ(time.zoneLabel(winter), "UTC-5");
    EXPECT_EQ(time.zoneLabel(summer), "UTC-4");
    EXPECT_EQ(time.format(summer, "HH:mm"), "08:00");
    time.setLocalZone(QTimeZone("Asia/Kolkata"));
    EXPECT_EQ(time.zoneLabel(winter), "UTC+5:30");
    EXPECT_EQ(time.format(winter, "HH:mm"), "17:30");
    time.setLocalZone(QTimeZone("Asia/Kathmandu"));
    EXPECT_EQ(time.zoneLabel(winter), "UTC+5:45");
    EXPECT_EQ(time.nextBoundary(utcMs(2026, 1, 15, 12), kHour), utcMs(2026, 1, 15, 12, 15)); // 18:00 local
    time.setZone("UTC");
    time.setLocalZone(QTimeZone());
}

// A range across a daylight-saving change states each end's own offset, so two
// different instants never print alike; within one offset (and in UTC) one suffix.
TEST(DisplayTimeZone, RangeAcrossAChangeStatesBothOffsets) {
    auto& time = DisplayTime::instance();
    time.setZone("UTC");
    const QString pattern = "MM-dd HH:mm";
    const qint64 fallFrom = utcMs(2026, 11, 1, 5), fallTo = utcMs(2026, 11, 1, 6);
    const qint64 springFrom = utcMs(2026, 3, 8, 6), springTo = utcMs(2026, 3, 8, 7);
    EXPECT_EQ(time.rangeText(fallFrom, fallTo, pattern), "11-01 05:00 to 11-01 06:00 UTC"); // the former UTC text
    time.setLocalZone(QTimeZone("America/New_York"));
    time.setZone("local");
    EXPECT_EQ(time.rangeText(fallFrom, fallTo, pattern), "11-01 01:00 UTC-4 to 11-01 01:00 UTC-5");
    EXPECT_EQ(time.rangeText(springFrom, springTo, pattern), "03-08 01:00 UTC-5 to 03-08 03:00 UTC-4");
    EXPECT_EQ(time.rangeText(utcMs(2026, 7, 1, 12), utcMs(2026, 7, 1, 14), pattern), "07-01 08:00 to 07-01 10:00 UTC-4");
    time.setZone("UTC");
    time.setLocalZone(QTimeZone());
    EXPECT_EQ(time.rangeText(springFrom, springTo, pattern), "03-08 06:00 to 03-08 07:00 UTC");
}

// Local mode follows the computer's zone without a restart: a changed system zone
// re-labels the axis, an unchanged one emits nothing, selecting Local re-reads it,
// and an injected zone wins over the system one.
TEST_F(TimeAxisModelZone, LocalFollowsASystemZoneChange) {
    auto& time = DisplayTime::instance();
    time.setZone("UTC");
    QByteArray system = "America/New_York";
    time.setSystemZoneIdSource([&system] { return system; });
    time.setLocalZone(QTimeZone()); // follow the (fake) system zone
    time.setZone("local");
    int changes = 0;
    const auto counter = QObject::connect(&time, &DisplayTime::zoneChanged, [&changes] { ++changes; });
    const auto newYork = ticks(utcMs(2026, 7, 1, 2), utcMs(2026, 7, 1, 12));
    EXPECT_TRUE(labels(newYork).contains("1 Jul")) << labels(newYork).join(' ').toStdString(); // 04:00Z
    EXPECT_FALSE(time.refreshSystemZone());
    EXPECT_EQ(changes, 0) << "no change emits nothing";
    system = "America/Los_Angeles";
    EXPECT_TRUE(time.refreshSystemZone());
    EXPECT_EQ(changes, 1);
    const auto losAngeles = current();
    EXPECT_TRUE(labels(losAngeles).contains("1 Jul")) << labels(losAngeles).join(' ').toStdString();
    for (const auto& t : losAngeles)
        if (t.label == "1 Jul") EXPECT_EQ(qint64(t.value), utcMs(2026, 7, 1, 7)) << "Los Angeles midnight";
    time.setZone("UTC");
    system = "Asia/Kolkata"; // changed while UTC is shown
    time.setZone("local");
    EXPECT_EQ(time.zoneLabel(utcMs(2026, 7, 1, 0)), "UTC+5:30") << "selecting Local re-reads the system zone";
    time.setLocalZone(QTimeZone("Asia/Tokyo"));
    changes = 0;
    system = "Europe/London";
    EXPECT_FALSE(time.refreshSystemZone());
    EXPECT_EQ(changes, 0);
    EXPECT_EQ(time.zoneLabel(utcMs(2026, 7, 1, 0)), "UTC+9") << "an injected zone wins";
    QObject::disconnect(counter);
}

// A transition that keeps the total offset (Lisbon 1992-09-27 01:00Z: summer time
// becomes standard UTC+1) just after the query must not split the segment into
// one-millisecond pieces: the next local hour is the transition instant itself.
TEST(DisplayTimeZone, OffsetKeepingTransitionStillFindsTheHour) {
    auto& time = DisplayTime::instance();
    time.setZone("UTC");
    time.setLocalZone(QTimeZone("Europe/Lisbon"));
    time.setZone("local");
    const qint64 at = utcMs(1992, 9, 27, 1);
    EXPECT_EQ(time.nextBoundary(at - 501, kHour), at);
    EXPECT_EQ(time.zoneLabel(at - 501), "UTC+1");
    // The rule itself (a millisecond-precision backend reports this transition as the
    // "previous" one for a query one second later; macOS does not report it at all).
    EXPECT_EQ(DisplayTime::segmentStart(at - 500, 3600, at, 3600), at - 500) << "a later transition is not the start";
    EXPECT_EQ(DisplayTime::segmentStart(at + 10, 3600, at, 3600), at);
    EXPECT_EQ(DisplayTime::segmentStart(at + 10, 3600, at, 7200), at + 10) << "a transition into another offset";
    time.setZone("UTC");
    time.setLocalZone(QTimeZone());
}

// Zoomed far out (W-0187): steps above one day keep the count near the target, on
// calendar boundaries of the display zone, and the labels span the whole width.
namespace {
enum class Cal { TwoDays, Week, TwoWeeks, Month, Quarter, Year };
// Every tick is the calendar boundary `cal` at local midnight in `zone`.
void expectCalendar(const std::vector<AxisModel::TickSnapshot>& list, const QTimeZone& zone, Cal cal) {
    ASSERT_GE(list.size(), 3u);
    for (const auto& t : list) {
        const auto wall = QDateTime::fromMSecsSinceEpoch(qint64(t.value), zone);
        const QDate d = wall.date();
        SCOPED_TRACE(wall.toString(Qt::ISODate).toStdString() + " " + t.label.toStdString());
        EXPECT_EQ(wall.time(), QTime(0, 0));
        switch (cal) {
        case Cal::TwoDays: EXPECT_EQ(d.toJulianDay() % 2, 0); break;
        case Cal::Week: EXPECT_EQ(d.dayOfWeek(), 1); break;
        case Cal::TwoWeeks: EXPECT_EQ(d.dayOfWeek(), 1); EXPECT_EQ((d.toJulianDay() / 7) % 2, 0); break;
        case Cal::Month: EXPECT_EQ(d.day(), 1); break;
        case Cal::Quarter: EXPECT_EQ(d.day(), 1); EXPECT_EQ((d.month() - 1) % 3, 0); break;
        case Cal::Year: EXPECT_EQ(d.day(), 1); EXPECT_EQ(d.month(), 1); break;
        }
    }
}
// Labelled ticks reach both ends: the first and last within one step of the edges.
void expectSpread(const std::vector<AxisModel::TickSnapshot>& list, double width) {
    ASSERT_GE(list.size(), 3u);
    double gap = 0;
    for (size_t i = 1; i < list.size(); ++i) gap = std::max(gap, list[i].position - list[i - 1].position);
    EXPECT_LE(list.front().position, gap) << "first label within one step of the left edge";
    EXPECT_GE(list.back().position, width - gap) << "last label within one step of the right edge";
    for (const auto& t : list) EXPECT_FALSE(t.label.isEmpty());
}
} // namespace

TEST_F(TimeAxisModelZone, NinetyDaysUseWeeksAcrossTheWholeWidth) {
    width = 1200; // 15 labels at 80 px: target 14
    const auto list = ticks(utcMs(2026, 1, 1, 0), utcMs(2026, 4, 1, 0));
    SCOPED_TRACE(labels(list).join(' ').toStdString());
    EXPECT_GE(list.size(), 7u);
    EXPECT_LE(list.size(), 15u);
    expectSpread(list, width);
    expectCalendar(list, QTimeZone::utc(), Cal::Week);
    EXPECT_EQ(labels(list), QStringList({"5 Jan", "12 Jan 2026", "19 Jan", "26 Jan", "2 Feb", "9 Feb", "16 Feb", "23 Feb",
                                         "2 Mar", "9 Mar", "16 Mar", "23 Mar", "30 Mar"}));
}

TEST_F(TimeAxisModelZone, TwoYearsUseQuartersAcrossTheWholeWidth) {
    width = 1200;
    const auto list = ticks(utcMs(2025, 1, 1, 0), utcMs(2027, 1, 1, 0));
    SCOPED_TRACE(labels(list).join(' ').toStdString());
    EXPECT_GE(list.size(), 4u);
    EXPECT_LE(list.size(), 15u);
    expectSpread(list, width);
    expectCalendar(list, QTimeZone::utc(), Cal::Quarter);
    EXPECT_EQ(labels(list), QStringList({"2025", "Apr", "Jul", "Oct", "2026", "Apr", "Jul", "Oct", "2027"}));
}

TEST_F(TimeAxisModelZone, CalendarStepsLandOnLocalBoundariesInEveryZone) {
    width = 1200; // target 14: range = 14 x (a raw step between two steps)
    struct Case { Cal cal; qint64 rangeMs; };
    const Case cases[] = {{Cal::TwoDays, 21 * kDay}, {Cal::Week, 70 * kDay}, {Cal::TwoWeeks, 140 * kDay},
                          {Cal::Month, 280 * kDay}, {Cal::Quarter, 840 * kDay}, {Cal::Year, 2800 * kDay}};
    for (const char* name : {"UTC", "America/New_York", "Asia/Kathmandu"}) {
        const QTimeZone zone = QByteArray(name) == "UTC" ? QTimeZone::utc() : QTimeZone(name);
        ASSERT_TRUE(DisplayTime::instance().setZone(name));
        // Starts that put the 2026 New York spring-forward and fall-back inside each view.
        for (const qint64 start : {utcMs(2026, 2, 20, 0), utcMs(2026, 10, 15, 0)})
            for (const auto& c : cases) {
                SCOPED_TRACE(std::string(name) + " case " + std::to_string(int(c.cal)));
                TimeAxisModel fresh; // no step memory from the previous case
                fresh.setViewportSize(width, 400.0);
                fresh.setGridViewState(&view);
                view.setViewport(start - c.rangeMs / 2, start + c.rangeMs / 2, 100.0, 200.0);
                std::vector<AxisModel::TickSnapshot> list;
                fresh.copyTicks(list);
                expectCalendar(list, zone, c.cal);
                expectSpread(list, width);
            }
    }
}

TEST_F(TimeAxisModelZone, PanningLessThanAStepKeepsTheTickInstants) {
    width = 1200;
    local("America/New_York");
    for (const qint64 range : {21 * kDay, 70 * kDay, 280 * kDay}) {
        SCOPED_TRACE(range / kDay);
        const qint64 from = utcMs(2026, 2, 1, 7);
        const auto before = ticks(from, from + range);
        const auto after = ticks(from + range / 40, from + range / 40 + range); // < 0.4 step
        std::vector<double> a, b;
        for (const auto& t : before) if (t.value >= from + range / 40) a.push_back(t.value);
        for (const auto& t : after) if (t.value <= from + range) b.push_back(t.value);
        EXPECT_EQ(a, b);
        EXPECT_GE(a.size(), 3u);
    }
}

// More ticks than the axis holds (a very wide window): a larger step, never the
// leftmost 32 only.
TEST_F(TimeAxisModelZone, TooManyTicksTakeALargerStepNotTheLeftmost) {
    width = 4000; // 50 labels at 80 px: an hour step over 49 h makes 50 ticks
    const auto list = ticks(utcMs(2026, 3, 1, 0), utcMs(2026, 3, 3, 1));
    SCOPED_TRACE(labels(list).join(' ').toStdString());
    EXPECT_LE(list.size(), 32u);
    EXPECT_GE(list.size(), 10u);
    expectSpread(list, width);
}

namespace {
std::vector<AxisModel::TickSnapshot> freshTicks(GridViewState& view, qint64 from, qint64 to, double width) {
    TimeAxisModel axis; // no step memory
    axis.setViewportSize(width, 400.0);
    axis.setGridViewState(&view);
    view.setViewport(from, to, 100.0, 200.0);
    std::vector<AxisModel::TickSnapshot> out;
    axis.copyTicks(out);
    return out;
}
} // namespace

// A calendar step can miss a narrow window entirely (no Monday, no 1st): a smaller
// step that fits takes over, with two ticks when the target allows.
TEST_F(TimeAxisModelZone, NarrowWindowsKeepTicksOnScreen) {
    const std::pair<qint64, qint64> cases[] = {
        {utcMs(2026, 1, 6, 0), utcMs(2026, 1, 11, 0)},  // a week step: Mondays 5 and 12 Jan are outside
        {utcMs(2026, 1, 2, 0), utcMs(2026, 1, 31, 0)},  // a month step: no 1st inside
        {utcMs(2026, 4, 15, 0), utcMs(2026, 6, 30, 0)}, // a quarter step: only Jul 1, outside
    };
    for (const auto& [from, to] : cases) {
        const auto list = freshTicks(view, from, to, 300); // 3 labels at 80 px: target 2
        SCOPED_TRACE(labels(list).join(' ').toStdString());
        EXPECT_GE(list.size(), 2u);
        EXPECT_LE(list.size(), 32u);
    }
}

// The year appears at least once: on the first label when no tick is a January or
// a year change.
TEST_F(TimeAxisModelZone, CalendarAxisNamesItsYearOnce) {
    const auto months = freshTicks(view, utcMs(2026, 2, 1, 0), utcMs(2026, 11, 30, 0), 1200);
    SCOPED_TRACE(labels(months).join(' ').toStdString());
    ASSERT_GE(months.size(), 3u);
    // February sits at x = 0: centred, its text would be clipped and not drawn, so
    // the year goes on March, the first label drawn whole.
    EXPECT_EQ(months.front().label, "Feb");
    EXPECT_EQ(months[1].label, "Mar 2026");
    EXPECT_EQ(labels(months).filter("2026").size(), 1);
}

// A January label clipped at the right edge does not count as naming the year.
TEST_F(TimeAxisModelZone, ClippedJanuaryDoesNotCountAsTheYear) {
    const auto months = freshTicks(view, utcMs(2026, 2, 20, 0), utcMs(2027, 1, 1, 6), 1200);
    SCOPED_TRACE(labels(months).join(' ').toStdString());
    ASSERT_GE(months.size(), 3u);
    EXPECT_EQ(months.back().label, "2027");
    EXPECT_FALSE(AxisLabelFit::centredFits(months.back().position, 4, 0, 1200)) << "January is at the edge";
    int drawnWithYear = 0;
    for (const auto& t : months)
        if (t.label.contains("2026") && AxisLabelFit::centredFits(t.position, int(t.label.size()), 0, 1200)) ++drawnWithYear;
    EXPECT_EQ(drawnWithYear, 1);
}

// Nor does one under the corner buttons, which cover the row's end without moving any time.
TEST_F(TimeAxisModelZone, AYearUnderTheCornerMovesToALabelThatIsDrawn) {
    width = 1200;
    const auto open = ticks(utcMs(2026, 2, 20, 0), utcMs(2027, 1, 20, 0));
    ASSERT_GE(open.size(), 3u);
    ASSERT_EQ(labels(open).filter("2027").size(), 1) << labels(open).join(' ').toStdString();
    ASSERT_TRUE(labels(open).filter("2026").isEmpty());
    const double january = open[size_t(labels(open).indexOf("2027"))].position;
    axis.setCoveredRightPx(1200 - january);
    const auto covered = current();
    EXPECT_EQ(labels(covered).filter("2026").size(), 1) << labels(covered).join(' ').toStdString();
    ASSERT_EQ(covered.size(), open.size());
    for (size_t i = 0; i < open.size(); ++i) EXPECT_DOUBLE_EQ(covered[i].position, open[i].position);
    axis.setCoveredRightPx(0);
    EXPECT_EQ(labels(current()), labels(open));
}

// Past the 100-year step the series continues (200, 500, 1000 ... years) on
// anchored years, so even 4,000 years fit without the leftmost-32 cut.
TEST_F(TimeAxisModelZone, MillenniaStayWithinCapacityAndAnchored) {
    view.setMaxTimeSpan(4100.0 * 365.25 * kDay);
    const auto list = freshTicks(view, utcMs(2000, 1, 1, 0), utcMs(6000, 1, 1, 0), 1200);
    SCOPED_TRACE(labels(list).join(' ').toStdString());
    EXPECT_LE(list.size(), 15u);
    expectSpread(list, 1200);
    for (const auto& t : list) {
        const QDate d = QDateTime::fromMSecsSinceEpoch(qint64(t.value), QTimeZone::UTC).date();
        EXPECT_EQ(d.year() % 500, 0);
        EXPECT_EQ(d.dayOfYear(), 1);
    }
}

// A date the zone skipped entirely (Apia jumped from 29 to 31 Dec 2011) is not a
// boundary: the 2-day period starts on the next date that exists.
TEST(DisplayTimeZone, SkippedDateMovesToTheNextExistingDate) {
    auto& time = DisplayTime::instance();
    time.setZone("UTC");
    const QTimeZone apia("Pacific/Apia");
    time.setLocalZone(apia);
    time.setZone("local");
    ASSERT_EQ(QDate(2011, 12, 30).toJulianDay() % 2, 0);
    ASSERT_FALSE(QDate(2011, 12, 30).startOfDay(apia).isValid());
    const qint64 after = QDateTime(QDate(2011, 12, 29), QTime(12, 0), apia).toMSecsSinceEpoch();
    EXPECT_EQ(time.nextCalendarBoundary(after, DisplayTime::Calendar::Days, 2),
              QDate(2011, 12, 31).startOfDay(apia).toMSecsSinceEpoch());
    time.setZone("UTC");
    time.setLocalZone(QTimeZone());
}

// A range oscillating around a calendar switch point keeps its step.
TEST_F(TimeAxisModelZone, CalendarStepsHoldAroundTheSwitchPoint) {
    width = 1200; // target 14: one week is the step at 98 days
    const qint64 from = utcMs(2026, 1, 1, 0);
    const auto gapDays = [](const std::vector<AxisModel::TickSnapshot>& list) {
        return list.size() < 2 ? qint64(0) : qint64(list[1].value - list[0].value) / kDay;
    };
    EXPECT_EQ(gapDays(ticks(from, from + 97 * kDay + kDay / 2)), 7);
    EXPECT_EQ(gapDays(ticks(from, from + 98 * kDay + kDay / 2)), 7) << "held";
    EXPECT_EQ(gapDays(ticks(from, from + 97 * kDay + kDay / 2)), 7);
    view.setViewport(from, from + 98 * kDay + kDay / 2, 100.0, 200.0);
    TimeAxisModel other; // first sees 98.5 days: two weeks
    other.setViewportSize(width, 400.0);
    other.setGridViewState(&view);
    std::vector<AxisModel::TickSnapshot> list;
    other.copyTicks(list);
    EXPECT_EQ(gapDays(list), 14);
    view.setViewport(from, from + 97 * kDay + kDay / 2, 100.0, 200.0);
    other.copyTicks(list);
    EXPECT_EQ(gapDays(list), 14) << "held";
}
