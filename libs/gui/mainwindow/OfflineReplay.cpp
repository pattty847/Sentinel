#include "OfflineReplay.hpp"
#include "LogString.hpp"
#include "SentinelLogging.hpp"
#include "config/AgentHostMode.hpp"
#include "config/ConfigTypes.hpp"
#include <QCoreApplication>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QMainWindow>
#include <QMessageBox>
#include <QPointer>
#include <QProcess>
#include <QSettings>
#include <QStatusBar>
#include <QThread>

namespace {
constexpr auto kTitle = "Offline BTC replay";
constexpr int kNoticeMs = 8000;

// Detached: closing either window leaves the other one running.
bool startDetached(const QString& program, const QStringList& arguments) {
    QProcess process;
    process.setProgram(program);
    process.setArguments(arguments);
    // It has its own log file, and must not hold this process's terminal or sockets.
    process.setStandardInputFile(QProcess::nullDevice());
    process.setStandardOutputFile(QProcess::nullDevice());
    process.setStandardErrorFile(QProcess::nullDevice());
#ifdef Q_OS_UNIX
    process.setUnixProcessParameters(QProcess::UnixProcessFlag::CloseFileDescriptors);
#endif
    qint64 pid = 0;
    const bool started = process.startDetached(&pid);
    if (started) sLog_App("offline replay started: pid=" << pid);
    else sLog_Error("offline replay did not start: " << process.errorString());
    return started;
}
} // namespace

bool isolateOfflineReplay(const QString& dir, ClientConfig& config, QString* error) {
    // No forbidden roots: they protect a directory an agent names. This one is new and private.
    if (!AgentHostMode::activate(dir, {}, error)) return false;
    config.gui.apiPort = 0;
    qunsetenv("SENTINEL_GUI_API_PORT"); // it would win over the config
    // The replay's status line is in UTC: show the axis in UTC too.
    QSettings(QSettings::defaultFormat(), QSettings::UserScope, "Sentinel", "SentinelTerminal")
        .setValue("heatmap/main/timeZoneId", "UTC");
    return true;
}

OfflineReplayLauncher::OfflineReplayLauncher(QMainWindow* window) : start(startDetached), window_(window) {}

OfflineReplayLauncher::~OfflineReplayLauncher() {
    cancelled_ = true;
    if (thread_) thread_->wait();
}

void OfflineReplayLauncher::open() {
    if (busy_) return;
    busy_ = true;
    window_->statusBar()->showMessage("Offline BTC replay: choose input.bin, the Coinbase BTC-USD recording of 17-18 Dec 2026");
    const QPointer<OfflineReplayLauncher> alive(this); // the dialog runs an event loop
    const QString path = QFileDialog::getOpenFileName(window_, "Choose input.bin: Coinbase BTC-USD, 17-18 Dec 2026", {},
                                                      "Replay recording (*.bin);;All files (*)");
    if (!alive) return;
    if (path.isEmpty()) {
        busy_ = false;
        window_->statusBar()->showMessage("Offline BTC replay cancelled: no file chosen", kNoticeMs);
        return;
    }
    check(path);
}

void OfflineReplayLauncher::check(const QString& path) {
    window_->statusBar()->showMessage("Offline BTC replay: checking the recording");
    const auto refusal = std::make_shared<QString>();
    thread_.reset(QThread::create([this, path, refusal, pinned = recording] {
        *refusal = ExecutionTape::load(path, pinned, [this] { return cancelled_.load(); }).error;
    }));
    connect(thread_.get(), &QThread::finished, this, [this, path, refusal] { finish(path, *refusal); });
    thread_->start();
}

void OfflineReplayLauncher::finish(const QString& path, const QString& refusal) {
    const QString file = QDir::toNativeSeparators(path);
    QString problem;
    if (!refusal.isEmpty()) {
        sLog_Warning("offline replay refused: file=" << sentinel::logging::logString(path.toStdString(), 256) << " reason=" << refusal);
        const QFileInfo info(path);
        problem = !info.isFile() || !info.isReadable()
            ? QStringLiteral("Cannot read this file:\n%1\n\nCheck that it is still there and that its drive is connected, then try again.").arg(file)
            : QStringLiteral("This is not the approved recording:\n%1\n(%2)\n\nThe replay opens only input.bin, the corrected "
                             "Coinbase BTC-USD recording of 17-18 December 2026. Choose that file from Tools again.").arg(file, refusal);
    } else if (!start(QCoreApplication::applicationFilePath(), {kOfflineBtcReplayFlag, path})) {
        problem = QStringLiteral("The recording is correct, but its window could not be started. See the Sentinel log.");
    }
    busy_ = false;
    window_->statusBar()->showMessage(problem.isEmpty() ? "Offline BTC replay opens in its own window"
                                                        : "Offline BTC replay not opened", kNoticeMs);
    if (!problem.isEmpty()) QMessageBox::warning(window_, kTitle, problem);
}
