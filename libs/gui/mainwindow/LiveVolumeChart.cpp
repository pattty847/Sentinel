#include "mainwindow/LiveVolumeChart.hpp"
#include "chart/core/ChartViewController.hpp"
#include "datasources/CandleSeriesBuffer.hpp"

namespace {
namespace policy = chart::live_volume;
using Stream = LiveExecutionFeed::Stream;
using History = LiveExecutionFeed::History;
using Issue = policy::Issue;
static_assert(chart::LiveVolumeMap::maxGroups == LiveExecutionFeed::MaxVolumeGroups);
static_assert(chart::LiveVolumeMap::unit == instrument::unitsPerVolumeSlot);

bool failed(History history) {
    return history == History::Exhausted || history == History::Refused || history == History::Failed ||
           history == History::TimedOut || history == History::Invalid;
}

QString issueText(Issue issue, bool loading) {
    switch (issue) {
    case Issue::Missing: return QStringLiteral("Missing trades in view");
    case Issue::Withdrawn: return QStringLiteral("Trades out of order across the hour");
    case Issue::Closing: return QStringLiteral("Waiting to confirm the hour's last trades");
    case Issue::Unverified:
        return loading ? QStringLiteral("Loading trade history…") : QStringLiteral("Hour start not verified");
    case Issue::Loading: return QStringLiteral("Loading trade history…");
    case Issue::Unavailable: return QStringLiteral("Trade history unavailable here");
    case Issue::None: break;
    }
    return {};
}
} // namespace

void LiveVolumeChart::reset() {
    lost_.reset();
    work_ = {};
}

bool LiveVolumeChart::detached() const { return !view_.viewPtr()->isAutoScrollEnabled(); }

LiveVolumeChart::Shown LiveVolumeChart::shown() const {
    const auto drawn = view_.camera().rasterCameraNow();
    if (drawn.valid) return {drawn.drawnStartMs, drawn.drawnEndMs};
    const auto stored = view_.snapshot();
    return {double(stored.start), double(stored.end)};
}

bool LiveVolumeChart::apply(CandleSeriesBuffer& buffer, const Feed::VolumeChange& change, const QString& stream) {
    deltas_.clear();
    for (const auto& hour : change.hours)
        deltas_.push_back({hour.hour, hour.removed, hour.firstIndex, hour.fromIndex, hour.groups});
    // The execution under a detached pointer is read before the slots change.
    std::optional<policy::Anchor> held;
    const auto* map = buffer.volumeMap();
    if (map && detached()) {
        const auto view = shown();
        held = policy::anchor(*map, view.start, view.end, pointer_ ? pointer_() : std::nullopt);
    }
    chart::LiveVolumeMap::Outcome outcome;
    CandleSeriesBuffer::VolumeWindow window{change.generation, change.revision, stream, change.volume.hours,
                                            change.volume.groups, change.volume.cropped};
    applying_ = true; // the update's own placement is not a move by the user
    const bool applied = buffer.updateVolume(std::move(window), deltas_, change.reset,
                                             held ? std::optional(held->id) : std::nullopt, &outcome);
    work_.written += outcome.work.written;
    work_.dropped += outcome.work.dropped;
    work_.laid += outcome.work.laid;
    work_.moved += outcome.work.moved;
    if (applied && outcome.anchorLost && !lost_) lost_ = held;
    if (applied && lost_ && !outcome.anchorLost) restore(*buffer.volumeMap());
    applying_ = false;
    if (!applied) lost_.reset();
    return applied;
}

// The lost execution is delivered again: show it where it was, at the same zoom.
void LiveVolumeChart::restore(const chart::LiveVolumeMap& map) {
    const auto slot = map.slotOf(lost_->id);
    if (!slot) return;
    const auto anchor = *lost_;
    lost_.reset();
    auto* view = view_.viewPtr();
    if (!detached() || !view->isTimeWindowValid()) return;
    // Whole slots: the stored view and the drawn camera agree on those.
    const int64_t start = view->getVisibleTimeStart(), span = view->getVisibleTimeEnd() - start;
    const int64_t shift = (*slot - anchor.slot) * chart::LiveVolumeMap::unit;
    if (!shift) return;
    view_.zoomGlide().shiftTime(shift);
    view_.setGpuViewportSelf(start + shift, start + shift + span, view->getMinPrice(), view->getMaxPrice(), true);
}

void LiveVolumeChart::viewMoved() {
    if (!applying_) lost_.reset();
}

std::optional<LiveVolumeChart::Range> LiveVolumeChart::demand(const CandleSeriesBuffer& buffer) {
    if (!detached()) {
        lost_.reset();
        return std::nullopt;
    }
    // One narrow request around the execution that went missing. It stays
    // the demand until it returns or the user moves the view.
    if (lost_) return Range{lost_->id, lost_->id};
    const auto* map = buffer.volumeMap();
    if (!map || !map->positions()) return std::nullopt;
    const auto view = shown();
    if (const auto anchor = policy::anchor(*map, view.start, view.end, pointer_ ? pointer_() : std::nullopt))
        return policy::pin(*map, view.start, view.end, *anchor);
    // Nothing shown: before the first group the worker may hold older ones.
    const auto* oldest = map->oldest();
    if (view.end <= double(map->firstSlot() * chart::LiveVolumeMap::unit))
        return Range{oldest->firstId, oldest->firstId};
    return std::nullopt;
}

QString LiveVolumeChart::notice(const Feed::Status& status, const CandleSeriesBuffer* buffer) const {
    if (status.stream == Stream::Disconnected) return QStringLiteral("Trade feed disconnected");
    if (status.stream == Stream::Revoked) return QStringLiteral("Waiting for BTC-USD subscription");
    if (status.stream == Stream::Unavailable || status.stream == Stream::Stopped)
        return QStringLiteral("Trade feed unavailable · Reselect interval to retry");
    const auto* map = buffer ? buffer->volumeMap() : nullptr;
    const bool priced = map && map->newest();
    const bool loading = status.history == History::Loading || status.history == History::Busy ||
                         status.history == History::Building;
    if (map) {
        const auto view = shown();
        if (const auto text = issueText(policy::visible(*map, view.start, view.end, detached()), loading);
            !text.isEmpty()) return text;
    }
    // No visible break explains it: the execution the view held left the delivery.
    if (lost_) return QStringLiteral("Trade history unavailable here");
    if (status.stream == Stream::Live && priced) return {};
    if (failed(status.history)) return QStringLiteral("Trade history unavailable · Reselect interval to retry");
    if (loading) return QStringLiteral("Loading trade history…");
    if (status.stream == Stream::Live || status.extent) return QStringLiteral("Verifying live trades…");
    if (status.history == History::Partial || status.history == History::Ready)
        return QStringLiteral("No trade history available");
    return QStringLiteral("Loading trades…");
}
