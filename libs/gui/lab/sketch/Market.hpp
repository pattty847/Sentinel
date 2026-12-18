#pragma once
#include "Refinement.hpp"
#include <map>
#include <cmath>

namespace sketch::market {
// A repeatable one-minute tape. All chart intervals, snaps and studies read this same tape.
constexpr int bars = 84, lastBar = 73, minutesPerBar = 5;
constexpr double priceRange = 3000, minute = 60000., origin = 1797235200000.;
constexpr int oldest = -7*1440, latest = 370;
inline double quote(double y) { return 47800 - priceRange*y; }
inline double time(int i) { return origin+i*minute; }
inline int index(double t) { return int(std::floor((t-origin)/minute)); }
inline QPointF world(const TimeAxisMapping& m,QPointF p) {
    return {m.screenXToTime(p.x()),m.screenYToPrice(p.y())};
}
inline QPointF project(const TimeAxisMapping& m,QPointF p) {
    return {m.timeToScreenX(p.x()),m.priceToScreenY(p.y())};
}
struct Window {
    double start=origin, end=time(420), low=44800, high=47800;
    TimeAxisMapping map(QSize size,double dpr,int interval) const;
};
TimeAxisMapping defaultView(int width,int height,double pan);
struct Row { double buy=0, sell=0; double volume() const { return buy+sell; } };
struct Bar {
    int start=0, count=0;
    double open=0, high=0, low=0, close=0, volume=0, value=0;
};
const Bar& minuteBar(int i);
using Rows = std::map<int,Row>;
Bar bar(int start,int minutes,Rows* rows=nullptr);
struct Profile { double poc=0, vah=0, val=0; };
Profile levels(const Rows& rows);
struct Stats { double percent; int minutes, up, down; bool range; };
void initialize(Mark& mark);
void shift(Mark& mark,QPointF delta);
QPointF snap(const TimeAxisMapping& map,QPointF point,Magnet strength);
Pair anchors(const Mark& mark);
Stats measure(const Mark& mark);
bool attach(Mark& mark,Link link,bool translate=true);
} // namespace sketch::market
