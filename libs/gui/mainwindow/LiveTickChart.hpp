#pragma once

#include "datasources/LiveExecutionFeed.hpp"
#include <QPointer>
#include <QTimer>

namespace chart { class ChartViewController; }
class CandleSeriesBuffer;
class HeaderStripModel;

// GUI-thread binding of one held BTC lease to one chart. The feed outlives
// interval changes and local exits, including an unanswered TRD1 request.
class LiveTickChart final : public QObject {
    Q_OBJECT
public:
    LiveTickChart(chart::ChartViewController& view, HeaderStripModel& header,
                  LiveExecutionFeed::Clock clock = {});
    int ticks() const { return ticks_; }
    // Only called for a confirmed, still-held main lease.
    bool select(IGridDataSource* source, CandleSeriesBuffer* buffer, int ticks);
    void reconfirm(IGridDataSource* source, CandleSeriesBuffer* buffer);
    void revoke();
    void enter();
    void stop();
    void viewportChanged();

signals:
    void received(bool priced);

private:
    friend struct MainWindowSymbolLifecyclePeer;
    using Feed = LiveExecutionFeed;
    using Range = Feed::IdRange;
    void bind(IGridDataSource* source, CandleSeriesBuffer* buffer);
    void apply(Feed::Publication change);
    void updateDemand();
    void refreshStatus();
    void unavailable();
    int64_t step() const;

    chart::ChartViewController& view_;
    HeaderStripModel& header_;
    Feed::Clock clock_;
    QPointer<IGridDataSource> source_;
    QPointer<CandleSeriesBuffer> buffer_;
    std::unique_ptr<Feed> feed_;
    QTimer demand_;
    Feed::Status status_;
    std::optional<Range> pin_;
    quint64 generation_ = 0, revision_ = 0;
    int ticks_ = 0;
    bool running_ = false;
};
