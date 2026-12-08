#include "ProfileNode.hpp"
#include "SentinelLogging.hpp"
#include <QFile>
#include <rhi/qshader.h>
#include <cstring>

static void initProfileShaders() { Q_INIT_RESOURCE(profile_shaders); }
namespace profile_render {
namespace {
struct alignas(16) Params {
    float mvp[16], rect[4], mapping[4], style[4], colors[3][4];
    uint32_t dims[4];
};
static_assert(sizeof(Params) == 176);
QShader shader(const char* name) {
    QFile f(QString::fromLatin1(name));
    return f.open(QIODevice::ReadOnly) ? QShader::fromSerialized(f.readAll()) : QShader{};
}
void rectValues(float* out, const QRectF& rect) {
    out[0] = float(rect.x()); out[1] = float(rect.y()); out[2] = float(rect.width()); out[3] = float(rect.height());
}
}
struct ProfileNode::Slot {
    std::unique_ptr<QRhiBuffer> rows, params;
    std::unique_ptr<QRhiShaderResourceBindings> bindings;
    uint64_t revision = 0;
};
ProfileNode::ProfileNode() = default;
ProfileNode::~ProfileNode() { releaseResources(); }
void ProfileNode::update(const ProfileSnapshotPtr& snapshot, const Presentation& look,
                         const FrameContext& frame) {
    pane_ = frame.surfaceBounds.intersected(frame.itemBounds); look_ = look;
    profiles_.update(snapshot, look, frame);
}
void ProfileNode::clearGpu() { pipeline_.reset(); slots_.clear(); prepared_ = false; }
void ProfileNode::releaseResources() {
    if (rhi_) rhi_->removeCleanupCallback(this);
    clearGpu(); rhi_ = nullptr;
}
void ProfileNode::error(const char* message) {
    if (lastError_ != message) sLog_Error("Profile renderer: " << message);
    lastError_ = message;
}
bool ProfileNode::allocate(Slot& slot, size_t count) {
    const size_t bytes = std::max(size_t(1), count) * sizeof(Row);
    if (bytes > size_t(INT_MAX)) { error("row buffer too large"); return false; }
    if (slot.rows && slot.bindings && size_t(slot.rows->size()) >= bytes) return true;
    if (pipeline_ && pipeline_->shaderResourceBindings() == slot.bindings.get()) pipeline_.reset();
    slot.bindings.reset(); slot.rows.reset(); slot.revision = 0;
    slot.rows.reset(rhi_->newBuffer(QRhiBuffer::Static, QRhiBuffer::StorageBuffer, int(bytes)));
    if (!slot.params) slot.params.reset(rhi_->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, sizeof(Params)));
    if (!slot.rows->create() || !slot.params->create()) { error("buffer allocation failed"); return false; }
    slot.bindings.reset(rhi_->newShaderResourceBindings());
    slot.bindings->setBindings({
        QRhiShaderResourceBinding::bufferLoad(0, QRhiShaderResourceBinding::FragmentStage, slot.rows.get()),
        QRhiShaderResourceBinding::uniformBuffer(1, QRhiShaderResourceBinding::VertexStage | QRhiShaderResourceBinding::FragmentStage, slot.params.get())});
    if (!slot.bindings->create()) { slot.bindings.reset(); error("row bindings failed"); return false; }
    return true;
}
bool ProfileNode::pipeline(QRhiRenderTarget* target) {
    const auto format = target->renderPassDescriptor()->serializedFormat();
    if (pipeline_ && format_ == format && samples_ == target->sampleCount()) return true;
    initProfileShaders();
    const auto vs = shader(":/profile/profile.vert.qsb"), fs = shader(":/profile/profile.frag.qsb");
    if (!vs.isValid() || !fs.isValid()) { error("shader load failed"); return false; }
    pipeline_.reset(rhi_->newGraphicsPipeline());
    pipeline_->setShaderStages({{QRhiShaderStage::Vertex, vs}, {QRhiShaderStage::Fragment, fs}});
    pipeline_->setTopology(QRhiGraphicsPipeline::TriangleStrip);
    pipeline_->setShaderResourceBindings(slots_.front()->bindings.get());
    pipeline_->setRenderPassDescriptor(target->renderPassDescriptor());
    pipeline_->setSampleCount(target->sampleCount());
    pipeline_->setFlags(QRhiGraphicsPipeline::UsesScissor);
    QRhiGraphicsPipeline::TargetBlend blend;
    blend.enable = true;
    blend.srcColor = blend.srcAlpha = QRhiGraphicsPipeline::One;
    blend.dstColor = blend.dstAlpha = QRhiGraphicsPipeline::OneMinusSrcAlpha;
    pipeline_->setTargetBlends({blend});
    if (!pipeline_->create()) { pipeline_.reset(); error("pipeline creation failed"); return false; }
    format_ = format; samples_ = target->sampleCount();
    return true;
}
void ProfileNode::prepare() {
    prepared_ = false;
    auto* target = renderTarget(); auto* cb = commandBuffer();
    if (!target || !cb) return;
    if (rhi_ != target->rhi()) {
        releaseResources(); rhi_ = target->rhi();
        rhi_->addCleanupCallback(this, [this](QRhi*) { clearGpu(); rhi_ = nullptr; });
    }
    const auto& entries = profiles_.entries();
    if (entries.empty()) return; // retain the pipeline and buffers across an empty viewport
    while (slots_.size() < entries.size()) slots_.push_back(std::make_unique<Slot>());
    // Match cached GPU rows across a pan that adds/removes a session at either edge.
    for (size_t i = 0; i < entries.size(); ++i) {
        auto found = std::find_if(slots_.begin() + i, slots_.end(), [&](const auto& s) { return s->revision == entries[i].revision; });
        if (found != slots_.end()) std::swap(slots_[i], *found);
        if (!allocate(*slots_[i], entries[i].rows.values.size())) return;
    }
    // The pipeline keeps the layout binding pointer. Retire it before its slot.
    for (size_t i = entries.size(); i < slots_.size(); ++i)
        if (pipeline_ && pipeline_->shaderResourceBindings() == slots_[i]->bindings.get()) pipeline_.reset();
    slots_.resize(entries.size());
    auto* updates = rhi_->nextResourceUpdateBatch();
    const QMatrix4x4 mvp = *projectionMatrix() * *matrix();
    for (size_t i = 0; i < entries.size(); ++i) {
        const auto& e = entries[i]; auto& slot = *slots_[i];
        if (slot.revision != e.revision) {
            const Row empty{};
            updates->uploadStaticBuffer(slot.rows.get(), 0, int(std::max(size_t(1), e.rows.values.size()) * sizeof(Row)),
                                        e.rows.values.empty() ? &empty : e.rows.values.data());
            slot.revision = e.revision;
        }
        Params p{};
        std::memcpy(p.mvp, mvp.constData(), sizeof(p.mvp));
        const auto& projection = e.projection;
        rectValues(p.rect, projection.valid() ? projection.rect : QRectF{});
        p.mapping[0] = float(projection.column); p.mapping[1] = float(projection.columns);
        p.mapping[2] = float(projection.row); p.mapping[3] = float(projection.rows);
        p.style[0] = float(gapPixels(projection.blockPx) / std::max(projection.blockPx, 1e-9));
        p.style[1] = float(inheritedOpacity()); p.style[2] = float(projection.blockPx);
        p.style[3] = float(projection.liveEdge);
        for (size_t c = 0; c < 3; ++c) {
            const auto color = look_.colors[c]; const float a = float(color.alphaF());
            p.colors[c][0] = float(color.redF()) * a; p.colors[c][1] = float(color.greenF()) * a;
            p.colors[c][2] = float(color.blueF()) * a; p.colors[c][3] = a;
        }
        p.dims[0] = uint32_t(e.rows.values.size()); p.dims[1] = look_.measure == Measure::Volume;
        p.dims[2] = e.rows.poc;
        updates->updateDynamicBuffer(slot.params.get(), 0, sizeof(p), &p);
    }
    cb->resourceUpdate(updates);
    prepared_ = pipeline(target);
}
void ProfileNode::render(const RenderState* state) {
    if (!prepared_) return;
    auto* cb = commandBuffer(); const auto size = renderTarget()->pixelSize();
    cb->setGraphicsPipeline(pipeline_.get());
    cb->setViewport(QRhiViewport(0, 0, float(size.width()), float(size.height())));
    const auto clip = state && state->scissorEnabled() ? state->scissorRect() : QRect(QPoint{}, size);
    cb->setScissor(QRhiScissor(clip.x(), clip.y(), clip.width(), clip.height()));
    for (const auto& slot : slots_) { cb->setShaderResources(slot->bindings.get()); cb->draw(4); }
}
} // namespace profile_render
