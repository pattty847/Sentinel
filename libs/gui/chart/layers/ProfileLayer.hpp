#pragma once
#include "IChartLayer.hpp"
#include "render/profile/ProfileState.hpp"
#include "render/profile/ProfileTpoScene.hpp"
#include "render/TpoOverlayRenderer.hpp"
#include <QObject>
#include <QSGClipNode>
#include <QSGOpacityNode>
#include <QTimer>

namespace profile_render { class ProfileNode; class ProfileLevelNode; }
namespace chart {
class ProfileFeed;
class LayerVisibility;
class HeatmapLayer;
// Engine profiles in the TPO look (the shared TpoOverlayRenderer fed through its scene
// input) with a volume histogram per session; GPU blocks when periods are too narrow
// for squares, or when the Blocks look is chosen.
class ProfileLayer final : public IChartLayer {
public:
    // `text`: the layer whose chart settings carry the text rule for the letters.
    explicit ProfileLayer(const HeatmapLayer* text = nullptr) : text_(text) {}
    std::string_view name() const override { return "profiles"; }
    void bind(ProfileFeed&, LayerVisibility&);
    void onRootRebuilt() override;
    QSGNode* createContainer() override;
    void sync(const ChartFrame&) override;
    void updateNodes(const ChartFrame&, LayerNodeContext&) override;
    profile_render::Presentation& presentation() { return presentation_; }
    profile_render::Mailbox& mailbox() { return mailbox_; }
    const profile_render::ProfileNode* node() const { return node_; }
    const profile_render::ProfileLevelNode* levels() const { return levels_; }
    const TpoOverlayRenderer& tpo() const { return tpo_; }
    bool squares() const { return squares_; }
    bool liveBoundaryArmed() const { return liveBoundary_.isActive(); }
    // Arms a single-shot redraw at the live session's end (see ProfileLayer.cpp).
    void armLiveBoundary(const ProfileSnapshotPtr&);
private:
    void applyStyle();
    const HeatmapLayer* text_ = nullptr;
    profile_render::Presentation presentation_, captured_;
    profile_render::Mailbox mailbox_;
    ProfileSnapshotPtr current_;
    QSGOpacityNode* gate_ = nullptr;
    QSGClipNode* clip_ = nullptr;
    profile_render::ProfileNode* node_ = nullptr;
    profile_render::ProfileLevelNode* levels_ = nullptr; // naked levels, above both looks
    TpoOverlayRenderer tpo_;
    profile_render::TpoScene scene_;
    TpoOverlayRenderer::Style style_;
    bool styled_ = false, squares_ = false;
    QTimer liveBoundary_;
    QObject connections_; // destroyed first: no callback can outlive this layer
};
} // namespace chart
