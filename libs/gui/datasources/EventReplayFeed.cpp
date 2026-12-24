#include "EventReplayFeed.hpp"
#include "EventReplaySession.hpp"
#include "chart/core/ExecutionAxis.hpp"
#include "SentinelLogging.hpp"
#include <QElapsedTimer>
#include <QWaitCondition>
#include <algorithm>
#include <cmath>

namespace {
constexpr int kStepMs = 50;
constexpr double kMinSpeed = 0.1, kMaxSpeed = 1000;

class ReplaySubscription final : public EquitySubscription {
public:
    explicit ReplaySubscription(EventReplayOptions options) : options_(std::move(options)) {}
    bool retune(quint64 id, qint64 interval) override {
        QMutexLocker lock(&mutex_);
        pending_ = Selection{id, interval};
        wake_.wakeAll();
        return true;
    }

private:
    struct Selection { quint64 id = 0; qint64 interval = 0; };

    std::optional<Selection> nextSelection() {
        QMutexLocker lock(&mutex_);
        if (!pending_) wake_.wait(&mutex_, kStepMs);
        return std::exchange(pending_, std::nullopt);
    }

    void run() override {
        const auto loaded = ExecutionTape::load(options_.path, options_.identity, [this] { return isInterruptionRequested(); });
        if (isInterruptionRequested()) return;
        if (!loaded.tape) {
            sLog_Error("event replay refused: " << loaded.error);
            emit status("Offline replay refused: " + loaded.error);
            return;
        }
        sLog_App("event replay input verified: executions=" << loaded.tape->size()
                 << " gap=" << loaded.tape->gap().has_value() << " speed=" << options_.speed);
        EventReplaySession session(loaded.tape);
        const int64_t from = std::max(options_.fromMs, loaded.tape->windowStart());
        session.advanceTo(from);
        QElapsedTimer elapsed;
        elapsed.start();
        quint64 id = 0;
        while (!isInterruptionRequested()) {
            if (const auto selection = nextSelection()) {
                id = selection->id;
                emit page(id, session.select(chart::ExecutionAxis::executions(selection->interval)));
                emit note(id, session.status().text());
            }
            if (id == 0) continue;
            const size_t before = session.arrived();
            const auto bars = session.advanceTo(from + int64_t(double(elapsed.elapsed()) * options_.speed));
            if (session.arrived() == before) continue;
            if (session.status().trust == EventReplayStatus::Trust::Failed) emit page(id, {});
            else if (!bars.empty()) emit extended(id, bars);
            emit note(id, session.status().text());
        }
    }

    EventReplayOptions options_;
    QMutex mutex_;
    QWaitCondition wake_;
    std::optional<Selection> pending_;
};

class ReplayFeed final : public EquityFeed {
public:
    explicit ReplayFeed(EventReplayOptions options) : options_(std::move(options)) {}
    std::vector<int64_t> intervals() const override { return chart::ExecutionAxis::intervals(); }
    EquitySubscription* create(const QString&, int64_t) const override { return new ReplaySubscription(options_); }

private:
    EventReplayOptions options_;
};

// Each setter returns whether it took the value.
bool setHash(EventReplayOptions& out, const QString& value) {
    out.identity.sha256 = QByteArray::fromHex(value.toLatin1());
    return value.size() == 64 && out.identity.sha256.toHex() == value.toLatin1().toLower();
}
bool setOrigin(EventReplayOptions& out, const QString& value) {
    bool id = false, rank = false;
    out.identity.originId = value.section(':', 0, 0).toULongLong(&id);
    out.identity.originRank = value.section(':', 1).toULongLong(&rank);
    return id && rank && out.identity.originId > 0;
}
bool setFrom(EventReplayOptions& out, const QString& value) {
    bool ok = false;
    out.fromMs = value.toLongLong(&ok);
    return ok && out.fromMs > 0;
}
bool setSpeed(EventReplayOptions& out, const QString& value) {
    bool ok = false;
    out.speed = value.toDouble(&ok);
    return ok && std::isfinite(out.speed) && out.speed >= kMinSpeed && out.speed <= kMaxSpeed;
}
bool setPath(EventReplayOptions& out, const QString& value) {
    out.path = value;
    return !value.isEmpty();
}
} // namespace

EventReplayOptions approvedBtcReplay(const QString& path) {
    return {path,
            {QByteArray::fromHex("dfa1a683f660caaaaadc56e1b77df4879b8e46b5bd256096d6461c588c571367"), 1'191'892'826, 10'000'037},
            1'797'602'400'000, 20, true};
}

std::optional<EventReplayOptions> parseEventReplay(const QStringList& arguments, QString* error) {
    struct Option { const char* name; bool (*set)(EventReplayOptions&, const QString&); bool required; };
    static constexpr Option options[] = {{"--event-replay", setPath, true},
                                         {"--event-replay-sha256", setHash, true},
                                         {"--event-replay-origin", setOrigin, true},
                                         {"--event-replay-from", setFrom, false},
                                         {"--event-replay-speed", setSpeed, false}};
    const bool requested = std::any_of(arguments.begin(), arguments.end(),
                                       [](const QString& a) { return a.startsWith("--event-replay"); });
    const auto approved = arguments.count(kOfflineBtcReplayFlag);
    if (!requested && approved == 0) return std::nullopt;
    const auto fail = [error](const QString& why) {
        if (error) *error = why;
        return std::nullopt;
    };
    if (approved > 0) {
        const QString path = arguments.value(arguments.indexOf(kOfflineBtcReplayFlag) + 1);
        if (requested || approved != 1 || path.isEmpty() || path.startsWith("--"))
            return fail(kOfflineBtcReplayFlag + " takes one file and no --event-replay option");
        return approvedBtcReplay(path);
    }
    EventReplayOptions out;
    qsizetype known = 0;
    for (const auto& option : options) {
        const QString name = QString::fromLatin1(option.name);
        const auto count = arguments.count(name);
        known += count;
        if (count == 0 && !option.required) continue;
        const auto at = arguments.indexOf(name);
        if (count != 1 || at + 1 >= arguments.size() || !option.set(out, arguments[at + 1]))
            return fail(name + (count == 0 ? " is required" : " has an invalid value"));
    }
    if (known != std::count_if(arguments.begin(), arguments.end(),
                               [](const QString& a) { return a.startsWith("--event-replay"); }))
        return fail("unknown --event-replay option");
    return out;
}

std::unique_ptr<EquityFeed> makeEventReplayFeed(EventReplayOptions options) {
    return std::make_unique<ReplayFeed>(std::move(options));
}
