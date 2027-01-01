#include "chart/core/CandleReadout.hpp"
#include "chart/core/ChartNumberFormat.hpp"
#include "chart/core/CandleInterval.hpp"
#include "chart/core/Crosshair.hpp"
#include "chart/core/LiveVolumePolicy.hpp"
#include "models/ChartInstrument.hpp"
#include <algorithm>
#include <cmath>

namespace chart::candle_readout {
namespace {
bool drawable(const CandleBar& bar) {
    return std::isfinite(bar.open) && std::isfinite(bar.high) && std::isfinite(bar.low) && std::isfinite(bar.close) &&
           std::isfinite(bar.volume) && bar.volume >= 0;
}
// A slot of the 1 BTC series: its group, or the reason it has no price.
// A separator never borrows a neighbour and nothing is read through it.
void readVolume(const ICandleSource& source, int64_t t, Reading& out) {
    const auto* map = source.volumeMap();
    const auto slot = map ? LiveVolumeMap::slotAt(double(t)) : std::nullopt;
    out.group.reset();
    out.gap.reset();
    if (!slot) return;
    const auto entry = map->at(*slot);
    if (entry.kind == LiveVolumeMap::Entry::Kind::Group) out.group = *entry.group;
    else if (entry.kind == LiveVolumeMap::Entry::Kind::Gap) out.gap = entry.gap;
    if (out.state == State::Bar && !out.group) out.state = State::Unknown;
    if (out.state != State::Bar)
        out.state = out.gap ? State::Unavailable : *slot >= map->endSlot() && map->positions() ? State::Future : State::Unknown;
}

// A stock's page carries no live run. Past its newest candle, only a time that has not come is known.
bool stockFuture(const ICandleSource& source, const QString& symbol, int64_t timeframeMs, int64_t t, int64_t nowMs) {
    CandleBar newest;
    return instrument::calendarBars(symbol) && t > nowMs && source.newestBar(symbol, timeframeMs, newest) &&
           t >= newest.timeEndMs;
}

State missing(const ICandleSource& source, const QString& symbol, int64_t timeframeMs, int64_t t, int64_t nowMs) {
    if (instrument::liveVolume(symbol)) return State::Unknown; // readVolume decides
    if (instrument::liveTicks(symbol)) {
        using Issue = CandleSeriesBuffer::TickIssue;
        switch (source.tickIssue(timeframeMs, t)) {
        case Issue::Missing: return State::Missing;
        case Issue::Conflict: return State::Conflict;
        case Issue::Loading: return State::Loading;
        case Issue::Unavailable: return State::Unavailable;
        case Issue::Future: return State::Future;
        default: return State::Unknown;
        }
    }
    const auto coverage = source.coverageAt(symbol, timeframeMs, t);
    if (coverage == ICandleSource::Coverage::History) return State::Quiet;
    if (stockFuture(source, symbol, timeframeMs, t, nowMs)) return State::Future;
    CandleBar newest;
    if (coverage != ICandleSource::Coverage::Live || !source.newestBar(symbol, timeframeMs, newest)) return State::Unknown;
    return liveGap(CandleWindow::from(newest), t, nowMs);
}

QString provisionalEndpoints(const TradeIdCoverage& coverage) {
    if (coverage.state == sentinel::marketdata::TickCoverage::Forming) return {};
    if (!coverage.firstPresent && !coverage.lastPresent) return QStringLiteral(" · Provisional open and close");
    if (!coverage.firstPresent) return QStringLiteral(" · Provisional open");
    if (!coverage.lastPresent) return QStringLiteral(" · Provisional close");
    return {};
}

QString grouped(double value, int decimals) {
    char text[crosshair::kTextCap];
    const int n = crosshair::formatPrice(value, std::pow(10.0, -decimals), {}, text);
    return QString::fromLatin1(text, n);
}

Reading readBar(const ICandleSource& source, const QString& symbol, int64_t timeframeMs, int64_t t,
                std::vector<CandleBar>& scratch, int64_t nowMs) {
    scratch.clear();
    // By start time; two intervals back also reaches a calendar bar longer than its nominal interval.
    source.visibleBars(symbol, timeframeMs, t - 2 * timeframeMs, t + 1, scratch);
    for (auto bar = scratch.rbegin(); bar != scratch.rend(); ++bar) {
        if (bar->timeStartMs > t || t >= bar->timeEndMs) continue;
        if (!drawable(*bar)) return {State::Unknown, {}, {}, {}};
        if (!drawsCandle(timeframeMs, bar->volume)) return {State::Quiet, {}, {}, {}};
        return {State::Bar, *bar, {}, {}};
    }
    return {missing(source, symbol, timeframeMs, t, nowMs), {}, {}, {}};
}

// The exchange clock in UTC to the millisecond: "23:59:58.250".
QString utcClock(int64_t ms) {
    char text[crosshair::kTextCap];
    const int n = crosshair::formatTime(double(ms), 1, 0, text, true);
    return QString::fromLatin1(text, n);
}

QString gapNote(LiveVolumeMap::Gap gap) {
    switch (gap) {
    case LiveVolumeMap::Gap::Missing: return QStringLiteral("Missing trades · No candle");
    case LiveVolumeMap::Gap::Unverified: return QStringLiteral("Hour start not verified · No candle");
    case LiveVolumeMap::Gap::Closing: return QStringLiteral("Hour's last trades not confirmed · No candle");
    case LiveVolumeMap::Gap::Withdrawn: return QStringLiteral("Trades out of order across the hour · No candle");
    }
    return {};
}
} // namespace

Reading read(const ICandleSource* source, const QString& symbol, int64_t timeframeMs, double timeMs,
             std::vector<CandleBar>& scratch, int64_t nowMs) {
    const double limit = instrument::liveSeries(symbol) ? 0x1.fffffffffffffp52 : 1e15;
    if (!source || !source->available() || timeframeMs <= 0 || !std::isfinite(timeMs) || std::abs(timeMs) > limit)
        return {State::Unknown, {}, {}, {}};
    const auto t = int64_t(std::floor(timeMs));
    auto reading = readBar(*source, symbol, timeframeMs, t, scratch, nowMs);
    if (instrument::liveVolume(symbol)) readVolume(*source, t, reading);
    return reading;
}

std::optional<CandleBar> guideCandle(const ICandleSource* source, const QString& symbol, int64_t timeframeMs,
                                     double timeMs, std::vector<CandleBar>& scratch) {
    if (instrument::executionAxis(symbol)) return {};
    // The clock only tells one missing candle from another, and every missing one is empty here.
    const auto reading = read(source, symbol, timeframeMs, timeMs, scratch, 0);
    if (reading.state != State::Bar || !(reading.bar.volume > 0 || instrument::calendarBars(symbol))) return {};
    return reading.bar;
}

crosshair::Bar guideBar(const ICandleSource* source, const QString& symbol, int64_t timeframeMs, double timeMs,
                        std::vector<CandleBar>& scratch) {
    const auto bar = guideCandle(source, symbol, timeframeMs, timeMs, scratch);
    return bar ? crosshair::Bar{bar->timeStartMs, bar->timeEndMs, timeframeMs} : crosshair::Bar{};
}

double priceStep(double rowTick, double price, sentinel::PriceDisplayUnit unit) {
    const double shown = std::abs(unit.toDisplay(price));
    const bool row = std::isfinite(rowTick) && rowTick > 0;
    if (!std::isfinite(shown) || !(shown > 0)) return row ? rowTick : 0.01;
    const double fine = unit.toRaw(std::pow(10.0, std::floor(std::log10(shown)) - 4));
    return row && sentinel::displayDecimals(unit.toDisplay(rowTick)) >= sentinel::displayDecimals(unit.toDisplay(fine))
        ? rowTick : fine;
}

QString formatPrice(double price, double step, sentinel::PriceDisplayUnit unit) {
    char text[crosshair::kTextCap];
    const int n = crosshair::formatPrice(price, step, unit, text);
    return QString::fromLatin1(text, n);
}

QString formatChange(double open, double close, int& direction) {
    direction = 0;
    if (!std::isfinite(open) || !std::isfinite(close) || !(open > 0)) return {};
    const double hundredths = std::round((close - open) / open * 10000);
    if (hundredths == 0) return QStringLiteral("0.00%");
    direction = hundredths > 0 ? 1 : -1;
    return (direction > 0 ? QStringLiteral("+") : QStringLiteral("-")) + grouped(std::abs(hundredths) / 100, 2) + u'%';
}

QString formatVolume(double volume) {
    if (!std::isfinite(volume) || volume < 0) return {};
    if (volume >= 1e6) {
        char text[24];
        const int n = formatChartNumber(volume, text);
        return QString::fromLatin1(text, n);
    }
    int decimals = 2;
    if (volume > 0) while (decimals < 8 && volume * std::pow(10.0, decimals) < 10) ++decimals; // two digits of a small size
    return grouped(volume, decimals);
}

Text format(const CandleBar& bar, double rowTick, sentinel::PriceDisplayUnit unit, const QString& base, bool cents) {
    Text out;
    out.change = formatChange(bar.open, bar.close, out.direction);
    double step = bar.ticks.expected || cents ? 0.01 : priceStep(rowTick, bar.close, unit);
    // A signed move can fit within one rounding cell. The same precision
    // applies to all four prices, even when the chart's rows are coarse.
    if (out.direction != 0) {
        const double move = unit.toDisplay(std::abs(bar.close - bar.open));
        const double fine = std::pow(10., std::floor(std::log10(move)));
        if (sentinel::displayDecimals(fine) > sentinel::displayDecimals(unit.toDisplay(step)))
            step = unit.toRaw(fine);
    }
    out.open = formatPrice(bar.open, step, unit);
    out.high = formatPrice(bar.high, step, unit);
    out.low = formatPrice(bar.low, step, unit);
    out.close = formatPrice(bar.close, step, unit);
    out.volume = formatVolume(bar.volume);
    if (!out.volume.isEmpty() && !base.isEmpty()) out.volume += u' ' + base;
    return out;
}

QString timeframeLabel(int64_t ms, bool executions) {
    if (ms <= 0) return {};
    if (executions) return QString::number(ms / instrument::unitsPerExecution) + u'T';
    if (ms == 604800000) return QStringLiteral("1W");
    if (ms == 2592000000) return QStringLiteral("1M");
    if (ms < 1000) return QString::number(ms) + QStringLiteral("ms");
    if (ms < 60000) return QString::number(ms / 1000) + u's';
    if (ms < 3600000) return QString::number(ms / 60000) + u'm';
    if (ms < 86400000) return QString::number(ms / 3600000) + u'h';
    return QString::number(ms / 86400000) + u'D';
}

QString intervalLabel(const QString& symbol, int64_t ms) {
    if (instrument::liveVolume(symbol)) return QStringLiteral("1 BTC");
    return timeframeLabel(ms, instrument::executionAxis(symbol));
}

QString volumeAmount(int64_t satoshis) {
    char text[24];
    const int n = live_volume::formatBtc(satoshis, text);
    return QString::fromLatin1(text, n) + QStringLiteral(" BTC");
}

QString volumeNote(const Reading& reading) {
    if (reading.gap) return gapNote(*reading.gap);
    if (reading.state != State::Bar || !reading.group) return {};
    using Closed = sentinel::marketdata::VolumeGroupState;
    const auto& g = *reading.group;
    QString closed;
    switch (g.state) {
    case Closed::Threshold: closed = QStringLiteral("Complete"); break;
    case Closed::Forming: closed = QStringLiteral("Forming"); break;
    case Closed::Short: closed = QStringLiteral("Short · Hour ended"); break;
    }
    const auto count = grouped(double(g.fills), 0) + (g.fills == 1 ? QStringLiteral(" trade") : QStringLiteral(" trades"));
    return count + QStringLiteral(" · ") + closed;
}

QString volumeTimes(const Reading& reading) {
    if (reading.state != State::Bar || !reading.group) return {};
    return QStringLiteral("%1 → %2 UTC").arg(utcClock(reading.group->firstMs), utcClock(reading.group->lastMs));
}

QString tickNote(State state, const TradeIdCoverage& coverage, int64_t step) {
    using Coverage = sentinel::marketdata::TickCoverage;
    const auto expected = step / instrument::unitsPerTradeId;
    if (state == State::Missing) return QStringLiteral("0/%1 · Missing trades").arg(expected);
    if (state == State::Conflict) return QStringLiteral("0/%1 · Conflicting trades").arg(expected);
    if (state == State::Loading) return QStringLiteral("Loading trades…");
    if (state == State::Unavailable) return QStringLiteral("Trades unavailable");
    if (state != State::Bar || !coverage.expected) return {};
    QString label;
    switch (coverage.state) {
    case Coverage::Complete: label = QStringLiteral("Complete"); break;
    case Coverage::Forming: label = QStringLiteral("Forming"); break;
    case Coverage::Loading: label = QStringLiteral("Loading"); break;
    case Coverage::Incomplete: label = QStringLiteral("Partial"); break;
    case Coverage::Conflict: label = QStringLiteral("Conflict"); break;
    case Coverage::Unavailable: label = QStringLiteral("Unavailable"); break;
    }
    return QStringLiteral("%1/%2 · %3").arg(coverage.observed).arg(coverage.expected).arg(label)
           + provisionalEndpoints(coverage);
}

QString baseUnit(const QString& symbol) {
    if (instrument::calendarBars(symbol)) return QStringLiteral("shares");
    const QString pair = instrument::providerSymbol(symbol);
    const auto dash = pair.indexOf(u'-');
    return dash > 0 ? pair.left(dash) : QString();
}
} // namespace chart::candle_readout
