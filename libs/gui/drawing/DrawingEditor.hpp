#pragma once
#include "drawing/ChartDrawing.hpp"
#include "drawing/PickerPolicy.hpp"
#include <QObject>
#include <QElapsedTimer>
#include <QTimer>
#include <QVariantMap>

class QQuickItem;
class QKeyEvent;
class IGridDataSource;
namespace chart {
class ChartViewController;
class DrawingStudyFeed;

QRect drawingPickerRect(const Drawing&,const TimeAxisMapping&,QSize,QPoint,QRect current={},const StudyResult* study=nullptr);

class DrawingEditor final : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString candleSymbol MEMBER candleSymbol_)
    Q_PROPERTY(QVariantMap state READ state NOTIFY changed)
    Q_PROPERTY(bool draftActive READ draftActive NOTIFY changed)
    Q_PROPERTY(double remaining READ remaining NOTIFY clockChanged)
    Q_PROPERTY(QRect panel READ panel NOTIFY panelChanged)
public:
    DrawingEditor(QQuickItem&,DrawingMailbox&,ChartViewController* view=nullptr);
    void bindFlowSource(IGridDataSource&);
    void completeDrag(QPoint at);
    QVariantMap state() const;
    bool draftActive() const { return box_.draft.has_value(); }
    QRect panel() const { return panel_; }
    double remaining() const { return box_.draft && !box_.editing ? countdown_.fraction() : -1.; }
    Q_INVOKABLE void invoke(const QString& command,int value=-1);
    Q_INVOKABLE void hover(bool on);
    void interrupted(bool inactive);
    void pointer(bool down);
    void sync(QPoint at,bool reset);
    void refresh();
    bool key(QKeyEvent&);
    void tick();
    void advanceTime(int elapsed);
signals:
    void draftReplaced();
    void magnetResult(const QString& message);
    void changed();
    void clockChanged();
    void panelChanged();
private:
    void snap(std::optional<int> handle);
    void position();
    void pause();
    void choose(DrawingTool);
    QQuickItem& item_;
    DrawingMailbox& box_;
    ChartViewController* view_;
    DrawingStudyFeed* feed_=nullptr;
    QString candleSymbol_;
    QTimer timer_;
    QElapsedTimer elapsed_;
    sketch::Countdown countdown_;
    uint64_t timedId_=0;
    unsigned coveredHandles_=0;
    bool checkInterior_=false;
    bool hover_=false, inactive_=false, pointer_=false;
    QPoint anchor_;
    QRect panel_;
    QSize size_;
    int favorites_=0;
};
}
