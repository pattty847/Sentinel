#pragma once
#include "chart/feeds/VolumeState.hpp"
#include "chart/layers/IChartLayer.hpp"
#include <memory>

class QSGGeometryNode;
namespace chart {
// Render-owned geometry. The hosting item supplies the synchronized camera
// and the vertical surface on which the band ends.
class VolumeBarLayer final : public IChartLayer {
public:
    explicit VolumeBarLayer(std::shared_ptr<VolumeState> state) : state_(std::move(state)) {}
    std::string_view name() const override { return "volumeBars"; }
    void onRootRebuilt() override;
    QSGNode* createContainer() override;
    void updateNodes(const ChartFrame& frame, LayerNodeContext&) override { render(frame); }
    bool render(const ChartFrame&, bool fullHeight = false);
private:
    struct Key {
        uint64_t revision;
        VolumeStyle style;
        QRectF surface, drawRect;
        double dpr, dataStart, offset, span;
        bool snap, drawable;
        bool operator==(const Key&) const = default;
    };
    std::shared_ptr<VolumeState> state_;
    Key key_{};
    QSGGeometryNode* node_ = nullptr;
    int capacity_ = 0;
    bool dirty_ = true;
};
} // namespace chart
