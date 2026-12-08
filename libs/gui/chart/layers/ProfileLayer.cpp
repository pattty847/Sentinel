#include "ProfileLayer.hpp"
#include "chart/feeds/ProfileFeed.hpp"
#include "chart/shell/LayerVisibility.hpp"
#include "chart/core/ChartFrame.hpp"
#include "render/profile/ProfileNode.hpp"

namespace chart {
void ProfileLayer::bind(ProfileFeed& feed, LayerVisibility& visibility) {
    const auto apply = [this, &feed, &visibility] {
        presentation_.enabled = visibility.profilesEnabled();
        feed.setEnabled(presentation_.enabled);
    };
    QObject::connect(&visibility, &LayerVisibility::layerVisibilityChanged, &connections_, apply);
    QObject::connect(&feed, &ProfileFeed::profilesChanged, &connections_, [this, &feed, visibility = QPointer<LayerVisibility>(&visibility)] {
        mailbox_.post(feed.data());
        if (visibility && visibility->requestUpdate) visibility->requestUpdate();
    });
    apply();
    mailbox_.post(feed.data());
}
void ProfileLayer::onRootRebuilt() { gate_ = nullptr; clip_ = nullptr; node_ = nullptr; }
QSGNode* ProfileLayer::createContainer() {
    if (!captured_.enabled) return nullptr;
    gate_ = new QSGOpacityNode;
    clip_ = new QSGClipNode;
    clip_->setIsRectangular(true);
    auto* geometry = new QSGGeometry(QSGGeometry::defaultAttributes_Point2D(), 4);
    geometry->setDrawingMode(QSGGeometry::DrawTriangleStrip);
    clip_->setGeometry(geometry); clip_->setFlag(QSGNode::OwnsGeometry);
    node_ = new profile_render::ProfileNode;
    gate_->appendChildNode(clip_); clip_->appendChildNode(node_);
    return gate_;
}
void ProfileLayer::sync(const ChartFrame&) {
    captured_ = presentation_;
    mailbox_.take(current_);
}
void ProfileLayer::updateNodes(const ChartFrame& frame, LayerNodeContext&) {
    if (!gate_) return;
    const auto pane = frame.context.surfaceBounds.intersected(frame.context.itemBounds);
    gate_->setOpacity(captured_.enabled ? 1 : 0);
    if (clip_->clipRect() != pane) {
        clip_->setClipRect(pane);
        QSGGeometry::updateRectGeometry(clip_->geometry(), pane);
        clip_->markDirty(QSGNode::DirtyGeometry);
    }
    node_->update(current_, captured_, frame.context.raster, pane);
}
} // namespace chart
