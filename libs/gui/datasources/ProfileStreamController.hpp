#pragma once
#include "ProfileDataCache.hpp"
#include "flow/FlowChunkClient.hpp"
#include "protocol/SentinelStreamClient.hpp"
#include "models/SessionCalendar.hpp"
#include <QTimer>
#include <atomic>

// GUI-thread consumer of a shared FlowChunkClient. All slab assembly/folds run
// on that service's worker. Cancellation is checked between slabs; publications
// use a GUI relay with a weak receiver, so destruction never waits for a fold. IDs 1/2 belong to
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
    // Naked levels on or off: the worker scans revisits only while on.
    void setLevels(bool on);
    // Compose again with unchanged inputs: a session finished by the clock alone (naked levels
    // go only to finished sessions). Cached folds are reused.
    void recompose() { schedule(); }
    // The worker's clock for finished sessions (empty: the wall clock); tests inject one.
    void setClock(std::function<int64_t()> clock);
    void unsubscribe(const QString& symbol);
    void onDisconnected();
    void onServerConfigReceived();
    void onFlowBarsReceived(SentinelStreamClient::FlowBatchPtr);
    void onFlowLiveFailed(quint64, const QString&);
    void onFlowLiveDropped(quint64, const QString&, int64_t);
    ProfileSnapshotPtr snapshot() const { return snapshot_; }
    quint64 wantId() const { return wantId_; }
    // Existing client.mem timer calls from GUI; only the worker reads the cache.
    // Off: no queued work. On: at most one outstanding sample, returned as scalars.
    void sampleMemory();
signals:
    void profilesChanged();
    void memorySampled(ProfileDataCache::MemoryApprox bytes);
private:
    friend struct ProfileStreamControllerTest;
    void advance();
    void retitle(); // republishes the current results under the current titles_
    void applyTitles(ProfileSnapshot&) const;
    void refresh();
    void startLive();
    void resetLive(bool unsubscribe);
    void schedule();
    sentinel::flow::FlowChunkClient& service_;
    Hooks hooks_;
    std::shared_ptr<ProfileDataCache> work_;
    ProfileSnapshotPtr snapshot_ = std::make_shared<const ProfileSnapshot>();
    const quint64 wantId_;
    quint64 generation_ = 0, subscription_ = 0, calendarBuilds_ = 0;
    std::shared_ptr<std::atomic<quint64>> token_ = std::make_shared<std::atomic<quint64>>(0);
    QMetaObject::Connection hidden_, revised_, stored_, failed_;
    QTimeZone zone_;
    SessionCalendar::Unit unit_ = SessionCalendar::Unit::Day;
    QString symbol_;
    std::vector<sentinel::profile::ProfileSpec> specs_;
    std::vector<std::string> titles_; // one per spec
    QTimer timer_, retry_;
    int retryMs_ = 100;
    bool levels_ = false;
    bool memoryPending_ = false;
    bool configReady_ = false, availabilityReady_ = false, composing_ = false, dirty_ = false;
};
