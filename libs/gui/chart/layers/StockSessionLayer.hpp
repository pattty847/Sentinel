#pragma once
#include "chart/core/StockSessionBands.hpp"
#include "chart/feeds/StockSessionState.hpp"
#include "chart/layers/IChartLayer.hpp"
#include <memory>
#include <optional>

class QSGGeometryNode;
namespace chart {
// Shades announced premarket, after-hours and overnight time behind the candles or the Volume bars.
// Each surface owns one instance over the shared state. One retained mesh, rewritten only when the
// hours, their style or the drawn time axis changes; its storage follows the number of sessions.
class StockSessionLayer final : public IChartLayer {
public:
    explicit StockSessionLayer(std::shared_ptr<StockSessionState> state) : state_(std::move(state)) {}
    std::string_view name() const override { return "stockSessions"; }
    void onRootRebuilt() override;
    // Lazy: no node until there are hours to shade.
    QSGNode* createContainer() override;
    void sync(const ChartFrame&) override { state_->sync(); }
    void updateNodes(const ChartFrame& frame, LayerNodeContext&) override { render(frame); }
    void render(const ChartFrame&);
    // Observers (tests).
    const QSGGeometryNode* mesh() const { return mesh_; }
    uint64_t rebuilds() const { return rebuilds_; }
private:
    struct Key {
        uint64_t revision;
        SessionPlot plot;
        double top, bottom, drawLeft, drawWidth, dataStart, columnMs, offset, span;
        bool shown;
        bool operator==(const Key&) const = default;
    };
    void rebuild(const TimeAxisMapping&);
    std::shared_ptr<StockSessionState> state_;
    std::optional<Key> key_;
    QSGGeometryNode* mesh_ = nullptr;
    int capacity_ = 0;
    uint64_t rebuilds_ = 0;
};
} // namespace chart
