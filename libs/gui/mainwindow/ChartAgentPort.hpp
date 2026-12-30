#pragma once
#include "AgentApiCodec.hpp"
#include "chart/core/ViewCommands.hpp"
#include "chart/feeds/FootprintSelection.hpp"
#include <functional>
#include <utility>
#include <vector>
namespace chart { class ChartViewController; class PublishedFrame; class FrameAck; }

class IGridDataSource;
namespace heatmap { class HeatmapSettingsModel; }
namespace chart { class ProfileFeed; class CvdFeed; class FlowFeed; class LayerVisibility; class ChartTpoQml; }
class ChartAgentPort {
public:
    ChartAgentPort() = default;
    ChartAgentPort(chart::ChartViewController& view, const chart::PublishedFrame& published,
                   chart::FrameAck& ack, std::function<void()> update,
                   chart::FlowFeed* flow = nullptr, chart::LayerVisibility* layers = nullptr, chart::CvdFeed* cvd = nullptr,
                   chart::ChartTpoQml* tpo = nullptr, chart::ProfileFeed* profiles = nullptr)
        : view_(&view), published_(&published), ack_(&ack), update_(std::move(update)), flow_(flow), layers_(layers), cvd_(cvd),
          profiles_(profiles), tpo_(tpo) {}
    void bindFlowSource(IGridDataSource&) const;
    std::pair<int64_t, int64_t> flowViewWindow() const;
    int64_t cvdHistoryAnchor(int64_t start, int64_t timeframe) const;
    QJsonObject profileSnapshot() const;
    void applyProfileLook(const QJsonObject&) const;
    QJsonObject profileLook() const;
    QJsonObject footprintSettings() const;
    void bindFootprintRows(heatmap::HeatmapSettingsModel*) const;
    chart::FootprintSelection footprintRows() const;
    std::vector<chart::FootprintStep> manualFootprintSteps() const;
    QString selectFootprintStep(heatmap::HeatmapSettingsModel&, const chart::FootprintSelection& shown,
                                chart::FootprintStep step) const;
    QString applyFootprintPatch(heatmap::HeatmapSettingsModel&, QJsonObject patch,
                                const chart::FootprintSelection* shown = nullptr) const;
    static QJsonObject footprintPatch(const QJsonObject&);
    void applyFootprintSettings(const QJsonObject&) const;
    // TPO look fields of a layers patch (tpoTheme, tpoPreset) and their state.
    static bool isTpoLookKey(const QString& key);
    void applyTpoLook(const QJsonObject& patch) const;
    QJsonObject tpoLook() const;
    AgentApi::ViewportSnapshot snapshot(AgentApi::Metadata meta = {}) const;
    std::optional<AgentApi::CandleSnapshot> liveCandles(const AgentApi::ValidationResult& query,
                                                        AgentApi::Metadata meta) const;
    AgentApi::ControlApply applyViewport(const AgentApi::ControlBody& body) const;
    QString applyViewportRequest(const chart::ViewportRequest& request) const;
    std::pair<quint64, quint64> rendered() const;
    void setControlRevision(quint64 revision, quint64 selectionEpoch) const;
private:
    chart::ChartViewController* view_ = nullptr;
    const chart::PublishedFrame* published_ = nullptr;
    chart::FrameAck* ack_ = nullptr;
    std::function<void()> update_;
    chart::FlowFeed* flow_ = nullptr;
    chart::LayerVisibility* layers_ = nullptr;
    chart::CvdFeed* cvd_ = nullptr;
    chart::ProfileFeed* profiles_ = nullptr;
    chart::ChartTpoQml* tpo_ = nullptr;
};
