#include "chart/feeds/RsiPaneFeed.hpp"
#include "chart/core/ChartViewController.hpp"
#include "chart/shell/CandleBufferSource.hpp"
#include "chart/shell/LayerVisibility.hpp"
#include <limits>

namespace chart {
void RsiPaneFeed::bind(ChartViewController& view, LayerVisibility& visibility, const CandleBufferSource& candles) {
    read_ = [&view, &visibility, &candles]() -> Selection {
        if (!visibility.rsiStripPx() || !candles.available()) return {};
        return {candles.buffer(), view.session().symbol, view.session().timeframeMs};
    };
    update_ = [&visibility] { if (visibility.requestUpdate) visibility.requestUpdate(); };
    connect(&visibility, &LayerVisibility::layerVisibilityChanged, this, &RsiPaneFeed::refresh);
    connect(&view, &ChartViewController::symbolChanged, this, &RsiPaneFeed::refresh);
    connect(&view, &ChartViewController::timeframeChanged, this, &RsiPaneFeed::refresh);
    refresh();
}
void RsiPaneFeed::refresh() {
    if (!read_) return;
    auto next = read_();
    if (next == selected_) return;
    selected_ = std::move(next);
    // The pane is for crypto: only a gap the buffer's coverage proves empty is bridged.
    const CandleSeriesBuffer none;
    feed_.select(selected_.buffer ? *selected_.buffer : none, selected_.symbol, selected_.timeframeMs,
                 RsiSeries::kDefaultPeriod, RsiFeed::Gaps::Coverage);
    publish();
}
void RsiPaneFeed::candlesDirty(const QString& symbol, int64_t timeframeMs, qint64 dirtyStartMs) {
    if (!selected_.buffer || timeframeMs != selected_.timeframeMs || symbol != selected_.symbol) return;
    const auto before = content();
    feed_.sync(*selected_.buffer, dirtyStartMs);
    if (!(content() == before)) publish(); // a forming update changes nothing here
}
RsiPaneFeed::Content RsiPaneFeed::content() const {
    const auto& points = feed_.series().points();
    if (points.empty()) return {}; // however often an empty series was read again
    return {feed_.rebuilds(), points.size(), points.front().startMs, points.back().startMs};
}
void RsiPaneFeed::publish() {
    auto samples = std::make_shared<std::vector<RsiSample>>();
    samples->reserve(feed_.series().points().size());
    for (const auto& point : feed_.series().points())
        samples->push_back({point.startMs, point.value.value_or(std::numeric_limits<double>::quiet_NaN())});
    state_.publish({std::move(samples), selected_.timeframeMs});
    ++published_;
    if (update_) update_();
}
} // namespace chart
