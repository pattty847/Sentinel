#include "ProfileStreamController.hpp"
#include "profile/ProfileTicks.hpp"
#include "servermodel/Hmc2Store.hpp"
#include "SentinelLogging.hpp"
#include "LogString.hpp"
#include <QCoreApplication>
#include <QPointer>
#include <atomic>
namespace p = sentinel::profile;
namespace f = sentinel::flow;
namespace w = protocol::chunks;
namespace {
std::atomic<quint64> nextWant{3};
// The worker never dereferences a GUI receiver. Its weak pointer is examined
// only after this relay reaches the GUI event loop, including during teardown.
template<class F> void post(QPointer<ProfileStreamController> target, F action) {
    QMetaObject::invokeMethod(QCoreApplication::instance(), [target, action = std::move(action)] {
        if (target) action(*target);
    }, Qt::QueuedConnection);
}
f::FlowChunkWant interest(const p::Grid& grid, const std::vector<p::ProfileSpec>& ranges,
                          std::vector<int64_t> hours = {}) {
    return {"coinbase:" + grid.symbol, "flow.rows", p::MinuteMs,
        std::max<int64_t>(recording::kHmc2MinMs, ranges.front().t0),
        std::min<int64_t>(recording::kHmc2EndMs, ranges.back().t1), 0, false, true, std::move(hours)};
}
}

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
            key.levelMs == p::MinuteMs) { schedule(); }
    };
    const auto invalidate = [weak = std::weak_ptr(work_)](const w::Key& key) {
        if (auto work = weak.lock()) work->invalidate(key);
    };
    stored_ = connect(&fetch, &f::FlowChunkFetcher::chunkStored, &fetch,
        [weak = std::weak_ptr(work_)](const w::Key& key) {
            if (auto work = weak.lock()) work->sourceChanged(key);
        }, Qt::DirectConnection);
    failed_ = connect(&fetch, &f::FlowChunkFetcher::chunkFailed, &fetch,
        [weak = std::weak_ptr(work_)](const w::Key& key) {
            if (auto work = weak.lock()) work->failed(key);
        }, Qt::DirectConnection);
    connect(&fetch, &f::FlowChunkFetcher::chunkFailed, this, changed, Qt::QueuedConnection);
    hidden_ = connect(&fetch, &f::FlowChunkFetcher::chunkHidden, &fetch, invalidate, Qt::DirectConnection);
    revised_ = connect(&fetch, &f::FlowChunkFetcher::chunkRevised, &fetch, invalidate, Qt::DirectConnection);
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
        advance(); resetLive(true); availabilityReady_ = false;
        service_.queued([work = work_](auto&) { work->clear(); });
        snapshot_ = std::make_shared<const ProfileSnapshot>();
        emit profilesChanged(); schedule();
    }, Qt::QueuedConnection);
}
ProfileStreamController::~ProfileStreamController() {
    timer_.stop(); retry_.stop();
    if (subscription_) hooks_.unsubscribe(subscription_);
    token_->store(UINT64_MAX);
    disconnect(hidden_); disconnect(revised_); disconnect(stored_); disconnect(failed_);
    service_.queued([id = wantId_, work = std::move(work_)](auto& fetch) { work->cancelSelection(); fetch.release(id); });
}
void ProfileStreamController::advance() { token_->store(++generation_); }
void ProfileStreamController::sampleMemory() {
    static const bool on = sentinel::logging::probeEnabled("client.mem");
    if (!on || memoryPending_) return;
    memoryPending_ = true;
    service_.queued([target = QPointer(this), work = work_](auto&) {
        const auto bytes = work->approxMemory();
        post(target, [bytes](auto& self) {
            self.memoryPending_ = false;
            emit self.memorySampled(bytes);
        });
    });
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
    const bool allowed = hooks_.permitted(symbol);
    if (allowed && symbol == symbol_ && zone == zone_ && unit == unit_ && specs_.size() >= 3 && to > from &&
        from >= specs_[1].t0 && from < specs_[1].t1 &&
        to > specs_[specs_.size()-2].t0 && to <= specs_[specs_.size()-2].t1) return;
    ++calendarBuilds_;
    auto ranges = specs(from, to, zone, unit);
    const auto grid = p::productGrid(symbol.toStdString());
    if (!grid || !allowed) ranges.clear();
    std::vector<std::string> titles;
    const SessionCalendar calendar(zone);
    for (const auto& spec : ranges) titles.push_back(calendar.title({spec.t0, spec.t1}, unit).toStdString());
    if (symbol == symbol_ && ranges == specs_) {
        // Same ranges in another zone (Honolulu and Kiritimati share midnight): only the names
        // change. The published numbers stay; no fold, no fetch.
        zone_ = zone; unit_ = unit;
        if (titles != titles_) { titles_ = std::move(titles); retitle(); }
        return;
    }
    const bool selectionChanged = symbol != symbol_;
    advance();
    if (selectionChanged || ranges.empty()) { resetLive(true); availabilityReady_ = false; }
    symbol_ = symbol; specs_ = std::move(ranges); zone_ = zone; unit_ = unit; titles_ = std::move(titles);
    if (selectionChanged || specs_.empty()) {
        auto empty = std::make_shared<ProfileSnapshot>(); empty->symbol = symbol.toStdString();
        if (!grid) empty->error = "unknown_product: no frozen profile tick";
        else if (!allowed) empty->error = "profile symbol is not permitted";
        else if (specs_.empty()) empty->error = "profile viewport or calendar is unavailable";
        snapshot_ = std::move(empty); emit profilesChanged();
    }
    const auto id = wantId_;
    if (specs_.empty()) service_.queued([id, work = work_](auto& fetch) {
        work->cancelSelection(); fetch.release(id);
    });
    else service_.queued([id, work = work_, want = interest(*grid, specs_)](auto& fetch) {
        work->follow(want.instrument.substr(9)); fetch.want(id, want, false);
    });
    schedule(); startLive();
}
void ProfileStreamController::applyTitles(ProfileSnapshot& snapshot) const {
    for (auto& result : snapshot.profiles) {
        if (!result.profile) continue;
        const auto& spec = result.profile->data().spec;
        const auto it = std::find_if(specs_.begin(), specs_.end(), [&](const auto& s) { return s.t0 == spec.t0 && s.t1 == spec.t1; });
        if (it != specs_.end()) result.title = titles_[size_t(it - specs_.begin())];
    }
}
void ProfileStreamController::retitle() {
    auto copy = std::make_shared<ProfileSnapshot>(*snapshot_);
    applyTitles(*copy);
    snapshot_ = std::move(copy);
    emit profilesChanged();
}
void ProfileStreamController::setLevels(bool on) {
    if (levels_ == on) return;
    levels_ = on;
    service_.queued([work = work_, on](auto&) { work->setLevels(on); });
    schedule(); // recompose: cached folds are reused, only the scan runs
}
void ProfileStreamController::setClock(std::function<int64_t()> clock) {
    service_.queued([work = work_, clock = std::move(clock)](auto&) { work->setClock(clock); });
}
void ProfileStreamController::clearSelection() {
    advance(); resetLive(true); availabilityReady_ = false;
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
    service_.queued([target = QPointer(this), work = work_, cache = &service_.cache(), token = token_,
                     id = wantId_, generation, grid, ranges = specs_](auto& fetch) {
        std::shared_ptr<ProfileSnapshot> out;
        const auto a = fetch.availability("coinbase:" + grid.symbol);
        const auto cancelled = [&] { return token->load() != generation; };
        try {
            if (cancelled()) throw ProfileCompositionCancelled{};
            if (a) work->availability(*a);
            if (work->knows(grid.symbol))
                out = std::make_shared<ProfileSnapshot>(work->compose(grid, ranges, *cache, cancelled));
            if (cancelled()) throw ProfileCompositionCancelled{};
            const auto blocked = [&](int64_t hour) {
                const w::Key key{"coinbase:" + grid.symbol, "flow.rows", p::MinuteMs, 1, hour};
                if (!fetch.blocked(key)) return false;
                work->failed(key); return true;
            };
            fetch.want(id, interest(grid, ranges, a ? work->pendingHours(ProfileDataCache::PendingBatch, blocked)
                                                  : std::vector<int64_t>{}), false);
            if (out) { out->chunkBytes = cache->stats().bytes; out->chunkWantedBytes = cache->stats().wantedBytes; }
        } catch (const ProfileCompositionCancelled&) { out.reset(); }
        catch (const std::exception& e) {
            out = std::make_shared<ProfileSnapshot>(); out->symbol = grid.symbol; out->error = e.what();
            sLog_Warning("Profile assembly refused symbol=" << sentinel::logging::logString(grid.symbol)
                         << " reason=" << sentinel::logging::logString(e.what(), 256));
        }
        post(target, [generation, ready = bool(a), out = std::move(out)](auto& self) {
            self.composing_ = false;
            if (generation == self.generation_) {
                self.availabilityReady_ = ready; self.startLive();
                if (out) { self.applyTitles(*out); self.snapshot_ = out; emit self.profilesChanged(); }
            }
            if (self.dirty_) self.schedule();
        });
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
    advance(); resetLive(false);
    service_.queued([work = work_](auto&) { work->resetFailures(); });
    schedule();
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
