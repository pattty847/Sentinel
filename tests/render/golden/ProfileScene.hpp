#pragma once
#include "../ProfileRenderFixture.hpp"
#include "chart/layers/ProfileLayer.hpp"
#include "chart/core/ChartFrame.hpp"
#include "chart/shell/ChartLookSettings.hpp"
#include "render/ChartTextRenderer.hpp"
#include "render/ITimeAxisMappingProvider.hpp"
#include <QQuickItem>

// Network-free profile publication built with the real slab/fold engine. The
// production layer consumes its mailbox and the chart's published raster camera.
class GoldenProfileItem final : public QQuickItem {
public:
    GoldenProfileItem(QQuickItem* parent, const ITimeAxisMappingProvider& mapping,
                      bool partial, profile_render::Measure measure)
        : QQuickItem(parent), mapping_(mapping) {
        setFlag(ItemHasContents, true);
        auto& p = layer_.presentation(); p.enabled = true; p.measure = measure;
        p.colors = {chart::ChartLookSettings::profileOutside(), chart::ChartLookSettings::profileValueArea(),
                    chart::ChartLookSettings::profilePoc()};
        layer_.mailbox().post(profile_scene::snapshot(partial));
    }
    void publish(ProfileSnapshotPtr snapshot) { layer_.mailbox().post(std::move(snapshot)); update(); }
protected:
    QSGNode* updatePaintNode(QSGNode* old, UpdatePaintNodeData*) override {
        const auto source = mapping_.currentFrameContext();
        chart::ChartFrame frame;
        frame.context.surfaceBounds = source.surfaceBounds;
        frame.context.presentationTimeMs = profile_scene::Start + profile_scene::Day / 2;
        frame.context.itemBounds = boundingRect();
        frame.context.raster = source.raster;
        layer_.sync(frame);
        if (!old) { layer_.onRootRebuilt(); old = layer_.createContainer(); }
        chart::LayerNodeContext context{window(), old, text_, atlas_, false};
        layer_.updateNodes(frame, context);
        return old;
    }
private:
    const ITimeAxisMappingProvider& mapping_;
    chart::ProfileLayer layer_;
    ChartTextRenderer text_;
    ChartTextAtlas atlas_;
};
