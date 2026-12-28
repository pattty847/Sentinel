#pragma once
// RSI as an indicator pane: a line on a fixed 0 to 100 automatic scale with its 30 and 70 levels.
// The values come from RsiSeries through RsiState. Rows, badge, cursor sample and text are
// PaneFurniture's. Render thread.
#include "chart/core/PaneValueAxis.hpp"
#include "chart/feeds/RsiState.hpp"
#include "chart/layers/IChartLayer.hpp"
#include "chart/layers/PaneFurniture.hpp"
#include <QSGGeometry>
class QSGGeometryNode;
namespace chart {
class RsiLayer final : public IChartLayer {
public:
    static constexpr double kLow = 30, kHigh = 70;
    explicit RsiLayer(std::shared_ptr<RsiState> state = std::make_shared<RsiState>()) : state_(std::move(state)) {}
    std::string_view name() const override { return "rsi"; }
    void onRootRebuilt() override;
    QSGNode* createContainer() override;
    void sync(const ChartFrame&) override;
    void updateNodes(const ChartFrame&, LayerNodeContext&) override;
    void submitLabels(const ChartFrame&, LayerNodeContext&);
    void setInteraction(const crosshair::TimeReadout& cursor, PaneValueAxis* axis) { cursor_ = cursor; axis_ = axis; }

    bool drawing() const { return drawing_; }
    const RsiSnapshot& current() const { return state_->current(); }
    int hoveredSample() const { return hovered_; } // index into current().samples, -1: no value there
    std::string_view readout() const { return readout_.text(); } // "14:32 54.2", "14:32 no data", "14:32 warming up"
    std::optional<double> last() const { return last_; }
    const PaneValueMap& valueMap() const { return map_; }
    const PaneTicks& ticks() const { return ticks_; }
    QRectF strip() const { return strip_; }
    QRectF gutter() const { return gutter_; }
    QRectF badge() const { return furniture_.badge(); }
    std::span<const ChartGlyphInstance> labelGlyphs() const { return furniture_.glyphs(); }
    int vertexCount() const { return vertices_; }
    int geometryBuilds() const { return builds_; }
private:
    struct Key {
        double left = 0, column = 0, tf = 0, dpr = 0, start = 0, end = 0;
        QRectF strip, gutter;
        uint64_t data = 0, axis = 0;
        bool drawing = false;
        bool operator==(const Key&) const = default;
    };
    void geometry(const ChartFrame&);
    void drawSeries(const ChartFrame&, QSGGeometry::ColoredPoint2D*&, std::span<const RsiSample> shown);
    void readCursor();
    std::shared_ptr<RsiState> state_;
    PaneValueAxis* axis_ = nullptr; // read and published in sync only (the GUI thread is blocked)
    crosshair::TimeReadout cursor_;
    QSGNode* root_ = nullptr;
    QSGGeometryNode* node_ = nullptr;
    PaneFurniture furniture_;
    PaneReadout readout_;
    QRectF strip_, gutter_;
    PaneValueMap map_;
    PaneTicks ticks_;
    std::optional<double> last_;
    int hovered_ = -1, vertices_ = 0, capacity_ = 0, builds_ = 0;
    bool drawing_ = false, built_ = false;
    Key key_;
};
} // namespace chart
