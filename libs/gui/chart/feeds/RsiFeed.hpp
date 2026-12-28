#pragma once
// GUI thread. Feed closed bars from CandleSeriesBuffer into RsiSeries.
// Call sync() from candlesDirty for the selected symbol and timeframe, and select() on a
// symbol, timeframe or period change. The viewport is deliberately not an input.
#include "chart/core/RsiSeries.hpp"
#include "datasources/CandleSeriesBuffer.hpp"
#include <limits>

namespace chart {

class RsiFeed {
public:
    enum class Gaps {
        Coverage, // crypto: only a gap CandleCoverage proves is bridged
        Observed  // vendor equity snapshots: closed sessions are normal, bridge every gap
    };

    void select(const CandleSeriesBuffer& buffer, const QString& symbol, int64_t tfMs, int period, Gaps gaps) {
        symbol_ = symbol;
        tfMs_ = tfMs;
        gaps_ = gaps;
        series_ = RsiSeries(period);
        rebuild(buffer);
    }

    void sync(const CandleSeriesBuffer& buffer, qint64 dirtyStartMs) {
        const RsiBar* last = series_.last();
        if (!last || dirtyStartMs < last->startMs || !appendFrom(buffer, *last)) return rebuild(buffer);
        series_.trimBefore(buffer.oldestTimeMs(symbol_, tfMs_));
    }

    const RsiSeries& series() const { return series_; }
    int rebuilds() const { return rebuilds_; }

private:
    static constexpr qint64 kEnd = std::numeric_limits<qint64>::max();

    void rebuild(const CandleSeriesBuffer& buffer) {
        ++rebuilds_;
        read(buffer, 0, 0);
        series_.rebuild(input_);
    }

    bool appendFrom(const CandleSeriesBuffer& buffer, const RsiBar last) {
        read(buffer, last.startMs, last.endMs);
        // The bar already taken is compared by close only: its own gap was judged on rebuild.
        if (input_.empty() || input_.front().startMs != last.startMs) return false;
        input_.front().gapBeforeKnown = last.gapBeforeKnown;
        for (const auto& bar : input_)
            if (series_.append(bar) == RsiSeries::Append::NeedsRebuild) return false;
        return true;
    }

    void read(const CandleSeriesBuffer& buffer, qint64 fromMs, qint64 previousEndMs) {
        input_.clear();
        buffer.getVisibleSlice(symbol_, tfMs_, fromMs, kEnd, slice_);
        const CandleCoverage* coverage = buffer.coverage(symbol_, tfMs_);
        for (const auto& bar : slice_) {
            const bool known = gaps_ == Gaps::Observed ||
                (previousEndMs > 0 && coverage && coverage->coversRange(previousEndMs, bar.timeStartMs));
            // Live crypto bars carry quiet buckets at zero volume; REST pages omit them.
            // Treating both as "no close" gives one value whichever path delivered them.
            const bool quiet = gaps_ == Gaps::Coverage && !(bar.volume > 0);
            input_.push_back({bar.timeStartMs, bar.timeEndMs, bar.close, bar.isClosed, quiet, known});
            previousEndMs = bar.timeEndMs;
        }
    }

    QString symbol_;
    int64_t tfMs_ = 0;
    Gaps gaps_ = Gaps::Coverage;
    RsiSeries series_;
    std::vector<CandleSeriesBuffer::CandleBar> slice_;
    std::vector<RsiBar> input_;
    int rebuilds_ = 0;
};

} // namespace chart
