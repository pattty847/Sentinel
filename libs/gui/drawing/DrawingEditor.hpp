#pragma once
#include "chart/core/ChartPorts.hpp"
#include "chart/core/Crosshair.hpp"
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
    Q_PROPERTY(QString candleSymbol READ candleSymbol WRITE setCandleSymbol NOTIFY rangeInputsChanged)
    // The instrument price increment for range tick counts. 0 means unknown.
    Q_PROPERTY(double instrumentTick READ instrumentTick WRITE setInstrumentTick NOTIFY rangeInputsChanged)
    Q_PROPERTY(QVariantMap tools READ tools NOTIFY toolsChanged)
    Q_PROPERTY(QVariantMap state READ state NOTIFY changed)
    Q_PROPERTY(bool draftActive READ draftActive NOTIFY changed)
    Q_PROPERTY(double remaining READ remaining NOTIFY clockChanged)
    Q_PROPERTY(QRect panel READ panel NOTIFY panelChanged)
public:
    DrawingEditor(QQuickItem&,DrawingMailbox&,ChartViewController* view=nullptr);
    void bindFlowSource(IGridDataSource&);
    // The symbol whose separate Candle or Hollow bars are on screen; empty without any.
    const QString& candleSymbol() const { return candleSymbol_; }
    void setCandleSymbol(const QString& symbol);
    // The pointer magnet (CandleMagnet.cpp). The router reports raw positions, item px, and keeps
    // its click, pan and hold thresholds on them. aim() chooses and shows the target. guide() also
    // stands the crosshair on it while something is placed or edited: a plain hover stays free.
    void aim(QPointF at,sketch::Intent::State press);
    void guide(crosshair::Pointer& pointer,sketch::Intent::State press);
    void clearAim();
    void press(QPointF at);
    void beginRuler(QPointF at);
    void moveRuler(QPointF at,QPointF press);
    void placeRuler(QPointF at,QPointF press,bool allowed);
    void placeLevel(QPointF at,bool allowed);
    void dragTo(QPointF at);
    void completeDrag(QPoint at);
    double instrumentTick() const { return box_.instrumentTick; }
    void setInstrumentTick(double tick);
    // GUI thread. One query of the chart candle source per range, within a shared bar budget.
    RangeStats rangeStats(QPointF start,QPointF end);
    void measureRanges();
    QVariantMap tools() const;
    bool levelArmed() const { return armed_; }
    void disarm();
    // The plot lost the keyboard: an armed level goes, except to the magnet's strength menu, which
    // gives it back.
    void focusLost() { if (!strengthMenu_) disarm(); }
    Q_INVOKABLE void strengthMenu(bool open);
    QVariantMap state() const;
    // Queried only on a command key. A pending press already belongs to the drawing router.
    Q_INVOKABLE bool ownsInput() const {
        return pointer_ || armed_ || box_.ruler.has_value() || draftActive() || box_.dragging();
    }
    bool draftActive() const { return !box_.hidden && box_.draft.has_value(); }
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
    void changed();
    void toolsChanged(); // with every changed(), and alone when only the magnet's state moved
    void aimStale();     // a still pointer may have another target now
    void clockChanged();
    void panelChanged();
    void rangeInputsChanged();
private:
    RangeStats measure(QPointF start,QPointF end,int64_t& budget);
    std::vector<CandleBar> rangeBars_;
    QTimer rangeTimer_;
    bool toolCommand(const QString&);
    bool armed_=false, strengthMenu_=false;
    bool magnetReady() const;
    std::optional<QPointF> candlePoint(QPointF at);
    void show(std::optional<QPointF> target);
    void checkAim();
    void setMagnet(bool on,bool strong);
    std::vector<CandleBar> magnetBars_; // reused by each lookup
    std::optional<QPointF> aimed_;      // the raw position the shown target was chosen for
    bool paused_=false;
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
