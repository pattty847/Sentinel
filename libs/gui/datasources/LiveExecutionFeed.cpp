#include "LiveExecutionFeed.hpp"
#include "IGridDataSource.hpp"
#include "LiveExecutionSession.hpp"
#include <QDateTime>
#include <QPointer>
#include <QThread>
#include <QTimer>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <utility>

namespace {
using Session = LiveExecutionSession;
const QString Product = QStringLiteral("BTC-USD");
constexpr int64_t HourMs = sentinel::marketdata::ExecutionVolumeGroups::HourMs;

quint64 nextRequestId() {
    static std::atomic<quint64> next{1};
    auto id = next.fetch_add(1, std::memory_order_relaxed);
    if (!id) id = next.fetch_add(1, std::memory_order_relaxed);
    return id;
}

struct Worker final : QObject {
    Session session;
};
} // namespace

struct LiveExecutionFeed::Impl {
    struct Request {
        quint64 generation, id;
        Window window;
        int64_t due;
    };

    LiveExecutionFeed& owner;
    QPointer<IGridDataSource> source;
    Clock clock;
    QObject receiver;
    QThread thread;
    Worker* worker = nullptr;
    QMetaObject::Connection trades;
    QTimer flush, deadline, hour;
    Session::Batch input;
    bool dirty = false, busy = false;
    int64_t hourSeen = -1; // the UTC hour of the last batch handed to the worker
    quint64 revision = 0;
    std::optional<Request> queued, issued;

    Impl(LiveExecutionFeed& feed, IGridDataSource* data, Clock c)
        : owner(feed), source(data), clock(std::move(c)) {
        if (!clock.utcMs) clock.utcMs = [] { return QDateTime::currentMSecsSinceEpoch(); };
        if (!clock.monotonicMs) clock.monotonicMs = [] {
            using namespace std::chrono;
            return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
        };
        flush.setSingleShot(true);
        deadline.setSingleShot(true);
        deadline.setTimerType(Qt::PreciseTimer);
        connect(&flush, &QTimer::timeout, &receiver, [this] { dispatch(); });
        connect(&deadline, &QTimer::timeout, &owner, &LiveExecutionFeed::onClock);
        // A late wake would leave a finished hour's remainder on screen.
        hour.setSingleShot(true);
        hour.setTimerType(Qt::PreciseTimer);
        connect(&hour, &QTimer::timeout, &owner, &LiveExecutionFeed::onHour);
        if (!source) return;
        connect(source, &QObject::destroyed, &receiver, [this] {
            issued.reset();
            if (input.lease) retire(Stream::Unavailable, Problem::SourceLost);
        });
        connect(source, &IGridDataSource::connectionStatusChanged, &receiver, [this](bool up) {
            if (up) return;
            issued.reset();
            if (input.lease) retire(Stream::Disconnected);
        });
        connect(source, &IGridDataSource::subscriptionRefused, &receiver, [this](const QString& symbol) {
            if (symbol == Product && input.lease) retire(Stream::Revoked);
        });
        connect(source, &IGridDataSource::tradeHistoryReceived, &receiver,
                [this](SentinelStreamClient::TradeHistoryPtr page) {
            if (!page || !issued || page->req != issued->id || page->symbol != "BTC-USD" ||
                page->startMs != issued->window.from || page->endMs != issued->window.to) return;
            reply({.page = std::move(page)});
        });
        connect(source, &IGridDataSource::tradeHistoryFailed, &receiver,
                [this](quint64 id, const QString& error) {
            if (issued && issued->id == id) reply({.error = error.left(4096).toStdString()});
        });
    }

    ~Impl() {
        // The worker never waits for the GUI. The queued-return context stays
        // alive through join; its destructor removes any undelivered callback.
        thread.quit();
        thread.wait();
    }

    bool connected() const {
        return source && source->thread() == owner.thread() &&
            source->connectionState().value_or(source->isConnectionActive());
    }

