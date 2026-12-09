#include "LiquidityRangeSlider.hpp"
#include "HeaderStripModel.hpp"
#include "themes/HeaderMenuStyle.hpp"
#include <QAccessible>
#include <QAccessibleWidget>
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

QMenu *menuOf(const QAction *action) {
    for (QObject *object : action->associatedObjects())
        if (auto *menu = qobject_cast<QMenu *>(object)) return menu;
    return nullptr;
}

// The slider: one Slider, its value the focused handle's size.
class SliderAccessible final : public QAccessibleWidget, public QAccessibleValueInterface {
public:
    explicit SliderAccessible(LiquidityRangeSlider *slider) : QAccessibleWidget(slider, QAccessible::Slider) {}
    LiquidityRangeSlider *slider() const { return static_cast<LiquidityRangeSlider *>(widget()); }
    void *interface_cast(QAccessible::InterfaceType type) override {
        if (type == QAccessible::ValueInterface) return static_cast<QAccessibleValueInterface *>(this);
        return QAccessibleWidget::interface_cast(type);
    }
    QAccessibleInterface *parent() const override {
        if (QAction *row = slider()->row()) return QAccessible::queryAccessibleInterface(row);
        return QAccessibleWidget::parent();
    }
    QString text(QAccessible::Text t) const override {
        auto *model = slider()->model();
        if (t == QAccessible::Name)
            return slider()->focusedHandle() == 0 ? QStringLiteral("Liquidity range, low handle (press for the high handle)")
                                                  : QStringLiteral("Liquidity range, high handle (press for the low handle)");
        if (t == QAccessible::Value && model) return model->liqText();
        if (t == QAccessible::Description && model) return model->liqToolTip();
        return QAccessibleWidget::text(t);
    }
    // QAccessibleValueInterface: base-asset sizes on the ends of the track.
    QVariant currentValue() const override {
        auto *model = slider()->model();
        if (!model) return {};
        return slider()->focusedHandle() == 0 ? model->liquidityRange().low() : model->liquidityRange().high();
    }
    // A drag (this slider's or the strip's) owns the range until it ends: the accessible edits wait,
    // as every key but Escape does (keyPressEvent). A handle switch mid-drag would announce the
    // other handle while the drag still moves and commits the pressed one.
    bool dragging() const {
        auto *model = slider()->model();
        return slider()->dragging() || (model && model->liquidityRange().dragging());
    }
    void setCurrentValue(const QVariant &value) override {
        auto *model = slider()->model();
        if (!model || !value.canConvert<double>() || dragging()) return;
        const double position = model->liquidityRange().positionOf(value.toDouble());
        model->liquidityPress(slider()->focusedHandle(), position);
        model->liquidityRelease(position);
    }
    QVariant maximumValue() const override {
        return slider()->model() ? QVariant(slider()->model()->liquidityRange().endHi()) : QVariant();
    }
    QVariant minimumValue() const override {
        return slider()->model() ? QVariant(slider()->model()->liquidityRange().endLo()) : QVariant();
    }
    QVariant minimumStepSize() const override { return 0.0; } // log steps: increase/decrease
    // Actions: the keyboard steps, and press for the handle switch. Only standard actions: Qt's
    // Cocoa bridge (qcocoaaccessibility.mm, getTranslatedAction) drops a custom action name, so
    // VoiceOver could not reach the high handle through one. Press is Space on a focused slider.
    QStringList actionNames() const override {
        return QStringList{increaseAction(), decreaseAction(), pressAction()} + QAccessibleWidget::actionNames();
    }
    QString localizedActionDescription(const QString &name) const override {
        if (name == increaseAction()) return QStringLiteral("Raise the focused handle one step");
        if (name == decreaseAction()) return QStringLiteral("Lower the focused handle one step");
        if (name == pressAction())
            return slider()->focusedHandle() == 0 ? QStringLiteral("Switch to the high handle")
                                                  : QStringLiteral("Switch to the low handle");
        return QAccessibleWidget::localizedActionDescription(name);
    }
    void doAction(const QString &name) override {
        auto *model = slider()->model();
        const bool edit = name == pressAction() || name == increaseAction() || name == decreaseAction();
        if (edit && dragging()) return;
        if (name == pressAction()) return slider()->setFocusedHandle(1 - slider()->focusedHandle());
        if (model && (name == increaseAction() || name == decreaseAction()))
            return model->liquidityStep(slider()->focusedHandle(), name == increaseAction() ? 1 : -1, false);
        QAccessibleWidget::doAction(name);
    }
};

