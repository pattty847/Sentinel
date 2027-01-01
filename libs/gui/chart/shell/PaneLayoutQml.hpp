#pragma once
#include "chart/core/PaneArrangement.hpp"
#include "render/ChartPaneItem.hpp"
#include <QJsonObject>
#include <QKeyEvent>
#include <QObject>
#include <QPointer>
#include <QRectF>
#include <QtQml/qqmlregistration.h>

class QMenu;
namespace chart {
// Publish the chart stack and preview a resize without changing preferences.
// PaneLayout owns the sizing and hit testing in logical pixels.
class PaneLayoutQml : public QObject {
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(double availableWidth READ availableWidth WRITE setAvailableWidth NOTIFY handlesChanged)
    Q_PROPERTY(double availableHeight READ availableHeight WRITE setAvailableHeight NOTIFY changed)
    Q_PROPERTY(double volumeHeight READ volumeHeight WRITE setVolumeHeight NOTIFY changed)
    Q_PROPERTY(double volumeTop READ volumeTop NOTIFY changed)
    Q_PROPERTY(double actualVolumeHeight READ actualVolumeHeight NOTIFY changed)
    Q_PROPERTY(double cvdHeight READ cvdHeight WRITE setCvdHeight NOTIFY changed)
    Q_PROPERTY(double rsiHeight READ rsiHeight WRITE setRsiHeight NOTIFY changed)
    Q_PROPERTY(double rsiTop READ rsiTop NOTIFY changed)
    Q_PROPERTY(double actualRsiHeight READ actualRsiHeight NOTIFY changed)
    Q_PROPERTY(bool footerEnabled READ footerEnabled WRITE setFooterEnabled NOTIFY changed)
    Q_PROPERTY(bool footerCells READ footerCells WRITE setFooterCells NOTIFY changed)
    Q_PROPERTY(double priceHeight READ priceHeight NOTIFY changed)
    Q_PROPERTY(double cvdTop READ cvdTop NOTIFY changed)
    Q_PROPERTY(double actualCvdHeight READ actualCvdHeight NOTIFY changed)
    Q_PROPERTY(double footerTop READ footerTop NOTIFY changed)
    Q_PROPERTY(double footerHeight READ footerHeight NOTIFY changed)
    Q_PROPERTY(QRectF volumeHandle READ volumeHandle NOTIFY handlesChanged)
    Q_PROPERTY(QRectF cvdHandle READ cvdHandle NOTIFY handlesChanged)
    Q_PROPERTY(QRectF rsiHandle READ rsiHandle NOTIFY handlesChanged)
    Q_PROPERTY(QString order READ order WRITE setOrder NOTIFY changed)
    Q_PROPERTY(int maximized READ maximized NOTIFY changed)
public:
    explicit PaneLayoutQml(QObject* parent = nullptr) : QObject(parent) { rebuild(); }
    double availableWidth() const { return width_; }
    double availableHeight() const { return height_; }
    double volumeHeight() const { return volume_; }
    double volumeTop() const { return extent(PaneLayout::kVolume).top; }
    double actualVolumeHeight() const { return extent(PaneLayout::kVolume).height; }
    double cvdHeight() const { return cvd_; }
    double rsiHeight() const { return rsi_; }
    double rsiTop() const { return extent(PaneLayout::kRsi).top; }
    double actualRsiHeight() const { return extent(PaneLayout::kRsi).height; }
    bool footerEnabled() const { return footer_; }
    bool footerCells() const { return cells_; }
    double priceHeight() const { return extent(PaneLayout::kPrice).height; }
    double cvdTop() const { return extent(PaneLayout::kCvd).top; }
    double actualCvdHeight() const { return extent(PaneLayout::kCvd).height; }
    double footerTop() const { return extent(PaneLayout::kFooter).top; }
    double footerHeight() const { return extent(PaneLayout::kFooter).height; }
    QRectF volumeHandle() const { return handle(PaneLayout::kVolume); }
    QRectF cvdHandle() const { return handle(PaneLayout::kCvd); }
    QRectF rsiHandle() const { return handle(PaneLayout::kRsi); }
    QString order() const { return QString::fromStdString(arrangement_.encoded()); }
    int maximized() const { return maximized_; }
    void setOrder(const QString& order) {
        if (order == this->order()) return;
        arrangement_ = PaneArrangement(order.toStdString());
        maximized_ = 0;
        rebuild();
    }
    // Only the handles are as wide as the plot. The price column can change that width because a
    // pane's height did, so a width must not announce the heights again or end a divider drag.
    // The chart view ends the drag when the chart itself is resized.
    void setAvailableWidth(double value) {
        if (!std::isfinite(value) || width_ == std::max(0.0, value)) return;
        if (width_ == 0 || value <= 0) return assign(width_, value);
        width_ = value;
        emit handlesChanged();
    }
    void setAvailableHeight(double value) { assign(height_, value); }
    void setVolumeHeight(double value) { assign(volume_, value); }
    void setCvdHeight(double value) { assign(cvd_, value); }
    void setRsiHeight(double value) { assign(rsi_, value); }
    void setFooterEnabled(bool value) { if (footer_ != value) { footer_ = value; maximized_ = 0; rebuild(); } }
    void setFooterCells(bool value) { if (cells_ != value) { cells_ = value; rebuild(); } }
    Q_INVOKABLE bool beginResize(double y, QObject* window) {
        const auto index = layout_.dividerAt(y, height_);
        if (drag_ || !index || !width_ || !window) return false;
        drag_ = PaneResize{*index, y};
        // A mouse grab alone lets the surface under the pointer handle a
        // simultaneous wheel or trackpad gesture. Guard this chart until release.
        window_ = window;
        window_->installEventFilter(this);
        return true;
    }
    Q_INVOKABLE void resizeTo(double y) {
        if (drag_ && drag_->move(layout_, y, height_)) publish();
    }
    Q_INVOKABLE void endResize(double y) {
        if (!drag_) return;
        drag_->move(layout_, y, height_);
        const auto sizes = drag_->result(layout_);
        finishGrab();
        const int volume = sizes.volume == volume_ ? 0 : sizes.volume;
        const int cvd = sizes.cvd == cvd_ ? 0 : sizes.cvd;
        const int rsi = sizes.rsi == rsi_ ? 0 : sizes.rsi;
        if (volume || cvd || rsi) {
            // The model applies the preferences together. Wait for all
            // bindings before laying out the price pane and footer again.
            committing_ = true;
            QJsonObject patch;
            if (volume) patch.insert("volumePanePx", volume);
            if (cvd) patch.insert("cvdStripPx", cvd);
            if (rsi) patch.insert("rsiStripPx", rsi);
            emit patchRequested(patch);
            committing_ = false;
        }
        rebuild();
    }
    Q_INVOKABLE void cancelResize() { if (drag_) rebuild(); }
    Q_INVOKABLE void toggleMaximized(int id) {
        maximized_ = maximized_ == id ? 0 : id;
        rebuild();
    }
    Q_INVOKABLE void restore() {
        if (!maximized_) return;
        maximized_ = 0;
        rebuild();
    }
    Q_INVOKABLE void movePane(int id, int direction) {
        if (maximized_ || drag_) return;
        const auto next = arrangement_.moved(layout_, id, direction);
        if (next) emit patchRequested({{"paneOrder", QString::fromStdString(next->encoded())}});
    }
    Q_INVOKABLE void resizeBy(int id, int delta) {
        const auto index = dividerAbove(id);
        if (!index || drag_) return;
        drag_ = PaneResize{*index, 0};
        endResize(-delta);
    }
    Q_INVOKABLE void openMenu(ChartPaneItem* pane, QPointF global, bool keyboard);
signals:
    void changed();
    void handlesChanged();
    void patchRequested(const QJsonObject& patch);
    void settingsRequested(ChartPaneItem* pane, bool keyboard);
private:
    void addIndicatorActions(QMenu*, ChartPaneItem*);
    bool eventFilter(QObject*, QEvent* event) override {
        switch (event->type()) {
        case QEvent::Wheel:
        case QEvent::NativeGesture:
            event->accept();
            return true;
        case QEvent::KeyPress:
            if (static_cast<QKeyEvent*>(event)->key() != Qt::Key_Escape) return false;
            cancelResize();
            return true;
        case QEvent::WindowDeactivate:
        case QEvent::Hide: cancelResize(); break;
        default: break;
        }
        return false;
    }
    void finishGrab() {
        if (window_) window_->removeEventFilter(this);
        window_.clear();
        drag_.reset();
    }
    void assign(double& field, double value) {
        if (!std::isfinite(value)) return;
        value = std::max(0.0, value);
        if (field == value) return;
        if ((field == 0) != (value == 0)) maximized_ = 0;
        field = value; rebuild();
    }
    PaneExtent extent(uint64_t id) const {
        for (const auto& p : extents_) if (p.id == id) return p;
        return {id, 0, 0};
    }
    QRectF handle(uint64_t below) const {
        const auto index = dividerAbove(below);
        if (!index) return {};
        const auto hit = layout_.dividerHit(*index, extents_);
        return {0, hit.top, width_, hit.height};
    }
    std::optional<size_t> dividerAbove(uint64_t below) const {
        if (maximized_) return {};
        for (size_t i = 1; i < extents_.size(); ++i)
            if (extents_[i].id == below) return i - 1;
        return {};
    }
    void rebuild() {
        if (committing_) return;
        finishGrab();
        layout_ = PaneLayout::flowLayout(height_, cvd_, footer_, volume_, rsi_,
                                          cells_ ? PaneLayout::kFooterCellsHeight : PaneLayout::kFooterHeight);
        if (!arrangement_.apply(layout_, height_, maximized_)) maximized_ = 0;
        publish();
    }
    void publish() {
        extents_ = layout_.layout(height_);
        emit changed();
        emit handlesChanged();
    }
    PaneLayout layout_;
    PaneArrangement arrangement_;
    int maximized_ = 0;
    QPointer<QObject> window_;
    std::optional<PaneResize> drag_;
    std::vector<PaneExtent> extents_;
    double width_ = 0, height_ = 0, cvd_ = 0, volume_ = 0, rsi_ = 0;
    bool footer_ = false, cells_ = false, committing_ = false;
};
} // namespace chart
