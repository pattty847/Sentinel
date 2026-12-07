#include "ProfileStreamController.hpp"
#include "profile/ProfileTicks.hpp"
#include "servermodel/Hmc2Store.hpp"
#include "SentinelLogging.hpp"
#include "LogString.hpp"
#include <QSemaphore>
#include <atomic>
namespace p = sentinel::profile;
namespace f = sentinel::flow;
namespace w = protocol::chunks;
namespace { std::atomic<quint64> nextWant{3}; }

ProfileStreamController::ProfileStreamController(f::FlowChunkClient& service, Hooks hooks, size_t budget)
    : service_(service), hooks_(std::move(hooks)), work_(std::make_shared<ProfileDataCache>(budget)),
      wantId_(nextWant.fetch_add(1)) {
    timer_.setSingleShot(true); timer_.setInterval(50);
    retry_.setSingleShot(true);
    connect(&timer_, &QTimer::timeout, this, &ProfileStreamController::refresh);
    connect(&retry_, &QTimer::timeout, this, &ProfileStreamController::startLive);
    auto& fetch = service_.fetcher();
    const auto changed = [this](const w::Key& key) {
        if (key.instrument == "coinbase:" + symbol_.toStdString() && key.channel == "flow.rows" &&
            key.levelMs == p::MinuteMs) schedule();
    };
    connect(&fetch, &f::FlowChunkFetcher::chunkStored, this, changed, Qt::QueuedConnection);
    connect(&fetch, &f::FlowChunkFetcher::chunkHidden, this, changed, Qt::QueuedConnection);
    connect(&fetch, &f::FlowChunkFetcher::chunkRevised, this, changed, Qt::QueuedConnection);
    connect(&fetch, &f::FlowChunkFetcher::availabilityChanged, this, [this](const w::Availability& a) {
        if (a.instrument != "coinbase:" + symbol_.toStdString()) return;
        availabilityReady_ = true;
        service_.queued([work = work_, symbol = symbol_.toStdString(), from = a.liveFromMs](auto&) {
            work->retention(symbol, from);
        });
        startLive(); schedule();
    }, Qt::QueuedConnection);
    connect(&fetch, &f::FlowChunkFetcher::storeCleared, this, [this] {
        ++generation_; resetLive(true); availabilityReady_ = false;
        service_.queued([work = work_](auto&) { work->clear(); });
        snapshot_ = std::make_shared<const ProfileSnapshot>();
        emit profilesChanged(); schedule();
    }, Qt::QueuedConnection);
}
ProfileStreamController::~ProfileStreamController() {
    timer_.stop(); retry_.stop();
    if (subscription_) hooks_.unsubscribe(subscription_);
    QSemaphore drained;
    service_.queued([id = wantId_, &drained](auto& fetch) { fetch.release(id); drained.release(); });
    drained.acquire();
}
std::vector<p::ProfileSpec> ProfileStreamController::specs(int64_t from, int64_t to,
                                                         const QTimeZone& zone, SessionCalendar::Unit unit) {
    std::vector<p::ProfileSpec> out;
    if (from < recording::kHmc2MinMs || to > recording::kHmc2EndMs || to <= from) return out;
    const SessionCalendar calendar(zone);
    const auto first = calendar.neighbours(from, unit);
    const auto last = calendar.neighbours(to - 1, unit);
    if (!first[0].isValid() || !last[2].isValid()) return out;
    for (auto range = first[0]; range.startMs < last[2].endMs; range = calendar.containing(range.endMs, unit)) {
        if (!range.isValid() || range.startMs % p::MinuteMs || range.endMs % p::MinuteMs) return {};
        out.push_back({range.startMs, range.endMs, p::DefaultPeriodLen});
    }
    return out;
}
void ProfileStreamController::setViewport(const QString& symbol, int64_t from, int64_t to,
                                          const QTimeZone& zone, SessionCalendar::Unit unit) {
    auto ranges = specs(from, to, zone, unit);
    const auto grid = p::productGrid(symbol.toStdString());
    const bool allowed = hooks_.permitted(symbol);
    if (!grid || !allowed) ranges.clear();
    if (symbol == symbol_ && ranges == specs_) return;
    const bool selectionChanged = symbol != symbol_;
    ++generation_;
    if (selectionChanged || ranges.empty()) { resetLive(true); availabilityReady_ = false; }
    symbol_ = symbol; specs_ = std::move(ranges);
    auto empty = std::make_shared<ProfileSnapshot>(); empty->symbol = symbol.toStdString();
    if (!grid) empty->error = "unknown_product: no frozen profile tick";
    else if (!allowed) empty->error = "profile symbol is not permitted";
    else if (specs_.empty()) empty->error = "profile viewport or calendar is unavailable";
    snapshot_ = std::move(empty); emit profilesChanged();
    const auto id = wantId_;
    if (specs_.empty()) service_.queued([id, work = work_](auto& fetch) {
        work->cancelSelection(); fetch.release(id);
    });
    else {
        f::FlowChunkWant want{"coinbase:" + symbol.toStdString(), "flow.rows", p::MinuteMs,
            std::max<int64_t>(recording::kHmc2MinMs, specs_.front().t0),
            std::min<int64_t>(recording::kHmc2EndMs, specs_.back().t1), 0, false};
        service_.queued([this, id, want, work = work_, generation = generation_](auto& fetch) {
            fetch.want(id, want);
            const auto availability = fetch.availability(want.instrument);
            if (availability) work->retention(want.instrument.substr(9), availability->liveFromMs);
            QMetaObject::invokeMethod(this, [this, generation, ready = bool(availability)] {
                if (generation != generation_) return;
                availabilityReady_ = ready; startLive();
            }, Qt::QueuedConnection);
        });
    }
    schedule(); startLive();
}
void ProfileStreamController::clearSelection() {
    ++generation_; resetLive(true); availabilityReady_ = false;
    symbol_.clear(); specs_.clear(); timer_.stop(); dirty_ = false;
    snapshot_ = std::make_shared<const ProfileSnapshot>();
    service_.queued([id = wantId_, work = work_](auto& fetch) { work->cancelSelection(); fetch.release(id); });
    emit profilesChanged();
}
void ProfileStreamController::unsubscribe(const QString& symbol) {
    if (symbol == symbol_) clearSelection();
}
void ProfileStreamController::schedule() {
    dirty_ = true;
    if (!timer_.isActive()) timer_.start();
}
void ProfileStreamController::refresh() {
    timer_.stop();
    if (composing_ || specs_.empty() || !hooks_.permitted(symbol_)) return;
    composing_ = true; dirty_ = false;
    const auto generation = generation_;
    const auto grid = *p::productGrid(symbol_.toStdString());
    service_.queued([this, work = work_, cache = &service_.cache(), generation, grid, ranges = specs_](auto&) {
        auto out = std::make_shared<ProfileSnapshot>();
        try { *out = work->compose(grid, ranges, *cache); }
        catch (const std::exception& e) {
            out->symbol = grid.symbol; out->error = e.what();
            sLog_Warning("Profile assembly refused symbol=" << sentinel::logging::logString(grid.symbol)
                         << " reason=" << sentinel::logging::logString(e.what(), 256));
        }
        QMetaObject::invokeMethod(this, [this, generation, out = std::move(out)] {
            composing_ = false;
            if (generation == generation_) { snapshot_ = out; emit profilesChanged(); }
            if (dirty_) schedule();
        }, Qt::QueuedConnection);
    });
}
void ProfileStreamController::resetLive(bool unsubscribe) {
    if (subscription_ && unsubscribe) hooks_.unsubscribe(subscription_);
    subscription_ = 0; retry_.stop(); retryMs_ = 100;
    service_.queued([work = work_](auto&) { work->resetLive(); });
}
void ProfileStreamController::startLive() {
    if (!configReady_ || !availabilityReady_ || specs_.empty() || subscription_ || retry_.isActive() ||
        !hooks_.connected() || !hooks_.permitted(symbol_)) return;
    service_.queued([work = work_](auto&) { work->resetLive(); });
    subscription_ = hooks_.subscribe(symbol_);
}
void ProfileStreamController::onDisconnected() {
    configReady_ = availabilityReady_ = false;
    ++generation_; resetLive(false); schedule();
}
void ProfileStreamController::onServerConfigReceived() { configReady_ = true; startLive(); schedule(); }
void ProfileStreamController::onFlowBarsReceived(SentinelStreamClient::FlowBatchPtr batch) {
    if (!batch || !subscription_ || batch->id != subscription_ || batch->secondHistory) return;
    if (batch->replayReady) {
        retryMs_ = 100;
        service_.queued([work = work_, symbol = symbol_.toStdString(), from = batch->liveFromMs](auto&) {
            work->retention(symbol, from);
        });
    } else {
        if (batch->symbol != symbol_ || batch->timeframeMs != p::MinuteMs) return;
        service_.queued([work = work_, batch](auto&) {
            for (const auto& r : batch->bars) work->live(batch->symbol.toStdString(), {r.bar, r.revision, r.complete, false});
        });
    }
    schedule();
}
void ProfileStreamController::onFlowLiveFailed(quint64 id, const QString& message) {
    if (!id || id != subscription_) return;
    subscription_ = 0;
    sLog_Warning("Profile live retry symbol=" << sentinel::logging::logString(symbol_.toStdString())
                 << " reason=" << sentinel::logging::logString(message.toStdString(), 256));
    service_.queued([work = work_](auto&) { work->resetLive(); });
    retry_.start(retryMs_); retryMs_ = std::min(5000, retryMs_ * 2); schedule();
}
void ProfileStreamController::onFlowLiveDropped(quint64 id, const QString& symbol, int64_t tf) {
    if (!id || id != subscription_ || symbol != symbol_ || tf != p::MinuteMs) return;
    hooks_.unsubscribe(id); onFlowLiveFailed(id, "incomplete replay");
}
