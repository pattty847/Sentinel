#pragma once

#include "chart/core/ChartCamera.hpp"
#include "chart/core/ChartFrame.hpp"
#include "chart/core/ViewCommands.hpp"
#include "chart/core/LivePlacement.hpp"
#include "chart/core/KeyboardPan.hpp"
#include "chart/core/MidLock.hpp"
#include "chart/core/PriceCameraLimits.hpp"
#include "chart/core/PriceFitter.hpp"
#include "chart/core/PriceCarryPolicy.hpp"
#include "chart/core/TimeAxisPolicy.hpp"
#include "chart/core/TimeframeSwitch.hpp"
#include "chart/core/ChartSession.hpp"
#include "chart/core/ExecutionAxis.hpp"
#include "chart/core/ZoomGlide.hpp"
#include "chart/core/ZoomController.hpp"
#include "render/GridViewState.hpp"

#include <QObject>
#include <QString>
#include <cstdint>
#include <functional>
#include <memory>

namespace chart {

struct ViewSnapshot {
    qint64 start = 0, end = 0, timeframeMs = 0; // the bounds are epoch ms on every axis
    double low = 0, high = 0, width = 0, height = 0;
    uint64_t viewportVersion = 0;
    bool timeWindowValid = false, followLive = false, autoScale = false, lockMid = false;
    qint64 axisSpanMs = 0; // the span on the axis: end - start without the weekends it skips
};

class ChartViewController : public QObject {
    Q_OBJECT
public:
    ChartViewController(IChartEnvironment& environment, IHeatmapViewSink& sink,
                        ITickOracle& ticks, PublishedFrame& published, QObject* parent = nullptr);

    ViewSnapshot snapshot() const;
    QString applyViewportRequest(const ViewportRequest& request) { return commands_.applyViewportRequest(request); }

    GridViewState* viewPtr() const { return view_.get(); }
    ChartSession& session() { return session_; }
    const ChartSession& session() const { return session_; }
    PlacementFlags& flags() { return livePlacement_.flags(); }
    const PlacementFlags& flags() const { return livePlacement_.flags(); }
    InitialViewSettings& initialViewSettings() { return livePlacement_.initialViewSettings(); }
    const InitialViewSettings& initialViewSettings() const { return livePlacement_.initialViewSettings(); }

    ZoomGlideState& glide() { return glide_; }
    const ZoomGlideState& glide() const { return glide_; }
    ChartCamera& camera() { return camera_; }
    const ChartCamera& camera() const { return camera_; }

    LivePlacement& livePlacement() { return livePlacement_; }

    PriceCarryPolicy& priceCarry() { return priceCarry_; }
    TimeframeSwitch& timeframeSwitch() { return timeframeSwitch_; }
    void setTimeframe(int64_t next);
    TimeAxisPolicy& timeAxis() { return timeAxis_; }
    const TimeAxisPolicy& timeAxis() const { return timeAxis_; }
    // The epoch bounds of a stored or displayed window (GridViewState's camera ms).
    std::pair<qint64, qint64> realWindow(std::pair<qint64, qint64> window) const {
        return chart::realWindow(session_.weekdays, window.first, window.second);
    }
    // Before the shell selects another symbol: nothing of the old one's camera may carry over in
    // units the next one does not count in.
    void leaveSymbol();
    // After the shell switched the session, the heatmap layer and the overlays to a new
    // symbol: the placement and the layer's view follow, and symbolChanged tells the feeds.
    void symbolSwitched();

