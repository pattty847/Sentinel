#include "../protocol/SentinelStreamClient.hpp" // shared-frame metatype declaration
#include "ChunkFetcher.hpp"
#include "HeatmapSpanPlanner.hpp"
#include "../SentinelLogging.hpp"
#include <QThread>
#include <QDateTime>
#include <algorithm>
#include <stdexcept>
#include <chrono>
#include <limits>

namespace heatmap {
namespace {
// Lowest priority that counts as visible work: every tier above Prefetch.
const int kForegroundPriority = SpanRank{SpanTier::Prefetch, 0}.fetchPriority() + 1;
// A rollup backfill runs newest day first, so a daily level's advertised
// interval also grows backwards while its end (every body's cutoff) stays put.
// True when it now reaches time of this chunk that it did not cover before.
bool extendsBack(const ChunkKey &key, const protocol::chunkwire::LevelInfo *before,
                 const protocol::chunkwire::LevelInfo &now) {
    return key.levelMs == kDayMs && before && now.oldestMs < before->oldestMs && before->oldestMs > key.startMs &&
           now.oldestMs < key.startMs + chunkSpanMs(key.levelMs);
}
// An open daily body served from a shorter run: the advertised interval holds
// days of this chunk before the first one the body scanned.
bool lacksPrefix(const StoredChunk &body, const protocol::chunkwire::LevelInfo &level) {
    const auto &key = body.key;
    if (key.levelMs != kDayMs || body.sealed) return false;
    const auto &scanned = body.columns->scannedRanges;
    const auto from = scanned.empty() ? key.startMs + chunkSpanMs(key.levelMs) : scanned.front().startMs;
    return std::max(level.oldestMs, key.startMs) < std::min(from, level.committedThroughMs);
}
} // namespace
struct ChunkFetcher::RevisionRelay {
    std::mutex mutex;
    ChunkFetcher *target = nullptr;
};
ChunkFetcher::ChunkFetcher(ChunkStore &store, ChunkTransport &transport, QObject *parent)
    : ChunkFetcher(store, transport, Options{}, parent) {}
ChunkFetcher::ChunkFetcher(ChunkStore &store, ChunkTransport &transport, Options options, QObject *parent)
    : QObject(parent), store_(store), transport_(transport), options_(std::move(options)),
      retry_(new QTimer(this)), relay_(std::make_shared<RevisionRelay>()) {
    qRegisterMetaType<ChunkKey>();
    qRegisterMetaType<OptionalChunkKey>();
    qRegisterMetaType<ChunkFramePtr>();
    qRegisterMetaType<ChunkAvailability>();
    if (!options_.nowMs) options_.nowMs = [] {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    options_.retryBaseMs = std::max(1, options_.retryBaseMs);
    options_.retryMaxMs = std::max(options_.retryBaseMs, options_.retryMaxMs);
    options_.requestTimeoutMs = std::max(1, options_.requestTimeoutMs);
    retry_->setSingleShot(true);
    connect(retry_, &QTimer::timeout, this, &ChunkFetcher::pump);
    connect(&transport_, &ChunkTransport::connected, this, [this] {
        if (connected_) disconnected();
        connected_ = true;
        sLog_Data("Chunk fetcher connected; waiting for fresh availability");
    }, Qt::QueuedConnection);
    connect(&transport_, &ChunkTransport::disconnected, this, &ChunkFetcher::disconnected, Qt::QueuedConnection);
    connect(&transport_, &ChunkTransport::availability, this, &ChunkFetcher::onAvailability, Qt::QueuedConnection);
    connect(&transport_, &ChunkTransport::liveReceived, this, &ChunkFetcher::onLive, Qt::QueuedConnection);
    connect(&transport_, &ChunkTransport::received, this, &ChunkFetcher::onReceived, Qt::QueuedConnection);
    connect(&transport_, &ChunkTransport::failed, this, &ChunkFetcher::onFailed, Qt::QueuedConnection);
    connect(&transport_, &ChunkTransport::hostChanged, this, &ChunkFetcher::hostChanged, Qt::QueuedConnection);
    connect(&transport_, &ChunkTransport::wireVersionMismatch, this, &ChunkFetcher::wireVersionMismatch, Qt::QueuedConnection);
    relay_->target = this;
    store_.setRevisionListener([relay = relay_, &store](const ChunkKey &key) {
        std::scoped_lock lock(relay->mutex);
        if (auto *target = relay->target) {
            const auto generation = store.generationOf(key);
            QMetaObject::invokeMethod(target, [target, key, generation] {
                if (target->store_.generationOf(key) == generation) {
                    target->trimLive(key);
                    emit target->chunkRevised(key, generation);
                }
            }, Qt::QueuedConnection);
        }
    });
}
ChunkFetcher::~ChunkFetcher() {
    for (const auto &[symbol, interest] : live_)
        if (interest.subscription) transport_.unsubscribeLive(symbol);
    {
        std::scoped_lock lock(relay_->mutex);
        relay_->target = nullptr;
    }
    store_.setRevisionListener({});
    for (const auto &[key, d] : demands_)
        if (!d.charts.empty()) store_.setWanted(key, false);
}
void ChunkFetcher::wantLive(ChartId chart, const std::string &symbol) {
    Q_ASSERT(chart && QThread::currentThread() == thread());
    if (auto it = live_.find(symbol); it != live_.end() && it->second.charts.contains(chart)) return;
    releaseLive(chart);
    if (symbol.empty()) return;
    auto &interest = live_[symbol];
    interest.charts.insert(chart);
    subscribeLive(symbol, interest);
}
void ChunkFetcher::releaseLive(ChartId chart) {
    for (auto it = live_.begin(); it != live_.end();) {
        auto &interest = it->second;
        if (!interest.charts.erase(chart) || !interest.charts.empty()) { ++it; continue; }
        if (interest.subscription) transport_.unsubscribeLive(it->first);
        std::vector<ChunkKey> keys(interest.wanted.begin(), interest.wanted.end());
        release(0, keys);
        it = live_.erase(it);
    }
}
std::vector<std::shared_ptr<const LiveEdgeSnapshot>> ChunkFetcher::live(const std::string &symbol) const {
    std::vector<std::shared_ptr<const LiveEdgeSnapshot>> out;
    if (const auto it = live_.find(symbol); it != live_.end())
        for (const auto &[source, edge] : it->second.edges) out.push_back(edge.snapshot());
    return out;
}
void ChunkFetcher::subscribeLive(const std::string &symbol, LiveInterest &interest) {
    if (!connected_ || !compatible_) return;
    if (interest.retryPending && options_.nowMs() < interest.dueMs) return;
    const auto available = availability_.find(symbol);
    if (available == availability_.end()) return;
    std::vector<std::string> sources;
    int64_t since = INT64_MAX;
    for (const auto &source : available->second.sources)
        for (const auto &level : source.levels) if (level.levelMs == kMinuteMs) {
            sources.push_back(source.id);
            auto open = recording::floorDiv(level.committedThroughMs, kHourMs) * kHourMs;
            if (const auto e = interest.edges.find(source.id); e != interest.edges.end() && e->second.snapshot()->openEndMs)
                open = recording::floorDiv(e->second.snapshot()->openEndMs - 1, kHourMs) * kHourMs;
            const auto chunk = store_.cached({symbol, source.id, kMinuteMs, open});
            since = std::min(since, chunk ? chunk->committedThroughMs : int64_t(0));
        }
    std::sort(sources.begin(), sources.end());
    if (sources.empty() || (interest.attempted && !interest.retryPending && interest.sources == sources)) return;
    interest.sources = sources;
    for (const auto &source : sources) {
        auto [it, inserted] = interest.edges.try_emplace(source, symbol, source);
        it->second.newEpoch();
    }
    std::erase_if(interest.edges, [&](const auto &e) { return !std::binary_search(sources.begin(), sources.end(), e.first); });
    interest.attempted = true;
    interest.retryPending = false;
    interest.subscription = transport_.subscribeLive(symbol, std::move(sources), since == INT64_MAX ? 0 : since);
    sLog_Data("Heatmap live subscribe symbol=" << symbol << " sub=" << interest.subscription << " since=" << since);
}
void ChunkFetcher::revalidate(const ChunkKey &key) {
    auto it = demands_.find(key);
    if (it == demands_.end()) return;
    const auto stored = store_.cached(key);
    if (!stored || stored->sealed || stored->committedThroughMs >= committedThrough(key) || it->second.failed) return;
    current_.erase(key);
    auto &d = it->second;
    if (d.request) d.refresh = true;
    else d.pending = true; // a live revision must not shorten an existing retry backoff
    schedule();
}
void ChunkFetcher::onLive(quint64 subscription, ChunkFramePtr frame) {
    if (!connected_ || !compatible_ || !frame) return;
    const auto it = live_.find(frame->key.symbol);
    if (it == live_.end() || !subscription || subscription != it->second.subscription) return;
    auto &interest = it->second;
    const auto edge = interest.edges.find(frame->key.source);
    if (edge == interest.edges.end() || !edge->second.accept(frame, store_)) return;
    interest.failures = 0;
    // Keep the chunks containing the retained tail until their commits are
    // local. Existing chart wants also cover holes whose final was lost.
    std::unordered_set<ChunkKey, ChunkKeyHash> wanted;
    for (const auto &[source, buffer] : interest.edges) {
        const auto state = buffer.snapshot();
        if (!state->openEndMs) continue;
        const auto first = state->minutes.empty() ? state->openEndMs - 1 : state->minutes.begin()->first;
        auto lo = recording::floorDiv(first, kHourMs) * kHourMs;
        if (const auto a = availability_.find(state->symbol); a != availability_.end())
            for (const auto &s : a->second.sources) if (s.id == source)
                for (const auto &l : s.levels) if (l.levelMs == kMinuteMs)
                    lo = std::max(lo, recording::floorDiv(l.oldestMs, kHourMs) * kHourMs);
        const auto hi = recording::floorDiv(state->openEndMs - 1, kHourMs) * kHourMs;
        for (auto start = lo; start <= hi; start += kHourMs) wanted.insert({state->symbol, source, kMinuteMs, start});
    }
    std::vector<ChunkKey> dropped;
    for (const auto &key : interest.wanted) if (!wanted.contains(key)) dropped.push_back(key);
    release(0, dropped);
    interest.wanted = std::move(wanted);
    want(0, std::vector<ChunkKey>(interest.wanted.begin(), interest.wanted.end()), 1'000'000);
    for (const auto &[key, demand] : demands_)
        if (key.symbol == frame->key.symbol && key.source == frame->key.source && key.levelMs == kMinuteMs)
            revalidate(key);
    sLog_Probe("heatmap.live.receive", "symbol=" << frame->key.symbol << " source=" << frame->key.source
               << " revision=" << frame->state.revision << " minutes=" << edge->second.snapshot()->minutes.size());
    const auto symbol = QString::fromStdString(frame->key.symbol);
    emit liveAccepted(symbol, QDateTime::currentMSecsSinceEpoch());
    emit liveChanged(symbol);
}
void ChunkFetcher::trimLive(const ChunkKey &key) {
    if (key.levelMs != kMinuteMs) return;
    if (const auto it = live_.find(key.symbol); it != live_.end())
        if (const auto e = it->second.edges.find(key.source); e != it->second.edges.end() && e->second.trim(store_))
            emit liveChanged(QString::fromStdString(key.symbol));
}
void ChunkFetcher::schedule() {
    if (scheduled_) return;
    scheduled_ = true;
    QMetaObject::invokeMethod(this, [this] { scheduled_ = false; pump(); }, Qt::QueuedConnection);
}
void ChunkFetcher::want(ChartId chart, const std::vector<ChunkKey> &keys, int priority) {
    Q_ASSERT(QThread::currentThread() == thread());
    for (const auto &key : keys) {
        auto &d = demands_[key];
        if (!d.order) {
            d.order = ++order_;
            if (const auto b = backoffs_.find(key); b != backoffs_.end()) {
                if (b->second.forgetMs > options_.nowMs()) {
                    d.dueMs = b->second.dueMs;
                    d.busyCount = b->second.busyCount;
                }
                backoffs_.erase(b);
            }
        }
        if (d.charts.empty()) store_.setWanted(key, true); // retained while wanted
        d.charts[chart] = priority;
        // A chart can explicitly retry after fresh availability. The automatic
        // live-tail want repeats every frame and must preserve terminal failure.
        if (chart) d.failed = false;
        const auto cached = store_.peek(key);
        const bool current = current_.contains(key) && !stale_.contains(key);
        if (!d.failed && !d.request && (!cached || (!cached->sealed && !current))) d.pending = true;
    }
    schedule();
}
void ChunkFetcher::release(ChartId chart, const std::vector<ChunkKey> &keys) {
    Q_ASSERT(QThread::currentThread() == thread());
    for (const auto &key : keys) {
        if (auto it = demands_.find(key); it != demands_.end() && it->second.charts.erase(chart) &&
                                          it->second.charts.empty())
            store_.setWanted(key, false);
        prune(key);
    }
    schedule();
}
void ChunkFetcher::release(ChartId chart) {
    releaseLive(chart);
    std::vector<ChunkKey> keys;
    for (const auto &[key, d] : demands_) if (d.charts.contains(chart)) keys.push_back(key);
    release(chart, keys);
}
void ChunkFetcher::prune(const ChunkKey &key) {
    const auto it = demands_.find(key);
    if (it == demands_.end() || !it->second.charts.empty() || it->second.request) return;
    if (it->second.busyCount && !options_.legacyBackpressure) remember(key, it->second);
    demands_.erase(it);
}
void ChunkFetcher::remember(const ChunkKey &key, const Demand &d) {
    const auto now = options_.nowMs();
    if (backoffs_.size() >= kMaxRememberedBackoffs && !backoffs_.contains(key)) {
        std::erase_if(backoffs_, [now](const auto &e) { return e.second.forgetMs <= now; });
        if (backoffs_.size() >= kMaxRememberedBackoffs)
            backoffs_.erase(std::min_element(backoffs_.begin(), backoffs_.end(), [](const auto &a, const auto &b) {
                return a.second.forgetMs < b.second.forgetMs;
            }));
    }
    backoffs_[key] = {d.dueMs, std::max(d.dueMs, now) + kBackoffMemoryMs, d.busyCount};
}
int ChunkFetcher::rank(const Demand &d) const {
    int best = std::numeric_limits<int>::min();
    for (const auto &[chart, priority] : d.charts) best = std::max(best, priority);
    return best;
}
void ChunkFetcher::busyHold(uint64_t round) {
    // Escalate once per refused round: only a request admitted after the latest
    // hold began lengthens it. Refusals from the burst that started the hold
    // re-arm it at its current length.
    if (!holdLevel_ || round == holdRound_) {
        ++holdRound_;
        holdLevel_ = std::min(holdLevel_ + 1, 16u);
    }
    int64_t hold = kBusyHoldMs;
    for (unsigned n = 1; n < holdLevel_ && hold < kBusyHoldMaxMs; ++n) hold = std::min(hold * 2, kBusyHoldMaxMs);
    stats_.holdUntilMs = std::max(stats_.holdUntilMs, options_.nowMs() + hold);
}
void ChunkFetcher::disconnected() {
    connected_ = false;
    for (auto &[symbol, interest] : live_) {
        interest.subscription = 0;
        interest.attempted = false;
        interest.retryPending = false;
        interest.failures = 0;
        for (auto &[source, edge] : interest.edges) edge.newEpoch();
    }
    retry_->stop();
    for (const auto &[id, request] : requests_) transport_.forget(id);
    requests_.clear();
    availability_.clear();
    current_.clear();
    stale_.clear();
    stats_.inFlightChunks = stats_.inFlightBytes = 0;
    stats_.holdUntilMs = 0;
    holdLevel_ = 0;
    backoffs_.clear();
    for (auto it = demands_.begin(); it != demands_.end();) {
        auto &d = it->second;
        if (d.charts.empty()) { it = demands_.erase(it); continue; }
        const auto cached = store_.cached(it->first);
        d.pending = d.pending || d.request || !cached || !cached->sealed;
        d.request = 0;
        d.refresh = false;
        d.failed = false;
        d.held.reset();
        d.dueMs = 0;
        d.busyCount = 0;
        d.storeAttempts = 0;
        ++it;
    }
    sLog_Data("Chunk fetcher disconnected; retained wanted keys=" << demands_.size());
}
void ChunkFetcher::clear() {
    const bool wasConnected = connected_;
    disconnected();
    connected_ = wasConnected;
    store_.clear();
    for (auto &[symbol, interest] : live_) {
        interest.edges.clear();
        interest.sources.clear();
        emit liveChanged(QString::fromStdString(symbol));
    }
    for (auto &[key, d] : demands_) d.pending = true;
    emit storeCleared();
}
void ChunkFetcher::hostChanged() {
    clear();
    compatible_ = true;
    sLog_Data("Chunk fetcher cache cleared for host change");
}
void ChunkFetcher::wireVersionMismatch() {
    clear();
    compatible_ = false;
    sLog_Warning("Chunk fetcher cache cleared for wire version mismatch");
}
std::optional<ChunkAvailability> ChunkFetcher::availability(const std::string &symbol) const {
    const auto it = availability_.find(symbol);
    return it == availability_.end() ? std::nullopt : std::optional(it->second);
}
const protocol::chunkwire::LevelInfo *ChunkFetcher::advertised(const ChunkKey &key) const {
    if (const auto it = availability_.find(key.symbol); it != availability_.end())
        for (const auto &s : it->second.sources) if (s.id == key.source)
            for (const auto &l : s.levels) if (l.levelMs == key.levelMs) return &l;
    return nullptr;
}
int64_t ChunkFetcher::advertisedThrough(const ChunkKey &key) const {
    const auto *level = advertised(key);
    return level ? level->committedThroughMs : 0;
}
int64_t ChunkFetcher::committedThrough(const ChunkKey &key) const {
    int64_t through = advertisedThrough(key);
    if (key.levelMs == kMinuteMs)
        if (const auto it = live_.find(key.symbol); it != live_.end())
            if (const auto edge = it->second.edges.find(key.source); edge != it->second.edges.end())
                through = std::max(through, edge->second.snapshot()->committedThroughMs);
    return through;
}
bool ChunkFetcher::ready(const ChunkKey &key) const {
    // Even unavailable keys receive a terminal transport error, rather than
    // sitting pending forever. The fresh message gates the symbol, not its data.
    return connected_ && compatible_ && availability_.contains(key.symbol);
}
void ChunkFetcher::onAvailability(ChunkAvailability value) {
    if (!connected_) return;
    if (value.chunkWireVersion != kChunkWireVersion) { wireVersionMismatch(); return; }
    compatible_ = true;
    // Minute keys: an open body is stale once the advertised cutoff passes the
    // cutoff it was built with, and a request in flight is followed up once the
    // advertised cutoff moves. A retained live edge stands in for neither: after
    // a server restart the body may be the empty one served while the cutoff was
    // unknown. Rollup levels keep the availability comparison (a level's first
    // advertisement must invalidate an open partial body with the same cutoff).
    const auto heldThrough = [&](const ChunkKey &key) {
        const auto body = key.levelMs == kMinuteMs ? store_.cached(key) : nullptr;
        return body && !body->sealed ? body->committedThroughMs : committedThrough(key);
    };
    const auto flightThrough = [&](const ChunkKey &key) {
        return key.levelMs == kMinuteMs ? advertisedThrough(key) : committedThrough(key);
    };
    // An advertisement that grows backwards moves no cutoff. Only the growth
    // itself triggers a refresh, so a server that keeps answering short is asked
    // once per growth, not per message.
    std::vector<ChunkKey> advanced;
    for (const auto &key : current_) {
        if (key.symbol != value.symbol) continue;
        for (const auto &s : value.sources) if (s.id == key.source)
            for (const auto &l : s.levels)
                if (l.levelMs == key.levelMs &&
                    (l.committedThroughMs > heldThrough(key) || extendsBack(key, advertised(key), l)))
                    advanced.push_back(key);
    }
    // Also track advances while the first body for a key is in flight.
    for (auto &[key, d] : demands_) {
        if (key.symbol != value.symbol || !d.request) continue;
        for (const auto &s : value.sources) if (s.id == key.source)
            for (const auto &l : s.levels)
                if (l.levelMs == key.levelMs &&
                    (l.committedThroughMs > flightThrough(key) || extendsBack(key, advertised(key), l)))
                    d.refresh = true;
    }
    sLog_Probe("chunks.fetch.availability", "symbol=" << value.symbol << " advances=" << advanced.size());
    availability_[value.symbol] = value;
    for (const auto &key : advanced) {
        current_.erase(key);
        const auto cached = store_.cached(key);
        auto it = demands_.find(key);
        if (it == demands_.end() || it->second.charts.empty() || (cached && cached->sealed)) continue;
        if (it->second.request) it->second.refresh = true;
        else it->second.pending = true;
    }
    if (auto it = live_.find(value.symbol); it != live_.end()) subscribeLive(value.symbol, it->second);
    emit availabilityChanged(std::move(value));
    schedule();
}
size_t ChunkFetcher::estimate(const ChunkKey &key) const {
    size_t bytes = 4ull << 20;
    if (options_.estimateBytes) bytes = options_.estimateBytes(key);
    else if (const auto held = store_.cached(key)) bytes = held->bytes;
    return std::clamp(bytes, size_t(1), kMaxInFlightBytes);
}
void ChunkFetcher::pump() {
    Q_ASSERT(QThread::currentThread() == thread());
    retry_->stop();
    if (!connected_ || !compatible_) return;
    const auto now = options_.nowMs();
    std::vector<quint64> expired;
    for (const auto &[id, request] : requests_)
        if (request.deadlineMs <= now) expired.push_back(id);
    for (const auto id : expired)
        retire(id, {}, QStringLiteral("timeout"), QStringLiteral("chunk request deadline expired"), false);
    std::vector<ChunkKey> pending;
    int64_t nextDue = std::numeric_limits<int64_t>::max();
    for (auto &[symbol, interest] : live_) if (interest.retryPending) {
        if (interest.dueMs <= now) subscribeLive(symbol, interest);
        else nextDue = std::min(nextDue, interest.dueMs);
    }
    const bool held = stats_.holdUntilMs > now;
    if (held) nextDue = std::min(nextDue, stats_.holdUntilMs);
    else stats_.holdUntilMs = 0;
    bool foregroundWaits = false;
    size_t backgroundInFlight = 0;
    for (const auto &[key, d] : demands_) {
        if (d.request) { if (rank(d) < kForegroundPriority) ++backgroundInFlight; continue; }
        if (!d.pending || d.charts.empty() || !ready(key)) continue;
        if (d.dueMs > now) {
            nextDue = std::min(nextDue, d.dueMs);
            foregroundWaits = foregroundWaits || rank(d) >= kForegroundPriority;
            continue;
        }
        if (!held) pending.push_back(key);
    }
    std::sort(pending.begin(), pending.end(), [&](const auto &a, const auto &b) {
        const auto &x = demands_.at(a), &y = demands_.at(b);
        const auto px = rank(x), py = rank(y);
        return px != py ? px > py : x.order < y.order;
    });
    // Reserve capacity in global priority order before grouping by series;
    // batching a source must not let its prefetch displace another source's view.
    std::vector<ChunkKey> admitted;
    for (const auto &key : pending) {
        const auto bytes = estimate(key);
        if (stats_.inFlightChunks == kMaxInFlightChunks) break;
        // Do not fill spare bytes with lower ranks while visible work waits;
        // doing so could keep the higher-priority key blocked indefinitely.
        if (bytes > kMaxInFlightBytes - stats_.inFlightBytes) break;
        auto &d = demands_.at(key);
        // Pending is sorted by rank, so every later key is background too.
        const bool background = rank(d) < kForegroundPriority;
        if (background && foregroundWaits && backgroundInFlight >= kMaxBackgroundWhileForegroundWaits &&
            !options_.legacyBackpressure) break;
        backgroundInFlight += background;
        d.held = store_.peek(key);
        d.estimate = bytes;
        d.pending = false;
        d.refresh = false;
        ++stats_.inFlightChunks;
        stats_.inFlightBytes += bytes;
        admitted.push_back(key);
    }
    while (!admitted.empty()) {
        const auto first = admitted.front();
        std::vector<ChunkKey> batch;
        std::vector<int64_t> starts;
        std::vector<std::optional<uint64_t>> hashes;
        for (auto it = admitted.begin(); it != admitted.end();) {
            const auto &key = *it;
            if (key.symbol != first.symbol || key.source != first.source || key.levelMs != first.levelMs ||
                batch.size() == protocol::chunkwire::kMaxStarts) { ++it; continue; }
            const auto &d = demands_.at(key);
            batch.push_back(key);
            starts.push_back(key.startMs);
            hashes.push_back(d.held ? std::optional(d.held->contentHash) : std::nullopt);
            it = admitted.erase(it);
        }
        const auto id = transport_.request(first.symbol, first.source, first.levelMs, std::move(starts), std::move(hashes));
        for (const auto &key : batch) demands_.at(key).request = id;
        requests_[id] = {std::move(batch), now + options_.requestTimeoutMs, holdRound_};
        ++stats_.requests;
        stats_.requestedChunks += requests_[id].keys.size();
        sLog_Probe("chunks.fetch.request", "req=" << id << " keys=" << requests_[id].keys.size()
                   << " flight=" << stats_.inFlightChunks << " bytes=" << stats_.inFlightBytes);
    }
    for (const auto &[id, request] : requests_) nextDue = std::min(nextDue, request.deadlineMs);
    if (nextDue != std::numeric_limits<int64_t>::max())
        retry_->start(int(std::min<int64_t>(nextDue - now, std::numeric_limits<int>::max())));
}
void ChunkFetcher::finish(const ChunkKey &key, Demand &d) {
    if (auto it = requests_.find(d.request); it != requests_.end()) {
        std::erase(it->second.keys, key);
        if (it->second.keys.empty()) {
            transport_.forget(d.request);
            requests_.erase(it);
        }
    }
    --stats_.inFlightChunks;
    stats_.inFlightBytes -= d.estimate;
    d.request = 0;
    d.held.reset();
}
void ChunkFetcher::onReceived(quint64 request, ChunkFramePtr frame) {
    if (!frame) { retire(request, {}, QStringLiteral("malformed"), QStringLiteral("null chunk reply"), false); return; }
    const auto it = demands_.find(frame->key);
    if (it == demands_.end() || !request || it->second.request != request) return;
    auto &d = it->second;
    sLog_Probe("chunks.fetch.received", "req=" << request << " start=" << frame->key.startMs
               << " kind=" << int(frame->kind) << " hash=" << frame->contentHash);
    stats_.holdUntilMs = 0; // a reply arrived: the server has a free job again
    try {
        std::shared_ptr<const StoredChunk> stored;
        if (frame->kind == ChunkKind::NotModified) {
            if (!d.held || d.held->contentHash != frame->contentHash)
                throw std::invalid_argument("NotModified without matching held body");
            stored = store_.cached(frame->key);
            if (!stored || stored->contentHash != frame->contentHash || stored->sealed != frame->state.sealed)
                stored = store_.put(frame->key, d.held->columns, frame->state, frame->contentHash);
            ++stats_.notModified;
        } else if (frame->kind == ChunkKind::Chunk) {
            // Aliasing pointer: the store retains the decoded frame's columns.
            auto columns = std::shared_ptr<const SparseColumns>(frame, &frame->columns);
            stored = store_.put(frame->key, std::move(columns), frame->state, frame->contentHash);
            ++stats_.bodies;
        } else throw std::invalid_argument("unexpected chunk reply kind");
        if (!stored) {
            // Budget rejection and an evicted winning revision are both bounded:
            // retrying an oversized body forever cannot satisfy the chart.
            const auto code = ++d.storeAttempts < kMaxStoreAttempts ? QStringLiteral("busy")
                                                                   : QStringLiteral("store_rejected");
            retire(request, frame->key, code, QStringLiteral("chunk store rejected body"), false);
            return;
        }
        holdLevel_ = 0;
        current_.insert(frame->key);
        // A minute body behind the advertised cutoff (built before the server's
        // cutoff moved) is followed up even when the live edge covers it.
        const auto *level = advertised(frame->key);
        d.pending = !stored->sealed &&
                    ((d.refresh && (stored->committedThroughMs < committedThrough(frame->key) ||
                                    (level && lacksPrefix(*stored, *level)))) ||
                     (frame->key.levelMs == kMinuteMs && stored->committedThroughMs < advertisedThrough(frame->key)));
        if (d.pending) stale_.insert(frame->key);
        else stale_.erase(frame->key);
        d.busyCount = 0;
        d.storeAttempts = 0;
        d.dueMs = 0;
        trimLive(frame->key);
        emit chunkStored(frame->key, stored->generation);
        finish(frame->key, d);
        prune(frame->key);
        schedule();
    } catch (const std::exception &e) {
        retire(request, frame->key, QStringLiteral("malformed"), QString::fromUtf8(e.what()), false);
    }
}
void ChunkFetcher::onFailed(quint64 request, OptionalChunkKey key, const QString &code, const QString &message) {
    retire(request, std::move(key), code, message, true);
}
void ChunkFetcher::retire(quint64 request, OptionalChunkKey key, const QString &code, const QString &message,
                          bool serverReply) {
    for (auto &[symbol, interest] : live_) if (request && interest.subscription == request) {
        sLog_Warning("Heatmap live subscription failed symbol=" << symbol << " sub=" << request
                     << " code=" << code << " message=" << message);
        transport_.unsubscribeLive(symbol);
        interest.subscription = 0; // ignore queued frames from the refused subscription
        for (auto &[source, edge] : interest.edges) edge.newEpoch();
        int64_t delay = options_.retryBaseMs;
        for (unsigned n = 0; n < interest.failures && delay < options_.retryMaxMs; ++n)
            delay = std::min<int64_t>(delay * 2, options_.retryMaxMs);
        ++interest.failures;
        interest.dueMs = options_.nowMs() + delay;
        interest.retryPending = true;
        schedule();
        return;
    }
    std::vector<ChunkKey> keys;
    std::optional<uint64_t> round;
    if (const auto it = requests_.find(request); it != requests_.end()) {
        round = it->second.round;
        for (const auto &candidate : it->second.keys) if (!key || *key == candidate) keys.push_back(candidate);
        // Request-level refusals can echo a sentinel start (0), not a real key.
        if (keys.empty()) keys = it->second.keys;
    } else if (!request) {
        // No readable envelope id: recover the slots, but only an explicitly
        // identified key is proven bad. Retry every other key with backoff.
        for (const auto &[id, batch] : requests_) keys.insert(keys.end(), batch.keys.begin(), batch.keys.end());
    }
    const bool refused = serverReply && round && !keys.empty() && !options_.legacyBackpressure &&
                         (code == QStringLiteral("busy") || code == QStringLiteral("client_overloaded"));
    if (refused) {
        ++stats_.busy;
        busyHold(*round);
    } else if (serverReply && round) {
        stats_.holdUntilMs = 0; // any other reply means a server job finished
    }
    for (const auto &k : keys) {
        auto &d = demands_.at(k);
        finish(k, d);
        d.pending = false;
        const bool unidentified = !request && (!key || *key != k);
        if (unidentified || code == QStringLiteral("busy") || code == QStringLiteral("client_overloaded") ||
            code == QStringLiteral("timeout")) {
            int64_t delay = options_.retryBaseMs;
            for (unsigned n = 0; n < d.busyCount && delay < options_.retryMaxMs; ++n)
                delay = std::min<int64_t>(delay * 2, options_.retryMaxMs);
            ++d.busyCount;
            d.dueMs = options_.nowMs() + delay;
            d.pending = !d.charts.empty();
            ++stats_.retries;
            sLog_Probe("chunks.fetch.busy", "req=" << request << " retryMs=" << delay << " holdMs="
                       << std::max<int64_t>(0, stats_.holdUntilMs - options_.nowMs()));
        } else if (code != QStringLiteral("superseded")) {
            d.failed = true;
            sLog_Warning("Chunk fetch failed req=" << request << " start=" << k.startMs
                         << " code=" << code << " message=" << message);
            emit chunkFailed(k, code, message);
        }
        prune(k);
    }
    schedule();
}
} // namespace heatmap
