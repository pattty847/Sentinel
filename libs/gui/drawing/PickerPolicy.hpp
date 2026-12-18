#pragma once
#include <QRect>
#include <QList>
#include <algorithm>
#include <tuple>

namespace sketch {
class Countdown {
public:
    void begin(int ms) { total_=std::max(1,ms); remaining_=ms; paused_=false; }
    void pause(bool value) { paused_=value; }
    bool advance(int elapsedMs) {
        if (paused_ || !remaining_) return false;
        remaining_=std::max(0,remaining_-std::max(0,elapsedMs));
        return !remaining_;
    }
    double fraction() const { return double(remaining_)/total_; }
private:
    int total_=1, remaining_=0;
    bool paused_=false;
};

template<class Touches>
QPoint pickerPosition(QRect area,QRect preferred,QRect avoid,const QList<QRect>& handles,
                      const QList<QRect>& labels,Touches touches) {
    if (!preferred.intersects(avoid)) return preferred.topLeft();
    auto score=[&](QRect r) {
        auto hits=[&](const QList<QRect>& boxes) {
            return std::count_if(boxes.begin(),boxes.end(),[&](QRect box){ return r.intersects(box); });
        };
        const auto overlap=touches(r) ? r.intersected(avoid) : QRect();
        return std::tuple{hits(handles),hits(labels),overlap.width()*overlap.height(),
                          (r.topLeft()-preferred.topLeft()).manhattanLength()};
    };
    auto best=preferred;
    const int w=best.width(), h=best.height();
    for (int x : {preferred.x(),avoid.left()-w,avoid.right()+1}) {
        for (int y : {preferred.y(),avoid.top()-h,avoid.bottom()+1}) {
            QRect candidate(std::clamp(x,area.left(),area.right()-w+1),
                            std::clamp(y,area.top(),area.bottom()-h+1),w,h);
            if (score(candidate)<score(best)) best=candidate;
        }
    }
    return best.topLeft();
}
}
