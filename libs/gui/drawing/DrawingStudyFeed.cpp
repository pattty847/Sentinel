#include "drawing/DrawingStudyFeed.hpp"
#include "drawing/DrawingStudies.hpp"
#include "chart/core/ChartViewController.hpp"
#include "datasources/IGridDataSource.hpp"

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

void DrawingStudyFeed::resetScope() {
    summary_.clear();
    detail_.clear();
    invalidate();
}

void DrawingStudyFeed::bind(IGridDataSource& source) {
    if (source_) disconnect(source_,nullptr,this,nullptr);
    const auto generation=++generation_;
    source_=&source;
    summary_.bind(source,true);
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
            summary_.clear(); detail_.clear();
        } else {
            summary_.receive(*batch);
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

void DrawingStudyFeed::poll() {
    const auto& session=view_.session();
    const auto book=box_.symbols.find(session.symbol);
    const auto& m=box_.camera;
    if (!source_ || source_->connectionState()==false || !m.valid || view_.flags().reseedPrice ||
        book==box_.symbols.end() || &book->second!=box_.book ||
        m.appendMs!=session.timeframeMs || box_.now<=0 || !std::isfinite(m.viewEndMs) || m.viewEndMs<=0) {
        invalidate();
        return;
    }
    const auto tf=std::max<int64_t>(1000,session.timeframeMs);
    const auto closed=box_.now/tf;
    const auto right=int64_t(std::min(m.viewEndMs,double(box_.now)))/tf;
    const auto* summary=summary_.series(session.symbol,tf);
    const auto* detail=detail_.series(session.symbol,tf);
    // Disconnects and retention may clear a buffer without publishing a batch.
    auto size=[](const auto* s){return s ? s->bars.size()+s->coverage.size() : 0;};
    const size_t total=size(summary)+size(detail);
    if (!dirty_ && lastClosed_==closed && lastRight_==right && total==sourceSize_) return;
    dirty_=false;
    lastClosed_=closed; lastRight_=right; sourceSize_=total;
    StudyBudget budget;
    std::map<uint64_t,StudyResult> next;
    auto add=[&](const Drawing& d) {
        if (!isStudy(d.tool)) return;
        const auto* series=d.tool==DrawingTool::Vwap ? summary : detail;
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
