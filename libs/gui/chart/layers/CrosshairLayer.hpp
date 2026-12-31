#pragma once
// The chart crosshair (Settings > Chart > Crosshair, the header's pointer toggle): thin
// dashed guides across the price plot, one horizontal and one vertical, each one device
// pixel wide, and the price the pointer reads on the price axis. The horizontal guide is on
// the free pointer, or on the candle price a drawing or measurement takes. The vertical one stands on the drawn wick of the candle under the
// pointer and reads that candle's start; where no single candle is drawn it is on the
// pointer too. The time it reads goes to the panes below (PaneRenderSource::crosshairTime): the
// indicator panes draw the same column, the time axis its badge. A pointer over one of those
// panes shows the column here too, without a row or a price. Both readouts come from the frame's drawn camera, so a
// camera that moves under a still pointer updates them. The input router feeds the pointer
// (hover and drag moves) with the candle under it, and hides it on leave, deactivation or a
// mode switch; the layer never reads a QObject. It takes the candle only while the drawn
// camera still has the pointer inside it, so a late one is never pointed at.
// Foreground plane, after the text: above every chart label, so the price badge covers
// the axis label it lands on. The guide mesh is rebuilt only when the plot's device size
// changes; a pointer or camera move rewrites the vertices it has. Nothing allocates in
// steady state.
#include "chart/core/Crosshair.hpp"
#include "chart/core/ExecutionAxis.hpp"
#include "chart/layers/CrosshairBadge.hpp"
#include "chart/layers/IChartLayer.hpp"
#include <cstdint>
#include <optional>

class QSGGeometryNode;
class QSGOpacityNode;
struct PaneRenderSource;

namespace chart {
struct FootprintPresentation;
// How the chart draws its candles: what decides whether and where a wick is.
struct CandleLook {
    bool visible = true, line = false;
    int wickWidth = 1;
    double bodyFraction = 0.85, maxBodyPx = 71;
    bool operator==(const CandleLook&) const = default;
};
class CrosshairLayer final : public IChartLayer {
public:
    // Kept clear at the price axis' bottom for a scaled symbol's unit tag (DepthChartView's
    // priceUnitTag: 12 px bold text, 4 px padding, 4 px margin, and a 2 px gap).
    static constexpr double kUnitTagReservePx = 26;
    explicit CrosshairLayer(PaneRenderSource& panes) : panes_(panes) {}
    std::string_view name() const override { return "crosshair"; }
    void onRootRebuilt() override;
    QSGNode* createContainer() override;
    void sync(const ChartFrame&) override;
    void updateNodes(const ChartFrame&, LayerNodeContext&) override;
    // GUI thread; applied at the next sync. Off hides the guides and both badges.
    void setEnabled(bool on) { enabled_ = on; }
    bool enabled() const { return enabled_; }
    void setPointer(crosshair::Pointer pointer) { pointer_ = pointer; }
    const crosshair::Pointer& pointer() const { return pointer_; }
    // The candle under the pointer (hoveredBar); empty: the vertical guide stays free.
    void setBar(const crosshair::Bar& bar) { bar_ = bar; }
    const crosshair::Bar& bar() const { return bar_; }
    void setCandles(const CandleLook& look) { candles_ = look; }
    void setFormat(crosshair::Format format) { format_ = format; }
    const crosshair::Format& format() const { return format_; }
    // The chart zone's offsets: GUI-owned, rebuilt in place by the input router; the
    // layer reads it only in sync (the GUI thread blocked) to set the time readout.
    crosshair::ZoneTable& zone() { return zone_; }
    // Set the same way when the axis counts executions: the time readout is then the
    // candle's first execution, and hidden where there is no candle.
    ExecutionClock& executions() { return executions_; }
    const QRectF* axisReserved = nullptr; // current frame, laid out before the crosshair
    FootprintPresentation* footprint = nullptr; // the candles' own spine decision, read in sync
    // Observers (tests).
    const crosshair::Guides& drawn() const { return drawn_; }
    const CrosshairBadge& priceBadge() const { return price_; }
    const QSGGeometryNode* mesh() const { return mesh_; }
    uint64_t meshBuilds() const { return meshBuilds_; }
    uint64_t vertexWrites() const { return vertexWrites_; }
private:
    struct Plot {
        int widthDev = 0, heightDev = 0;
        double dpr = 0;
        bool operator==(const Plot&) const = default;
    };
    struct BadgeKey {
        crosshair::Guides guides;
        double tick = 0;
        crosshair::Format format;
        float scale = 0;
        double axisLeft = 0, axisWidth = 0, plotHeight = 0;
        QRectF reserved;
        bool operator==(const BadgeKey&) const = default;
    };
    void standOnCandle(const ChartFrame&);
    std::optional<int> wickColumn(const ChartFrame&) const;
    crosshair::TimeReadout timeReadout(const ChartFrame&) const;
    double badgeTick(const chart_raster::RasterCamera&) const;
    void placeGuides(const Plot& plot);
    void placePrice(const BadgeKey& key, LayerNodeContext& context);
    PaneRenderSource& panes_;
    // GUI-thread values, read only while the GUI thread is blocked in sync.
    bool enabled_ = true;
    crosshair::Pointer pointer_;
    crosshair::Bar bar_;
    CandleLook candles_;
    crosshair::Format format_;
    crosshair::ZoneTable zone_;
    ExecutionClock executions_;
    // Render-thread state.
    crosshair::Guides next_, drawn_;
    Plot plot_, nextPlot_;
    BadgeKey badge_, nextBadge_;
    QSGNode* container_ = nullptr;
    QSGOpacityNode* gate_ = nullptr;
    QSGGeometryNode* mesh_ = nullptr;
    CrosshairBadge price_;
    char text_[crosshair::kTextCap] = {};
    uint64_t meshBuilds_ = 0, vertexWrites_ = 0;
};
} // namespace chart
