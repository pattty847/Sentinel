#include "drawing/DrawingStudyFeed.hpp"
#include "drawing/DrawingStudies.hpp"
#include "chart/core/ChartViewController.hpp"
#include "datasources/RemoteGridDataSource.hpp"
#include <set>

namespace chart {
DrawingStudyFeed::DrawingStudyFeed(QObject* parent,DrawingMailbox& box,ChartViewController& view,
                                   std::function<void()> changed)
    : QObject(parent),box_(box),view_(view),changed_(std::move(changed)) {
    timer_.setInterval(100);
    connect(&timer_,&QTimer::timeout,this,&DrawingStudyFeed::poll);
    connect(&view_,&ChartViewController::timeframeChanged,this,&DrawingStudyFeed::resetScope);
    connect(&view_,&ChartViewController::symbolChanged,this,&DrawingStudyFeed::resetScope);
}

void DrawingStudyFeed::invalidate() {
    dirty_=true;
    if (box_.studies.empty()) return;
    box_.studies.clear();
    ++box_.revision;
    changed_();
}

DrawingStudyFeed::~DrawingStudyFeed() { releaseWindow(); }

void DrawingStudyFeed::releaseWindow() {
    if (!demandTf_) return;
    if (auto* source=qobject_cast<RemoteGridDataSource*>(source_.data()))
        source->setVwapWindow(demandSymbol_,demandTf_,0,0);
    demandTf_=0;
}

void DrawingStudyFeed::resetScope() {
    releaseWindow();
    detail_.clear();
    invalidate();
}

void DrawingStudyFeed::bind(IGridDataSource& source) {
    releaseWindow();
    if (source_) disconnect(source_,nullptr,this,nullptr);
    const auto generation=++generation_;
    source_=&source;
    detail_.bind(source);
    resetScope();
    connect(&source,&QObject::destroyed,this,[this,generation]{
        if (generation==generation_) resetScope();
    });
    connect(&source,&IGridDataSource::connectionStatusChanged,this,[this,generation](bool){
        if (generation==generation_) resetScope();
    });
    connect(&source,&IGridDataSource::flowBarsReceived,this,[this,generation](auto batch){
        if (!timer_.isActive() || generation!=generation_ || !batch || batch->symbol!=view_.session().symbol ||
            batch->timeframeMs!=std::max<int64_t>(1000,view_.session().timeframeMs)) return;
        // Remote replacement notifications have no payload. Access resolves their
        // new buffers on the next coalesced poll. Synthetic batches merge locally.
        if (batch->bars.empty() && batch->ranges.empty() && !batch->replayReady) {
            detail_.clear();
        } else {
            detail_.receive(*batch);
        }
        dirty_=true;
    });
}

void DrawingStudyFeed::reconcile() {
    bool active=box_.draft && isStudy(box_.draft->tool);
    if (!active && box_.active) for (const auto& d:*box_.active)
        if (isStudy(d.tool) && (!box_.draft || d.id!=box_.draft->id)) { active=true; break; }
    if (!active) {
        timer_.stop();
        resetScope();
        return;
    }
    if (!timer_.isActive()) timer_.start();
    dirty_=true;
    poll();
}

const FlowSeriesBuffer::Series* DrawingStudyFeed::summary(const QString& symbol,int64_t tf,VwapWindow window) {
    auto* remote=qobject_cast<RemoteGridDataSource*>(source_.data());
    if (!remote) return detail_.series(symbol,tf);
    if (!window.to) { releaseWindow(); return nullptr; }
    auto from=window.to;
    const auto limit=int64_t(FlowSeriesBuffer::kMaxBuckets)*tf;
    // The immediately preceding midpoint is needed to clip the first
    // visible segment, including when the viewport begins inside a bar.
    const auto left=box_.camera.viewStartMs;
    auto detailFrom=window.to;
    if (tf>=60000 && std::isfinite(left) && left>=0 && left<window.to) {
        const auto bucket=int64_t(std::min(left,double(window.through)))/tf*tf;
        detailFrom=std::max<int64_t>(0,bucket+(bucket+tf*.5<left ? 0 : -tf));
    }
    std::set<int64_t> anchors;
    auto include=[&](const Drawing& d) {
        if (d.tool!=DrawingTool::Vwap || !(d.a.x()>=0 && d.a.x()<window.to)) return;
        const auto start=int64_t(d.a.x())/tf*tf;
        if (start==window.through && !window.preview) return;
        if (window.to-start>limit && detailFrom<window.to && window.through-detailFrom<=limit &&
            start<detailFrom) {
            anchors.insert(start);
            if (anchors.size()>sentinel::flow::kMaxVwapAnchors) anchors.erase(anchors.begin());
        } else if (window.through-start<=limit) from=std::min(from,start);
    };
    for (const auto& d:*box_.active)
        if (!box_.draft || d.id!=box_.draft->id) include(d);
    if (box_.draft && !box_.dragging()) include(*box_.draft);
    if (!anchors.empty() && from==window.to) from=detailFrom;
    if (from<window.to) {
        demandSymbol_=symbol;
        demandTf_=tf;
        const auto begin=anchors.empty() ? from : std::min(from,detailFrom);
        remote->setVwapWindow(symbol,tf,from,begin+std::min(limit,window.to-begin),
                              begin,{anchors.begin(),anchors.end()});
    } else releaseWindow();
    const auto* buffer=remote->vwapBuffer();
    return buffer && buffer->symbol()==symbol ? buffer->series(tf) : nullptr;
}

void DrawingStudyFeed::poll() {
    const auto& session=view_.session();
    const auto book=box_.symbols.find(session.symbol);
    const auto& m=box_.camera;
    if (!source_ || source_->connectionState()==false || !m.valid || view_.flags().reseedPrice ||
        book==box_.symbols.end() || &book->second!=box_.book ||
        m.appendMs!=session.timeframeMs || box_.now<=0 || !std::isfinite(m.viewEndMs) || m.viewEndMs<=0) {
        releaseWindow();
        invalidate();
        return;
    }
    const auto tf=std::max<int64_t>(1000,session.timeframeMs);
    const auto closed=box_.now/tf;
    const auto window=vwapWindow(m.viewEndMs,box_.now,tf);
    const auto* vwap=summary(session.symbol,tf,window);
    const auto* detail=detail_.series(session.symbol,tf);
    // Disconnects and retention may clear a buffer without publishing a batch.
    auto size=[](const auto* s){return s ? s->bars.size()+s->coverage.size() : 0;};
    const size_t total=size(vwap)+size(detail);
    if (!dirty_ && lastClosed_==closed && lastWindow_==window && total==sourceSize_) return;
    dirty_=false;
    lastClosed_=closed; lastWindow_=window; sourceSize_=total;
    StudyBudget budget;
    std::map<uint64_t,StudyResult> next;
    auto add=[&](const Drawing& d) {
        if (!isStudy(d.tool)) return;
        const auto* series=d.tool==DrawingTool::Vwap ? vwap : detail;
        next.emplace(d.id,calculateStudy(d,series,tf,m.viewEndMs,box_.now,budget));
    };
    // Preserve budget order when an existing study is selected for editing.
    for (const auto& d:*box_.active) {
        if (!box_.draft || d.id!=box_.draft->id) add(d);
        else if (!box_.dragging()) add(*box_.draft);
    }
    if (box_.draft && !box_.editing && !box_.dragging()) add(*box_.draft);
    if (next==box_.studies) return;
    box_.studies=std::move(next);
    ++box_.revision;
    changed_();
}
}
