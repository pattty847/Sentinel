#pragma once
#include "chart/layers/CrosshairBadge.hpp"
#include "chart/layers/IChartLayer.hpp"
#include "drawing/ChartDrawing.hpp"
#include <memory>

struct PaneRenderSource;

namespace chart {
// Draw after ordinary axis text. Reuse the chart atlas, a retained badge per visible
// level and three retained lines per visible range. Statistics arrive in the mailbox.
class DrawingReadouts final : public IChartLayer {
public:
    DrawingReadouts(const DrawingMailbox& box,PaneRenderSource& panes) : box_(box),panes_(panes) {}
    std::string_view name() const override { return "drawingReadouts"; }
    void onRootRebuilt() override;
    QSGNode* createContainer() override;
    void updateNodes(const ChartFrame&,LayerNodeContext&) override;
    // The label of the range under the pointer, then of each visible placed range (tests).
    struct RangeText {
        CrosshairBadge line[3];
        QSizeF size[3];
        QRectF bounds;
        RangeLabelSpot::Where where{};
        uint64_t revision=0;
        QPointF a,z;
        bool shown=false;
    };
    const RangeText& preview() const { return preview_; }
    const RangeText* range(size_t index) const { return index<usedRanges_ ? ranges_[index].get() : nullptr; }
    const CrosshairBadge* level(size_t index) const {
        return index<used_ ? &prices_[index]->badge : nullptr;
    }
private:
    struct Key {
        double y,price,step;
        unsigned color;
        bool operator==(const Key&) const = default;
    };
    struct Price {
        CrosshairBadge badge;
        Key key{};
    };
    struct Layout {
        double dpr,height,left,width,plot;
        float scale;
        sentinel::PriceDisplayUnit unit;
        bool operator==(const Layout&) const = default;
    };
    void updateMarks(LayerNodeContext&,bool layoutChanged);
    void price(const Drawing&,LayerNodeContext&,bool);
    void label(RangeText&,const RangeStats&,QPointF a,QPointF z,LayerNodeContext&,bool layoutChanged);
    static void hide(RangeText&,LayerNodeContext&);
    const DrawingMailbox& box_;
    PaneRenderSource& panes_;
    Layout layout_{};
    QSGNode* root_=nullptr;
    RangeText preview_;
    std::vector<std::unique_ptr<Price>> prices_;
    std::vector<std::unique_ptr<RangeText>> ranges_;
    size_t used_=0, usedRanges_=0;
};
} // namespace chart