    bool select(quint64 generation, Selection selection, bool fresh) {
        const bool valid = selection.mode == Mode::Volume
            ? selection.ticks == 0 && selection.satoshis == OneBtc
            : selection.mode == Mode::Ticks && selection.satoshis == 0 &&
                (selection.ticks == 10 || selection.ticks == 100 || selection.ticks == 1000);
        if (!connected() || generation <= input.generation || (fresh && input.lease) ||
            (!fresh && !input.lease) || !valid) return false;
        if (fresh) {
            input.lease = generation;
            input.detached.reset();
            // The source already delivers on the GUI thread. Install this tap
            // before the first request and fence queued calls from old leases.
            trades = connect(source, &IGridDataSource::tradeReceived, &receiver,
                             [this, generation](const Trade& t) {
                if (generation != input.lease || t.product_id != "BTC-USD") return;
                if (input.trades.size() == MaxBatch) return retire(Stream::Unavailable, Problem::Pressure);
                if (t.trade_id.size() > protocol::SentinelProtocol::kTradeHistoryMaxIdBytes)
                    return retire(Stream::Unavailable, Problem::UnsafePosition);
                input.trades.push_back(t);
                schedule();
            });
        }
        input.generation = generation;
        input.selection = selection;
        input.reply.reset();
        queued.reset();
        arm();
        armHour();
        schedule();
        return true;
    }

    void schedule() {
        dirty = true;
        if (!busy && !flush.isActive()) flush.start(0);
    }

    void dispatch() {
        if (busy || !dirty) return;
        dirty = false;
        if (!worker) {
            if (!input.lease) return;
            worker = new Worker;
            worker->moveToThread(&thread);
            connect(&thread, &QThread::finished, worker, &QObject::deleteLater);
            thread.start();
        }
        // One work item, including its return delivery, can be in flight.
        // A stalled peer leaves only one bounded GUI batch and one page.
        busy = true;
        Session::Batch batch{input.lease, input.generation, input.selection, clock.utcMs(), input.detached,
                             std::exchange(input.trades, {}), std::exchange(input.reply, {})};
        hourSeen = batch.utcMs >= 0 ? batch.utcMs / HourMs : -1;
        QMetaObject::invokeMethod(worker, [this, batch = std::move(batch)] {
            auto out = worker->session.apply(batch);
            QMetaObject::invokeMethod(&receiver, [this, generation = batch.generation, out = std::move(out)]() mutable {
                deliver(generation, std::move(out));
            }, Qt::QueuedConnection);
        }, Qt::QueuedConnection);
    }

    void publish(Change change) {
        change.revision = ++revision;
        emit owner.changed(std::make_shared<const Change>(std::move(change)));
    }

    void publish(VolumeChange change) {
        change.revision = ++revision;
        emit owner.volumeChanged(std::make_shared<const VolumeChange>(std::move(change)));
    }

    void deliver(quint64 generation, Session::Output out) {
        busy = false;
        if (dirty) schedule();
        if (!input.lease || input.generation != generation) return;
        if (out.change.status.stream == Stream::Unavailable ||
            out.volume.status.stream == Stream::Unavailable) cancel();
        else if (out.request) {
            queued = Request{generation, 0, out.request->window, clock.monotonicMs() + out.request->delayMs};
            arm();
        }
        // The worker fills exactly one of them, by the selection's mode.
        if (out.change.generation) publish(std::move(out.change));
        if (out.volume.generation) publish(std::move(out.volume));
    }

    void cancel() {
        disconnect(trades);
        deadline.stop();
        hour.stop();
        queued.reset();
        input.lease = 0;
        input.reply.reset();
        input.trades.clear();
        // TRD1 has no cancellation message. Keep a superseded wire request
        // occupying the slot until its reply, disconnect or original deadline.
        if (worker) schedule();
    }

    void retire(Stream stream, Problem problem = Problem::None) {
        cancel();
        if (input.selection.mode == Mode::Volume) {
            VolumeChange change;
            change.reset = true;
            change.generation = input.generation;
            change.satoshis = input.selection.satoshis;
            change.status.stream = stream;
            change.status.problem = problem;
            return publish(std::move(change));
        }
        Change change;
        change.reset = true;
        change.generation = input.generation;
        change.ticks = input.selection.ticks;
        change.status.stream = stream;
        change.status.problem = problem;
        publish(std::move(change));
    }

