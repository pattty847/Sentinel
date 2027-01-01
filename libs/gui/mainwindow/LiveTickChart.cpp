#include "mainwindow/LiveTickChart.hpp"
#include "chart/core/ChartViewController.hpp"
#include "chart/core/LiveTickPolicy.hpp"
#include "datasources/IGridDataSource.hpp"
#include "widgets/HeaderStripModel.hpp"
#include "SentinelLogging.hpp"

#include <cmath>
#include <limits>

namespace {
namespace grid = chart::live_ticks;
using Stream = LiveExecutionFeed::Stream;
using History = LiveExecutionFeed::History;
using Issue = CandleSeriesBuffer::TickIssue;
static_assert(grid::maxBlocks == LiveExecutionFeed::MaxPinnedBlocks);

bool failed(History history) {
    return history == History::Exhausted || history == History::Refused ||
           history == History::Failed || history == History::TimedOut || history == History::Invalid;
}

QString streamName(Stream stream) {
    switch (stream) {
    case Stream::Live: return QStringLiteral("live");
    case Stream::Syncing: return QStringLiteral("syncing");
    case Stream::Disconnected: return QStringLiteral("disconnected");
    case Stream::Revoked: return QStringLiteral("revoked");
    case Stream::Stopped: return QStringLiteral("stopped");
    case Stream::Unavailable: return QStringLiteral("unavailable");
    }
    return {};
}

QString notice(const LiveExecutionFeed::Status& status, Issue issue) {
    if (status.stream == Stream::Disconnected) return QStringLiteral("Trade feed disconnected");
    if (status.stream == Stream::Revoked) return QStringLiteral("Waiting for BTC-USD subscription");
    if (status.stream == Stream::Unavailable || status.stream == Stream::Stopped)
        return QStringLiteral("Trade feed unavailable · Reselect interval to retry");
    if (issue == Issue::Conflict) return QStringLiteral("Conflicting trades excluded");
    if (issue == Issue::Missing || issue == Issue::Partial) return QStringLiteral("Missing trades in view");
    if (issue == Issue::Unavailable) return QStringLiteral("Trade history unavailable here");
    if (issue == Issue::Loading) return QStringLiteral("Loading trade history…");
    if (status.stream == Stream::Live) return {};
    if (failed(status.history)) return QStringLiteral("Trade history unavailable · Reselect interval to retry");
    if (status.extent) return QStringLiteral("Verifying live trades…");
    if (status.history == History::Partial || status.history == History::Ready)
        return QStringLiteral("No trade history available");
    return QStringLiteral("Loading trades…");
}

std::optional<grid::Range> visibleIds(chart::ChartViewController& view) {
    const auto drawn = view.camera().rasterCameraNow();
    if (drawn.valid) return grid::visible(drawn.drawnStartMs, drawn.drawnEndMs);
    const auto stored = view.snapshot();
    return grid::visible(stored.start, stored.end);
}
} // namespace

LiveTickChart::LiveTickChart(chart::ChartViewController& view, HeaderStripModel& header, Feed::Clock clock)
    : view_(view), header_(header), clock_(std::move(clock)), groups_(view) {
    demand_.setSingleShot(true);
    connect(&demand_, &QTimer::timeout, this, &LiveTickChart::updateDemand);
    connect(view.viewPtr(), &GridViewState::viewportChanged, this, &LiveTickChart::viewportChanged);
    connect(view.viewPtr(), &GridViewState::panVisualOffsetChanged, this, &LiveTickChart::viewportChanged);
    connect(view.viewPtr(), &GridViewState::autoScrollEnabledChanged, this, &LiveTickChart::viewportChanged);
    connect(&view.zoomGlide(), &chart::ZoomGlide::rasterChanged, this, [this] {
        if (active()) refreshStatus();
    });
}

int64_t LiveTickChart::step() const {
    return volume_ ? instrument::unitsPerVolumeSlot : ticks_ * instrument::unitsPerTradeId;
}

