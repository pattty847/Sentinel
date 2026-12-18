#pragma once
#include "Canvas.hpp"
#include "Market.hpp"
#include <QPixmap>
#include <QFrame>
#include <QPushButton>

namespace sketch {
inline QColor boardColor(int index) {
    static const std::array<QColor,6> colors{"#ffc46a","#8ac4ff","#66e2ba","#ff8578","#c4a4ff","#eef3fa"};
    return colors.at(index);
}

enum class Placement { Inline, Docked, Compact };

class Picker final : public QFrame {
public:
    explicit Picker(QWidget* parent);
    std::function<void(Form)> choose;
    std::function<void(int)> tint;
    std::function<void(Adjustment)> toggle;
    std::function<void(bool)> hovering;
    std::function<void()> accept, discard, remove;
    void place(const Mark& mark, QRect plot, QPoint at, Placement placement, bool editing);
    void refresh(const Mark& mark);
    void progress(double fraction);
    void paintEvent(QPaintEvent*) override;
    void enterEvent(QEnterEvent*) override;
    void leaveEvent(QEvent*) override;
private:
    void expand(bool open);
    void arrangeCompact(QRect plot, QPoint at, bool down);
    void paintCompact(QPainter& p);
    bool arrangeStrip(int width, bool editing);
    QPushButton *remove_, *ok_, *cancel_;
    QPushButton *weight_, *snap_, *dash_, *lock_;
    bool compactMode_ = false;
    QStringList metrics_;
    double upShare_ = -1;
    QColor accent_;
    Form form_ = Form::Line;
    double fraction_ = -1;
    QWidget* head_;
    QWidget* palette_;
    QList<QPushButton*> options_, colors_;
    QRect inlineHeader_;
    bool above_ = false, strip_ = false, editing_ = false;
    int paletteHeight_ = 0;
};

enum class Layer { Candles, Heatmap, Footprint, Tpo };

class Board final : public Canvas {
public:
    explicit Board(QWidget* parent);
    TimeAxisMapping mapping() const { return window_.map(plot().size(),devicePixelRatioF(),interval_); }
    void navigate(market::Window w);
    void zoom(QPointF at,double x,double y);
    void fit();
    void setInterval(int minutes);
    void setLayer(Layer layer);
    void arm(std::optional<Form> tool);
    std::optional<Form> armed() const { return tool_; }
    void select(int i);
    void action(int i,bool duplicate);
    void openArchive(QString file);
    void flush();
    bool hidden = false, autoFit = false;
    Magnet magnet = Magnet::Off;
    QString status;
    bool placing() const { return placing_; }
    const Sheet& sheet() const { return sheet_; }
    bool timed() const { return !placing_ && !drag_ && sheet_.preview() && sheet_.editing()<0 && durationMs>0; }
    bool paused() const { return timed() && (hover_ || inactive_ || menu_ || suspended_); }
    void setDuration(int ms);
    void durationMenu(bool open);
    int durationMs = 6000;
    Placement placement = Placement::Compact;
    void acceptPreview();
    void escape();
    void undo();
    void redo();
    void remove();
    void clearBoard();
    void cycle(int step);
    void received(Recording record, Analysis result) override;
    void mousePressEvent(QMouseEvent*) override;
    void mouseMoveEvent(QMouseEvent*) override;
    void mouseDoubleClickEvent(QMouseEvent*) override;
    void wheelEvent(QWheelEvent*) override;
    void mouseReleaseEvent(QMouseEvent*) override;
    void resizeEvent(QResizeEvent*) override;
    bool event(QEvent*) override;
    void panBy(QPointF offset) override;
    void paintMarket(QPainter&) override;
    void paintUnderlay(QPainter&) override;
    void positionPicker();
private:
    void beginPreview(QPoint at);
    int hitAt(QPoint at) const;
    int handleAt(QPoint at) const;
    void context(QPoint at);
    void adjust(QPoint at);
    void changedForm();
    void clearPickerOverlap(const Mark& mark);
    void applyMagnet();
    void drawScene(QPainter&);
    void stopInteraction();
    market::Window window_, initial_;
    int interval_=5, axis_=0, handle_=-1;
    Layer layer_=Layer::Candles;
    std::optional<Form> tool_;
    std::optional<Mark> drag_;
    bool placing_=false, moved_=false;
    QString file_;
    QTimer saveTimer_;
    size_t saved_=0;
    QPixmap scene_, drawings_;
    size_t cachedRevision_=0;
    int cachedEdit_=-1;
    QPointF cursorPos_;
    void invalidate() { scene_={}; drawings_={}; update(); }
    void sync();
    void tickPreview();
    void pause(bool hover);
    Sheet sheet_;
    Picker* picker_;
    Countdown countdown_;
    QTimer timer_;
    QElapsedTimer elapsed_;
    qint64 lastTick_ = 0;
    bool hover_ = false, inactive_ = false, menu_ = false, suspended_ = false;
    QPoint press_, anchor_;
};
} // namespace sketch