    // Only a volume selection has a clock-dependent projection. The wake is
    // for the next UTC hour and is independent of the request deadline.
    void armHour() {
        hour.stop();
        if (!input.lease || input.selection.mode != Mode::Volume) return;
        const auto now = clock.utcMs();
        if (now >= 0) hour.start(int(HourMs - now % HourMs)); // 1 ms to one hour
    }

    void onHour() {
        if (!input.lease || input.selection.mode != Mode::Volume) return;
        if (!connected()) return retire(Stream::Disconnected);
        // An early or repeated wake, or a batch that already carried the new
        // hour, schedules nothing. The worker only ever withdraws on this.
        const auto now = clock.utcMs();
        if (now >= 0 && now / HourMs != hourSeen) schedule();
        armHour();
    }

    void arm() {
        deadline.stop();
        if (!input.lease || (!issued && !queued)) return;
        const auto due = issued ? issued->due : queued->due;
        deadline.start(int(std::clamp<int64_t>(due - clock.monotonicMs(), 0, TimeoutMs)));
    }

    void reply(Session::Reply result) {
        const auto generation = issued->generation;
        issued.reset();
        if (input.lease && generation == input.generation) {
            input.reply = std::move(result);
            schedule();
        }
        arm();
    }

    void onClock() {
        if (!input.lease) return;
        if (!connected()) return retire(Stream::Disconnected);
        const auto now = clock.monotonicMs();
        if (issued) {
            if (now >= issued->due) reply({.timedOut = true});
            else arm();
            return;
        }
        if (!queued || now < queued->due) return arm();
        issued = std::exchange(queued, {});
        issued->id = nextRequestId();
        issued->due = now + TimeoutMs;
        arm(); // even a silent default source has an independent deadline
        source->requestTradeHistory(Product, issued->window.from, issued->window.to, issued->id);
    }
};

LiveExecutionFeed::LiveExecutionFeed(IGridDataSource* source, QObject* parent, Clock clock)
    : QObject(parent), impl_(std::make_unique<Impl>(*this, source, std::move(clock))) {}
LiveExecutionFeed::~LiveExecutionFeed() = default;

bool LiveExecutionFeed::confirmBtcLease(quint64 generation, uint32_t ticks) {
    return impl_->select(generation, Selection::everyTicks(ticks), true);
}

bool LiveExecutionFeed::retune(quint64 generation, uint32_t ticks) {
    return impl_->select(generation, Selection::everyTicks(ticks), false);
}

bool LiveExecutionFeed::confirmBtcLease(quint64 generation, Selection selection) {
    return impl_->select(generation, selection, true);
}

bool LiveExecutionFeed::retune(quint64 generation, Selection selection) {
    return impl_->select(generation, selection, false);
}

bool LiveExecutionFeed::setViewport(quint64 generation, std::optional<IdRange> detached) {
    auto& input = impl_->input;
    if (!input.lease || input.generation != generation || (detached && !Session::validViewport(*detached)))
        return false;
    if (input.detached != detached) {
        input.detached = detached;
        impl_->schedule();
    }
    return true;
}

void LiveExecutionFeed::stop() { impl_->retire(Stream::Stopped); }
void LiveExecutionFeed::revokeLease() { impl_->retire(Stream::Revoked); }
void LiveExecutionFeed::sequenceDiscontinuity() { impl_->retire(Stream::Unavailable, Problem::Discontinuity); }
void LiveExecutionFeed::onClock() { impl_->onClock(); }
void LiveExecutionFeed::onHour() { impl_->onHour(); }

LiveExecutionFeed::Probe LiveExecutionFeed::probe() const {
    Probe p{impl_->busy, !impl_->busy && !impl_->dirty && !impl_->flush.isActive(), {}, {}};
    if (impl_->deadline.isActive()) p.requestWakeMs = impl_->deadline.interval();
    if (impl_->hour.isActive()) p.hourWakeMs = impl_->hour.interval();
    return p;
}
