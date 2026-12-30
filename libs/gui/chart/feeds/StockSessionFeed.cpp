#include "chart/feeds/StockSessionFeed.hpp"
#include "chart/core/ChartViewController.hpp"
#include "chart/shell/CandleBufferSource.hpp"
#include "models/ChartInstrument.hpp"

namespace chart {
void StockSessionFeed::bind(ChartViewController& view, const CandleBufferSource& candles,
                            std::function<void()> requestUpdate) {
    view_ = &view;
    candles_ = &candles;
    requestUpdate_ = std::move(requestUpdate);
    connect(&view, &ChartViewController::symbolChanged, this, &StockSessionFeed::refresh);
    connect(&view, &ChartViewController::timeframeChanged, this, &StockSessionFeed::refresh);
    refresh();
}
void StockSessionFeed::refresh() {
    if (!view_) return;
    const auto& session = view_->session();
    const auto* buffer = candles_->buffer();
    const bool stock = buffer && instrument::intradayStock(session.symbol, session.timeframeMs);
    const auto hours = stock ? buffer->sessions(session.symbol, session.timeframeMs) : std::span<const StockSession>{};
    if (state_.publish(hours, hours.empty() ? 0 : session.timeframeMs)) requestUpdate_();
}
void StockSessionFeed::candlesDirty(const QString& symbol, int64_t timeframeMs) {
    if (view_ && timeframeMs == view_->session().timeframeMs && symbol == view_->session().symbol) refresh();
}
void StockSessionFeed::setStyle(const StockSessionStyle& style) {
    if (state_.setStyle(style) && requestUpdate_) requestUpdate_();
}
} // namespace chart
