#include "LiquidityRangeSlider.hpp"
#include "SentinelLogging.hpp"
#include "themes/ThemePalette.hpp"
#include <QMouseEvent>
#include <QKeyEvent>
#include <QFocusEvent>
#include <QPainter>
#include <algorithm>

namespace {
constexpr double kHandleRadius = 6;
} // namespace

LiquidityRangeSlider::LiquidityRangeSlider(QWidget *parent) : QWidget(parent) {
    setObjectName("liquidityRangeSlider");
    setMouseTracking(false);
    setCursor(Qt::PointingHandCursor);
    setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    setFocusPolicy(Qt::StrongFocus);
    setAccessibleName("Liquidity range, base-asset size per heatmap cell");
    refreshTip();
}

void LiquidityRangeSlider::setBaseUnit(const QString &unit) {
    if (unit.isEmpty() || unit == baseUnit_) return;
    baseUnit_ = unit;
    refreshTip();
}

void LiquidityRangeSlider::shareScale(LiquidityRangeScale *scale) {
    scale_ = scale ? scale : &own_;
    refresh();
}

void LiquidityRangeSlider::refresh() {
    refreshTip();
    update();
}

void LiquidityRangeSlider::setDomain(double lo, double hi) {
    if (scale_->setDomain(lo, hi)) update();
}

void LiquidityRangeSlider::setValues(double low, double high) {
    if (!scale_->setValues(low, high)) return;
    refreshTip();
    update();
}

double LiquidityRangeSlider::trackLeft() const { return kHandleRadius + 1; }
double LiquidityRangeSlider::trackRight() const { return std::max(trackLeft() + 1, width() - kHandleRadius - 1); }

double LiquidityRangeSlider::xOf(double value) const {
    return trackLeft() + scale_->positionOf(value) * (trackRight() - trackLeft());
}

double LiquidityRangeSlider::positionAt(double x) const {
    return std::clamp((x - trackLeft()) / (trackRight() - trackLeft()), 0.0, 1.0);
}

double LiquidityRangeSlider::valueAt(double x) const { return scale_->valueAt(positionAt(x)); }

void LiquidityRangeSlider::paintEvent(QPaintEvent *) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    const double cy = height() / 2.0;
    const double l = trackLeft(), r = trackRight(), xl = xOf(low()), xh = xOf(high());
    p.setPen(Qt::NoPen);
    p.setBrush(theme::textOff()); // hidden below the low handle
    p.drawRoundedRect(QRectF(l, cy - 2, r - l, 4), 2, 2);
    QLinearGradient ramp(xl, 0, xh, 0); // colour ramp between the handles
    ramp.setColorAt(0, theme::sel());
    ramp.setColorAt(1, theme::accent());
    p.setBrush(ramp);
    p.drawRect(QRectF(xl, cy - 2, xh - xl, 4));
    p.setBrush(theme::accent()); // saturated above the high handle
    p.drawRect(QRectF(xh, cy - 2, r - xh, 4));
    for (const auto &[x, handle] : {std::pair{xl, Handle::Low}, std::pair{xh, Handle::High}}) {
        p.setPen(QPen(theme::bg0(), 1.5));
        p.setBrush(scale_->active() == handle || (hasFocus() && focusedHandle_ == handle) ? theme::text() : theme::text3());
        p.drawEllipse(QPointF(x, cy), kHandleRadius, kHandleRadius);
    }
    if (hasFocus()) {
        p.setBrush(Qt::NoBrush);
        p.setPen(QPen(theme::selLine(), 1));
        p.drawRoundedRect(rect().adjusted(0, 0, -1, -1), 3, 3);
    }
}

void LiquidityRangeSlider::mousePressEvent(QMouseEvent *event) {
    if (event->button() != Qt::LeftButton) return QWidget::mousePressEvent(event);
    const double x = event->position().x();
    focusedHandle_ = scale_->press(positionAt(x));
    setFocus(Qt::MouseFocusReason);
    moveActive(x);
    event->accept();
}

void LiquidityRangeSlider::keyPressEvent(QKeyEvent *event) {
    if (dragging()) {
        event->accept();
        return; // The mouse owns this transaction until release.
    }
    if (event->key() == Qt::Key_Home || event->key() == Qt::Key_End || event->key() == Qt::Key_Space) {
        if (event->key() == Qt::Key_Space)
            focusedHandle_ = focusedHandle_ == Handle::Low ? Handle::High : Handle::Low;
        else focusedHandle_ = event->key() == Qt::Key_Home ? Handle::Low : Handle::High;
        update();
        event->accept();
        return;
    }
    int direction = 0;
    if (event->key() == Qt::Key_Right || event->key() == Qt::Key_Up || event->key() == Qt::Key_PageUp)
        direction = 1;
    else if (event->key() == Qt::Key_Left || event->key() == Qt::Key_Down || event->key() == Qt::Key_PageDown)
        direction = -1;
    if (!direction) return QWidget::keyPressEvent(event);
    const bool big = event->modifiers() & Qt::ShiftModifier || event->key() == Qt::Key_PageUp ||
                     event->key() == Qt::Key_PageDown;
    if (scale_->step(focusedHandle_, direction, big)) {
        refreshTip();
        update();
        emit rangeEdited(low(), high(), true);
    }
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

void LiquidityRangeSlider::mouseMoveEvent(QMouseEvent *event) {
    if (!dragging()) return QWidget::mouseMoveEvent(event);
    moveActive(event->position().x());
    event->accept();
}

void LiquidityRangeSlider::mouseReleaseEvent(QMouseEvent *event) {
    if (!dragging()) return QWidget::mouseReleaseEvent(event);
    moveActive(event->position().x());
    scale_->release();
    sLog_App("ui: liquidity range low=" << low() << " high=" << high());
    emit rangeEdited(low(), high(), true);
    update();
    event->accept();
}

void LiquidityRangeSlider::moveActive(double x) {
    const bool changed = scale_->moveTo(positionAt(x));
    refreshTip();
    update();
    if (changed) emit rangeEdited(low(), high(), false);
}

void LiquidityRangeSlider::refreshTip() {
    const QString tip = scale_->toolTip(baseUnit_);
    setToolTip(tip);
    setAccessibleDescription(tip);
}