void LiveTickChart::clearSeries() {
    groups_.reset();
    if (!buffer_) return;
    buffer_->clearObservedTicks();
    buffer_->clearVolume();
}

void LiveTickChart::bind(IGridDataSource* source, CandleSeriesBuffer* buffer) {
    if (feed_ && source_ == source && buffer_ == buffer) return;
    stop();
    buffer_ = buffer;
    if (feed_ && source_ == source) return; // retain an outstanding request on this wire
    feed_.reset();
    revision_ = 0;
    source_ = source;
    feed_ = std::make_unique<Feed>(source, nullptr, clock_);
    connect(feed_.get(), &Feed::changed, this, [this, sender = feed_.get()](Feed::Publication change) {
        if (feed_.get() == sender) apply(std::move(change));
    });
    connect(feed_.get(), &Feed::volumeChanged, this, [this, sender = feed_.get()](Feed::VolumePublication change) {
        if (feed_.get() == sender) applyVolume(std::move(change));
    });
}

bool LiveTickChart::select(IGridDataSource* source, CandleSeriesBuffer* buffer, Selection next) {
    const bool volume = next.mode == Feed::Mode::Volume;
    const bool known = volume ? next == Selection::oneBtc()
                              : next == Selection::everyTicks(next.ticks) && ChartInterval::liveSize(next.ticks);
    if (!source || !buffer || !known || generation_ == std::numeric_limits<quint64>::max()) return false;
    bind(source, buffer);
    const bool retry = running_ && failed(status_.history) && status_.stream != Stream::Live;
    if (running_ && !retry && active() && selection() == next) return true;
    if (retry) {
        running_ = false;
        feed_->stop();
    }
    const auto generation = generation_ + 1;
    const bool accepted = running_ ? feed_->retune(generation, next) : feed_->confirmBtcLease(generation, next);
    if (!accepted) {
        if (retry) unavailable();
        return false;
    }
    generation_ = generation;
    ticks_ = volume ? 0 : int(next.ticks);
    volume_ = volume;
    running_ = true;
    status_ = {};
    status_.stream = Stream::Syncing;
    pin_.reset();
    if (view_.session().symbol == key()) {
        // Capture the old observed anchor before withdrawing its projection.
        const bool retune = view_.session().timeframeMs != step();
        view_.setTimeframe(step());
        clearSeries();
        // Clearing the old width notifies only its old subscribers.
        if (retune) view_.candlesDirty(key(), step(), 0, 0);
        emit received(false);
        updateDemand();
    } else {
        clearSeries(); // the other local series is retired before this one is entered
    }
    return true;
}

void LiveTickChart::enter() {
    view_.livePlacement().enterLiveSeries(step());
    header_.setWaiting(false);
    updateDemand();
}

void LiveTickChart::reconfirm(IGridDataSource* source, CandleSeriesBuffer* buffer) {
    if (!active() || running_) return;
    if (status_.stream == Stream::Disconnected || status_.stream == Stream::Revoked)
        select(source, buffer, selection());
}

void LiveTickChart::revoke() {
    if (running_) feed_->revokeLease();
}

void LiveTickChart::stop() {
    if (!active()) return;
    ticks_ = 0;
    volume_ = false;
    running_ = false; // stop() can publish synchronously
    demand_.stop();
    pin_.reset();
    feed_->stop();
    clearSeries();
    header_.setEquityStatus({});
}

void LiveTickChart::unavailable() {
    running_ = false;
    feed_->stop();
    clearSeries();
    emit received(false);
    status_ = {};
    status_.stream = Stream::Unavailable;
    refreshStatus();
}

