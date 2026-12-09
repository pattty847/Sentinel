#pragma once
#include "datasources/ProfileStreamController.hpp"
#include <QJsonObject>
#include <QPointer>

class IGridDataSource;
namespace chart {
class ChartViewController;
class ProfileLookSettings;
// GUI-thread feed; immutable snapshots are published to the independent profile layer.
class ProfileFeed final : public QObject {
    Q_OBJECT
public:
    struct Ports {
        std::function<QString()> symbol;
        std::function<std::pair<int64_t, int64_t>()> window;
        std::function<QTimeZone()> zone;
    };
    ProfileFeed();
    ~ProfileFeed() override;
    void bind(ChartViewController&);
    void bindSource(IGridDataSource&);
    void setPorts(Ports ports) { ports_ = std::move(ports); }
    void setController(ProfileStreamController*);
    void setUnit(SessionCalendar::Unit);
    void setEnabled(bool);
    bool enabled() const { return enabled_; }
    void onFrameChanged();
    void refresh();
    // A session boundary passed with no new data: compose again so a finished session gets
    // its naked levels.
    void recompose() { if (enabled_ && controller_) controller_->recompose(); }
    ProfileSnapshotPtr data() const;
    void setLookSettings(ProfileLookSettings*);
    const ProfileLookSettings* lookSettings() const;
    QString measure() const;
    void setMeasure(const QString&);
    QJsonObject snapshot();
    static QJsonObject resultJson(const ProfileResult&);
signals:
    void profilesChanged();
private:
    void applyLevels();
    QPointer<ProfileLookSettings> look_;
    QMetaObject::Connection changed_;
    bool enabled_ = false;
    Ports ports_;
    QPointer<ProfileStreamController> controller_;
    SessionCalendar::Unit unit_ = SessionCalendar::Unit::Day;
    QTimer timer_;
};
} // namespace chart
