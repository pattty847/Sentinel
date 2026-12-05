#pragma once
// The liquidity range filter as a widget (the header's overflow menu entry): one
// two-handle slider on the log scale of LiquidityRangeScale, which holds the values,
// the ends and the drag and keyboard rules. The header shares its own scale
// (shareScale), so one drag state covers the strip and this slider. GUI thread only. Track and handles use the
// shared theme tokens: textOff below the low handle (cells there are off), sel to
// accent between the handles, accent above the high one.
#include "models/LiquidityRangeScale.hpp"
#include <QWidget>

class LiquidityRangeSlider final : public QWidget {
    Q_OBJECT
public:
    explicit LiquidityRangeSlider(QWidget *parent = nullptr);

    void setDomain(double lo, double hi);
    // The handles (no signal). Invalid values are ignored.
    void setValues(double low, double high);
    void setBaseUnit(const QString &unit);
    // Work on a scale someone else owns (and outlives this widget) instead of our own.
    void shareScale(LiquidityRangeScale *scale);
    // Repaint and retitle after the shared scale changed elsewhere.
    void refresh();
    double low() const { return scale_->low(); }
    double high() const { return scale_->high(); }
    double endLo() const { return scale_->endLo(); }
    double endHi() const { return scale_->endHi(); }
    bool dragging() const { return scale_->dragging(); }
    // Track geometry (tests): the x of a value and the value at an x.
    double xOf(double value) const;
    double valueAt(double x) const;

    QSize sizeHint() const override { return {170, 22}; }
    QSize minimumSizeHint() const override { return {90, 18}; }

signals:
    // A user edit. final is false while dragging and true on release.
    void rangeEdited(double low, double high, bool final);

protected:
    void paintEvent(QPaintEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;
    void focusInEvent(QFocusEvent *event) override;
    void focusOutEvent(QFocusEvent *event) override;

private:
    using Handle = LiquidityRangeScale::Handle;
    double trackLeft() const;
    double trackRight() const;
    double positionAt(double x) const;
    void moveActive(double x);
    void refreshTip();

    LiquidityRangeScale own_;
    LiquidityRangeScale *scale_ = &own_;
    Handle focusedHandle_ = Handle::Low;
    QString baseUnit_ = "BTC";
};
