#pragma once
#include "ProfileDataCache.hpp"
#include "flow/FlowChunkClient.hpp"
#include "protocol/SentinelStreamClient.hpp"
#include "models/SessionCalendar.hpp"
#include <QTimer>

// GUI-thread consumer of a shared FlowChunkClient. All slab assembly/folds run
// on that service's worker. Destroy this consumer before the service; its final
// queue barrier retires publications before QObject teardown. IDs 1/2 belong to
// FlowStreamController; each profile consumer allocates its own ID starting at 3.
class ProfileStreamController final : public QObject {
    Q_OBJECT
public:
    struct Hooks {
        std::function<bool(const QString&)> permitted;
        std::function<bool()> connected;
        std::function<quint64(const QString&)> subscribe;
        std::function<void(quint64)> unsubscribe;
    };
    ProfileStreamController(sentinel::flow::FlowChunkClient&, Hooks, size_t slabBudget = 64ull << 20);
    ~ProfileStreamController() override;
    void setViewport(const QString&, int64_t from, int64_t to, const QTimeZone&,
                     SessionCalendar::Unit unit = SessionCalendar::Unit::Day);
    static std::vector<sentinel::profile::ProfileSpec> specs(int64_t from, int64_t to, const QTimeZone&,
                                                           SessionCalendar::Unit);
    void clearSelection();
    void unsubscribe(const QString& symbol);
    void onDisconnected();
    void onServerConfigReceived();
    void onFlowBarsReceived(SentinelStreamClient::FlowBatchPtr);
    void onFlowLiveFailed(quint64, const QString&);
    void onFlowLiveDropped(quint64, const QString&, int64_t);
    ProfileSnapshotPtr snapshot() const { return snapshot_; }
    quint64 wantId() const { return wantId_; }
signals:
    void profilesChanged();
private:
    friend struct ProfileStreamControllerTest;
    void refresh();
    void startLive();
    void resetLive(bool unsubscribe);
    void schedule();
    sentinel::flow::FlowChunkClient& service_;
    Hooks hooks_;
    std::shared_ptr<ProfileDataCache> work_;
    ProfileSnapshotPtr snapshot_ = std::make_shared<const ProfileSnapshot>();
    const quint64 wantId_;
    quint64 generation_ = 0, subscription_ = 0;
    QString symbol_;
    std::vector<sentinel::profile::ProfileSpec> specs_;
    QTimer timer_, retry_;
    int retryMs_ = 100;
    bool configReady_ = false, availabilityReady_ = false, composing_ = false, dirty_ = false;
};
