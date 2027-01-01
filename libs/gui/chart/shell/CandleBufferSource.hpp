#pragma once
#include "chart/core/ChartPorts.hpp"
#include <QPointer>

namespace chart {
class CandleBufferSource final : public ICandleSource {
public:
    bool available() const override { return !buffer_.isNull(); }
    CandleSeriesBuffer* buffer() const { return buffer_.data(); }
    void setBuffer(CandleSeriesBuffer* buffer) { buffer_ = buffer; }
    void visibleBars(const QString& symbol, int64_t tfMs, int64_t start, int64_t end,
                     std::vector<CandleBar>& out) const override {
        if (buffer_) buffer_->getVisibleSlice(symbol, tfMs, start, end, out);
    }
    bool newestBar(const QString& symbol, int64_t tfMs, CandleBar& out) const override {
        return buffer_ && buffer_->newestBar(symbol, tfMs, out);
    }
    std::optional<double> liveClose(const QString& symbol, int64_t step) const override {
        return buffer_ ? buffer_->liveClose(symbol, step) : std::nullopt;
    }
    Coverage coverageAt(const QString& symbol, int64_t tfMs, int64_t timeMs) const override {
        const auto* coverage = buffer_ ? buffer_->coverage(symbol, tfMs) : nullptr;
        if (!coverage) return Coverage::Unknown;
        if (coverage->spanContaining(timeMs)) return Coverage::History;
        return coverage->liveFromMs() > 0 && timeMs >= coverage->liveFromMs() ? Coverage::Live : Coverage::Unknown;
    }
    CandleSeriesBuffer::TickIssue tickIssue(int64_t step, int64_t position) const override {
        return buffer_ ? buffer_->tickIssue(step, position) : CandleSeriesBuffer::TickIssue::Unknown;
    }
    std::optional<uint64_t> nearestObservedId(int64_t step, CandleSeriesBuffer::IdRange range) const override {
        return buffer_ ? buffer_->nearestObservedId(step, range) : std::nullopt;
    }
    const CandleSeriesBuffer::TickWindow* tickWindow(int64_t step) const override {
        return buffer_ ? buffer_->tickWindow(step) : nullptr;
    }
    const LiveVolumeMap* volumeMap() const override { return buffer_ ? buffer_->volumeMap() : nullptr; }
    bool live(const QString& symbol, int64_t tfMs) const override {
        const auto* coverage = buffer_ ? buffer_->coverage(symbol, tfMs) : nullptr;
        return coverage && coverage->liveFromMs() > 0;
    }
    int64_t oldestTimeMs(const QString& symbol, int64_t tfMs) const override {
        return buffer_ ? buffer_->oldestTimeMs(symbol, tfMs) : 0;
    }
private:
    QPointer<CandleSeriesBuffer> buffer_;
};
} // namespace chart
