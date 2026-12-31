#include "chart/layers/DrawingReadouts.hpp"
#include "chart/layers/CrosshairLayer.hpp"
#include "render/PaneRenderSource.hpp"
#include <QSGNode>
#include <algorithm>
#include <mutex>

namespace chart {
void DrawingReadouts::onRootRebuilt() {
    root_=nullptr;
    for (auto& line:preview_.line) line.onRootRebuilt();
    preview_.shown=false;
    prices_.clear();
    ranges_.clear();
    used_=usedRanges_=0;
}

QSGNode* DrawingReadouts::createContainer() {
    const auto labelled=[](const Drawing& d){return d.tool==DrawingTool::Level || d.tool==DrawingTool::Range;};
    if (!box_.ruler && (!box_.draft || !labelled(*box_.draft))) {
        if (!box_.active || std::none_of(box_.active->begin(),box_.active->end(),labelled)) return nullptr;
    }
    root_=new QSGNode;
    for (auto& line:preview_.line) root_->appendChildNode(line.createRoot());
    return root_;
}

void DrawingReadouts::price(const Drawing& d,LayerNodeContext& c,bool layoutChanged) {
    if (d.tool!=DrawingTool::Level) return;
    const double y=box_.camera.priceToScreenY(d.a.y());
    if (!std::isfinite(y) || y<0 || y>layout_.height) return;
    if (used_==prices_.size()) {
        prices_.push_back(std::make_unique<Price>());
        root_->appendChildNode(prices_.back()->badge.createRoot());
    }
    auto& p=*prices_[used_++];
    Key key{y,d.a.y(),d.levelStep,drawingColors[d.color]};
    if (!layoutChanged && p.key==key && p.badge.shown()) return;
    char text[crosshair::kTextCap];
    int n=crosshair::formatPrice(key.price,key.step,layout_.unit,text);
    p.key=key;
    p.badge.setAccent(key.color);
    const auto size=p.badge.measure(c.atlas,{text,size_t(n)},layout_.scale);
    if (size.isEmpty()) return p.badge.hide(c.window,c.atlas);
    const double bottom=layout_.height-(layout_.unit.scaled() ? CrosshairLayer::kUnitTagReservePx : 0.);
    const double top=crosshair::clampedStart(y,size.height(),0,bottom);
    const double left=layout_.left+std::min(1.,layout_.width-size.width()-1);
    p.badge.show(c.window,c.atlas,{QPointF(left,top),size},layout_.dpr);
}

void DrawingReadouts::hide(RangeText& text,LayerNodeContext& c) {
    if (!text.shown) return;
    for (auto& line:text.line) line.hide(c.window,c.atlas);
    text.shown=false;
}

static bool outsidePlot(const RangeBox& box,const RangeBox& plot) {
    return !std::isfinite(box.left+box.top+box.right+box.bottom) || box.right<plot.left || box.left>plot.right ||
           box.bottom<plot.top || box.top>plot.bottom;
}

void DrawingReadouts::label(RangeText& text,const RangeStats& stats,QPointF a,QPointF z,LayerNodeContext& c,
                            bool layoutChanged) {
    const RangeBox plot{0,0,layout_.plot,layout_.height};
    const RangeBox box{std::min(a.x(),z.x()),std::min(a.y(),z.y()),std::max(a.x(),z.x()),std::max(a.y(),z.y())};
    if (outsidePlot(box,plot)) return hide(text,c);
    // A pan or zoom only moves a label. Text is laid out again when the mailbox or layout changed.
    const bool fresh=layoutChanged || !text.shown || text.revision!=box_.revision;
    if (!fresh && text.a==a && text.z==z) return;
    if (fresh) {
        const auto lines=formatRange(stats,layout_.unit,box_.instrumentTick,box_.volumeUnit);
        const unsigned rgb=stats.price>=0 ? kRangeGain : kRangeLoss;
        for (int i=0;i<3;++i) {
            text.line[i].setAccent(rgb);
            text.size[i]=text.line[i].measure(c.atlas,lines.line[i],layout_.scale);
            if (text.size[i].isEmpty()) return hide(text,c);
        }
    }
    const auto& size=text.size;
    const double width=std::max({size[0].width(),size[1].width(),size[2].width()});
    const double height=size[0].height()+size[1].height()+size[2].height();
    const auto spot=placeRangeLabel(box,width,height,plot);
    double top=spot.y;
    for (int i=0;i<3;++i) {
        // One block: every line gets the full width and centers its own text.
        text.line[i].show(c.window,c.atlas,{spot.x,top,width,size[i].height()},layout_.dpr);
        top+=size[i].height();
    }
    text.bounds={spot.x,spot.y,width,height};
    text.where=spot.where;
    text.revision=box_.revision;
    text.a=a;
    text.z=z;
    text.shown=true;
}

void DrawingReadouts::updateMarks(LayerNodeContext& c,bool layoutChanged) {
    const auto mark=[&](const Drawing& d) {
        price(d,c,layoutChanged);
        if (d.tool!=DrawingTool::Range) return;
        const auto stats=box_.ranges.find(d.id);
        if (stats==box_.ranges.end()) return;
        if (usedRanges_==ranges_.size()) {
            ranges_.push_back(std::make_unique<RangeText>());
            for (auto& line:ranges_.back()->line) root_->appendChildNode(line.createRoot());
        }
        label(*ranges_[usedRanges_++],stats->second,projectDrawing(box_.camera,d.a),
              projectDrawing(box_.camera,d.z),c,layoutChanged);
    };
    if (box_.active) for (const auto& d:*box_.active)
        if (!box_.draft || box_.draft->id!=d.id) mark(d);
    if (box_.draft) mark(*box_.draft);
}

void DrawingReadouts::updateNodes(const ChartFrame& frame,LayerNodeContext& c) {
    if (!root_) return;
    const auto& f=frame.context;
    Layout next{f.surfaceDpr,f.itemBounds.height(),f.itemBounds.width()+f.rightGutterPx,0,f.itemBounds.width(),1,box_.unit};
    {
        std::lock_guard lock(panes_.timeText->mutex);
        next.scale=panes_.timeText->scale;
        next.width=panes_.timeText->priceColumnPx;
    }
    const bool changed=next!=layout_;
    layout_=next;
    const auto previous=used_, previousRanges=usedRanges_;
    used_=usedRanges_=0;
    if (f.mapping.valid && !box_.hidden && c.atlasReady) updateMarks(c,changed);
    for (auto i=used_;i<previous;++i) prices_[i]->badge.hide(c.window,c.atlas);
    for (auto i=usedRanges_;i<previousRanges;++i) hide(*ranges_[i],c);
    if (box_.ruler && c.atlasReady && box_.camera.valid)
        label(preview_,box_.ruler->stats,projectDrawing(box_.camera,box_.ruler->startWorld),
              box_.ruler->endOnScreen(box_.camera),c,changed);
    else hide(preview_,c);
}
} // namespace chart
