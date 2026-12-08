#pragma once
// Calendar sessions in an explicitly supplied zone. No clock, QObject, settings or
// server session definitions: callers keep UTC epoch milliseconds at the boundary.
#include <QString>
#include <QTimeZone>
#include <array>
#include <optional>
#include <utility>

class SessionCalendar {
public:
    // Weeks start on Monday. Sessions: the back-to-back trading sessions (see Market).
    enum class Unit { Day, Week, Month, Sessions };
    // Each day splits into three back-to-back sessions on city clocks, never the chart zone:
    // Asia from the New York close (17:00 New York) to the London open (08:00 London), London
    // to the New York open (09:30 New York), New York to its close. Every boundary uses its
    // city's own zone and DST, so Asia and London change length in the weeks between the US
    // and UK DST changes. Every day, weekends included (crypto trades 24/7).
    enum class Market { Asia, London, NewYork };
    struct Cities {
        QTimeZone newYork, london;
        static Cities standard(); // America/New_York and Europe/London
    };
    struct Range {
        qint64 startMs = 0, endMs = 0; // [startMs, endMs)
        bool isValid() const { return startMs < endMs; }
        bool contains(qint64 ms) const { return startMs <= ms && ms < endMs; }
        bool operator==(const Range&) const = default;
    };
    struct TradingSession {
        Range range;
        Market market = Market::Asia;
        bool operator==(const TradingSession&) const = default;
    };
    explicit SessionCalendar(QTimeZone zone, Cities cities = Cities::standard())
        : m_zone(std::move(zone)), m_cities(std::move(cities)) {}
    const QTimeZone& zone() const { return m_zone; }
    bool setZone(const QTimeZone& zone);
    // Invalid zones or unrepresentable dates return an invalid range. Sessions ignore the
    // chart zone: their boundaries are the cities' clocks.
    Range containing(qint64 ms, Unit unit) const;
    // Previous, containing, next; no assumption that days have 24 hours.
    std::array<Range, 3> neighbours(qint64 ms, Unit unit) const;
    // A profile's title for a range of this calendar: the market name for Sessions, else the
    // range's first date in the chart zone ("Tue 1 Dec", "Week 30 Nov", "Dec 2026").
    QString title(const Range& range, Unit unit) const;

    // Pure: the trading session containing ms on the given city clocks; an invalid range
    // when a city zone is invalid.
    static TradingSession tradingSession(qint64 ms, const Cities& cities);
    static const char* marketName(Market);
    // The settings, menu and Agent API value of a unit: "day", "week", "month", "sessions".
    static const char* unitName(Unit);
    static std::optional<Unit> unitFromName(const QString& name);
private:
    QTimeZone m_zone;
    Cities m_cities;
};
