#pragma once

#include "datasources/LiveExecutionFeed.hpp"
#include "mainwindow/LiveVolumeChart.hpp"
#include <QPointer>
#include <QTimer>

namespace chart { class ChartViewController; }
class CandleSeriesBuffer;
class HeaderStripModel;

// GUI-thread binding of one held BTC lease to one chart. The feed outlives
// interval changes and local exits, including an unanswered TRD1 request.
// A trade ID grid and the 1 BTC groups are two selections of the same feed:
// changing between them is a retune of the one lease, never a second request.
class LiveTickChart final : public QObject {
    Q_OBJECT
public:
    using Selection = LiveExecutionFeed::Selection;
    LiveTickChart(chart::ChartViewController& view, HeaderStripModel& header,
                  LiveExecutionFeed::Clock clock = {});
    int ticks() const { return ticks_; }
    bool volume() const { return volume_; }
    bool active() const { return ticks_ || volume_; }
    // The chart identity of the selection: never a provider symbol.
    const QString& key() const { return volume_ ? instrument::liveBtcVolume : instrument::liveBtc; }
    void setPointer(LiveVolumeChart::Pointer pointer) { groups_.setPointer(std::move(pointer)); }
    // Only called for a confirmed, still-held main lease.
    bool select(IGridDataSource* source, CandleSeriesBuffer* buffer, int ticks) {
        return select(source, buffer, Selection::everyTicks(uint32_t(ticks)));
    }
    bool select(IGridDataSource* source, CandleSeriesBuffer* buffer, Selection selection);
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
    void applyVolume(Feed::VolumePublication change);
    Selection selection() const { return volume_ ? Selection::oneBtc() : Selection::everyTicks(uint32_t(ticks_)); }
    void clearSeries();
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
    bool volume_ = false;
    bool running_ = false;
    LiveVolumeChart groups_;
};
