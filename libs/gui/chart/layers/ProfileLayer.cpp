#include "ProfileLayer.hpp"
#include "chart/feeds/ProfileFeed.hpp"
#include "chart/shell/LayerVisibility.hpp"
#include "chart/core/ChartFrame.hpp"
#include "chart/layers/HeatmapLayer.hpp"
#include "render/CandlePixelGeometry.hpp"
#include "render/profile/ProfileLevelNode.hpp"
#include "render/profile/ProfileNode.hpp"
#include "SentinelLogging.hpp"
#include <QDateTime>
#include <climits>

namespace chart {
namespace {
// Room left at the pane's right edge for the squares' POC/VAH/VAL tags (TpoOverlayRenderer).
constexpr double kSquaresTagInsetPx = 44.0;
}
void ProfileLayer::bind(ProfileFeed& feed, LayerVisibility& visibility) {
    const auto apply = [this, &feed, &visibility] {
        presentation_.enabled = visibility.profilesEnabled();
        feed.setEnabled(presentation_.enabled);
        armLiveBoundary(feed.data());
    };
    QObject::connect(&visibility, &LayerVisibility::layerVisibilityChanged, &connections_, apply);
    QObject::connect(&feed, &ProfileFeed::profilesChanged, &connections_, [this, &feed, visibility = QPointer<LayerVisibility>(&visibility)] {
        mailbox_.post(feed.data());
        armLiveBoundary(feed.data());
        if (visibility && visibility->requestUpdate) visibility->requestUpdate();
    });
    liveBoundary_.setSingleShot(true);
    QObject::connect(&liveBoundary_, &QTimer::timeout, &connections_, [this, &feed, visibility = QPointer<LayerVisibility>(&visibility)] {
        feed.recompose(); // the finished session becomes eligible for naked levels
        armLiveBoundary(feed.data());
        if (visibility && visibility->requestUpdate) visibility->requestUpdate();
    });
    apply();
    mailbox_.post(feed.data());
}
void ProfileLayer::armLiveBoundary(const ProfileSnapshotPtr& snapshot) {
    // GUI thread. An idle chart must still redraw when the wall clock leaves the live session,
    // so the live mark moves to the new day (or clears) at midnight without new data or input,
    // and the worker composes again so the finished session gets its naked levels.
    liveBoundary_.stop();
    if (!presentation_.enabled || !snapshot) return;
    const int64_t now = presentation_.clock ? presentation_.clock() : QDateTime::currentMSecsSinceEpoch();
    for (const auto& r : snapshot->profiles) {
        if (!r.profile) continue;
        const auto& spec = r.profile->data().spec;
        if (spec.t0 <= now && now < spec.t1) {
            liveBoundary_.start(int(std::min<int64_t>(spec.t1 - now, INT_MAX)));
            return;
        }
    }
}
void ProfileLayer::onRootRebuilt() { gate_ = nullptr; clip_ = nullptr; node_ = nullptr; levels_ = nullptr; tpo_.onRootRebuilt(); }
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
void ProfileLayer::updateNodes(const ChartFrame& frame, LayerNodeContext& context) {
    if (!gate_) return;
    const auto pane = frame.context.surfaceBounds.intersected(frame.context.itemBounds);
    gate_->setOpacity(captured_.enabled ? 1 : 0);
    if (clip_->clipRect() != pane) {
        clip_->setClipRect(pane);
        QSGGeometry::updateRectGeometry(clip_->geometry(), pane);
        clip_->markDirty(QSGNode::DirtyGeometry);
    }
    const auto& camera = frame.context.raster;
    const double periodPx = camera.valid && camera.dpr > 0 ? camera.pxPerMs() / camera.dpr * double(captured_.periodMs) : 0.0;
    const double threshold = squares_ ? profile_render::kSquaresLeavePx : profile_render::kSquaresEnterPx;
    squares_ = captured_.enabled && captured_.look == profile_render::Look::Tpo && periodPx >= threshold;
    sLog_Probe("profile.layer", "periodPx=" << periodPx << " squares=" << squares_ << " dpr=" << camera.dpr
               << " periodMs=" << captured_.periodMs);
    node_->update(squares_ ? ProfileSnapshotPtr{} : current_, captured_, frame.context);
    if (squares_ && scene_.update(current_, camera.drawnStartMs, camera.drawnEndMs, captured_.measure, captured_.periodMs))
        tpo_.setScene(scene_.scene());
    applyStyle();
    tpo_.setTextRule(text_ ? text_->textRule() : ChartTextRule{});
    tpo_.setPaneBounds(pane); // titles and level labels stay whole inside the visible pane
    const auto snap = candle_pixels::axisSnap(camera);
    tpo_.render(context.window, clip_, squares_, context.atlas, context.atlasReady, camera,
                frame.context.surfaceDpr, snap.x, snap.y, frame.context.surfaceBounds);
    // Appended after the squares' subtree (created on their first render), so lines draw on top.
    if (!levels_) { levels_ = new profile_render::ProfileLevelNode; clip_->appendChildNode(levels_); }
    levels_->update(current_, captured_, {&camera, frame.context.surfaceBounds, pane, squares_ ? kSquaresTagInsetPx : 0.0},
                    context.window, context.atlas, context.atlasReady);
}
void ProfileLayer::applyStyle() {
    TpoOverlayRenderer::Style style;
    style.look = captured_.tpoLook;
    style.tpoShare = profile_render::kTpoShare;
    style.buyColor = captured_.buyColor;
    style.sellColor = captured_.sellColor;
    if (styled_ && style.look == style_.look && style.buyColor == style_.buyColor && style.sellColor == style_.sellColor) return;
    style_ = style; styled_ = true;
    tpo_.setStyle(style);
}
} // namespace chart
