#include "LiquidityRangeSlider.hpp"
#include "HeaderStripModel.hpp"
#include "themes/HeaderMenuStyle.hpp"
#include <QAction>
#include <QFocusEvent>
#include <QKeyEvent>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <algorithm>
#include <cmath>
#include <utility>

namespace {
constexpr double kHandleRadius = 6; // 12 px handles, as the strip's
} // namespace

LiquidityRangeSlider::LiquidityRangeSlider(HeaderStripModel *model, QWidget *parent) : QWidget(parent), model_(model) {
    setObjectName("liquidityRangeSlider");
    setCursor(Qt::PointingHandCursor);
    setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    setFixedSize(sizeHint());
    setFocusPolicy(Qt::StrongFocus);
    setAccessibleName("Liquidity range, base-asset size per heatmap cell");
    if (model_) {
        connect(model_, &HeaderStripModel::rangeChanged, this, [this] {
            setToolTip(model_->liqToolTip());
            update();
        });
        connect(model_, &HeaderStripModel::chartAttachedChanged, this, [this] {
            if (!model_->chartAttached()) pressed_ = false; // the model dropped the drag (setChartAttached)
            setEnabled(model_->chartAttached());
        });
        setToolTip(model_->liqToolTip());
        setEnabled(model_->chartAttached());
    }
}

double LiquidityRangeSlider::trackLeft() const { return kHandleRadius; }
double LiquidityRangeSlider::trackRight() const { return std::max(trackLeft() + 1, width() - kHandleRadius); }
double LiquidityRangeSlider::xOf(double position) const { return trackLeft() + position * (trackRight() - trackLeft()); }
double LiquidityRangeSlider::positionAt(double x) const {
    return std::clamp((x - trackLeft()) / (trackRight() - trackLeft()), 0.0, 1.0);
}

bool LiquidityRangeSlider::rowIsCurrent() const {
    for (QWidget *p = parentWidget(); p; p = p->parentWidget())
        if (auto *menu = qobject_cast<QMenu *>(p)) return !row_ || menu->activeAction() == row_;
    return true;
}

void LiquidityRangeSlider::paintEvent(QPaintEvent *) {
    if (!model_) return;
    using namespace headertokens;
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    const double cy = height() / 2.0;
    const double l = trackLeft(), r = trackRight();
    const double xl = std::round(xOf(model_->liqLow())), xh = std::round(xOf(model_->liqHigh()));
    p.setPen(Qt::NoPen);
    p.setBrush(markOff());
    p.drawRect(QRectF(l, cy - 1, r - l, 2));
    p.setBrush(isEnabled() ? onLayerMark() : textOff());
    p.drawRect(QRectF(xl, cy - 1, xh - xl, 2));
    for (const auto &[x, handle] : {std::pair{xl, 0}, std::pair{xh, 1}}) {
        const bool lit = (pressed_ || hasFocus()) && focusedHandle_ == handle;
        p.setPen(QPen(bg2(), 1));
        p.setBrush(!isEnabled() ? textOff() : lit ? text() : text2());
        p.drawEllipse(QPointF(x, cy), kHandleRadius, kHandleRadius);
    }
    if (hasFocus()) { // keyboard focus ring
        p.setBrush(Qt::NoBrush);
        p.setPen(QPen(accent(), 1));
        p.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), radius, radius);
    }
}

void LiquidityRangeSlider::mousePressEvent(QMouseEvent *event) {
    if (event->button() != Qt::LeftButton || !model_) return QWidget::mousePressEvent(event);
    const double position = positionAt(event->position().x());
    // The nearer handle takes the press (the model picks the same one).
    focusedHandle_ = std::abs(position - model_->liqLow()) <= std::abs(position - model_->liqHigh()) ? 0 : 1;
    pressed_ = true;
    setFocus(Qt::MouseFocusReason);
    model_->liquidityPress(-1, position);
    update();
    event->accept();
}

void LiquidityRangeSlider::mouseMoveEvent(QMouseEvent *event) {
    if (!pressed_ || !model_) return QWidget::mouseMoveEvent(event);
    model_->liquidityMove(positionAt(event->position().x()));
    event->accept();
}

void LiquidityRangeSlider::mouseReleaseEvent(QMouseEvent *event) {
    if (!pressed_ || !model_) return QWidget::mouseReleaseEvent(event);
    pressed_ = false;
    model_->liquidityRelease(positionAt(event->position().x()));
    update();
    event->accept();
}

void LiquidityRangeSlider::hideEvent(QHideEvent *event) {
    QWidget::hideEvent(event);
    if (!pressed_) return;
    pressed_ = false;
    if (model_) model_->liquidityCancel();
}

void LiquidityRangeSlider::keyPressEvent(QKeyEvent *event) {
    if (pressed_) return event->accept(); // the mouse owns this edit until release
    if (!model_ || !rowIsCurrent()) return event->ignore(); // the menu's current row is another one
    const int key = event->key();
    if (key == Qt::Key_Home || key == Qt::Key_End || key == Qt::Key_Space) {
        focusedHandle_ = key == Qt::Key_Home ? 0 : key == Qt::Key_End ? 1 : 1 - focusedHandle_;
        update();
        return event->accept();
    }
    const int direction = key == Qt::Key_Right || key == Qt::Key_PageUp     ? 1
                          : key == Qt::Key_Left || key == Qt::Key_PageDown ? -1
                                                                            : 0;
    if (!direction) return event->ignore(); // Up, Down, Return, Escape: the menu's
    const bool big = (event->modifiers() & Qt::ShiftModifier) || key == Qt::Key_PageUp || key == Qt::Key_PageDown;
    model_->liquidityStep(focusedHandle_, direction, big);
    event->accept();
}

void LiquidityRangeSlider::focusInEvent(QFocusEvent *event) {
    QWidget::focusInEvent(event);
    update();
}

void LiquidityRangeSlider::focusOutEvent(QFocusEvent *event) {
    QWidget::focusOutEvent(event);
    update();
}
