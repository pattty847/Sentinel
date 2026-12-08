#pragma once
#include "ProfileState.hpp"
#include <QSGRenderNode>
#include <rhi/qrhi.h>

namespace profile_render {
// One draw/quad per visible session. Rows are uploaded only on a new immutable
// profile or measure; pan/zoom changes only uniforms. No GUI objects are read.
class ProfileNode final : public QSGRenderNode {
public:
    ProfileNode();
    ~ProfileNode() override;
    void update(const ProfileSnapshotPtr&, const Presentation&, const chart_raster::RasterCamera&, const QRectF&);
    void prepare() override;
    void render(const RenderState*) override;
    void releaseResources() override;
    StateFlags changedStates() const override { return ViewportState | ScissorState; }
    RenderingFlags flags() const override { return BoundedRectRendering | NoExternalRendering; }
    QRectF rect() const override { return pane_; }
    const VisibleProfiles& profiles() const { return profiles_; }
private:
    struct Slot;
    void clearGpu();
    bool allocate(Slot&, size_t);
    bool pipeline(QRhiRenderTarget*);
    void error(const char*);
    VisibleProfiles profiles_;
    Presentation look_;
    QRectF pane_;
    QRhi* rhi_ = nullptr;
    std::vector<std::unique_ptr<Slot>> slots_;
    std::unique_ptr<QRhiGraphicsPipeline> pipeline_;
    QVector<quint32> format_;
    int samples_ = 0;
    bool prepared_ = false;
    const char* lastError_ = nullptr;
};
} // namespace profile_render
