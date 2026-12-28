#pragma once
// Wilder RSI over closed candles. No Qt, no I/O, no clock, single-threaded.
//
// Value. The first `period` close-to-close changes seed the average gain and loss with
// their plain mean; each later change x updates avg = (avg * (period - 1) + x) / period.
// RSI = 100 * gain / (gain + loss). The first value is on close number period + 1.
//
// Flat convention: when both averages are 0 (no price change since the seed) RSI is 50:
// neither side has any strength. Only-gains is 100 and only-losses is 0.
//
// Unknown data never gets a value. A run ends, and the next one warms up from nothing,
// at a time gap the caller cannot vouch for, a bar that never closed, or a close that is
// not finite. So a line drawn through neighbouring points that both have a value never
// crosses a break: every run starts with at least `period` points without one.
//
// The input is the whole retained series, never the viewport: panning only slices points().
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <vector>

namespace chart {

struct RsiBar {
    int64_t startMs = 0;
    int64_t endMs = 0; // exclusive
    double close = 0.0;
    bool closed = false;
    // Known to hold no trade (a carried bar): keeps the run alive, is no close of its own.
    bool quiet = false;
    // The caller vouches that no bar is missing between the previous bar and this one.
    bool gapBeforeKnown = false;
    bool operator==(const RsiBar&) const = default;
};

struct RsiPoint {
    int64_t startMs = 0;
    int64_t endMs = 0;
    // Closes in this run up to and including this one. The seed's remaining weight is
    // (1 - 1/period)^(closes - period - 1): small counts still move when history grows.
    uint32_t closes = 0;
    std::optional<double> value; // empty while warming up
};

class RsiSeries {
public:
    static constexpr int kDefaultPeriod = 14;
    static constexpr int kMinPeriod = 2;
    static constexpr int kMaxPeriod = 500;
    static constexpr bool validPeriod(int period) { return period >= kMinPeriod && period <= kMaxPeriod; }

    enum class Append {
        Added,       // a new closed bar was taken
        Ignored,     // forming, not finite, or an exact repeat: no value changed
        NeedsRebuild // changes a bar already taken: nothing changed here, call rebuild()
    };

    explicit RsiSeries(int period = kDefaultPeriod) : period_(period) {
        if (!validPeriod(period)) throw std::invalid_argument("RSI period out of range");
    }

    int period() const { return period_; }
    const std::vector<RsiPoint>& points() const { return points_; }
    // The newest closed bar taken, quiet ones included; nullptr when there is none.
    const RsiBar* last() const { return last_ ? &*last_ : nullptr; }

    void clear() {
        points_.clear();
        unresolved_.clear();
        last_.reset();
        startRun();
    }

    // Replaces everything. Bars must have strictly rising starts; otherwise the series is
    // left empty and the result is false.
    bool rebuild(std::span<const RsiBar> bars) {
        clear();
        for (size_t i = 1; i < bars.size(); ++i)
            if (bars[i].startMs <= bars[i - 1].startMs) return false;
        points_.reserve(bars.size());
        for (const auto& bar : bars) append(bar);
        return true;
    }

    Append append(const RsiBar& bar) {
        if (last_ && bar.startMs < last_->startMs) return Append::NeedsRebuild;
        if (last_ && bar.startMs == last_->startMs)
            return !bar.closed || bar == *last_ ? Append::Ignored : Append::NeedsRebuild;
        if (!bar.closed || !std::isfinite(bar.close)) {
            markUnresolved(bar.startMs);
            return Append::Ignored;
        }
        if (!continuesRun(bar)) startRun();
        std::erase_if(unresolved_, [&](int64_t start) { return start <= bar.startMs; });
        last_ = bar;
        if (!bar.quiet) points_.push_back({bar.startMs, bar.endMs, closes_ + 1, advance(bar.close)});
        return Append::Added;
    }

    // Drops points of evicted bars. Later values keep the state those bars left.
    void trimBefore(int64_t startMs) {
        points_.erase(points_.begin(), lowerBound(startMs));
    }

    // Points whose bars start in [startMs, endMs). A line needs one more on each side.
    std::span<const RsiPoint> slice(int64_t startMs, int64_t endMs) const {
        if (endMs <= startMs) return {};
        return {lowerBound(startMs), lowerBound(endMs)};
    }

private:
    std::vector<RsiPoint>::const_iterator lowerBound(int64_t startMs) const {
        return std::lower_bound(points_.begin(), points_.end(), startMs,
                                [](const RsiPoint& p, int64_t ms) { return p.startMs < ms; });
    }

    // Seen but without a usable close. A later close for the same start resolves it.
    void markUnresolved(int64_t startMs) {
        if (std::find(unresolved_.begin(), unresolved_.end(), startMs) == unresolved_.end())
            unresolved_.push_back(startMs);
    }

    bool continuesRun(const RsiBar& bar) const {
        if (!last_ || bar.startMs < last_->endMs) return false;
        if (std::any_of(unresolved_.begin(), unresolved_.end(),
                        [&](int64_t start) { return start < bar.startMs; })) return false;
        return bar.startMs == last_->endMs || bar.gapBeforeKnown;
    }

    void startRun() {
        closes_ = 0;
        gain_ = loss_ = previousClose_ = 0.0;
    }

    std::optional<double> advance(double close) {
        const double change = close - previousClose_;
        previousClose_ = close;
        if (++closes_ == 1) return std::nullopt;
        const double up = std::max(change, 0.0), down = std::max(-change, 0.0);
        const uint32_t changes = closes_ - 1, period = static_cast<uint32_t>(period_);
        if (changes <= period) { // sums until the seed is complete
            gain_ += up;
            loss_ += down;
            if (changes < period) return std::nullopt;
            gain_ /= period_;
            loss_ /= period_;
        } else {
            gain_ = (gain_ * (period_ - 1) + up) / period_;
            loss_ = (loss_ * (period_ - 1) + down) / period_;
        }
        const double total = gain_ + loss_;
        return total > 0.0 ? 100.0 * gain_ / total : 50.0;
    }

    int period_;
    uint32_t closes_ = 0;
    double gain_ = 0.0, loss_ = 0.0, previousClose_ = 0.0;
    std::optional<RsiBar> last_;
    std::vector<int64_t> unresolved_; // starts after last_
    std::vector<RsiPoint> points_;
};

} // namespace chart
