#pragma once
#include <QObject>
#include <QPointF>
#include <QSizeF>
#include <QElapsedTimer>
#include <cmath>
#include <functional>
#include <utility>

class GridViewState : public QObject {
    Q_OBJECT
    
public:
    explicit GridViewState(QObject* parent = nullptr);
    
    // Camera ms: epoch ms, except on a daily stock chart that skips weekends, where they count
    // weekdays (ChartSession::weekdays). Real bounds: ChartViewController::realWindow.
    qint64 getVisibleTimeStart() const { return m_visibleTimeStart_ms; }
    qint64 getVisibleTimeEnd() const { return m_visibleTimeEnd_ms; }
    double getMinPrice() const { return m_minPrice; }
    double getMaxPrice() const { return m_maxPrice; }
    double getViewportWidth() const { return m_viewportWidth; }
    double getViewportHeight() const { return m_viewportHeight; }
    // The camera revision: advances once with every committed change of the stored
    // view (time or price bounds), together with viewportChanged. The surface size
    // has its own revision; a resize leaves the camera revision.
    uint64_t getViewportVersion() const { return m_viewportVersion; }
    uint64_t sizeRevision() const { return m_sizeRevision; }
    
    QPointF getPanVisualOffset() const { return m_panVisualOffset; }
    bool isAutoScrollEnabled() const { return m_autoScrollEnabled; }
    bool isTimeWindowValid() const { return m_timeWindowValid; }
    bool isDragging() const { return m_isDragging; }
    
    // Change viewport bounds through setViewport so viewportVersion advances;
    // direct field writes leave render rebuilds unaware of the new view.
    // Explicit placements advance even when the bounds are bit-identical. Only
    // automatic refits/follow updates preserve the placement (not viewportVersion).
    void setViewport(qint64 timeStart, qint64 timeEnd, double priceMin, double priceMax,
                     bool preservePlacement = false);
    uint64_t placementVersion() const { return m_placementVersion; }
    // Spec rules 1 and 9 (S6b, GPU heatmap): optional maximum spans (<= 0: none).
    // setViewport and every zoom handler apply them, so wheel, axis drags and the
    // Agent API clamp the same way. The price maximum bounds a zoom-out only: a span
    // grows no wider than it or the current span, and a fit is never cropped. Setting
    // them never moves the resting price; a time span over the new time limit shrinks.
    void setMaxSpans(double maxTimeSpanMs, double maxPriceSpan);
    // New limits and a new viewport as one change (one viewportVersion step): the
    // limits are not applied to the old viewport first. A timeframe switch uses it.
    void setViewportAndMaxSpans(qint64 timeStart, qint64 timeEnd, double priceMin, double priceMax,
                                double maxTimeSpanMs, double maxPriceSpan);
    double maxTimeSpanMs() const { return m_maxTimeSpanMs; }
    double maxPriceSpan() const { return m_maxPriceSpan; }
    // Price spans setViewport shrank to the zoom-out limit (tests: a zoom's chosen span is never cropped).
    uint64_t priceSpanCropsForTest() const { return m_priceSpanCrops; }
    // A zoom gesture joining price from a window already on screen (a glide's frame, wider
    // than its committed target) adopts that window: the next setViewport only reads `span`
    // as the current one, so the maximum does not crop what is drawn.
    void adoptShownPriceSpan(double span) { m_shownPriceSpan = std::isfinite(span) && span > 0 ? span : 0.0; }
    // Zoom-in floors (<= 0: none; the legacy renderer sets none). Only the zoom
    // handlers apply them: a zoom-in step stops at the minimum span, a direct
    // viewport is not widened. Setting them does not change the viewport.
    void setMinSpans(double minTimeSpanMs, double minPriceSpan);
    double minTimeSpanMs() const { return m_minTimeSpanMs; }
    double minPriceSpan() const { return m_minPriceSpan; }
    // The surface size (logical px): advances sizeRevision when it changes; the
    // camera (and its revision) stays.
    void setViewportSize(double width, double height);
    // Auto price scale (off by default,
    // the gpu renderer turns it on). While on, setViewport takes its price range from
    // the price fit for the new time range (so a time change and its refit are ONE
    // viewport change), chart drags and keyboard pans move time only, and the chart
    // wheel zooms time only. A price zoom (axis drag or wheel) turns it off first.
    // The fit returns false when it has nothing to fit (the given price is kept).
    using PriceFit = std::function<bool(qint64 timeStart, qint64 timeEnd, double& priceMin, double& priceMax)>;
    void setPriceFit(PriceFit fit) { m_priceFit = std::move(fit); }
    bool autoPriceScale() const { return m_autoPriceScale; }
    // The time window on screen: the committed one shifted by an active drag's visual
    // offset (a drag commits only at release). The auto price fit and its candle
    // checks use it, so newly revealed candles fit during the drag.
    std::pair<qint64, qint64> displayedTimeWindow() const;
    // Does not touch the viewport (the caller refits through setViewport).
    void setAutoPriceScale(bool enabled);
    // A view policy (lock to mid) owns price: chart drags move time only, as under
    // the auto price scale. Does not touch the viewport.
    void setPriceLocked(bool locked) { m_priceLocked = locked; }
    bool priceLocked() const { return m_priceLocked; }
    // Whole-pixel chart mapping (render/ChartRaster.hpp). The raster anchor is the
    // view point (fractions of the width from the left and of the height from the
    // top) that keeps its screen position when the drawn pixels per row or column
    // step: the zoom handlers set it to the cursor; the renderer sets it for its own
    // moves. It never changes the viewport.
    struct RasterAnchor {
        double fracX = 0.5, fracY = 0.5;
        bool operator==(const RasterAnchor&) const = default;
    };
    void setRasterAnchor(double fracX, double fracY);
    RasterAnchor rasterAnchor() const { return m_rasterAnchor; }
    // The committed shifts for a drag offset (logical px): what the drawn picture
    // shows, whole device pixels at the drawn pixels per row and column (the time
    // shift in whole ms). The pan commit, the displayed window and the drag's auto
    // fit use it, so a release lands exactly where the drag left the picture. False:
    // none (the continuous scale applies).
    using PanShift = std::function<bool(QPointF dragLogicalPx, qint64& timeShiftMs, double& priceShift)>;
    void setPanShift(PanShift shift) { m_panShift = std::move(shift); }
    // Lowest drag offset at the drawn scale, so excess motion at zero is consumed
    // before the next delta (reversing a drag responds immediately).
    void setPanFloor(std::function<double()> floor) { m_panFloor = std::move(floor); }
    void handlePanStart(const QPointF& position);
    void handlePanMove(const QPointF& position);
    void handlePanEnd(bool applyViewport = true);
    void clearPanVisualOffset();
    
