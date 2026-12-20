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
                      bool partial, profile_render::Measure measure,
                      profile_render::Look look = profile_render::Look::Blocks, bool naked = false)
        : QQuickItem(parent), mapping_(mapping) {
        setFlag(ItemHasContents, true);
        auto& p = layer_.presentation(); p.enabled = true; p.measure = measure; p.look = look;
        p.buyColor = {38, 166, 154, 255}; p.sellColor = {239, 83, 80, 255};
        if (look == profile_render::Look::Tpo || naked) {
            ChartTextAtlas::BuildParams params;
            params.fontFamily = "Roboto Mono"; params.fontPx = 64; params.pxRange = 4.0f;
            params.charset = QStringLiteral(" 0123456789.+-,:/<>$%kMBABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz");
            params.resourceFont = QStringLiteral(":/fonts/RobotoMono/RobotoMono-Regular.ttf");
            atlasReady_ = atlas_.build(params);
        }
        p.colors = {chart::ChartLookSettings::profileOutside(), chart::ChartLookSettings::profileValueArea(),
                    chart::ChartLookSettings::profilePoc()};
        layer_.mailbox().post(profile_scene::snapshot(partial));
    }
    profile_render::Presentation& presentation() { return layer_.presentation(); }
    void publish(ProfileSnapshotPtr snapshot) { layer_.mailbox().post(std::move(snapshot)); update(); }
    // The next frame drops the layer's whole node tree and builds it again (as after a scene
    // graph reset), with the same data and camera.
    void recreateRoot() { recreate_ = true; update(); }
protected:
    QSGNode* updatePaintNode(QSGNode* old, UpdatePaintNodeData*) override {
        const auto source = mapping_.currentFrameContext();
        chart::ChartFrame frame;
        frame.context.presentationTimeMs = profile_scene::Start + profile_scene::Day / 2; // the fixture's captured live day
        frame.context.surfaceBounds = source.surfaceBounds;
        frame.context.itemBounds = boundingRect();
        frame.context.raster = source.raster;
        frame.context.surfaceDpr = source.surfaceDpr;
        layer_.sync(frame);
        // A plain root holds the layer's container, so a recreation swaps only the container.
        if (!old) { old = new QSGNode; container_ = nullptr; }
        if (recreate_ || !container_) {
            if (container_) { old->removeChildNode(container_); delete container_; }
            layer_.onRootRebuilt();
            container_ = layer_.createContainer();
            if (container_) old->appendChildNode(container_);
            recreate_ = false;
        }
        chart::LayerNodeContext context{window(), container_, text_, atlas_, atlasReady_};
        layer_.updateNodes(frame, context);
        return old;
    }
private:
    const ITimeAxisMappingProvider& mapping_;
    chart::ProfileLayer layer_;
    ChartTextRenderer text_;
    ChartTextAtlas atlas_;
    bool atlasReady_ = false;
    bool recreate_ = false;
    QSGNode* container_ = nullptr;
public:
    bool atlasReady() const { return atlasReady_; }
    const chart::ProfileLayer& layer() const { return layer_; }
};
