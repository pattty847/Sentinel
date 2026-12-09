#pragma once
#include "render/profile/ProfileState.hpp"
#include "models/SessionCalendar.hpp"
#include <QObject>

namespace chart {
// GUI-only settings block; render sync copies the plain presentation values.
class ProfileLookSettings final : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString measure READ measure WRITE setMeasure NOTIFY changed)
    Q_PROPERTY(QColor outsideColor READ outsideColor WRITE setOutsideColor NOTIFY changed)
    Q_PROPERTY(QColor valueAreaColor READ valueAreaColor WRITE setValueAreaColor NOTIFY changed)
    Q_PROPERTY(QColor pocColor READ pocColor WRITE setPocColor NOTIFY changed)
    Q_PROPERTY(QString look READ look WRITE setLook NOTIFY changed)
    Q_PROPERTY(int periodMinutes READ periodMinutes WRITE setPeriodMinutes NOTIFY changed)
    Q_PROPERTY(QString session READ session WRITE setSession NOTIFY changed)
    Q_PROPERTY(QString squares READ squares WRITE setSquares NOTIFY changed)
    Q_PROPERTY(QString naked READ naked WRITE setNaked NOTIFY changed)
public:
    explicit ProfileLookSettings(profile_render::Presentation& presentation) : presentation_(presentation) {}
    QString measure() const { return presentation_.measure == profile_render::Measure::Time ? "time" : "volume"; }
    void setMeasure(const QString& value) {
        if (value != "time" && value != "volume") return;
        if (value == measure()) return;
        presentation_.measure = value == "time" ? profile_render::Measure::Time : profile_render::Measure::Volume;
        emit changed();
    }
    // "tpo" (squares, letters, histogram; blocks when zoomed far out) or "blocks".
    QString look() const { return presentation_.look == profile_render::Look::Tpo ? "tpo" : "blocks"; }
    void setLook(const QString& value) {
        if ((value != "tpo" && value != "blocks") || value == look()) return;
        presentation_.look = value == "tpo" ? profile_render::Look::Tpo : profile_render::Look::Blocks;
        emit changed();
    }
    // TPO square width: 15 (default) or 30 minutes; statistics stay on the engine's periods.
    int periodMinutes() const { return int(presentation_.periodMs / 60000); }
    void setPeriodMinutes(int minutes) {
        if ((minutes != 15 && minutes != 30) || minutes == periodMinutes()) return;
        presentation_.periodMs = int64_t(minutes) * 60000;
        emit changed();
    }
    // The same width as the header and settings name it: "15m" or "30m".
    QString squares() const { return periodMinutes() == 30 ? QStringLiteral("30m") : QStringLiteral("15m"); }
    void setSquares(const QString& value) {
        if (value == "15m") setPeriodMinutes(15);
        else if (value == "30m") setPeriodMinutes(30);
    }
    // Naked levels: "off" (default), "poc", or "all" (POC, VAH and VAL). Computed with every
    // publication; switching only changes what is drawn.
    QString naked() const {
        return presentation_.naked == profile_render::Naked::Poc ? QStringLiteral("poc")
             : presentation_.naked == profile_render::Naked::All ? QStringLiteral("all") : QStringLiteral("off");
    }
    void setNaked(const QString& value) {
        if ((value != "off" && value != "poc" && value != "all") || value == naked()) return;
        presentation_.naked = value == "poc" ? profile_render::Naked::Poc
                            : value == "all" ? profile_render::Naked::All : profile_render::Naked::Off;
        emit changed();
    }
    // The session each profile covers: "day" (default), "week" (from Monday) or "month" in the
    // chart time zone, or "sessions" (Asia, London, New York on their cities' clocks). A change
    // asks the feed for new sessions.
    SessionCalendar::Unit unit() const { return unit_; }
    QString session() const { return QString::fromLatin1(SessionCalendar::unitName(unit_)); }
    void setSession(const QString& value) {
        const auto unit = SessionCalendar::unitFromName(value);
        if (!unit || *unit == unit_) return;
        unit_ = *unit;
        emit sessionChanged();
        emit changed();
    }
    // The TPO style (its style store) and the buy/sell bar colours.
    void setTpoLook(const tpo::StyleModel& look, const tpo::Rgba& buy, const tpo::Rgba& sell) {
        if (presentation_.tpoLook == look && presentation_.buyColor == buy && presentation_.sellColor == sell) return;
        presentation_.tpoLook = look; presentation_.buyColor = buy; presentation_.sellColor = sell;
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
    void sessionChanged();
private:
    void setColor(size_t index, const QColor& value) {
        if (!value.isValid() || presentation_.colors[index] == value) return;
        presentation_.colors[index] = value;
        emit changed();
    }
    profile_render::Presentation& presentation_;
    SessionCalendar::Unit unit_ = SessionCalendar::Unit::Day;
};
} // namespace chart