    void panLeft();
    void panRight();
    void panUp();
    void panDown();
    
    void enableAutoScroll(bool enabled);
    
    double calculateOptimalPriceResolution() const;

signals:
    void viewportChanged();
    // Time can re-snap around a different anchor without changing the stored bounds.
    void rasterAnchorXChanged();
    void panVisualOffsetChanged();
    void autoScrollEnabledChanged();
    void autoPriceScaleChanged();
    void priceInteracted();

private:
    // Every committed camera change goes through here: the revision advances and
    // viewportChanged is emitted together, once.
    void publishCamera();
    // A drag's time shift for a window of spanMs (0 when not dragging).
    qint64 dragShiftMs(qint64 spanMs) const;

    qint64 m_visibleTimeStart_ms = 0;
    qint64 m_visibleTimeEnd_ms = 0;
    double m_minPrice = 0.0;
    double m_maxPrice = 0.0;
    bool m_timeWindowValid = false;
    
    double m_viewportWidth = 800.0;
    double m_viewportHeight = 600.0;
    
    bool m_autoScrollEnabled = true;
    bool m_autoPriceScale = false;
    bool m_priceLocked = false;
    PriceFit m_priceFit;
    PanShift m_panShift;
    std::function<double()> m_panFloor;
    RasterAnchor m_rasterAnchor{1.0, 0.5}; // follow-live (the default) anchors the view end

    
    bool m_isDragging = false;
    QPointF m_lastMousePos;
    QPointF m_initialMousePos;
    QPointF m_panVisualOffset;
    double m_panRemainderTimeMs = 0.0;
    QElapsedTimer m_interactionTimer;
    uint64_t m_viewportVersion = 1;
    uint64_t m_sizeRevision = 0;
    uint64_t m_placementVersion = 0;
    double m_maxTimeSpanMs = 0.0;
    double m_maxPriceSpan = 0.0;
    uint64_t m_priceSpanCrops = 0;
    double m_shownPriceSpan = 0.0; // adoptShownPriceSpan: read once by the next setViewport
    double m_minTimeSpanMs = 0.0;
    double m_minPriceSpan = 0.0;
};
