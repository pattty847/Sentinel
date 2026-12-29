#include "FlowChunkFetcher.hpp"
#include "SentinelLogging.hpp"
#include <QThread>
#include <chrono>
#include <tuple>
namespace sentinel::flow {
namespace w = protocol::chunks;
constexpr int kBackgroundTier = 3; // planFlowChunks adds 3 to every background tier
FlowChunkFetcher::FlowChunkFetcher(FlowChunkCache& c, w::Transport& t, QObject* p)
    : FlowChunkFetcher(c, t, Options{}, p) {}
FlowChunkFetcher::FlowChunkFetcher(FlowChunkCache& c, w::Transport& t, Options o, QObject* p)
    : QObject(p), cache_(c), transport_(t), options_(std::move(o)), timer_(new QTimer(this)) {
    qRegisterMetaType<w::Key>(); qRegisterMetaType<w::ReplyPtr>(); qRegisterMetaType<w::Availability>(); qRegisterMetaType<w::Failure>();
    if (!options_.nowMs) options_.nowMs = [] { return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count(); };
    options_.retryBaseMs = std::max(1, options_.retryBaseMs);
    options_.retryMaxMs = std::max(options_.retryBaseMs, options_.retryMaxMs);
    options_.timeoutMs = std::max(1, options_.timeoutMs);
    timer_->setSingleShot(true); connect(timer_, &QTimer::timeout, this, &FlowChunkFetcher::pump);
    connect(&t, &w::Transport::connected, this, [this] {
        if (online_) down(); online_ = true; subscribe(true);
    }, Qt::QueuedConnection);
    connect(&t, &w::Transport::disconnected, this, &FlowChunkFetcher::down, Qt::QueuedConnection);
    connect(&t, &w::Transport::hostChanged, this, &FlowChunkFetcher::hostChanged, Qt::QueuedConnection);
    connect(&t, &w::Transport::availability, this, &FlowChunkFetcher::onAvailability, Qt::QueuedConnection);
    connect(&t, &w::Transport::received, this, &FlowChunkFetcher::received, Qt::QueuedConnection);
    connect(&t, &w::Transport::failed, this, &FlowChunkFetcher::failed, Qt::QueuedConnection);
}
FlowChunkFetcher::~FlowChunkFetcher() {
    for (const auto& [id, r] : requests_) transport_.forget(id);
    transport_.subscribe({}); cache_.wanted({});
}
size_t FlowChunkFetcher::estimate(const Key& key) const {
    if (options_.estimateBytes) return std::max<size_t>(1, options_.estimateBytes(key));
    const auto e = cache_.inspect(key);
    return e ? std::max<size_t>(1, e->body->storageBytes) : flowChunkEstimate(key);
}
bool FlowChunkFetcher::want(ChartId chart, FlowChunkWant want, bool retryFailures) {
    Q_ASSERT(thread() == QThread::currentThread());
    if (!validWant(want)) return false;
    const auto previous = charts_.find(chart);
    if (!retryFailures && previous != charts_.end() && previous->second == want) return true;
    std::set<std::string> ids{want.instrument};
    for (const auto& [id, view] : charts_) if (id != chart) ids.insert(view.instrument);
    if (ids.size() > 8) return false;
    charts_[chart] = std::move(want);
    if (retryFailures) for (auto& [key, d] : demands_)
        if (key.instrument == charts_[chart].instrument && key.channel == charts_[chart].channel) d.failed = false;
    subscribe(); replan(); return true;
}
bool FlowChunkFetcher::blocked(const Key& key) const {
    const auto d = demands_.find(key);
    return unavailable_.contains(key) || (d != demands_.end() && d->second.failed);
}
void FlowChunkFetcher::release(ChartId chart) {
    Q_ASSERT(thread() == QThread::currentThread());
    charts_.erase(chart); subscribe(); replan();
}
void FlowChunkFetcher::subscribe(bool force) {
    std::set<std::string> ids;
    for (const auto& [id, view] : charts_) ids.insert(view.instrument);
    const std::vector<std::string> instruments(ids.begin(), ids.end());
    if (!force && subscribed_ == instruments) return;
    std::erase_if(availability_, [&](const auto& entry) { return !ids.contains(entry.first); });
    transport_.subscribe(instruments); subscribed_ = instruments;
}
void FlowChunkFetcher::schedule() {
    if (scheduled_) return; scheduled_ = true;
    QMetaObject::invokeMethod(this, [this] { scheduled_ = false; pump(); }, Qt::QueuedConnection);
}
bool FlowChunkFetcher::current(const Key& key) const {
    const auto e = cache_.inspect(key);
    const auto a = availability_.find(key.instrument);
    return e && !e->hidden && a != availability_.end() && e->epoch == a->second.epoch(key);
}
void FlowChunkFetcher::replan(bool countCacheHits) {
    for (auto& [key, d] : demands_) d.wanted = false;
    std::set<Key> wanted;
    for (const auto& [chart, view] : charts_) {
        const auto a = availability_.find(view.instrument); if (a == availability_.end()) continue;
        const auto heldKey = [this, &a, &view](Key key) {
            // Only current rows substitute for summary demand. A stale or hidden
            // rows entry must not force the smaller summary to revalidate rows.
            // Historical VWAP keeps the small summaries themselves pinned.
            if (key.channel == "flow.summary" && view.vwapAnchors.empty()) {
                auto rows = key; rows.channel = "flow.rows"; rows.priceStep = 1;
                if (current(rows) && !unavailable_.contains(rows) && a->second.contains(rows)) return rows;
            }
            return key;
        };
        // Apply the same substitution before budgeting padding: a retained rows
        // allocation can be substantially larger than a summary allocation.
        const auto plan = planFlowChunks(view, a->second, [&](const Key& k) { return estimate(heldKey(k)); }, view.padding ? PaddingBytes : 0);
        for (auto item : plan) {
            item.key = heldKey(item.key);
            auto [it, inserted] = demands_.try_emplace(item.key);
            auto& d = it->second;
            if (inserted) if (const auto b = backoffs_.find(item.key); b != backoffs_.end()) {
                if (b->second.forget > options_.nowMs()) { d.due = b->second.due; d.attempts = b->second.attempts; }
                backoffs_.erase(b);
            }
            if (!d.wanted || std::tie(item.tier, item.order) < std::tie(d.tier, d.order)) {
                d.tier = item.tier; d.order = item.order;
            }
            d.wanted = true; wanted.insert(item.key);
            if (current(item.key)) {
                if (item.tier < kBackgroundTier) cache_.read(item.key);
                if (countCacheHits) { ++stats_.cacheHits; ++burst_.hits; }
            }
        }
    }
    stats_.wanted = wanted.size(); cache_.wanted(std::move(wanted));
    dropUnwanted();
    schedule();
}
void FlowChunkFetcher::dropUnwanted() {
    const auto now = options_.nowMs();
    for (auto it = demands_.begin(); it != demands_.end();) {
        const auto& d = it->second;
        if (d.wanted || d.request) { ++it; continue; }
        if (d.attempts && !options_.legacyBackpressure) {
            if (backoffs_.size() >= kMaxRememberedBackoffs && !backoffs_.contains(it->first)) {
                std::erase_if(backoffs_, [now](const auto& e) { return e.second.forget <= now; });
                if (backoffs_.size() >= kMaxRememberedBackoffs)
                    backoffs_.erase(std::min_element(backoffs_.begin(), backoffs_.end(), [](const auto& a, const auto& b) {
                        return a.second.forget < b.second.forget; }));
            }
            backoffs_[it->first] = {d.due, std::max(d.due, now) + kBackoffMemoryMs, d.attempts};
        }
        it = demands_.erase(it);
    }
}
void FlowChunkFetcher::down() {
    timer_->stop(); online_ = false;
    for (const auto& [id, r] : requests_) transport_.forget(id);
    requests_.clear(); availability_.clear(); unavailable_.clear(); backoffs_.clear();
    stats_.inFlightChunks = stats_.inFlightBytes = 0; stats_.holdUntilMs = 0; holdLevel_ = 0;
    for (auto& [key, d] : demands_) { d.request = 0; d.held.reset(); d.due = 0; d.attempts = 0; d.failed = false; }
}
void FlowChunkFetcher::hostChanged() {
    Q_ASSERT(thread() == QThread::currentThread());
    const auto online = online_; down(); online_ = online;
    cache_.clear(); emit storeCleared();
}
std::optional<w::Availability> FlowChunkFetcher::availability(const std::string& id) const {
    const auto it = availability_.find(id); return it == availability_.end() ? std::nullopt : std::optional(it->second);
}
void FlowChunkFetcher::onAvailability(w::Availability a) {
    if (!online_) return;
    const auto old = availability_.find(a.instrument);
    std::erase_if(unavailable_, [&](const Key& k) {
        return k.instrument == a.instrument && a.contains(k) &&
            (old == availability_.end() || !old->second.contains(k) || old->second.epoch(k) != a.epoch(k));
    });
    for (auto& [key, demand] : demands_)
        if (key.instrument == a.instrument && a.contains(key) &&
            (old == availability_.end() || !old->second.contains(key) || old->second.epoch(key) != a.epoch(key)))
            demand.failed = false;
    for (const auto& key : cache_.apply(a)) emit chunkHidden(key);
    availability_[a.instrument] = a;
    // Retained chart wants count as current demand after a seal/epoch change.
    replan(); emit availabilityChanged(std::move(a));
}
void FlowChunkFetcher::pump() {
    Q_ASSERT(thread() == QThread::currentThread());
    timer_->stop(); if (!online_) return;
    dropUnwanted();
    const auto now = options_.nowMs();
    std::vector<quint64> expired;
    for (const auto& [id, r] : requests_) if (r.deadline <= now) expired.push_back(id);
    for (auto id : expired) retire({id, {}, "timeout", "chunk request deadline expired"}, false);
    std::vector<Key> pending;
    int64_t due = INT64_MAX;
    const bool held = stats_.holdUntilMs > now;
    if (held) due = std::min(due, stats_.holdUntilMs); else stats_.holdUntilMs = 0;
    for (const auto& [key, d] : demands_) {
        const auto a = availability_.find(key.instrument);
        if (!d.wanted || d.request || d.failed || unavailable_.contains(key) || a == availability_.end() ||
            !a->second.contains(key) || current(key)) continue;
        if (d.due > now) { due = std::min(due, d.due); continue; }
        if (!held) pending.push_back(key);
    }
    std::sort(pending.begin(), pending.end(), [&](const Key& a, const Key& b) {
        const auto& x = demands_.at(a); const auto& y = demands_.at(b);
        return std::tie(x.tier, x.order, a) < std::tie(y.tier, y.order, b);
    });
    std::vector<Key> admitted;
    for (const auto& key : pending) {
        // As in heatmap, admission estimates saturate at the entire budget so
        // one decoded body bigger than it can progress; actual cache bytes do not.
        const auto bytes = std::min(estimate(key), MaxBytes);
        if (stats_.inFlightChunks >= maxChunks() || bytes > MaxBytes - stats_.inFlightBytes) break;
        auto& d = demands_.at(key); d.bytes = bytes; d.held = cache_.inspect(key);
        ++stats_.inFlightChunks; stats_.inFlightBytes += bytes; admitted.push_back(key);
    }
    while (!admitted.empty()) {
        const auto first = admitted.front(); std::vector<Key> keys;
        std::vector<int64_t> starts; std::vector<std::optional<uint64_t>> hashes;
        // Only adjacent same-series keys: batching cannot promote padding ahead
        // of another chart's visible keys in the global admission order.
        auto it = admitted.begin();
        while (it != admitted.end() && it->instrument == first.instrument && it->channel == first.channel && it->levelMs == first.levelMs) {
            const auto& d = demands_.at(*it); keys.push_back(*it); starts.push_back(it->startMs);
            hashes.push_back(d.held ? std::optional(d.held->hash) : std::nullopt); ++it;
        }
        admitted.erase(admitted.begin(), it);
        const auto id = transport_.request(first, std::move(starts), std::move(hashes));
        for (const auto& k : keys) demands_.at(k).request = id;
        stats_.requested += keys.size(); burst_.requested += keys.size();
        requests_[id] = {std::move(keys), now, now + options_.timeoutMs, holdRound_};
    }
    for (const auto& [id, r] : requests_) due = std::min(due, r.deadline);
    if (due != INT64_MAX) timer_->start(int(std::clamp<int64_t>(due - now, 0, INT_MAX)));
    probe();
}
void FlowChunkFetcher::finish(const Key& key) {
    auto& d = demands_.at(key);
    if (const auto it = requests_.find(d.request); it != requests_.end()) {
        std::erase(it->second.keys, key);
        if (it->second.keys.empty()) { transport_.forget(d.request); requests_.erase(it); }
    }
    --stats_.inFlightChunks; stats_.inFlightBytes -= d.bytes;
    d.request = 0; d.held.reset();
}
void FlowChunkFetcher::received(quint64 id, w::ReplyPtr reply) {
    const auto r = requests_.find(id); if (r == requests_.end()) return;
    if (r->second.deadline <= options_.nowMs()) { retire({id, {}, "timeout", "late chunk reply"}, false); return; }
    stats_.holdUntilMs = 0; // a reply arrived: the server has a free job again
    if (!reply) { retire({id, {}, "malformed", "null chunk reply"}, false); return; }
    const auto& f = reply->frame; const auto key = w::requestKey(f.key);
    if (std::find(r->second.keys.begin(), r->second.keys.end(), key) == r->second.keys.end() || !w::matches(key, f.key)) {
        retire({id, {}, "malformed", "chunk reply key differs from request"}, false); return;
    }
    auto& d = demands_.at(key);
    const auto a = availability_.find(key.instrument);
    if (a == availability_.end() || !a->second.contains(key)) { finish(key); schedule(); return; }
    // An older queued frame is a consistent body/epoch pair, but cannot confirm
    // the new epoch. Keep the old drawn body and retry against current rules.
    if (f.epoch != a->second.epoch(key)) { retire({id, key, "busy", "epoch changed during request"}, false); return; }
    const auto previous = cache_.inspect(key);
    const auto at = d.tier >= kBackgroundTier ? FlowChunkCache::Insert::Cold : FlowChunkCache::Insert::Warm;
    if (f.kind == w::Kind::NotModified && d.held && d.held->hash == f.contentHash &&
        d.held->body->key == f.key) {
        cache_.put(key, d.held->body, f.epoch, f.contentHash, at); ++stats_.notModified;
    } else if (f.kind == w::Kind::Chunk && reply->body && reply->body->key == f.key && reply->body->epoch == f.epoch) {
        cache_.put(key, reply->body, f.epoch, f.contentHash, at); ++stats_.bodies;
    } else { retire({id, key, "malformed", "invalid decoded chunk or not_modified without held body"}, false); return; }
    burst_.bytes += reply->wireBytes; burst_.chunkReplyRttSum += options_.nowMs() - r->second.start;
    d.attempts = 0; d.due = 0; holdLevel_ = 0;
    if (previous && previous->hash != f.contentHash) emit chunkRevised(key);
    emit chunkStored(key); finish(key);
    // A newly decoded allocation replaces the cold estimate. Rebudget padding
    // immediately, even when the chart has not panned since requesting it.
    replan(false);
}
void FlowChunkFetcher::failed(w::Failure f) { retire(std::move(f), true); }
void FlowChunkFetcher::busyHold(uint64_t round) {
    // As in the heatmap fetcher: escalate once per refused round.
    if (!holdLevel_ || round == holdRound_) { ++holdRound_; holdLevel_ = std::min(holdLevel_ + 1, 16u); }
    int64_t hold = kBusyHoldMs;
    for (unsigned n = 1; n < holdLevel_ && hold < kBusyHoldMaxMs; ++n) hold = std::min(hold * 2, kBusyHoldMaxMs);
    stats_.holdUntilMs = std::max(stats_.holdUntilMs, options_.nowMs() + hold);
}
void FlowChunkFetcher::retire(w::Failure f, bool serverReply) {
    std::vector<Key> keys;
    std::optional<uint64_t> round;
    if (const auto it = requests_.find(f.requestId); it != requests_.end()) {
        round = it->second.round;
        if (it->second.deadline <= options_.nowMs()) {
            f.key.reset(); f.code = "timeout"; f.message = "chunk request deadline expired"; serverReply = false;
        }
        for (const auto& k : it->second.keys) if (!f.key || *f.key == k) keys.push_back(k);
        if (keys.empty()) keys = it->second.keys;
    } else if (!f.requestId) for (const auto& [id, r] : requests_) keys.insert(keys.end(), r.keys.begin(), r.keys.end());
    if (f.code == "malformed" && !keys.empty()) ++stats_.rejected;
    if (serverReply && round && !keys.empty() && !options_.legacyBackpressure && (f.code == "busy" || f.code == "client_overloaded")) {
        ++stats_.busy; ++burst_.busy; busyHold(*round);
    } else if (serverReply && round) {
        stats_.holdUntilMs = 0; // any other reply means a server job finished
    }
    for (const auto& key : keys) {
        auto& d = demands_.at(key); finish(key);
        if ((!f.requestId && (!f.key || *f.key != key)) || f.code == "busy" || f.code == "timeout" || f.code == "client_overloaded") {
            int64_t delay = options_.retryBaseMs;
            for (unsigned n = 0; n < d.attempts && delay < options_.retryMaxMs; ++n) delay = std::min<int64_t>(2 * delay, options_.retryMaxMs);
            if (d.attempts < 32) ++d.attempts;
            d.due = options_.nowMs() + delay; ++stats_.retries; ++burst_.retries;
        } else {
            d.failed = true;
            if (f.code == "unavailable") {
                unavailable_.insert(key); if (cache_.hide(key)) emit chunkHidden(key);
                d.failed = false; // a later reseal, not a timer, retries this key
            }
            static sentinel::log_throttle::Site warning;
            uint32_t suppressed = 0;
            if (warning.admit(2000, sentinel::log_throttle::nowMs(), suppressed)) sLog_Warning("Flow chunk failed req=" << f.requestId << " instrument=" << key.instrument
                << " start=" << key.startMs << " code=" << f.code << " message=" << f.message);
            emit chunkFailed(key, f.code, f.message);
        }
    }
    schedule();
}
void FlowChunkFetcher::probe() {
    if (stats_.inFlightChunks || (!burst_.requested && !burst_.hits && !burst_.busy)) return;
    const auto now = options_.nowMs();
    if (now - burst_.lastLog < 1000) return;
    sLog_Probe("flow.chunks.fetch", "wanted=" << stats_.wanted << " requested=" << burst_.requested
        << " cached=" << burst_.hits << " bytes=" << burst_.bytes << " busy=" << burst_.busy
        << " retries=" << burst_.retries << " chunkReplyRttSumMs=" << burst_.chunkReplyRttSum);
    burst_ = {0, 0, 0, 0, 0, 0, now};
}
}