void LiveTickChart::apply(Feed::Publication change) {
    if (!change || !running_ || volume_ || change->generation != generation_ ||
        change->ticks != uint32_t(ticks_) || change->revision <= revision_) return;
    revision_ = change->revision;
    if (!buffer_) {
        view_.candlesDirty(instrument::liveBtc, step(), 0, 0);
        return unavailable();
    }
    status_ = change->status;
    running_ = status_.stream == Stream::Live || status_.stream == Stream::Syncing;
    if (!running_) {
        demand_.stop();
        pin_.reset();
        buffer_->clearObservedTicks();
        emit received(false);
    } else {
        CandleSeriesBuffer::TickWindow window{status_.extent, status_.loadingBefore, status_.loadingAfter,
            status_.unknownBefore, generation_, revision_, streamName(status_.stream)};
        if (!buffer_->updateObservedTicks(ticks_, std::move(window), change->changed,
                                         change->evicted, change->reset)) return unavailable();
        CandleSeriesBuffer::CandleBar bar;
        if (!buffer_->newestBar(instrument::liveBtc, step(), bar)) emit received(false);
        else if (!change->changed.empty()) emit received(true);
    }
    refreshStatus();
}

// One 1 BTC publication: sender, selection, generation, revision and quantity
// must all be the current ones. A fresh selection may start above revision one.
void LiveTickChart::applyVolume(Feed::VolumePublication change) {
    if (!change || !running_ || !volume_ || change->generation != generation_ ||
        change->satoshis != Feed::OneBtc || change->revision <= revision_) return;
    revision_ = change->revision;
    if (!buffer_) {
        view_.candlesDirty(key(), step(), 0, 0);
        return unavailable();
    }
    status_ = change->status;
    running_ = status_.stream == Stream::Live || status_.stream == Stream::Syncing;
    if (!running_) {
        demand_.stop();
        pin_.reset();
        clearSeries();
        emit received(false);
        return refreshStatus();
    }
    const bool wasLost = groups_.anchorLost();
    if (!groups_.apply(*buffer_, *change, streamName(status_.stream))) {
        // It cannot join what is shown. Withdraw the series: reselecting starts again.
        sLog_Warning("live 1 BTC update refused: generation=" << change->generation << " revision=" << change->revision
                     << " hours=" << change->hours.size() << " reset=" << change->reset);
        return unavailable();
    }
    if (!buffer_->volumeMap()->newest()) emit received(false);
    else if (!change->hours.empty()) emit received(true);
    // Ask once for an execution that left the delivery under a detached view.
    if (groups_.anchorLost() != wasLost) return updateDemand();
    refreshStatus();
}

void LiveTickChart::viewportChanged() {
    if (volume_) groups_.viewMoved();
    if (running_ && !demand_.isActive()) demand_.start(0);
}

void LiveTickChart::updateDemand() {
    if (!running_ || !buffer_) return;
    demand_.stop();
    if (volume_) pin_ = groups_.demand(*buffer_);
    else if (view_.viewPtr()->isAutoScrollEnabled()) pin_.reset();
    else if (const auto range = visibleIds(view_)) {
        const auto observed = buffer_->nearestObservedId(step(), *range);
        const auto middle = range->first + (range->last - range->first) / 2;
        pin_ = grid::pin(*range, observed.value_or(middle));
    }
    if (!feed_->setViewport(generation_, pin_)) return unavailable();
    refreshStatus();
}

void LiveTickChart::refreshStatus() {
    if (volume_) return header_.setEquityStatus(groups_.notice(status_, buffer_));
    Issue issue = Issue::None;
    if (buffer_ && status_.extent) {
        if (const auto range = visibleIds(view_)) {
            issue = buffer_->visibleTickIssue(step(), range->first * grid::unit, (range->last + 1) * grid::unit);
            if (issue == Issue::None && !view_.viewPtr()->isAutoScrollEnabled() &&
                range->last / ticks_ < status_.extent->first / ticks_)
                issue = status_.loadingBefore ? Issue::Loading : Issue::Unavailable;
        }
    }
    header_.setEquityStatus(notice(status_, issue));
}
