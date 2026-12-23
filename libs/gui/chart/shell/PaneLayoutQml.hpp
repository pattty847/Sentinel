#pragma once
#include "chart/core/PaneLayout.hpp"
#include <QObject>
#include <QtQml/qqmlregistration.h>

namespace chart {
// Fixed pane composition for the chart host. Height/minimum arithmetic lives in
// the Qt-free policy; this adapter only publishes the resulting extents to QML.
class PaneLayoutQml : public QObject {
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(double availableHeight READ availableHeight WRITE setAvailableHeight NOTIFY changed)
    Q_PROPERTY(double volumeHeight READ volumeHeight WRITE setVolumeHeight NOTIFY changed)
    Q_PROPERTY(double volumeTop READ volumeTop NOTIFY changed)
    Q_PROPERTY(double actualVolumeHeight READ actualVolumeHeight NOTIFY changed)
    Q_PROPERTY(double cvdHeight READ cvdHeight WRITE setCvdHeight NOTIFY changed)
    Q_PROPERTY(bool footerEnabled READ footerEnabled WRITE setFooterEnabled NOTIFY changed)
    Q_PROPERTY(double priceHeight READ priceHeight NOTIFY changed)
    Q_PROPERTY(double cvdTop READ cvdTop NOTIFY changed)
    Q_PROPERTY(double actualCvdHeight READ actualCvdHeight NOTIFY changed)
    Q_PROPERTY(double footerTop READ footerTop NOTIFY changed)
    Q_PROPERTY(double footerHeight READ footerHeight NOTIFY changed)
public:
    explicit PaneLayoutQml(QObject* parent = nullptr) : QObject(parent) { rebuild(); }
    double availableHeight() const { return height_; }
    double volumeHeight() const { return volume_; }
    double volumeTop() const { return extent(PaneLayout::kVolume).top; }
    double actualVolumeHeight() const { return extent(PaneLayout::kVolume).height; }
    double cvdHeight() const { return cvd_; }
    bool footerEnabled() const { return footer_; }
    double priceHeight() const { return extent(PaneLayout::kPrice).height; }
    double cvdTop() const { return extent(PaneLayout::kCvd).top; }
    double actualCvdHeight() const { return extent(PaneLayout::kCvd).height; }
    double footerTop() const { return extent(PaneLayout::kFooter).top; }
    double footerHeight() const { return extent(PaneLayout::kFooter).height; }
    void setAvailableHeight(double value) { assign(height_, value); }
    void setVolumeHeight(double value) { assign(volume_, value); }
    void setCvdHeight(double value) { assign(cvd_, value); }
    void setFooterEnabled(bool value) { if (footer_ != value) { footer_ = value; rebuild(); } }
signals:
    void changed();
private:
    void assign(double& field, double value) {
        if (!std::isfinite(value)) return;
        value = std::max(0.0, value);
        if (field == value) return;
        field = value; rebuild();
    }
    PaneExtent extent(uint64_t id) const {
        for (const auto& p : extents_) if (p.id == id) return p;
        return {id, 0, 0};
    }
    void rebuild() {
        extents_ = PaneLayout::flowPanes(height_, cvd_, footer_, volume_);
        emit changed();
    }
    std::vector<PaneExtent> extents_;
    double height_ = 0, cvd_ = 0, volume_ = 0;
    bool footer_ = false;
};
} // namespace chart
