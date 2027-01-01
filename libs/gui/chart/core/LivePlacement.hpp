#pragma once
#include "chart/core/ChartPorts.hpp"
#include <QObject>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace chart {
class ChartViewController;

struct PlacementFlags {
    void markPriceKnown() { priceKnown = true; reseedPrice = false; }
    bool priceKnown = false;
    bool reseedPrice = false;
    bool pristine = false;
    bool selfViewport = false;
    bool limitsDeferred = false;
};
struct InitialViewSettings {
    int columnPx = 8;
    int pricePct = 5;
};

class ILivePlacementTimer {
public:
    virtual ~ILivePlacementTimer() = default;
    virtual void setInterval(int ms) = 0;
    virtual bool isActive() const = 0;
    virtual void start() = 0;
    virtual void stop() = 0;
};

class LivePlacement : public QObject {
    Q_OBJECT
public:
    // A timeframe switch preserves this padding while its placement is still current.
    struct FollowPadding {
        int64_t padMs = 0, startMs = 0, endMs = 0, tfMs = 0;
        uint64_t placement = 0;
    };
    static constexpr int64_t kMaxTradeLeadMs = 5000;
    using TimerFactory = std::function<std::unique_ptr<ILivePlacementTimer>(std::function<void()>)>;
    LivePlacement(ChartViewController& controller, IChartEnvironment& environment);
    PlacementFlags& flags() { return flags_; }
    const PlacementFlags& flags() const { return flags_; }
    InitialViewSettings& initialViewSettings() { return initialViewSettings_; }
    const InitialViewSettings& initialViewSettings() const { return initialViewSettings_; }
    std::optional<FollowPadding>& followPadding() { return followPadding_; }
    void setApplyPriceCarry(std::function<bool(double)> apply) { applyPriceCarry_ = std::move(apply); }
    void setTimingForTest(std::function<qint64()> clock, TimerFactory timerFactory);
    void stopBootstrap();
    void followGpuLive();
    void followGpuLiveTo(int64_t openEnd);
    void seedGpuViewport(double bestBid, double bestAsk);
    void returnGpuToLive();
    // A pair opened from a candles-only chart: that chart's window (calendar bars, execution
    // positions) places nothing on the pair's axis, and the pair's own live edge may not be
    // known yet. The clock places it, as it does a first seed; span and follow-live stay.
    void placeAtClock();
    // A local live series (trade ID grid or 1 BTC slots) has no clock or book
    // seed. Only its first agreeing observation may establish a price. The
    // clock view is saved once, on the way in from a clock chart: a change
    // between two local series keeps the original.
    void enterLiveSeries(int64_t step);
    // Restores the saved clock view. True when that view was a valid detached
    // one: a window the user chose, which the clock must not replace.
    bool leaveLiveSeries();
    // Back on a pair's clock chart after a local series. The same product with
    // a detached clock view keeps exactly that window. A followed view, a view
    // that was never valid and any other product are placed at the clock.
    void returnFromLiveSeries(bool sameProduct);
    void bootstrapGpuTimeView();
    qint64 gpuInitialSpanMs(double widthPx) const;
    void enableAutoScroll(bool enabled);
    void setLiveBookTop(double bestBid, double bestAsk);
    static bool matchesUtf8Product(QStringView symbol, std::string_view product);
    void onTrade(const std::string& product, double price, int64_t timeMs);
    void candlesDirty(const QString& symbol, int64_t timeframeMs);
    void resize(double width);
    // A symbol switch ends an untouched seed: the new symbol inherits a placed view, so
    // a resize keeps its window and a timeframe switch keeps its columns.
    void symbolSwitched();
    static int64_t liveEndCeil(int64_t x, int64_t tf);
signals:
    void priceSourceChanged();
    void liveRenderTick();
    void autoScrollEnabledChanged();
    void updateRequested();
    // The price line's source may have changed (an accepted trade, a change of the shown
    // stream's candles, the candle source set, cleared or replaced, a symbol or timeframe
    // switch): the shell asks the price-line layer whether its DRAWN price differs.
    void lineMayMove();
private:
    void seedPrice(double bestBid, double bestAsk);
    void observedTicksChanged(const ICandleSource* source);
    void observedVolumeChanged(const ICandleSource* source); // LiveVolumePlacement.cpp
    void unpriced();
    struct ClockView {
        int64_t start, end;
        double low, high;
        bool follow, autoScale, lock;
    };
    std::optional<ClockView> clockView_;
    // The 1 BTC series has been placed on real slots since it was entered. An
    // empty series later does not clear it: unpriced is not unpositioned.
    bool volumePlaced_ = false;
    int64_t initialLiveEndMs() const;
    int64_t clockViewEndMs(int64_t span) const;
    bool acceptTradeTime(int64_t timeMs);
    bool tradeTimeAllowed(int64_t timeMs) const;
    void followTrade(int64_t previousTradeMs);
    void placeAtLive(bool automatic);
    bool awaitingTimeframe() const;
    bool keepsFollowPadding(int64_t start, int64_t end, int64_t tf) const;
    bool shouldSeed(double bestBid, double bestAsk) const;
    static constexpr double kAutoScrollPaddingFrac = 0.08;
    static constexpr double kSeedBandTick = 1.0;
    static constexpr int kSeedBandRows = 2048;
    ChartViewController& controller_;
    IChartEnvironment& environment_;
    PlacementFlags flags_;
    InitialViewSettings initialViewSettings_;
    std::optional<FollowPadding> followPadding_;
    std::unique_ptr<ILivePlacementTimer> bootstrapTimer_;
    std::function<qint64()> clock_;
    TimerFactory timerFactory_;
    std::function<bool(double)> applyPriceCarry_ = [](double) { return false; };
};
} // namespace chart