// The menu row: an item whose one child is the slider (Qt's own QWidgetAction item is a leaf).
class RowAccessible final : public QAccessibleInterface {
public:
    explicit RowAccessible(LiquidityRangeRow *row) : row_(row) {}
    bool isValid() const override { return row_ && row_->slider(); }
    QObject *object() const override { return row_; }
    QWindow *window() const override {
        auto *menu = row_ ? menuOf(row_) : nullptr;
        return menu ? menu->windowHandle() : nullptr;
    }
    QAccessibleInterface *parent() const override {
        auto *menu = row_ ? menuOf(row_) : nullptr;
        return menu ? QAccessible::queryAccessibleInterface(menu) : nullptr;
    }
    QAccessibleInterface *child(int index) const override {
        return index == 0 && isValid() ? QAccessible::queryAccessibleInterface(row_->slider()) : nullptr;
    }
    int childCount() const override { return isValid() ? 1 : 0; }
    int indexOfChild(const QAccessibleInterface *child) const override {
        return isValid() && child && child->object() == row_->slider() ? 0 : -1;
    }
    QAccessibleInterface *childAt(int x, int y) const override {
        auto *slider = child(0);
        return slider && slider->rect().contains(x, y) ? slider : nullptr;
    }
    QString text(QAccessible::Text t) const override {
        if (!row_) return {};
        if (t == QAccessible::Name) return row_->text();
        if (t == QAccessible::Value && row_->slider() && row_->slider()->model()) return row_->slider()->model()->liqText();
        return {};
    }
    void setText(QAccessible::Text, const QString &) override {}
    QRect rect() const override {
        auto *menu = row_ ? menuOf(row_) : nullptr;
        if (!menu) return {};
        const QRect local = menu->actionGeometry(row_);
        return QRect(menu->mapToGlobal(local.topLeft()), local.size());
    }
    QAccessible::Role role() const override { return QAccessible::MenuItem; }
    QAccessible::State state() const override {
        QAccessible::State s;
        if (!row_) return s;
        auto *menu = menuOf(row_);
        s.disabled = !row_->isEnabled();
        s.invisible = !menu || !menu->isVisible();
        s.focusable = true;
        s.active = menu && menu->activeAction() == row_;
        return s;
    }

private:
    QPointer<LiquidityRangeRow> row_;
};

QAccessibleInterface *accessibleFactory(const QString &className, QObject *object) {
    if (className == QLatin1String("LiquidityRangeSlider"))
        return new SliderAccessible(static_cast<LiquidityRangeSlider *>(object));
    if (className == QLatin1String("LiquidityRangeRow")) return new RowAccessible(static_cast<LiquidityRangeRow *>(object));
    return nullptr;
}

void installAccessibleFactory() {
    static const bool installed = (QAccessible::installFactory(accessibleFactory), true);
    (void)installed;
}
} // namespace

LiquidityRangeRow::LiquidityRangeRow(QObject *parent, LiquidityRangeSlider *slider) : QWidgetAction(parent), slider_(slider) {
    installAccessibleFactory();
}

void LiquidityRangeSlider::setFocusedHandle(int handle) {
    handle = handle == 0 ? 0 : 1;
    if (focusedHandle_ == handle) return;
    focusedHandle_ = handle;
    update();
    if (QAccessible::isActive()) {
        QAccessibleEvent name(this, QAccessible::NameChanged);
        QAccessible::updateAccessibility(&name);
        QAccessibleValueChangeEvent value(this, focusedHandle_ == 0 ? model_->liquidityRange().low() : model_->liquidityRange().high());
        QAccessible::updateAccessibility(&value);
    }
}

LiquidityRangeSlider::LiquidityRangeSlider(HeaderStripModel *model, QWidget *parent) : QWidget(parent), model_(model) {
    setObjectName("liquidityRangeSlider");
    setCursor(Qt::PointingHandCursor);
    setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    setFixedSize(sizeHint());
    setFocusPolicy(Qt::StrongFocus);
    installAccessibleFactory();
    if (model_) {
        connect(model_, &HeaderStripModel::rangeChanged, this, [this] {
            setToolTip(model_->liqToolTip());
            update();
            if (QAccessible::isActive()) {
                const auto &range = model_->liquidityRange();
                QAccessibleValueChangeEvent value(this, focusedHandle_ == 0 ? range.low() : range.high());
                QAccessible::updateAccessibility(&value);
            }
        });
        connect(model_, &HeaderStripModel::liquidityDragAborted, this, [this] {
            pressed_ = false;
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
    setFocusedHandle(std::abs(position - model_->liqLow()) <= std::abs(position - model_->liqHigh()) ? 0 : 1);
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
    if (pressed_) {
        // The mouse owns this edit until release; Escape ends it unchanged.
        if (event->key() == Qt::Key_Escape && model_) model_->liquidityAbort();
        return event->accept();
    }
    if (!model_ || !rowIsCurrent()) return event->ignore(); // the menu's current row is another one
    const int key = event->key();
    if (key == Qt::Key_Home || key == Qt::Key_End || key == Qt::Key_Space) {
        setFocusedHandle(key == Qt::Key_Home ? 0 : key == Qt::Key_End ? 1 : 1 - focusedHandle_);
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
