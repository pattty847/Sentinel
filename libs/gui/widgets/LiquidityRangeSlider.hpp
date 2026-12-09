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
// the menu. A drag the menu closes under is committed where it was; Escape during a drag
// ends it unchanged (the range at the press, nothing persisted).
//
// Accessibility: one QAccessible::Slider whose value is the focused handle's base-asset size
// (its name says which handle; Home/End/Space or the press action pick the other), with the
// increase/decrease actions of the keyboard steps and the whole range as its value text. It
// advertises only actions Qt's Cocoa bridge translates (a test holds the list), so VoiceOver
// can reach both handles. While a drag is on, its edits (press, increase, decrease, a set
// value) do nothing, as the keys do. Qt's menu tree shows a QWidgetAction as a leaf item, so the menu row
// (LiquidityRangeRow) has its own accessible item whose one child is this slider.
#include <QPointer>
#include <QWidget>
#include <QWidgetAction>

class HeaderStripModel;
class QAction;

class LiquidityRangeSlider final : public QWidget {
    Q_OBJECT
public:
    explicit LiquidityRangeSlider(HeaderStripModel *model, QWidget *parent = nullptr);
    // The menu row this slider is: keys edit only while the row is the menu's current one.
    void setRow(QAction *row) { row_ = row; }
    int focusedHandle() const { return focusedHandle_; }
    void setFocusedHandle(int handle);
    HeaderStripModel *model() const { return model_; }
    QAction *row() const { return row_; }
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

// The Heatmap menu's liquidity row: a QWidgetAction whose accessible item exposes its slider.
class LiquidityRangeRow final : public QWidgetAction {
    Q_OBJECT
public:
    LiquidityRangeRow(QObject *parent, LiquidityRangeSlider *slider);
    LiquidityRangeSlider *slider() const { return slider_; }

private:
    QPointer<LiquidityRangeSlider> slider_;
};
