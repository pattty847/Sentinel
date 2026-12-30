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
    QTimer flush, deadline;
    Session::Batch input;
    bool dirty = false, busy = false;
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

    bool select(quint64 generation, uint32_t ticks, bool fresh) {
        if (!connected() || generation <= input.generation || (fresh && input.lease) ||
            (!fresh && !input.lease) || (ticks != 10 && ticks != 100 && ticks != 1000)) return false;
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
        input.ticks = ticks;
        input.reply.reset();
        queued.reset();
        arm();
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
        Session::Batch batch{input.lease, input.generation, input.ticks, clock.utcMs(), input.detached,
                             std::exchange(input.trades, {}), std::exchange(input.reply, {})};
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

    void deliver(quint64 generation, Session::Output out) {
        busy = false;
        if (dirty) schedule();
        if (!input.lease || input.generation != generation) return;
        if (out.change.status.stream == Stream::Unavailable) cancel();
        else if (out.request) {
            queued = Request{generation, 0, out.request->window, clock.monotonicMs() + out.request->delayMs};
            arm();
        }
        if (out.change.generation) publish(std::move(out.change));
    }

    void cancel() {
        disconnect(trades);
        deadline.stop();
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
        Change change;
        change.reset = true;
        change.generation = input.generation;
        change.ticks = input.ticks;
        change.status.stream = stream;
        change.status.problem = problem;
        publish(std::move(change));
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
    return impl_->select(generation, ticks, true);
}

bool LiveExecutionFeed::retune(quint64 generation, uint32_t ticks) {
    return impl_->select(generation, ticks, false);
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
