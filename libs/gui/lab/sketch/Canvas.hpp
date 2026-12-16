#pragma once

#include "Recording.hpp"
#include <QElapsedTimer>
#include <QTimer>
#include <QWidget>
#include <functional>

namespace sketch {
class Canvas : public QWidget {
public:
    explicit Canvas(QWidget* parent);
    std::function<void()> changed;
    int holdMs = 300;
    int slop = 5;
    double threshold = 60;
    enum View { Raw, Even, Fit, Compare };
    View view = Compare;

    const Analysis& analysis() const { return result_; }
    const Recording& item() const { return record_; }
    bool hasStroke() const { return !record_.stroke.empty(); }
    Tool selected() const { return selected_; }
    void markSaved(Tool intended) { record_.intended = intended; saved_ = true; notify(); }
    bool saved() const { return saved_; }
    bool demo() const { return demo_; }
    bool busy() const { return replay_ || intent_.state() != Intent::Idle; }
    void cancel();
    void clear();
    void example(Tool kind);
    void choose(Tool kind);
    void replay();
    void review(const Recording& recording);
    void reclassify();
    void centerChart();
    bool event(QEvent* event) override;
    void paintEvent(QPaintEvent*) override;
    void mousePressEvent(QMouseEvent*) override;
    void mouseMoveEvent(QMouseEvent*) override;
    void mouseReleaseEvent(QMouseEvent*) override;
    void resizeEvent(QResizeEvent*) override;

protected:
    virtual void paintMarket(QPainter& p);
    virtual void panBy(QPointF offset);
    virtual void received(Recording record, Analysis result);
    virtual void paintUnderlay(QPainter&) {}
    QRect plot() const;
    double pan() const { return pan_; }
    Intent::State intentState() const { return intent_.state(); }
private:
    void advance(QPointF p);
    void tick();
    void finish(Recording recording, bool isDemo);
    void notify();
    void paintAnalysis(QPainter& p);
    void paintInk(QPainter& p, const Stroke& stroke, int untilMs) const;
    Recording record_, pending_;
    Analysis result_{};
    Tool selected_ = Tool::Ink;
    Intent intent_;
    bool saved_ = false, demo_ = false, replay_ = false;
    double pan_ = 0, initialPan_ = 0;
    QPointF start_, cursor_{-1,-1};
    QTimer timer_;
    QElapsedTimer clock_;
};
} // namespace sketch
