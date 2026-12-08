#pragma once
#include "render/profile/ProfileState.hpp"
#include <QObject>

namespace chart {
// GUI-only settings block; render sync copies the plain presentation values.
class ProfileLookSettings final : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString measure READ measure WRITE setMeasure NOTIFY changed)
    Q_PROPERTY(QColor outsideColor READ outsideColor WRITE setOutsideColor NOTIFY changed)
    Q_PROPERTY(QColor valueAreaColor READ valueAreaColor WRITE setValueAreaColor NOTIFY changed)
    Q_PROPERTY(QColor pocColor READ pocColor WRITE setPocColor NOTIFY changed)
public:
    explicit ProfileLookSettings(profile_render::Presentation& presentation) : presentation_(presentation) {}
    QString measure() const { return presentation_.measure == profile_render::Measure::Time ? "time" : "volume"; }
    void setMeasure(const QString& value) {
        if (value != "time" && value != "volume") return;
        if (value == measure()) return;
        presentation_.measure = value == "time" ? profile_render::Measure::Time : profile_render::Measure::Volume;
        emit changed();
    }
    QColor outsideColor() const { return presentation_.colors[0]; }
    QColor valueAreaColor() const { return presentation_.colors[1]; }
    QColor pocColor() const { return presentation_.colors[2]; }
    void setOutsideColor(const QColor& value) { setColor(0, value); }
    void setValueAreaColor(const QColor& value) { setColor(1, value); }
    void setPocColor(const QColor& value) { setColor(2, value); }
signals:
    void changed();
private:
    void setColor(size_t index, const QColor& value) {
        if (!value.isValid() || presentation_.colors[index] == value) return;
        presentation_.colors[index] = value;
        emit changed();
    }
    profile_render::Presentation& presentation_;
};
} // namespace chart
