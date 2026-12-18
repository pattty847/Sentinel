#pragma once
#include "chart/feeds/FlowBufferAccess.hpp"
#include <QPointer>
#include <QTimer>

namespace chart {
class ChartViewController;
struct DrawingMailbox;

// GUI-thread consumer of the chart's already composed flow. Never requests history.
class DrawingStudyFeed final : public QObject {
public:
    DrawingStudyFeed(QObject* parent,DrawingMailbox&,ChartViewController&,std::function<void()>);
    void bind(IGridDataSource&);
    void reconcile();
private:
    void invalidate();
    void poll();
    void resetScope();
    DrawingMailbox& box_;
    ChartViewController& view_;
    std::function<void()> changed_;
    FlowBufferAccess summary_, detail_;
    QPointer<IGridDataSource> source_;
    QTimer timer_;
    uint64_t generation_=0;
    bool dirty_=true;
    int64_t lastClosed_=0, lastRight_=0;
    size_t sourceSize_=0;
};
}
