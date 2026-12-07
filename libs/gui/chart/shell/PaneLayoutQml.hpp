#pragma once
#include "chart/core/PaneLayout.hpp"
#include "chart/core/FlowFooter.hpp"
#include <QObject>
#include <QtQml/qqmlregistration.h>

namespace chart {
// Fixed pane composition for the chart host. Height/minimum arithmetic lives in
// the Qt-free policy; this adapter only publishes the resulting extents to QML.
class PaneLayoutQml : public QObject {
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(double availableHeight READ availableHeight WRITE setAvailableHeight NOTIFY changed)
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
    double cvdHeight() const { return cvd_; }
    bool footerEnabled() const { return footer_; }
    double priceHeight() const { return extent(1).height; }
    double cvdTop() const { return extent(2).top; }
    double actualCvdHeight() const { return extent(2).height; }
    double footerTop() const { return extent(3).top; }
    double footerHeight() const { return extent(3).height; }
    void setAvailableHeight(double value) { assign(height_, value); }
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
        std::vector<PaneSpec> panes{{1, 0, 80, true, true}};
        if (cvd_ > 0) panes.push_back({2, cvd_, std::min(cvd_, 24.0), false, true});
        if (footer_) panes.push_back({3, FlowFooterLayout::height, FlowFooterLayout::height, false, false});
        layout_.setPanes(std::move(panes));
        extents_ = layout_.layout(height_);
        emit changed();
    }
    PaneLayout layout_;
    std::vector<PaneExtent> extents_;
    double height_ = 0, cvd_ = 0;
    bool footer_ = false;
};
} // namespace chart
