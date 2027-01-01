#include "chart/feeds/CvdFeed.hpp"
#include "chart/core/ChartViewController.hpp"
#include "chart/core/PublishedFrame.hpp"
#include "chart/shell/LayerVisibility.hpp"
#include "chart/shell/ProfileLookSettings.hpp"
#include "datasources/IGridDataSource.hpp"
#include "render/GridViewState.hpp"
#include "chart/core/CvdHistory.hpp"
#include "SentinelLogging.hpp"
#include "models/DisplayTime.hpp"
#include <QDateTime>
#include <algorithm>
#include <cmath>
#include <cstdio>
namespace chart {
namespace {
int64_t loadedStart(const FlowSeriesBuffer::Series& source, int64_t firstBar, int64_t boundary) {
    auto reached = firstBar;
    auto it = source.coverage.upper_bound(firstBar);
    while (it != source.coverage.begin() && reached > boundary) {
        const auto& range = (--it)->second;
        if (range.toMs < reached || (range.status != SentinelStreamClient::FlowStatus::Complete &&
                                   range.status != SentinelStreamClient::FlowStatus::Live)) break;
        reached = std::min(reached, range.fromMs);
    }
    return std::max(boundary, reached);
}
// A second without trades has no bar: history answers it as its own Complete range, never as a
// fabricated bar. Any other status, or no answer, does not prove that nothing traded.
bool provenQuiet(int64_t time, const FlowSeriesBuffer::Range& range, int64_t timeframe) {
    return range.status == SentinelStreamClient::FlowStatus::Complete &&
        range.fromMs == time && range.toMs == time + timeframe;
}
// Bars in time order. Below one minute, a proven quiet second after the first bar is a zero
// delta, so the total holds level through it; an unproven second stays a gap in the curve.
template<class Take>
void eachDelta(const FlowSeriesBuffer::Series& source, int64_t timeframe, int64_t from, double to, Take take) {
    auto quiet = timeframe < 60000 ? source.coverage.lower_bound(from) : source.coverage.end();
    bool started = false;
    const auto quietBefore = [&](double end) {
        for (; quiet != source.coverage.end() && double(quiet->first) < end; ++quiet)
            if (started && provenQuiet(quiet->first, quiet->second, timeframe)) take(quiet->first, 0.0);
    };
    for (auto it = source.bars.lower_bound(from); it != source.bars.end() && double(it->first) < to; ++it) {
        quietBefore(double(it->first));
        if (quiet != source.coverage.end() && quiet->first == it->first) ++quiet;
        const auto& bar = it->second.bar;
        if (bar.baseScale <= 0 || bar.timeframeMs != timeframe) continue;
        take(it->first, double(bar.delta) / bar.baseScale);
        started = true;
    }
    quietBefore(to);
}
void buildVisible(CvdSnapshot& out, const FlowSeriesBuffer::Series& source, double from, double to) {
    if (!std::isfinite(from) || !std::isfinite(to) || from >= to ||
        from >= double(std::numeric_limits<int64_t>::max())) return;
    const auto first = from <= double(std::numeric_limits<int64_t>::min()) ?
        std::numeric_limits<int64_t>::min() : int64_t(std::ceil(from));
    eachDelta(source, out.timeframeMs, first, to, [&](int64_t time, double delta) {
        out.series.pushVisible(time, delta, from, to);
    });
}
void footerTotals(CvdSnapshot& out, const FlowSeriesBuffer::Series& source) {
    for (int i = 0; i < out.series.count; ++i) {
        auto& totals = out.totals[size_t(i)];
        totals = {};
        const auto it = source.bars.find(out.series.points[size_t(i)].timeMs);
        if (it == source.bars.end()) continue;
        const auto& bar = it->second.bar;
        if (bar.baseScale <= 0 || bar.timeframeMs != out.timeframeMs) continue;
        totals = {double(bar.delta) / bar.baseScale,
                  double(bar.sellVol) / bar.baseScale + double(bar.buyVol) / bar.baseScale, true};
    }
}
void baselineLabel(CvdSnapshot& out) {
    const char* mode = out.reset == CvdReset::Visible ? "view" : out.reset == CvdReset::Day ? "day" :
        out.reset == CvdReset::Week ? "week" : "session";
    std::snprintf(out.label.data(), out.label.size(), "CVD since %s start", mode);
    const auto loaded = out.series.incompleteStart();
    if (out.reset == CvdReset::Visible || loaded < 0 || !out.series.count) return;
    // Partial coverage is always labelled in the chart's chosen zone.
    const auto at = DisplayTime::instance().at(loaded);
    const auto last = DisplayTime::instance().at(out.series.points[size_t(out.series.count - 1)].timeMs);
    const auto text = at.toString(at.date() == last.date() ? QStringLiteral("HH:mm") : QStringLiteral("yyyy-MM-dd HH:mm")).toLatin1();
    // The shared atlas has no parentheses; keep its default texture unchanged.
    std::snprintf(out.label.data(), out.label.size(), "CVD %s since %s loaded", mode, text.constData());
}
void unavailableLabel(CvdSnapshot& out) {
    std::snprintf(out.label.data(), out.label.size(), "CVD session calendar unavailable");
    static bool logged = false;
    if (!std::exchange(logged, true))
        sLog_Warning("CVD Session reset: trading-session city zones unavailable; no reset is drawn");
}
} // namespace
CvdMailbox::CvdMailbox(CvdPresentation* presentation) : presentation_(presentation), back_(std::make_unique<CvdSnapshot>()), pending_(std::make_unique<CvdSnapshot>()) {}
void CvdMailbox::post() {
    if (presentation_) {
        presentation_->hasData = back_->series.count > 0;
        presentation_->dataTimeframeMs = back_->timeframeMs;
        presentation_->dataReset = back_->reset;
        presentation_->label = back_->label;
    }
    std::lock_guard lock(mutex_);
    back_.swap(pending_); fresh_ = true;
}
bool CvdMailbox::take(std::unique_ptr<CvdSnapshot>& current) {
    std::lock_guard lock(mutex_);
    if (!fresh_) return false;
    current.swap(pending_); fresh_ = false;
    return true;
}
CvdFeed::CvdFeed(CvdMailbox& mailbox, CvdPresentation& presentation) : mailbox_(mailbox), presentation_(presentation) {
    timer_.setSingleShot(true);
    connect(&timer_, &QTimer::timeout, this, &CvdFeed::publish);
}
void CvdFeed::bind(ChartViewController& view, const PublishedFrame& published,
                   LayerVisibility& visibility, ProfileLookSettings& profiles) {
    // The Session reset follows the profile session: a calendar day, week or month in the chart zone.
    ports_ = {[&published] { return published.current(); }, [&view] { return view.session().symbol; },
              [&profiles] { return profiles.unit(); },
              [&visibility] {
                  emit visibility.cvdSnapshotPosted();
                  if (visibility.requestUpdate) visibility.requestUpdate();
              }};
    const auto apply = [this, &visibility] {
        presentation_.stripPx = visibility.cvdStripPx();
        presentation_.flowFooter = visibility.flowFooter();
        presentation_.footerMode = visibility.footerCells() ? FooterMode::ExactCells : FooterMode::Adaptive;
        presentation_.reset = visibility.cvdResetRule();
        presentation_.area = visibility.cvdStyle() == "area";
        const auto anchor = visibility.cvdFillAnchor();
        presentation_.fillAnchor = anchor == "zero" ? CvdFillAnchor::Zero :
            anchor == "edge" ? CvdFillAnchor::Edge :
            anchor == "none" ? CvdFillAnchor::None : CvdFillAnchor::Auto;
        onFrameChanged();
        emit visibility.cvdSnapshotPosted(); // another reset rule no longer matches the posted total
    };
    connect(&visibility, &LayerVisibility::layerVisibilityChanged, this, apply);
    connect(&profiles, &ProfileLookSettings::sessionChanged, this, [this, &visibility] {
        onFrameChanged();
        visibility.refreshCvdSessionHistory();
    });
    connect(view.viewPtr(), &GridViewState::viewportChanged, this, &CvdFeed::onFrameChanged);
    connect(&view, &ChartViewController::symbolChanged, this, &CvdFeed::onFrameChanged); // selects the symbol
    connect(&view, &ChartViewController::symbolChanged, &visibility, &LayerVisibility::cvdSnapshotPosted); // and clears
    connect(&view, &ChartViewController::timeframeChanged, this, &CvdFeed::onFrameChanged);
    connect(view.viewPtr(), &GridViewState::panVisualOffsetChanged, this, &CvdFeed::onFrameChanged);
    connect(&DisplayTime::instance(), &DisplayTime::zoneChanged, this, [this, &visibility] {
        onFrameChanged();
        if (cvdFollowsChartZone(presentation_.reset))
            visibility.refreshCvdHistory();
    });
    apply();
}
void CvdFeed::bindSource(IGridDataSource& source) {
    disconnect(sourceConnection_);
    buffer_.bind(source, true);
    sourceConnection_ = connect(&source, &IGridDataSource::flowBarsReceived, this, &CvdFeed::receive);
    publish();
}
void CvdFeed::selectSymbol() {
    const auto symbol = ports_.symbol ? ports_.symbol() : QString{};
    if (symbol == symbol_) return;
    symbol_ = symbol; buffer_.clear();
    unit_ = {};
    const auto base = symbol.section(QLatin1Char('-'), 0, 0).toLatin1();
    std::copy_n(base.constData(), std::min<qsizetype>(base.size(), qsizetype(unit_.size() - 1)), unit_.begin());
    mailbox_.back().series.clear(); mailbox_.post();
}
void CvdFeed::onFrameChanged() {
    selectSymbol();
    if (!presentation_.stripPx && !presentation_.flowFooter) { timer_.stop(); return; }
    if (!timer_.isActive()) timer_.start(67);
}
void CvdFeed::receive(SentinelStreamClient::FlowBatchPtr batch) {
    selectSymbol();
    if (!batch || batch->symbol != symbol_) return;
    buffer_.receive(*batch);
    onFrameChanged();
}
uint64_t CvdFeed::contentSignature(const CvdSnapshot& out) {
    uint64_t signature = FeedTiming::mix(0, out.series.count);
    for (int i = 0; i < out.series.count; ++i) {
        const auto& point = out.series.points[size_t(i)];
        const auto& totals = out.totals[size_t(i)];
        signature = FeedTiming::mix(FeedTiming::mix(signature, point.timeMs), point.resetMs);
        signature = FeedTiming::mix(FeedTiming::mixValue(signature, point.value), point.loadedFromMs);
        signature = FeedTiming::mixValue(FeedTiming::mixValue(signature, totals.delta), totals.volume);
        signature = FeedTiming::mix(signature, totals.valid);
    }
    return signature;
}
// flow.timing: one line per change of the bars the strip and footer use.
void CvdFeed::reportTiming(const FlowSeriesBuffer::Series* series, const MappingFrameContext& frame) {
    if (!timing_.on()) return;
    const auto& out = mailbox_.back();
    const int64_t tf = std::max<int64_t>(1, out.timeframeMs);
    int totals = 0;
    for (int i = 0; i < out.series.count; ++i) totals += out.totals[size_t(i)].valid;
    uint64_t signature = FeedTiming::mix(uint64_t(qHash(symbol_)), tf);
    signature = FeedTiming::mix(signature, int64_t(out.reset));
    signature = FeedTiming::mix(signature, FeedTiming::bucket(frame.raster.drawnStartMs, tf));
    signature = FeedTiming::mix(signature, FeedTiming::bucket(frame.raster.drawnEndMs, tf));
    signature = FeedTiming::mix(signature, contentSignature(out));
    signature = FeedTiming::mix(signature, series ? int64_t(series->bars.size()) : -1);
    const double ms = timing_.finish(signature);
    if (ms < 0) return;
    sLog_Probe("flow.timing", "cvd build symbol=" << symbol_ << " tfMs=" << out.timeframeMs << " buildMs=" << ms
               << " points=" << out.series.count << " footerBars=" << totals
               << " sourceBars=" << (series ? series->bars.size() : 0)
               << " drawn=[" << FeedTiming::bucket(frame.raster.drawnStartMs, 1) << ".."
               << FeedTiming::bucket(frame.raster.drawnEndMs, 1) << ")");
}
SessionCalendar::Unit CvdFeed::sessionUnit() const {
    return ports_.sessionUnit ? ports_.sessionUnit() : SessionCalendar::Unit::Day;
}
int64_t CvdFeed::historyAnchor(int64_t start, int64_t timeframe) const {
    return cvdHistoryAnchor(start, timeframe, presentation_.stripPx || presentation_.flowFooter, presentation_.reset,
                            sessionUnit(), DisplayTime::instance().timeZone());
}
// CVD resets at bar level. Day, week and month periods hold the bars that start in them. With
// the trading sessions, a chart bar that contains a session start begins that session: the whole
// bar counts to the new session (CvdResetBoundary::bar). That is exact on 30-minute or finer
// charts (every session boundary is on :00 or :30) and approximate on 1h and coarser bars.
void CvdFeed::build(CvdSnapshot& out, const FlowSeriesBuffer::Series& source,
                    const MappingFrameContext& frame, CvdReset reset, SessionCalendar::Unit session,
                    const SessionCalendar::Cities& cities) {
    out.series.clear(); out.timeframeMs = frame.activeTimeframeMs > 0 ? std::max<int64_t>(1000, frame.activeTimeframeMs) : 0; out.reset = reset;
    const auto& cam = frame.raster;
    if (!cam.valid || out.timeframeMs <= 0) return;
    if (reset == CvdReset::Visible) {
        buildVisible(out, source, cam.drawnStartMs, cam.drawnEndMs);
        footerTotals(out, source);
        baselineLabel(out);
        return;
    }
    CvdResetBoundary resetBoundary(reset, session, DisplayTime::instance().timeZone(), cities);
    int64_t period = std::numeric_limits<int64_t>::min(), from = 0;
    if (source.anchorMs >= 0 && source.prefixThroughMs > source.anchorMs) {
        const auto prefixPeriod = resetBoundary.prefix(source.prefixThroughMs, out.timeframeMs);
        if (prefixPeriod == source.anchorMs) {
            period = prefixPeriod;
            from = source.loadedFromMs;
            out.series.push(source.prefixThroughMs - 1, source.prefixDelta, period, false, from);
        }
    }
    eachDelta(source, out.timeframeMs, std::numeric_limits<int64_t>::min(),
              std::numeric_limits<double>::infinity(), [&](int64_t time, double delta) {
        const auto boundary = resetBoundary.bar(time, out.timeframeMs);
        if (boundary != period) { period = boundary; from = loadedStart(source, time, boundary); }
        const bool visible = double(time) < cam.drawnEndMs && double(time) + out.timeframeMs > cam.drawnStartMs;
        out.series.push(time, delta, boundary, visible, from);
    });
    footerTotals(out, source);
    baselineLabel(out);
    if (resetBoundary.unavailable()) unavailableLabel(out);
}
void CvdFeed::publish() {
    timing_.start();
    selectSymbol();
    auto& out = mailbox_.back();
    out.series.clear(); out.reset = presentation_.reset; out.unit = unit_;
    const auto frame = ports_.frame ? ports_.frame() : MappingFrameContext{};
    out.timeframeMs = frame.activeTimeframeMs > 0 ? std::max<int64_t>(1000, frame.activeTimeframeMs) : 0;
    const FlowSeriesBuffer::Series* series = nullptr;
    if (presentation_.stripPx || presentation_.flowFooter) {
        series = buffer_.series(symbol_, out.timeframeMs);
        if (series) build(out, *series, frame, presentation_.reset, sessionUnit());
    }
    reportTiming(series, frame);
    if (out.series.overflow) {
        static sentinel::log_throttle::Site warning;
        uint32_t suppressed = 0;
        if (warning.admit(5000, sentinel::log_throttle::nowMs(), suppressed))
            sLog_Warning("CVD series full: symbol=" << symbol_ << " dropped=" << out.series.overflow
                         << sentinel::log_throttle::Suppressed{suppressed});
    }
    mailbox_.post();
    if (ports_.update) ports_.update();
}
} // namespace chart
