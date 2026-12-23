#pragma once
#include "chart/feeds/FeedTiming.hpp"
#include "chart/feeds/FlowBufferAccess.hpp"
#include "chart/core/FootprintLod.hpp"
#include "render/ITimeAxisMappingProvider.hpp"
#include <QTimer>
#include <array>
#include <functional>
#include <memory>
#include <mutex>

class IGridDataSource;
namespace chart {
class PublishedFrame;
class ChartViewController;
class LayerVisibility;
struct FootprintPresentation;
struct FlowCell {
    int64_t row = 0, span = 1; // [row, row + span) on the snapshot's grid; coarse native bins stay intact
    int64_t bidVol = 0, askVol = 0;
};
struct FlowColumn {
    int64_t startMs = 0, baseScale = 1;
    int64_t bidVol = 0, askVol = 0, delta = 0; // whole-bar totals, including offscreen rows
    int64_t maxRowVol = 0;
    int firstCell = 0, cellCount = 0;
    int64_t maxSideVol = 0, lowRow = 0, highRow = 0;
};
struct FlowSnapshot {
    enum class WindowState { Loading, Unavailable, Ready, Incomplete };
    static constexpr int kMaxBars = kFootprintMaxBars, kMaxCells = 131072;
    uint64_t serial = 0;
    // Bumped on a scope change (symbol), never on an ordinary publication: a layer that
    // sees a new generation forgets its text decision even when the switch coalesced.
    uint64_t scopeGeneration = 0;
    bool valid = false;
    WindowState windowState = WindowState::Loading;
    int64_t timeframeMs = 0;
    double tick = 0, fromMs = 0, toMs = 0, low = 0, high = 0, maxRowVolume = 0;
    // tick always identifies the camera. A one-pixel fallback cannot price data rows.
    bool tickSupplied = true;
    double nativePrice = 0;
    double rowPrice() const { return tickSupplied ? tick : nativePrice; }
    double midPrice(const FlowCell& cell) const { return (double(cell.row) + cell.span * .5) * rowPrice(); }
    bool matches(const chart_raster::RasterCamera& cam, int64_t tf) const {
        return valid && tick == cam.tick && tickSupplied == cam.tickSupplied && timeframeMs == tf;
    }
    double windowFromMs = 0, windowToMs = 0, windowLow = 0, windowHigh = 0;
    int barCount = 0, cellCount = 0, visibleBarCount = 0;
    int skippedBars = 0, truncatedBars = 0;
    int64_t bandRows = 1; // price rows per band in this snapshot
    std::array<FlowColumn, kMaxBars> bars{};
    std::array<FlowCell, kMaxCells> cells{};
};
// Three fixed-capacity buffers: GUI back/pending, render current. No copying on sync.
class FlowMailbox {
public:
    explicit FlowMailbox(FootprintCoverage* coverage = nullptr);
    FlowSnapshot& back() { return *back_; }
    bool post();
    bool take(std::unique_ptr<FlowSnapshot>& current);
private:
    FootprintCoverage* coverage_;
    std::mutex mutex_;
    std::unique_ptr<FlowSnapshot> back_, pending_;
    bool fresh_ = false;
};
struct FlowFeedPorts {
    std::function<MappingFrameContext()> frame;
    std::function<QString()> symbol;
    std::function<void()> update;
};
class FlowFeed final : public QObject {
public:
    static constexpr int kIntervalMs = 67;
    explicit FlowFeed(FlowMailbox& mailbox);
    void setPorts(FlowFeedPorts ports) { ports_ = std::move(ports); }
    void bind(ChartViewController&, const PublishedFrame&, LayerVisibility&, FootprintPresentation&);
    void bindSource(IGridDataSource&);
    void receive(SentinelStreamClient::FlowBatchPtr);
    void onFrameChanged();
    void publishRows();
    void setEnabled(bool);
    bool pending() const { return timer_.isActive(); }
    // Deterministic GUI-side binning; also usable by a later consumer of bar totals.
    // Rows merge into price bands sized for the stage (footprintBandRows).
    static bool bin(FlowSnapshot&, const FlowSeriesBuffer::Series&, const MappingFrameContext&, FootprintStage,
                    int64_t previousBand = 0);
    static bool bin(FlowSnapshot&, const FlowSeriesBuffer::Series&, const MappingFrameContext&);
    static FlowSnapshot::WindowState windowState(const FlowSeriesBuffer::Series&, const MappingFrameContext&);
    // flow.timing: a hash of every published column and cell field (probe only).
    static uint64_t contentSignature(const FlowSnapshot&);
private:
    struct BandHistory {
        int64_t rows = 0, timeframeMs = 0;
        double price = 0;
        bool tickSupplied = true;
    };
    static bool binRows(FlowSnapshot&, const FlowSeriesBuffer::Series&, const MappingFrameContext&,
                        FootprintStage, BandHistory);
    void selectSymbol();
    void withdraw();
    void post();
    bool visible(const MappingFrameContext&);
    void report(const FlowSnapshot&);
    void reportTiming(const FlowSnapshot&, const FlowSeriesBuffer::Series*);
    FlowMailbox& mailbox_;
    FlowFeedPorts ports_;
    std::function<void()> coverageChanged_;
    FlowBufferAccess buffer_;
    QTimer timer_;
    QMetaObject::Connection sourceConnection_;
    QString symbol_;
    uint64_t serial_ = 0, scopeGeneration_ = 0;
    bool enabled_ = false;
    FootprintStage lod_ = FootprintStage::Hidden;
    BandHistory band_;
    bool numbers_ = true, spine_ = true;
    FeedTiming timing_;
};
} // namespace chart