    PriceFitter& priceFitter() { return priceFitter_; }
    // The candle buffer the chart draws (null: none): the fit and the price line read it.
    void setCandleSource(const ICandleSource* source) {
        priceFitter_.setCandleSource(source);
        timeAxis_.refresh();
        emit livePlacement_.lineMayMove();
    }
    // The live price line: the close of the forming candle the chart draws (the candle
    // source's newest bar of the shown symbol and timeframe, when it is live: seq > 0),
    // else the newest trade. Read, never copied: a reconnect, a removed or replaced buffer
    // or a selection reset is seen at the next read. When candle updates pause while
    // trades continue, the line stays on the drawn close (one value with the candle).
    // A live tick or 1 BTC series has only its own newest verified close
    // (ICandleSource::liveClose): 0 without one, never a clock trade, a book or an older candle.
    double linePrice() const;
    // A candle buffer change: the time axis it can be shown on, the price line, then the auto price fit.
    void candlesDirty(const QString& symbol, int64_t timeframeMs, qint64 dirtyStart, qint64 dirtyEnd) {
        timeAxis_.candlesDirty(symbol, timeframeMs);
        livePlacement_.candlesDirty(symbol, timeframeMs);
        priceFitter_.candlesDirty(symbol, timeframeMs, dirtyStart, dirtyEnd);
        emit candlesChanged(symbol, timeframeMs);
    }
    // The exchange times of the candles that touch [start, end) when the axis counts
    // executions; an inactive clock on a time axis.
    void captureExecutionClock(int64_t start, int64_t end, ExecutionClock& out) {
        ExecutionAxis::capture(session_, priceFitter_.candleSource(), start, end, clockBars_, out);
    }

    ViewCommands& commands() { return commands_; }

    ZoomController& zoom() { return zoom_; }

    ZoomGlide& zoomGlide() { return zoomGlide_; }
    MidLock& midLock() { return midLock_; }
    const MidLock& midLock() const { return midLock_; }
    KeyboardPan& keyboardPan() { return keyboardPan_; }
    // One frame of the view policies (a held pan key, a zoom glide, the lock's spring) and
    // whether another frame is needed (the shell's polish loop).
    void advanceFrame(qint64 now) { keyboardPan_.advance(now); zoomGlide_.advanceZoomGlide(now); midLock_.advance(now); }
    bool framePending() const {
        return glide_.time.active || glide_.price.active || midLock_.moving() || keyboardPan_.moving();
    }

    FrameInputs frameInputs(const QRectF& bounds, double dpr, int64_t activeTimeframeMs,
                            const std::function<int64_t()>& clock, FrameContext::OverlayActivationSet overlays) const;

    // Installs the zoom limits and gives the heatmap the reference price they use
    // (IHeatmapViewSink::setReferencePrice).
    void applyGpuLimits();
    // The price zoom limits now (PriceCameraLimits): the data's finest preset and the price.
    PriceSpanLimits priceLimits();
    // The reference price now (PriceCameraLimits referencePrice; 0 = unknown).
    double referencePriceNow();
    void syncGpuView();
    void setGpuViewportSelf(qint64 start, qint64 end, double priceMin, double priceMax,
                            bool preservePlacement = false);
    double gpuLivePrice() const;

signals:
    void liveRenderTick();
    void timeframeChanged(int64_t next);
    void symbolChanged();
    // After the stored view moved to another time axis (TimeAxisPolicy).
    void timeAxisChanged();
    // After the placement and the price fit followed a candle change.
    void candlesChanged(const QString& symbol, int64_t timeframeMs);

private:
    IChartEnvironment& environment_;
    IHeatmapViewSink& sink_;
    std::unique_ptr<GridViewState> view_;
    ChartSession session_;
    ZoomGlideState glide_;
    ChartCamera camera_;
    ZoomGlide zoomGlide_;
    ZoomController zoom_;
    PriceFitter priceFitter_;
    LivePlacement livePlacement_;
    PriceCarryPolicy priceCarry_;
    TimeframeSwitch timeframeSwitch_;
    ViewCommands commands_;
    MidLock midLock_;
    KeyboardPan keyboardPan_;
    TimeAxisPolicy timeAxis_;
    std::vector<CandleBar> clockBars_; // reused by captureExecutionClock
};

} // namespace chart
