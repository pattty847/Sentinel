#pragma once
#include "chart/layers/IChartLayer.hpp"
#include "drawing/ChartDrawing.hpp"
class QSGGeometryNode;
namespace chart {
struct FootprintPresentation;
class DrawingLayer final : public IChartLayer {
public:
    DrawingMailbox mailbox;
    FootprintPresentation* footprint = nullptr; // the candles' own spine decision, read in sync
    std::string_view name() const override { return "drawings"; }
    void onRootRebuilt() override { mesh_ = nullptr; capacity_ = 0; }
    QSGNode* createContainer() override;
    void updateNodes(const ChartFrame&, LayerNodeContext&) override;
private:
    void syncView(const ChartFrame&, bool cameraMoved);
    QSGGeometryNode* mesh_ = nullptr;
    int capacity_ = 0;
    uint64_t revision_ = 0;
    QRectF visible_;
};
}
