#pragma once

#include "chart/core/LiveVolumePolicy.hpp"
#include "datasources/LiveExecutionFeed.hpp"
#include <functional>
#include <vector>

namespace chart { class ChartViewController; }
class CandleSeriesBuffer;

// The 1 BTC side of the one live BTC binding (LiveTickChart owns the feed,
// the lease and the generation). It turns one worker publication into one
// buffer update and holds a detached view on the execution it shows.
class LiveVolumeChart {
public:
    using Feed = LiveExecutionFeed;
    using Range = Feed::IdRange;
    using Work = chart::LiveVolumeMap::Work;
    // The chart position under the pointer, when it is over the plot.
    using Pointer = std::function<std::optional<double>()>;

    explicit LiveVolumeChart(chart::ChartViewController& view) : view_(view) {}
    void setPointer(Pointer pointer) { pointer_ = std::move(pointer); }
    void reset(); // a new selection or a retired one
    // Every delta is applied exactly once, in order, whatever was painted in
    // between. False: it cannot join what is held, and the series is withdrawn.
    bool apply(CandleSeriesBuffer& buffer, const Feed::VolumeChange& change, const QString& stream);
    // What a detached view asks the worker to keep. Nothing while following.
    std::optional<Range> demand(const CandleSeriesBuffer& buffer);
    void viewMoved(); // by the user: an execution that was lost is no longer wanted
    QString notice(const Feed::Status& status, const CandleSeriesBuffer* buffer) const;
    bool anchorLost() const { return lost_.has_value(); }
    const Work& totalWork() const { return work_; } // since the selection began

private:
    struct Shown {
        double start = 0, end = 0;
    };
    Shown shown() const;
    bool detached() const;
    void restore(const chart::LiveVolumeMap& map);

    chart::ChartViewController& view_;
    Pointer pointer_;
    std::vector<chart::LiveVolumeMap::Delta> deltas_; // keeps its capacity
    std::optional<chart::live_volume::Anchor> lost_;  // it left the delivery. Asked for once
    Work work_;
    bool applying_ = false;
};
