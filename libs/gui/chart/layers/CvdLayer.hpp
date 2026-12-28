#pragma once
#include "chart/layers/IChartLayer.hpp"
#include "chart/layers/CvdLayerLayout.hpp"
#include "chart/layers/PaneFurniture.hpp"
#include "chart/feeds/CvdState.hpp"
#include "chart/core/Crosshair.hpp"
#include "chart/core/PaneCamera.hpp"
#include "chart/core/PaneValueAxis.hpp"
#include "render/ChartTextPrimitives.hpp"
#include <QSGGeometry>
#include <span>
class QSGOpacityNode;
class QSGGeometryNode;
namespace chart {
class CvdLayer final : public IChartLayer {
public:
    explicit CvdLayer(std::shared_ptr<CvdState> state = std::make_shared<CvdState>());
    std::string_view name() const override { return "cvd"; }
    void onRootRebuilt() override;
    QSGNode* createContainer() override;
    void sync(const ChartFrame&) override;
    void updateNodes(const ChartFrame&, LayerNodeContext&) override;
    void submitLabels(const ChartFrame&, LayerNodeContext&);
    // The pane's shared time cursor and its own value axis, set before sync. Without an axis the
    // range is always the fitted one.
    void setInteraction(const crosshair::TimeReadout& cursor, PaneValueAxis* axis) { cursor_ = cursor; axis_ = axis; }
    CvdStripStyle& style() { return style_; }
    const CvdGutterValues& gutterValues() const { return values_; }
    QRectF gutter() const { return gutter_; }
    std::span<const ChartGlyphInstance> labelGlyphs() const { return furniture_.glyphs(); }
    CvdMailbox& mailbox() { return state_->mailbox(); }
    const CvdPresentation& presentation() const { return state_->presentation(); }
    CvdPresentation& presentation() { return state_->presentation(); }
    uint64_t snapshotRevision() const { return revision_; }
    bool drawing() const { return drawing_; }
    int vertexCount() const { return vertices_; }
    const CvdSnapshot& current() const { return state_->current(); }
    std::shared_ptr<CvdState> state() const { return state_; }
    const PaneCameraSnapshot& camera() const { return camera_.snapshot(); }
    QRectF strip() const { return strip_; }
    const PaneValueMap& valueMap() const { return map_; }
    const PaneTicks& ticks() const { return ticks_; }
    int hoveredSample() const { return hovered_; } // index into current().series, -1: none there
    std::string_view readout() const { return readout_.text(); } // "last in view -81.7 BTC", "14:32 no data"
    bool lastBadgeShown() const { return furniture_.badge().isValid(); }
    QRectF badge() const { return furniture_.badge(); }
private:
    struct Key {
        double left = 0, column = 0, tf = 0, dpr = 0, start = 0, end = 0;
        QRectF strip, gutter;
        bool area = false, drawing = false;
        CvdFillAnchor fillAnchor = CvdFillAnchor::Auto;
        uint64_t axis = 0;
        bool operator==(const Key&) const = default;
    };
    void geometry(const ChartFrame&);
    void drawSeries(const ChartFrame&, QSGGeometry::ColoredPoint2D*&);
    void readCursor();
    std::shared_ptr<CvdState> state_;
    CvdPresentation captured_;
    const CvdSnapshot* current_ = nullptr;
    PaneCamera camera_;
    QSGOpacityNode* gate_ = nullptr;
    QSGGeometryNode* node_ = nullptr;
    QRectF strip_, gutter_;
    CvdStripStyle style_, capturedStyle_;
    CvdGutterValues values_;
    PaneValueAxis* axis_ = nullptr; // read and published in sync only (the GUI thread is blocked)
    crosshair::TimeReadout cursor_;
    PaneValueMap map_;
    PaneTicks ticks_;
    PaneFurniture furniture_;
    PaneReadout readout_;
    int hovered_ = -1;
    bool drawing_ = false, dirty_ = true;
    Key key_;
    uint64_t revision_ = 0;
    int vertices_ = 0;
};
} // namespace chart
