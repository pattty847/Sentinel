#pragma once
#include "datasources/ProfileStreamController.hpp"
#include <QJsonObject>
#include <QPointer>

class IGridDataSource;
namespace chart {
class ChartViewController;
// Data-only chart feed. No layer, render mailbox or old TPO/VP coupling.
class ProfileFeed final : public QObject {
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
    QJsonObject snapshot();
    static QJsonObject resultJson(const ProfileResult&);
private:
    bool enabled_ = false;
    Ports ports_;
    QPointer<ProfileStreamController> controller_;
    SessionCalendar::Unit unit_ = SessionCalendar::Unit::Day;
    QTimer timer_;
};
} // namespace chart
