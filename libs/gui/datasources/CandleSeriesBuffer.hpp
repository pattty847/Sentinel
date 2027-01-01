/*
Sentinel — CandleSeriesBuffer
Role: GUI-thread candle ring buffer for live candle updates.
Threading: GUI thread only.
*/
#pragma once

#include <QObject>
#include <QString>
#include <QHash>
#include "CandleCoverage.hpp"
#include "../models/ChartInterval.hpp"
#include "../models/ChartInstrument.hpp"
#include "../models/StockSession.hpp"
#include "../chart/core/LiveVolumeMap.hpp"
#include <memory>
#include <span>
#include <unordered_map>
#include <vector>

class CandleSeriesBuffer : public QObject {
    Q_OBJECT
    Q_PROPERTY(qlonglong pricedTickStep READ pricedTickStep NOTIFY pricedTickStepChanged)
public:
    qlonglong pricedTickStep() const;
    struct CandleBar {
        qint64 timeStartMs = 0;
        qint64 timeEndMs = 0;
        double open = 0.0;
        double high = 0.0;
        double low = 0.0;
        double close = 0.0;
        double volume = 0.0;
        bool isClosed = false;
        int64_t seq = 0;
        bool historyRefreshable = false; // cached across a session/selection boundary
        // The first execution's exchange time where timeStartMs and timeEndMs count
        // executions (chart/core/ExecutionAxis.hpp); 0 on a clock axis.
        qint64 exchangeMs = 0;
        TradeIdCoverage ticks{};
    };

    explicit CandleSeriesBuffer(QObject* parent = nullptr);
    ~CandleSeriesBuffer() override;

    // Independent sparse index for the one selected live grid. Gaps have no
    // CandleBar, no exchange time and no clock-history coverage.
    using IdRange = sentinel::marketdata::ExecutionRunStore::IdRange;
    using Slot = sentinel::marketdata::TickSlot;
    struct TickWindow {
        std::optional<IdRange> extent;
        std::optional<uint64_t> loadingBefore, loadingAfter, unknownBefore;
        quint64 generation = 0, revision = 0;
        QString stream;
    };
    enum class TickIssue { None, Loading, Partial, Missing, Conflict, Unavailable, Unknown, Future };
    bool updateObservedTicks(int ticks, TickWindow window, std::span<const Slot> changed,
                             std::span<const IdRange> evicted, bool reset);
    void clearObservedTicks();
    const TickWindow* tickWindow(int64_t step) const;
    TickIssue tickIssue(int64_t step, int64_t position) const;
    TickIssue visibleTickIssue(int64_t step, int64_t start, int64_t end) const;
    std::optional<uint64_t> nearestObservedId(int64_t step, IdRange visible) const;

    // The one live 1 BTC series, under its own key. Groups, slots, gaps and
    // the facts of one revision are replaced together and announced once. A
    // gap has no CandleBar. A slot is a position, never an id or a time.
    using VolumeMap = chart::LiveVolumeMap;
    struct VolumeWindow {
        quint64 generation = 0, revision = 0;
        QString stream;
        size_t hours = 0, retained = 0; // the worker's hours and groups, shown or not
        bool cropped = false;           // some retained groups are outside the delivered window
    };
    // False refuses the update and withdraws the series. `anchor` is the
    // execution whose slot must not move (LiveVolumeMap::apply).
    bool updateVolume(VolumeWindow window, std::span<const VolumeMap::Delta> hours, bool reset,
                      std::optional<uint64_t> anchor = {}, VolumeMap::Outcome* outcome = nullptr);
    void clearVolume();
    const VolumeMap* volumeMap() const;
    const VolumeWindow* volumeWindow() const;

    void applyUpdate(const QString& symbol,
                     int64_t timeframeMs,
                     const CandleBar& bar,
                     int64_t seq,
                     bool isClosed);

    // Merges history by start time. Live-owned buckets always win, including
    // against "closed" REST snapshots; the live seq stream is not touched.
    // The page covers [coverStartMs, coverEndMs) (its wire window, also when it
    // is empty) and at least the span from its first to its last bar.
    void applyHistory(const QString& symbol,
                      int64_t timeframeMs,
                      const std::vector<CandleBar>& bars,
                      qint64 coverStartMs = 0,
                      qint64 coverEndMs = 0);

