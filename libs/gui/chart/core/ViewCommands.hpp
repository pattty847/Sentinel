#pragma once
#include "chart/core/ChartPorts.hpp"
#include <QObject>
#include <QString>

namespace chart {
class ChartViewController;
struct ViewportRequest {
    std::optional<qint64> startMs, endMs;
    std::optional<double> priceMin, priceMax;
    std::optional<bool> followLive, autoScale, lockMid;
    QString fit;
};

class ViewCommands : public QObject {
    Q_OBJECT
public:
    ViewCommands(ChartViewController& controller, IChartEnvironment& environment);
    void setAutoPriceScale(bool enabled);
    // A user price action (price axis, explicit bounds): the auto price scale and the
    // lock to mid let go of price; the window stays where it is.
    void releasePrice(const char* reason);
    bool fitView(bool time, bool price);
    // The newest candles (PriceFitter::recentCandleWindow) and their prices, one viewport change.
    // False, with the view and a zoom glide as they were, when no candle is held. Follow-live is kept.
    bool fitRecentCandles();
    QString applyViewportRequest(const ViewportRequest& request);
    bool resetView();
    // Epoch bounds, as every window from outside the chart.
    void setViewport(qint64 timeStart, qint64 timeEnd, double priceMin, double priceMax);
    void resetZoom();
    void beginPanAt(double x, double y);
    void updatePanAt(double x, double y);
    void endPanAt();
    void panLeft();
    void panRight();
    void panUp();
    void panDown();
    // Moves the picture by whole device pixels (right and down positive) and commits it as a
    // released drag does. Time lets go of follow-live and price of its policies, so the next
    // live update leaves the move in place. False when nothing moved.
    bool panDevicePixels(double dx, double dy);
    void onViewChanged(qint64 startTimeMs, qint64 endTimeMs, double minPrice, double maxPrice);
    void onViewportChanged();
    void onHeatmapSnapshot();
    void onHeatmapLive();
    void onOpenBucketMoved(); // below 1m: the live book moved to the next bucket
    void refitAfterHeatmapLive();
    void onHeatmapTick();
    void onHeatmapLimits();
    void onAutoPriceScaleChanged();
signals:
    void heatmapTickSizeChanged();
    void viewportChanged();
    void autoPriceScaleChanged();
    void updateRequested();
    void liveRenderTick();
private:
    struct FitWindow { qint64 start, end; double lo, hi; };
    bool fitUnavailable(bool time, bool price) const;
    enum class TimeFit { Keep, AllData, RecentCandles };
    bool fit(TimeFit timeFit, bool price);
    bool fitAxes(TimeFit timeFit, bool price, FitWindow& bounds);
    void anchorExplicitViewport(qint64 timeStart, qint64 timeEnd, double priceMin, double priceMax);
    struct RequestWindow {
        qint64 start0, end0, start, end;
        double lo, hi;
        bool follow;
    };
    bool hasPriceWindow(const ViewportRequest& request) const;
    bool resolveFlags(const ViewportRequest& request);
    RequestWindow resolveWindow(const ViewportRequest& request, qint64 start0, qint64 end0, bool follow);
    void commit(const RequestWindow& window);
    uint64_t livePriceFitRevision_ = 0;
    ChartViewController& controller_;
    IChartEnvironment& environment_;
};
} // namespace chart
