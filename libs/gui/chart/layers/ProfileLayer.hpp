#pragma once
#include "IChartLayer.hpp"
#include "render/profile/ProfileState.hpp"
#include <QObject>
#include <QSGClipNode>
#include <QSGOpacityNode>

namespace profile_render { class ProfileNode; }
namespace chart {
class ProfileFeed;
class LayerVisibility;
class ProfileLayer final : public IChartLayer {
public:
    std::string_view name() const override { return "profiles"; }
    void bind(ProfileFeed&, LayerVisibility&);
    void onRootRebuilt() override;
    QSGNode* createContainer() override;
    void sync(const ChartFrame&) override;
    void updateNodes(const ChartFrame&, LayerNodeContext&) override;
    profile_render::Presentation& presentation() { return presentation_; }
    profile_render::Mailbox& mailbox() { return mailbox_; }
    const profile_render::ProfileNode* node() const { return node_; }
private:
    profile_render::Presentation presentation_, captured_;
    profile_render::Mailbox mailbox_;
    ProfileSnapshotPtr current_;
    QSGOpacityNode* gate_ = nullptr;
    QSGClipNode* clip_ = nullptr;
    profile_render::ProfileNode* node_ = nullptr;
    QObject connections_; // destroyed first: no callback can outlive this layer
};
} // namespace chart