    // New sessions/selections revoke all cached live ownership. Fresh history
    // can correct closed cached bars; the new live stream re-establishes ownership.
    void resetSequences();
    // Vendor snapshots describe observed bars only. A gap is never proof of a quiet market.
    // One daily row per date in [1970, 2100), with room for calendar boundaries.
    static constexpr size_t maxObservedBars = 48000;
    // `sessions` are the extended hours announced with these bars. They live and die with them.
    void replaceObserved(const QString& symbol, int64_t ms, std::vector<CandleBar> bars,
                         std::vector<StockSession> sessions = {}) {
        if (instrument::liveSeries(symbol) || bars.size() > maxObservedBars) return;
        discardSeries(symbol, ms);
        if (!bars.empty()) {
            // Snapshots are already sorted and complete. Adopt their storage directly,
            // without going through the fixed-capacity remote history ring.
            auto& series = m_series[SeriesKey{symbol, ms}];
            series.capacity = series.count = bars.size();
            series.ring = std::move(bars);
            series.sessions = std::move(sessions);
        }
        emit candlesDirty(symbol, ms, 0, 4102444800000LL);
    }
    // Grows a replaceObserved snapshot at its end: a bar replaces the newest one of the same
    // start or follows it. Older bars never change here. False, and no change, when a bar
    // is out of order or the series would pass maxObservedBars.
    bool extendObserved(const QString& symbol, int64_t ms, const std::vector<CandleBar>& bars);
    void discardSeries(const QString& symbol, int64_t ms) { m_series.erase(SeriesKey{symbol, ms}); }
    // The extended hours of the held snapshot, valid until the series changes. Empty when none came with it.
    std::span<const StockSession> sessions(const QString& symbol, int64_t ms) const {
        const auto it = m_series.find(SeriesKey{symbol, ms});
        return it == m_series.end() ? std::span<const StockSession>{} : std::span<const StockSession>(it->second.sessions);
    }
    void resetSeriesForSelection(const QString& symbol, int64_t timeframeMs);
    // The live stream for this series (or for every series) stopped; its coverage ends at the last live bar.
    void endLiveCoverage(const QString& symbol, int64_t timeframeMs);
    void endLiveCoverage();
    // History reached the live edge at liveFromMs before a live bar: the selected
    // stream covers the time after it until the stream ends.
    void openLiveCoverage(const QString& symbol, int64_t timeframeMs, qint64 liveFromMs);

    // Fetched time of this series; nullptr when it has no series. Does not allocate.
    const CandleCoverage* coverage(const QString& symbol, int64_t timeframeMs) const;

    qint64 oldestTimeMs(const QString& symbol, int64_t timeframeMs) const;
    // The newest bar by start time; false when the series is empty. Does not allocate.
    bool newestBar(const QString& symbol, int64_t timeframeMs, CandleBar& out) const;
    // The close of a live BTC series' newest candle, open or closed, while its verified stream
    // ends in that candle. Nothing otherwise: an older candle never stands in. Does not allocate.
    std::optional<double> liveClose(const QString& symbol, int64_t step) const;
    bool historyCapacityReached(const QString& symbol, int64_t timeframeMs) const;

    bool getVisibleSlice(const QString& symbol,
                         int64_t timeframeMs,
                         qint64 timeStartMs,
                         qint64 timeEndMs,
                         std::vector<CandleBar>& out) const;

    // Copies at most limit bars for API pagination. The end is exclusive.
    // Returns false when this symbol/timeframe has no local series.
    bool getBoundedSlice(const QString& symbol, int64_t timeframeMs,
                         qint64 startMs, qint64 endMs, size_t limit,
                         std::vector<CandleBar>& out, bool& hasMore,
                         qint64& nextStartMs) const;

    // Approximate heap held (client.mem probe): ring storage only, from capacities.
    // Each series allocates its full ring on first use and keeps it.
    struct MemoryApprox {
        size_t series = 0, bars = 0, ringSlots = 0, ringBytes = 0;
    };
    MemoryApprox approxMemory() const;

signals:
    void pricedTickStepChanged();
    void candlesDirty(const QString& symbol,
                      int64_t timeframeMs,
                      qint64 dirtyStartMs,
                      qint64 dirtyEndMs);

private:
    struct SeriesKey {
        QString symbol;
        int64_t timeframeMs = 0;
        bool operator==(const SeriesKey& other) const {
            return timeframeMs == other.timeframeMs && symbol == other.symbol;
        }
    };

    struct SeriesKeyHash {
        size_t operator()(const SeriesKey& key) const noexcept {
            return qHash(key.symbol) ^ (static_cast<size_t>(key.timeframeMs) << 1);
        }
    };

    struct Series {
        std::vector<CandleBar> ring;
        size_t head = 0;
        size_t count = 0;
        size_t capacity = 0;
        int64_t lastSeq = 0;
        CandleCoverage coverage;
        std::vector<StockSession> sessions; // replaceObserved only
    };

    static size_t capacityFor(int64_t timeframeMs);
    static void resetOwnership(Series& series);
    void announceSeries(const SeriesKey& key); // candlesDirty over the whole series
    static const CandleBar& getAt(const Series& series, size_t index);
    static CandleBar& getAt(Series& series, size_t index);
    static size_t lowerBound(const Series& series, qint64 timeStartMs);
    static size_t upperBound(const Series& series, qint64 timeEndMs);
    static std::vector<CandleBar> linearize(const Series& series);
    // Replaces the ring with time-sorted bars, keeping the newest `capacity`.
    static void rebuild(Series& series, std::vector<CandleBar>&& sorted);
    static void trimEvictedCoverage(Series& series);
    static void limitBarlessCoverage(Series& series);
    Series& seriesFor(const QString& symbol, int64_t timeframeMs);

    struct TickSeries;
    std::unique_ptr<TickSeries> m_ticks;
    struct VolumeSeries;
    std::unique_ptr<VolumeSeries> m_volume;
    std::unordered_map<SeriesKey, Series, SeriesKeyHash> m_series;
};
