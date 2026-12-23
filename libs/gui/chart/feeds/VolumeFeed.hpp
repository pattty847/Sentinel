#pragma once
#include "chart/feeds/VolumeState.hpp"
#include "datasources/CandleSeriesBuffer.hpp"

namespace chart {
// GUI only. Selection changes withdraw immediately. Ordinary candle updates
// coalesce until polish, when the chart's drawn camera is known.
class VolumeFeed {
public:
    explicit VolumeFeed(VolumeState& state) : state_(state) {}
    void withdraw();
    bool markDirty(const CandleSeriesBuffer&, const QString& symbol, qint64 start, qint64 end);
    void publish(const CandleSeriesBuffer*, const QString& symbol, qint64 timeframeMs,
                 const TimeAxisMapping&);
private:
    VolumeSnapshot& begin(VolumeWindow);
    VolumeState& state_;
    VolumeWindow selected_;
    qint64 sliceStart_ = 0;
    bool dirty_ = true;
    std::vector<CandleSeriesBuffer::CandleBar> slice_;
};
} // namespace chart
