#pragma once
#include "chart/core/CvdSeries.hpp"
#include "chart/core/FlowFooter.hpp"
#include "chart/core/FlowFooterCells.hpp"
#include "chart/feeds/FeedTiming.hpp"
#include "chart/feeds/FlowBufferAccess.hpp"
#include "models/SessionCalendar.hpp"
#include "render/ITimeAxisMappingProvider.hpp"
#include <QTimer>
#include <memory>
#include <mutex>
namespace chart {
class ChartViewController;
class PublishedFrame;
class LayerVisibility;
class ProfileLookSettings;
// Edge uses the plot band only for one-sign visible data; crossing zero fills to zero.
enum class CvdFillAnchor { Auto, Zero, Edge, None };
struct CvdPresentation {
    int stripPx = 0;
    bool flowFooter = false;
    FooterMode footerMode = FooterMode::Adaptive;
    CvdReset reset = CvdReset::Day;
    bool area = false;
    CvdFillAnchor fillAnchor = CvdFillAnchor::Auto;
    // GUI mailbox publication, read only during render sync (GUI is blocked).
    int64_t dataTimeframeMs = 0;
    CvdReset dataReset = CvdReset::Day;
    bool hasData = false;
    std::array<char, 80> label{}; // CvdSnapshot::label of that publication, for the pane's hover
    bool matches(int64_t timeframeMs) const {
        return hasData && dataReset == reset &&
            dataTimeframeMs == std::max<int64_t>(1000, timeframeMs);
    }
    bool operator==(const CvdPresentation&) const = default;
    bool drawable(int64_t timeframeMs) const { return stripPx > 0 && matches(timeframeMs); }

};
struct CvdSnapshot {
    CvdSeries series;
    std::array<FlowFooterTotals, CvdSeries::kCapacity> totals{};
    int64_t timeframeMs = 0;
    CvdReset reset = CvdReset::Day;
    std::array<char, 80> label{};
    // The base asset the footer's values are in ("BTC" for BTC-USD): up to 20 characters,
    // the symbol rule's limit per side (AgentApiCodec, MainWindowGpu).
    std::array<char, 21> unit{};
};
class CvdMailbox {
public:
    explicit CvdMailbox(CvdPresentation* presentation = nullptr);
    CvdSnapshot& back() { return *back_; }
    void post();
    bool take(std::unique_ptr<CvdSnapshot>&);
private:
    CvdPresentation* presentation_ = nullptr;
    std::mutex mutex_;
    std::unique_ptr<CvdSnapshot> back_, pending_;
    bool fresh_ = false;
};
struct CvdFeedPorts {
    std::function<MappingFrameContext()> frame;
    std::function<QString()> symbol;
    std::function<SessionCalendar::Unit()> sessionUnit;
    std::function<void()> update;
};
class CvdFeed final : public QObject {
public:
    CvdFeed(CvdMailbox&, CvdPresentation&);
    void bind(ChartViewController&, const PublishedFrame&, LayerVisibility&, ProfileLookSettings&);
    void bindSource(IGridDataSource&);
    void setPorts(CvdFeedPorts ports) { ports_ = std::move(ports); }
    void onFrameChanged();
    void receive(SentinelStreamClient::FlowBatchPtr);
    void publish();
    int64_t historyAnchor(int64_t start, int64_t timeframe) const;
    static void build(CvdSnapshot&, const FlowSeriesBuffer::Series&, const MappingFrameContext&, CvdReset,
                      SessionCalendar::Unit session,
                      const SessionCalendar::Cities& cities = SessionCalendar::Cities::standard());
    // flow.timing: a hash of every published point and footer field (probe only).
    static uint64_t contentSignature(const CvdSnapshot&);
private:
    void selectSymbol();
    SessionCalendar::Unit sessionUnit() const;
    void reportTiming(const FlowSeriesBuffer::Series*, const MappingFrameContext&);
    CvdMailbox& mailbox_;
    CvdPresentation& presentation_;
    CvdFeedPorts ports_;
    FlowBufferAccess buffer_;
    QTimer timer_;
    QMetaObject::Connection sourceConnection_;
    QString symbol_;
    std::array<char, 21> unit_{};
    FeedTiming timing_;
};
} // namespace chart
