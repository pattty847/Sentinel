#pragma once
// The chart's time zone (setting `timeZoneId`): "local" follows the system,
// "UTC" or an IANA id pins a zone. Labels and calendar grid lines share its rules.
// Data timestamps and candle buckets remain UTC epoch milliseconds.
// Local is the default; system-zone changes are checked once a second on the GUI
// thread, never per frame. Tests can inject Local's zone or its system-id source.
// Process-wide like PriceUnits; HeatmapChartControls applies the chart setting.
// GUI thread only (the transition cache is not locked).
#include <QByteArray>
#include <QDateTime>
#include <QObject>
#include <QString>
#include <QTimeZone>
#include <QTimer>
#include <cstdint>
#include <functional>
#include <limits>
#include "SessionCalendar.hpp"

class DisplayTime : public QObject {
    Q_OBJECT
public:
    static DisplayTime& instance();
    QByteArray zoneId() const { return m_zoneId; }
    bool setZone(const QByteArray& id); // rejects unknown ids without changing the zone
    // Resolver for new named-zone selections; tests can simulate a listed ID
    // unavailable in the backend. Empty restores QTimeZone's resolver.
    void setNamedZoneResolver(std::function<QTimeZone(const QByteArray&)> resolver);
    QTimeZone timeZone() const { return m_zoneId == "local" ? m_local : m_named; }
    // The zone Local mode uses; the system zone by default. Tests inject a fixed zone
    // so they never depend on the machine's; an invalid zone restores the system one.
    void setLocalZone(const QTimeZone& zone);
    // Where the system zone id is read (default QTimeZone::systemTimeZoneId); tests
    // replace it. An empty function restores the default.
    void setSystemZoneIdSource(std::function<QByteArray()> source);
    // Re-reads the system zone (the 1 s poll in Local mode calls it). True, and
    // zoneChanged in Local mode, only when the zone changed and none is injected.
    bool refreshSystemZone();

    // `ms` in the active zone.
    QDateTime at(qint64 ms) const;
    QString format(qint64 ms, const QString& pattern) const { return at(ms).toString(pattern); }
    // The offset from UTC at `ms`, in seconds (0 in UTC mode).
    int offsetSeconds(qint64 ms) const { return segmentAt(ms).offsetSeconds; }
    // The zone as a label states it: "UTC", or the local offset at `ms` ("UTC-4",
    // "UTC+5:30"). An offset, not an abbreviation: platform abbreviations differ
    // ("IST" or "GMT+5:30") and an offset always says which instant is meant.
    QString zoneLabel(qint64 ms) const;
    // "<start> to <end> <zone>"; when the offset differs between the ends (a range
    // across a daylight-saving change) each end states its own:
    // "11-01 01:00 UTC-4 to 11-01 01:00 UTC-5".
    QString rangeText(qint64 startMs, qint64 endMs, const QString& pattern) const;
    // The first instant after `afterMs` whose wall clock in the active zone is a whole
    // multiple of `stepMs` from midnight (`stepMs` divides a day or is one day), so a
    // 1h grid lands on local hours and a 1d grid on local midnights, also across a
    // daylight-saving change and in 30- or 45-minute offset zones. In UTC mode it is
    // the next multiple of `stepMs` since the epoch.
    qint64 nextBoundary(qint64 afterMs, qint64 stepMs) const;
    // Calendar periods for steps above a day, all starting at a local midnight.
    enum class Calendar { Days, Weeks, Months };
    // The first period start after `afterMs` in the active zone: every `count`th day
    // (anchored on the Julian day, so panning never moves it), the Monday of every
    // `count`th week (anchored on the Julian week), or the 1st of every `count`th
    // month counted from January of year 0 (3: quarters, 12: years).
    qint64 nextCalendarBoundary(qint64 afterMs, Calendar unit, int count) const;
    // The first date on or after `date` that starts such a period.
    static QDate periodStartOnOrAfter(QDate date, Calendar unit, int count);
    // Where the offset segment holding `ms` starts, given the transition a backend
    // reported as previous: that transition only if it is not after `ms` and leads
    // into `offsetSeconds`; else `ms` itself (always correct, just not cached wider).
    static qint64 segmentStart(qint64 ms, int offsetSeconds, qint64 previousMs, int previousOffsetSeconds) {
        return previousMs <= ms && previousOffsetSeconds == offsetSeconds ? previousMs : ms;
    }

signals:
    void zoneChanged();

private:
    DisplayTime();
    struct Segment {
        qint64 from = std::numeric_limits<qint64>::min(); // first instant with this offset
        qint64 to = std::numeric_limits<qint64>::max();   // the next transition (exclusive)
        int offsetSeconds = 0;
    };
    Segment segmentAt(qint64 ms) const;
    void invalidateCaches();
    bool adoptSystemZone();
    // Far beyond any chart time (about 36 million years); keeps the arithmetic in range.
    static constexpr qint64 kBoundaryLimitMs = qint64(1) << 60;
    QByteArray m_zoneId = "local";
    QTimeZone m_named;
    QTimeZone m_local;
    std::function<QByteArray()> m_systemZoneId;
    std::function<QTimeZone(const QByteArray&)> m_namedZoneResolver;
    QByteArray m_systemId;
    bool m_injected = false;
    bool m_quitHooked = false;
    QTimer m_systemPoll;
    mutable Segment m_cache;
    mutable bool m_cacheValid = false;
    mutable std::array<SessionCalendar::Range, 3> m_calendarCache{};
};
