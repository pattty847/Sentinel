#pragma once
#include "chart/core/ChartViewController.hpp"
#include "chart/shell/CandleReadoutQml.hpp"
#include <QObject>
namespace chart {
class ChartInputRouter;
class ChartViewQml : public QObject {
    Q_OBJECT
    Q_PROPERTY(QObject* drawings READ drawings CONSTANT)
    Q_PROPERTY(bool autoScrollEnabled READ autoScrollEnabled WRITE enableAutoScroll NOTIFY autoScrollEnabledChanged)
    Q_PROPERTY(qint64 visibleTimeStart READ getVisibleTimeStart NOTIFY viewportChanged)
    Q_PROPERTY(qint64 visibleTimeEnd READ getVisibleTimeEnd NOTIFY viewportChanged)
    Q_PROPERTY(double minPrice READ getMinPrice NOTIFY viewportChanged)
    Q_PROPERTY(double maxPrice READ getMaxPrice NOTIFY viewportChanged)
    Q_PROPERTY(double heatmapTickSize READ heatmapTickSize NOTIFY heatmapTickSizeChanged)
    Q_PROPERTY(qint64 timeframeMs READ getCurrentTimeframe WRITE setTimeframe NOTIFY timeframeChanged)
    Q_PROPERTY(QPointF panVisualOffset READ getPanVisualOffset NOTIFY panVisualOffsetChanged)
    // The time axis counts New York weekdays (TimeAxisPolicy): a daily stock chart without weekends.
    Q_PROPERTY(bool skipsWeekends READ skipsWeekends NOTIFY timeAxisChanged)
    Q_PROPERTY(bool autoPriceScale READ autoPriceScale WRITE setAutoPriceScale NOTIFY autoPriceScaleChanged)
    // Lock to mid (price centred on the book mid; replaces the auto price scale).
    Q_PROPERTY(bool lockToMid READ lockToMid WRITE setLockToMid NOTIFY lockToMidChanged)
    Q_PROPERTY(QObject* viewState READ viewState CONSTANT)
    Q_PROPERTY(QObject* readout READ readoutObject CONSTANT)
public:
    void bind(ChartViewController& controller, IChartEnvironment& environment, ChartInputRouter& input);
    QObject* drawings() const;
    Q_INVOKABLE void arrowCursor(double x, double y, bool inside);
    // Reads the candle under a still pointer again, for the guide and the legend alike.
    Q_INVOKABLE void refreshHover();
    QObject* readoutObject() { return &readout_; }
    CandleReadoutQml& readout() { return readout_; }
    ChartViewController& controller() const { return *controller_; }
    GridViewState* getViewState() const { return controller_ ? controller_->viewPtr() : nullptr; }
    QObject* viewState() const { return getViewState(); }
    bool autoScrollEnabled() const { return getViewState() ? getViewState()->isAutoScrollEnabled() : false; }
    // Epoch ms on every axis.
    Q_INVOKABLE qint64 getVisibleTimeStart() const;
    Q_INVOKABLE qint64 getVisibleTimeEnd() const;
    Q_INVOKABLE double getMinPrice() const;
    Q_INVOKABLE double getMaxPrice() const;
    qint64 getCurrentTimeframe() const { return controller_->session().timeframeMs; }
    Q_INVOKABLE QPointF getPanVisualOffset() const;
    double heatmapTickSize() const;
    bool skipsWeekends() const { return controller_ && controller_->session().weekdays; }
    bool autoPriceScale() const { return getViewState() && getViewState()->autoPriceScale(); }
    void setAutoPriceScale(bool enabled);
    bool lockToMid() const { return controller_ && controller_->midLock().enabled(); }
    void setLockToMid(bool on) { controller_->midLock().setEnabled(on); }
    Q_INVOKABLE bool fitView(bool time, bool price);
    Q_INVOKABLE bool fitTimeToData() { return fitView(true, false); }
    Q_INVOKABLE bool fitPriceToData() { return fitView(false, true); }
    Q_INVOKABLE bool resetView();
    Q_INVOKABLE void setViewport(qint64 timeStart, qint64 timeEnd, double priceMin, double priceMax);
    Q_INVOKABLE void setTimeframe(qint64 timeframe_ms);
    // A click (mouse wheel
    // notch, keyboard, toolbar) moves to the next rung, a view with whole device pixels
    // per column and per row, by a kZoomGlideMs eased glide drawn with coverage; a
    // pinch or trackpad scroll zooms continuously and settles on the nearest rung.
    // Item coordinates (logical px); time/price select the axes.
    // The axes (QML). Unphased mouse notches are clicks (pixel deltas may be present); a
    // trackpad scroll is continuous until its ScrollEnd. Drags are continuous until the
    // release (endZoomGesture). A price zoom takes price over (auto price scale off).
    Q_INVOKABLE void zoomClicks(int clicks, double x, double y, bool time = true, bool price = true);
    Q_INVOKABLE void zoomContinuous(double factor, double x, double y, bool time = true, bool price = true);
    Q_INVOKABLE void endZoomGesture();
    Q_INVOKABLE void zoomTimeWheel(int angleDelta, int pixelDelta, int phase, double x);
    Q_INVOKABLE void zoomPriceWheel(int angleDelta, int pixelDelta, int phase, double y);
    Q_INVOKABLE void zoomTimePinch(double factor, double x);
    Q_INVOKABLE void endPinchGesture();
    Q_INVOKABLE void zoomTimeDrag(double delta, double x);
    Q_INVOKABLE void zoomPriceDrag(double delta, double y);
    Q_INVOKABLE void zoomTimeClicks(int clicks, double x);
    Q_INVOKABLE void zoomPriceClicks(int clicks, double y);
    Q_INVOKABLE void zoomIn();
    Q_INVOKABLE void zoomOut();
    Q_INVOKABLE void resetZoom();
    Q_INVOKABLE void beginPanAt(double x, double y);
    Q_INVOKABLE void updatePanAt(double x, double y);
    Q_INVOKABLE void endPanAt();
    Q_INVOKABLE void panLeft();
    Q_INVOKABLE void panRight();
    Q_INVOKABLE void panUp();
    Q_INVOKABLE void panDown();
    // The focused plot's view keys (ChartInputRouter::viewKey). True: the key was taken.
    Q_INVOKABLE bool pressViewKey(int key, int modifiers, bool autoRepeat);
    Q_INVOKABLE bool releaseViewKey(int key, bool autoRepeat);
    Q_INVOKABLE void stopKeyboardPan();
    Q_INVOKABLE void enableAutoScroll(bool enabled);
signals:
    void autoScrollEnabledChanged();
    void autoPriceScaleChanged();
    void lockToMidChanged();
    void viewportChanged();
    void timeframeChanged();
    void timeAxisChanged();
    void panVisualOffsetChanged();
    void heatmapTickSizeChanged();
private:
    double width() const { return environment_->surface().widthLogical; }
    double height() const { return environment_->surface().heightLogical; }
    ChartInputRouter* input_ = nullptr;
    CandleReadoutQml readout_;
    ChartViewController* controller_ = nullptr;
    IChartEnvironment* environment_ = nullptr;
};
} // namespace chart
