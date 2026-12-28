#pragma once
#include "chart/feeds/FlowBufferAccess.hpp"
#include "drawing/ChartDrawing.hpp"
#include <QPointer>
#include <QTimer>

namespace chart {
class ChartViewController;

// GUI-thread consumer. A chart's VWAPs share one bounded summary range;
// footprint rows and the CVD reset remain owned by their original feeds.
class DrawingStudyFeed final : public QObject {
public:
    DrawingStudyFeed(QObject* parent,DrawingMailbox&,ChartViewController&,std::function<void()>);
    ~DrawingStudyFeed() override;
    void bind(IGridDataSource&);
    void reconcile();
private:
    void invalidate();
    void poll();
    void resetScope();
    void releaseWindow();
    const FlowSeriesBuffer::Series* summary(const QString&,int64_t,VwapWindow);
    DrawingMailbox& box_;
    ChartViewController& view_;
    std::function<void()> changed_;
    FlowBufferAccess detail_;
    QString demandSymbol_;
    int64_t demandTf_=0;
    QPointer<IGridDataSource> source_;
    QTimer timer_;
    uint64_t generation_=0;
    bool dirty_=true;
    int64_t lastClosed_=0;
    VwapWindow lastWindow_;
    size_t sourceSize_=0;
};
}
