#pragma once
// Tools > Open Offline BTC Tick Replay: the ordinary window's side (choose the recording, check
// it, start a second sentinel-gui process) and the settings isolation of that second process.
// The two share nothing but the file path, so a replay cannot disturb the live window.
#include "datasources/EventReplayFeed.hpp"
#include <QObject>
#include <atomic>
#include <functional>
#include <memory>

struct ClientConfig;
class QMainWindow;
class QThread;

// Start-up of the replay process, before any QSettings use: settings and caches go to `dir`
// (fresh and private to this run) and the Agent API is off, whatever the config or environment say.
bool isolateOfflineReplay(const QString& dir, ClientConfig& config, QString* error);

// Main thread only; the check of the file runs on its own thread.
class OfflineReplayLauncher : public QObject {
public:
    explicit OfflineReplayLauncher(QMainWindow* window);
    ~OfflineReplayLauncher() override;
    // Asks for the file. Only the approved recording starts a replay. Ignored while a request is open.
    void open();

    // Replaced by tests.
    ExecutionTapeIdentity recording = approvedBtcReplay({}).identity;
    std::function<bool(const QString& program, const QStringList& arguments)> start;

private:
    void check(const QString& path);
    void finish(const QString& path, const QString& refusal);

    QMainWindow* window_;
    std::unique_ptr<QThread> thread_;
    std::atomic<bool> cancelled_{false};
    bool busy_ = false;
};
