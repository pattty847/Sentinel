#pragma once
// The liquidity range filter as a menu row (the header's Heatmap menu): the strip
// slider's two handles on LiquidityRangeScale's log track, drawn with the header tokens
// (markOff track, onLayerMark span, text2 handles; TOKENS.md). It holds no value of its
// own: it reads the model's handles and sends the strip slider's calls
// (HeaderStripModel::liquidityPress/Move/Release/Cancel/Step), so the drag rules, the
// persistence and the chart are the strip's. GUI thread only.
//
// Keys while its menu row is current: Left/Right step the focused handle (Shift, PageUp
// and PageDown: a big step), Home/End/Space pick the handle; Up/Down and Return go on to
// the menu. A drag the menu closes under is cancelled (committed where it was).
#include <QPointer>
#include <QWidget>

class HeaderStripModel;
class QAction;

class LiquidityRangeSlider final : public QWidget {
    Q_OBJECT
public:
    explicit LiquidityRangeSlider(HeaderStripModel *model, QWidget *parent = nullptr);
    // The menu row this slider is: keys edit only while the row is the menu's current one.
    void setRow(QAction *row) { row_ = row; }
    int focusedHandle() const { return focusedHandle_; }
    bool dragging() const { return pressed_; }
    // Track geometry (tests): the x of a 0..1 track position.
    double xOf(double position) const;

    QSize sizeHint() const override { return {130, 22}; }
    QSize minimumSizeHint() const override { return {90, 18}; }

protected:
    void paintEvent(QPaintEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;
    void focusInEvent(QFocusEvent *event) override;
    void focusOutEvent(QFocusEvent *event) override;
    void hideEvent(QHideEvent *event) override;

private:
    double trackLeft() const;
    double trackRight() const;
    double positionAt(double x) const;
    bool rowIsCurrent() const;

    QPointer<HeaderStripModel> model_;
    QPointer<QAction> row_;
    int focusedHandle_ = 0; // 0 low, 1 high
    bool pressed_ = false;
};
