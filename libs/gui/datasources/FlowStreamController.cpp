// GUI-owned selection/subscription; all chunk composition runs on flow-chunks.
// The service joins before m_client dies. No worker captures chart QObjects or
// reads GUI state: inputs are copied and publications are generation-fenced.
#include "FlowStreamController.hpp"
#include "SentinelLogging.hpp"
#include <QDateTime>
namespace f = sentinel::flow;
namespace w = protocol::chunks;
struct FlowStreamController::FlowWork {
    f::FlowChunkView rows, summary;
    quint64 wantGeneration = 0;
    std::optional<f::FlowChunkWant> vwapWant;
};
namespace {
// FlowChunkFetcher interest ids: chart=1, CVD prefix=2, profiles start at 3.
constexpr quint64 vwapInterest = 0;

f::chunks::Status status(SentinelStreamClient::FlowStatus value) {
    using S = SentinelStreamClient::FlowStatus;
    return value == S::Complete || value == S::Live ? f::chunks::Status::Complete :
        value == S::Unrecorded ? f::chunks::Status::Unrecorded :
        value == S::Building ? f::chunks::Status::Building : f::chunks::Status::Partial;
}
}
FlowStreamController::FlowStreamController(
    SentinelStreamClient& client, std::function<bool(const QString&)> permitted,
    std::function<bool(const QString&)> secondsPermitted, std::function<bool()> connected,
    std::function<qint64()> clock)
    : m_client(client), m_permitted(std::move(permitted)), m_secondsPermitted(std::move(secondsPermitted)),
      m_connected(std::move(connected)), m_clock(std::move(clock))
{
    initializeFlow();
}
void FlowStreamController::onDisconnected() {
    m_flowConfigReady = false;
    m_flowSubscription = 0; // The server already discarded this session.
    unsubscribeFlowLive();
    m_flowAvailabilityReady = false;
}
void FlowStreamController::onServerConfigReceived() {
    m_flowConfigReady = true;
    startFlowLive();
}
void FlowStreamController::unsubscribe(const QString& symbol) {
    if (symbol == m_flowSymbol) unsubscribeFlowLive();
}
void FlowStreamController::onFlowLiveFailed(quint64 sub, const QString& message) {
    if (!sub || sub != m_flowSubscription) return;
    m_flowSubscription = 0;
    sLog_Warning("Flow live refused symbol=" << m_flowSymbol << " retryMs=" << m_flowRetryMs << " reason=" << message);
    m_flowTimer.start(m_flowRetryMs); m_flowRetryMs = std::min(5000, m_flowRetryMs * 2);
}
void FlowStreamController::onFlowLiveDropped(quint64 sub, const QString& symbol, int64_t tf) {
    if (sub != m_flowSubscription || symbol != m_flowSymbol || tf != m_flowTimeframeMs) return;
    // A replay may have lost a whole bucket. Restart its complete replay,
    // with the same bounded retry policy; no legacy history repair path.
    m_client.unsubscribeFlowLive(sub);
    m_flowSubscription = 0;
    m_flowTimer.start(m_flowRetryMs);
    m_flowRetryMs = std::min(5000, m_flowRetryMs * 2);
}
FlowStreamController::~FlowStreamController() {
    m_flowTimer.stop(); m_flowViewTimer.stop(); m_flowSecondsTimer.stop();
    m_flowChunks.reset();
}
void FlowStreamController::initializeFlow() {
    m_flowClock.start();
    m_flowSecondsTimer.setSingleShot(true);
    connect(&m_flowSecondsTimer, &QTimer::timeout, this, &FlowStreamController::requestNextFlowSecondPage);
    m_flowChunks = std::make_unique<f::FlowChunkClient>([this](QObject* parent) {
        return new w::ClientTransport(m_client, parent);
    });
    m_flowTimer.setSingleShot(true); m_flowTimer.setTimerType(Qt::PreciseTimer);
    m_flowViewTimer.setSingleShot(true); m_flowViewTimer.setInterval(0);
    connect(&m_flowTimer, &QTimer::timeout, this, &FlowStreamController::startFlowLive);
    connect(&m_flowViewTimer, &QTimer::timeout, this, &FlowStreamController::refreshFlowView);
    auto& fetch = m_flowChunks->fetcher();
    connect(&fetch, &f::FlowChunkFetcher::availabilityChanged, this, [this](w::Availability a) {
        if (a.instrument != "coinbase:" + m_flowSymbol.toStdString()) return;
        invalidateVwapHistory();
        m_flowAvailabilityReady = true;
        const auto work = m_flowWork;
        if (work) m_flowChunks->queued([work, from = a.liveFromMs](auto&) {
            work->rows.retention(from); work->summary.retention(from);
        });
        startFlowLive(); m_flowViewTimer.start();
    }, Qt::QueuedConnection);
    const auto changed = [this](const w::Key& key) {
        if (key.instrument == "coinbase:" + m_flowSymbol.toStdString()) m_flowViewTimer.start();
    };
    connect(&fetch, &f::FlowChunkFetcher::chunkStored, this, [this, changed](const w::Key& key) {
        if (key.instrument == "coinbase:" + m_flowSymbol.toStdString()) m_flowProbe.fetched();
        changed(key);
    }, Qt::QueuedConnection);
    const auto revised = [this, changed](const w::Key& key) {
        if (key.instrument == "coinbase:" + m_flowSymbol.toStdString() && key.channel == "flow.summary")
            invalidateVwapHistory();
        changed(key);
    };
    connect(&fetch, &f::FlowChunkFetcher::chunkHidden, this, revised, Qt::QueuedConnection);
    connect(&fetch, &f::FlowChunkFetcher::chunkRevised, this, revised, Qt::QueuedConnection);
    connect(&fetch, &f::FlowChunkFetcher::storeCleared, this, [this] {
        const auto symbol = m_flowSymbol;
        const auto tf = m_flowTimeframeMs, from = m_flowFrom, to = m_flowTo, anchor = m_flowAnchor;
        const auto rows = m_flowRows;
        const auto vwap = m_vwapWindow;
        auto study = m_vwapWant;
        unsubscribeFlowLive(); m_flowOwnership.clear(); m_flowOwnershipOrder.clear();
        subscribeFlowLive(symbol, tf); setFlowViewport(symbol, tf, from, to, anchor, rows);
        setVwapWindow(symbol, tf, vwap.first, vwap.second, study ? study->fromMs : 0,
                      study ? std::move(study->vwapAnchors) : std::vector<int64_t>{});
    }, Qt::QueuedConnection);
}
void FlowStreamController::subscribeFlowLive(const QString& symbol, int64_t tf) {
    if (symbol == m_flowSymbol && tf == m_flowTimeframeMs) return;
    unsubscribeFlowLive();
    if (!m_connected() || !m_flowConfigReady || symbol.isEmpty() ||
        (tf != 1000 && (tf < 60000 || tf > 86400000 || tf % 60000 || 86400000 % tf)) || !m_permitted(symbol)) return;
    m_flowSymbol = symbol; m_flowTimeframeMs = tf; m_flowRetryMs = 100;
    const auto key = std::pair{symbol, tf};
    std::erase(m_flowOwnershipOrder, key);
    m_flowOwnershipOrder.push_back(key);
    while (m_flowOwnershipOrder.size() > 32) {
        m_flowOwnership.erase(m_flowOwnershipOrder.front()); m_flowOwnershipOrder.pop_front();
    }
    auto& held = m_flowOwnership[key];
    if (!held) held = std::make_shared<FlowWork>();
    m_flowWork = held;
    // One-second replay uses its separate history path, never sealed chunks.
    if (tf == 1000) startFlowLive();
}
void FlowStreamController::startFlowLive() {
    if (!m_connected() || !m_flowConfigReady || m_flowSymbol.isEmpty() || m_flowSubscription ||
        (m_flowTimeframeMs != 1000 && !m_flowAvailabilityReady) || m_flowTimer.isActive() || !m_permitted(m_flowSymbol)) return;
    const auto work = m_flowWork;
    m_flowChunks->queued([work](auto&) { work->rows.resetLive(); work->summary.resetLive(); });
    if (m_flowTimeframeMs == 1000) { m_flowSeconds.reset(); m_flowBuffer.clear(); m_flowSummary.clear(); }
    m_flowSubscription = m_client.subscribeFlowLive(m_flowSymbol.toStdString(), m_flowTimeframeMs);
    m_flowViewTimer.start();
}
void FlowStreamController::unsubscribeFlowLive() {
    if (m_flowSubscription) m_client.unsubscribeFlowLive(m_flowSubscription);
    ++m_flowGeneration;
    m_flowSubscription = 0; m_flowSymbol.clear(); m_flowTimeframeMs = 0;
    m_flowFrom = m_flowTo = 0; m_flowPan = 0; m_flowAnchor = -1;
    m_flowAvailabilityReady = false;
    m_flowTimer.stop(); m_flowViewTimer.stop(); m_flowSecondsTimer.stop();
    m_flowBuffer.clear(); m_flowSummary.clear(); m_flowProbe.reset(); m_flowSeconds.reset();
    m_vwapBuffer.clear(); m_vwapWindow = {}; m_vwapSubscription = 0;
    m_vwapWant.reset(); ++m_vwapVersion;
    const auto work = std::exchange(m_flowWork, {});
    m_flowChunks->queued([work](auto& fetch) {
        if (work) {
            work->rows.resetLive(); work->summary.resetLive();
            if (work->vwapWant) { fetch.release(vwapInterest); work->vwapWant.reset(); }
        }
        fetch.release(1); fetch.release(2);
    });
}
void FlowStreamController::setFlowViewport(const QString& symbol, int64_t tf, int64_t from, int64_t to,
                                          int64_t anchor, bool rows) {
    if (symbol != m_flowSymbol || tf != m_flowTimeframeMs || from < 0 || to <= from || !m_permitted(symbol)) return;
    if (from == m_flowFrom && to == m_flowTo && anchor == m_flowAnchor && rows == m_flowRows) return;
    if (m_flowTo > m_flowFrom) {
        const auto moved = (from - m_flowFrom) + (to - m_flowTo);
        if (moved) m_flowPan = moved > 0 ? 1 : -1;
    }
    ++m_flowGeneration;
    m_flowFrom = from; m_flowTo = to; m_flowAnchor = anchor; m_flowRows = rows;
    if (m_flowProbe.on()) m_flowProbe.viewChanged(symbol, tf, from, to, m_flowClock.elapsed());
    m_flowViewTimer.start();
}
void FlowStreamController::invalidateVwapHistory() {
    if (!m_vwapWant || m_vwapWant->vwapAnchors.empty()) return;
    m_vwapBuffer.clear(); m_vwapSubscription = 0;
    ++m_vwapVersion;
}
void FlowStreamController::setVwapWindow(const QString& symbol, int64_t tf, int64_t from, int64_t to,
                                         int64_t detailFrom, std::vector<int64_t> anchors) {
    if (!m_flowWork || symbol != m_flowSymbol || tf != m_flowTimeframeMs) return;
    if (from < 0 || to < from || from % tf || to % tf || to > INT64_MAX - tf ||
        (to - from) / tf > int64_t(FlowSeriesBuffer::kMaxBuckets)) return;
    const auto window = from < to ? std::pair{from, to} : std::pair<int64_t, int64_t>{};
    std::optional<f::FlowChunkWant> study;
    if (window.second && tf != 1000) {
        if (!anchors.empty()) from = std::min(from, detailFrom);
        study.emplace("coinbase:" + symbol.toStdString(), "flow.summary", tf, from, to, 0, false);
        study->vwapAnchors = std::move(anchors);
        if (!study->vwapAnchors.empty() &&
            (!f::validWant(*study) || (to - from) / tf > int64_t(FlowSeriesBuffer::kMaxBuckets))) return;
    }
    if (window == m_vwapWindow && study == m_vwapWant) return;
    // A narrower crop can use the current complete suffix. A rollover
    // can keep the preceding live point until the next bucket arrives.
    const bool history = (study && !study->vwapAnchors.empty()) ||
        (m_vwapWant && !m_vwapWant->vwapAnchors.empty());
    if (history && (!study || !m_vwapWant || study->fromMs < m_vwapWant->fromMs ||
        study->vwapAnchors != m_vwapWant->vwapAnchors)) {
        m_vwapBuffer.clear(); m_vwapSubscription = 0;
    }
    m_vwapWindow = window;
    m_vwapWant = std::move(study);
    ++m_vwapVersion;
    if (!window.second) m_vwapBuffer.clear();
    m_flowViewTimer.start();
}
void FlowStreamController::refreshFlowView() {
    if (!m_flowWork || m_flowTo <= m_flowFrom || !m_permitted(m_flowSymbol)) return;
    if (m_flowTimeframeMs == 1000) { requestNextFlowSecondPage(); return; }
    if (m_flowComposing) { m_flowDirty = true; return; }
    m_flowComposing = true; m_flowDirty = false;
    const auto work = m_flowWork;
    const auto generation = m_flowGeneration, subscription = m_flowSubscription;
    const auto symbol = m_flowSymbol;
    const auto anchor = m_flowAnchor;
    const auto version = m_vwapVersion;
    const bool rows = m_flowRows;
    f::FlowChunkWant want{"coinbase:" + symbol.toStdString(), rows ? "flow.rows" : "flow.summary",
                         m_flowTimeframeMs, m_flowFrom, m_flowTo, m_flowPan};
    auto* cache = &m_flowChunks->cache();
    m_flowChunks->queued([this, cache, work, generation, subscription, symbol, anchor, rows, want,
                          version, study = m_vwapWant](auto& fetch) mutable {
        if (want.timeframeMs >= 60000 && work->wantGeneration != generation) {
            work->wantGeneration = generation;
            fetch.want(1, want);
            if (anchor >= 0 && anchor < want.fromMs) {
                auto prefix = want; prefix.channel = "flow.summary"; prefix.fromMs = anchor; prefix.toMs = want.fromMs; prefix.padding = false;
                fetch.want(2, prefix);
            } else fetch.release(2);
        }
        // An exact, unpadded summary request. Never widen the footprint
        // request or substitute a drawing's start for the CVD reset.
        const auto heldAvailability = fetch.availability(want.instrument);
        auto availability = heldAvailability.value_or(w::Availability{});
        availability.instrument = want.instrument;
        if (study) study->fromMs = f::vwapDetailFrom(*study, availability);
        if (work->vwapWant != study) {
            work->summary.clearVwap();
            work->vwapWant = study;
            if (!study || !fetch.want(vwapInterest, *study, false)) fetch.release(vwapInterest);
        }
        work->rows.retention(availability.liveFromMs); work->summary.retention(availability.liveFromMs);
        auto composed = f::paddedFlowView(want);
        auto picture = rows ? work->rows.compose(*cache, composed, availability) : f::FlowViewSnapshot{};
        composed.channel = "flow.summary";
        auto summary = work->summary.compose(*cache, composed, availability, anchor);
        // Short lines can reuse a covering regular summary. Long lines
        // require current-epoch detail and the worker's verified scalars.
        f::FlowViewSnapshot extra;
        if (study && (!study->vwapAnchors.empty() || study->fromMs < composed.fromMs || study->toMs > composed.toMs))
            extra = work->summary.compose(*cache, *study, availability);
        QMetaObject::invokeMethod(this, [this, generation, subscription, symbol, tf = want.timeframeMs,
                                        version, extra = std::move(extra),
                                        ready = bool(heldAvailability),
                                        picture = std::move(picture), summary = std::move(summary)]() mutable {
            m_flowComposing = false;
            if (m_flowDirty) m_flowViewTimer.start();
            if (generation != m_flowGeneration) return;
            // Another shared-fetcher holder may retain availability without a new notification.
            if (ready && !m_flowAvailabilityReady) { m_flowAvailabilityReady = true; startFlowLive(); }
            m_flowBuffer.replace(symbol, tf, std::move(picture));
            m_flowSummary.replace(symbol, tf, std::move(summary));
            if (version == m_vwapVersion && subscription == m_flowSubscription) {
                m_vwapSubscription = subscription;
                if (extra.buckets.empty()) m_vwapBuffer.clear();
                else m_vwapBuffer.replace(symbol, tf, std::move(extra));
            }
            if (m_flowProbe.on())
                m_flowProbe.applied(m_flowRows ? m_flowBuffer : m_flowSummary, m_flowClock.elapsed(), QDateTime::currentMSecsSinceEpoch());
            auto notice = std::make_shared<SentinelStreamClient::FlowBatch>();
            notice->symbol = symbol; notice->timeframeMs = tf;
            emit flowBarsReceived(std::move(notice));
        }, Qt::QueuedConnection);
    });
}
void FlowStreamController::onFlowBarsReceived(SentinelStreamClient::FlowBatchPtr batch) {
    if (batch && batch->secondHistory) { onFlowSeconds(batch); return; }
    if (!batch || !m_flowWork || !m_flowSubscription || batch->id != m_flowSubscription) return;
    if (m_flowTimeframeMs == 1000) {
        if (batch->replayReady) m_flowRetryMs = 100;
        else if (batch->symbol == m_flowSymbol && batch->timeframeMs == 1000) {
            if (batch->secondRevision < m_flowSeconds.revision()) return;
            const bool revised = m_flowSeconds.revise(batch->secondRevision);
            if (revised) m_flowBuffer.clear();
            // On retry the first update can beat the zero-interval view timer.
            // Set up the retained window before merging that frame.
            if (revised || !m_flowSeconds.to()) requestNextFlowSecondPage();
            if (batch->secondRevisionNotice) return;
            m_flowBuffer.apply(*batch, m_clock(), m_flowSeconds.from(), m_flowSeconds.to());
            m_flowBuffer.retain(1000, m_flowSeconds.from(), m_flowSeconds.to());
            publishFlowSeconds();
        }
        return;
    }
    const auto work = m_flowWork;
    if (batch->replayReady) {
        m_flowRetryMs = 100;
        m_flowChunks->queued([work, from = batch->liveFromMs](auto&) {
            work->rows.retention(from); work->summary.retention(from);
        });
    } else {
        if (batch->symbol != m_flowSymbol || batch->timeframeMs != m_flowTimeframeMs) return;
        m_flowChunks->queued([work, batch](auto&) {
            for (const auto& record : batch->bars) {
                auto coverage = record.complete ? f::chunks::Status::Complete : f::chunks::Status::Partial;
                for (const auto& range : batch->ranges)
                    if (range.fromMs <= record.bar.startMs && record.bar.startMs < range.toMs) coverage = status(range.status);
                f::FlowViewBar live{record.bar, record.revision, record.complete, false,
                                    record.forming, record.historyOnly};
                work->rows.live(live, coverage);
                decltype(live.bar.rows){}.swap(live.bar.rows);
                decltype(live.bar.notable){}.swap(live.bar.notable); live.bar.maxRowVol = 0;
                work->summary.live(std::move(live), coverage);
            }
        });
    }
    m_flowViewTimer.start();
}

// Bounded one-second fallback; the GUI merges at most one decoded page.
void FlowStreamController::requestNextFlowSecondPage() {
    if (!m_connected() || !m_flowConfigReady || m_flowTimeframeMs != 1000 ||
        m_flowTo <= m_flowFrom || !m_secondsPermitted(m_flowSymbol)) return;
    const auto now = m_clock();
    auto view = sentinel::flow::paddedFlowView({{}, {}, 1000, m_flowFrom, m_flowTo});
    if (m_vwapWindow.second) {
        // Seconds have one bounded FHE1 replay, no separate summary channel.
        // Spend optional right padding before dropping a requested anchor.
        view.fromMs = std::min(view.fromMs, m_vwapWindow.first);
        constexpr auto span = int64_t(FlowSeriesBuffer::kMaxBuckets) * 1000;
        if (view.toMs - m_vwapWindow.first > span)
            view.toMs = std::max(m_flowTo, m_vwapWindow.first + span);
    }
    m_flowSeconds.window(view.fromMs, view.toMs, m_flowAnchor);
    m_flowBuffer.retain(1000, m_flowSeconds.from(), m_flowSeconds.to());
    if (const auto request = m_flowSeconds.next(now))
        m_client.requestFlowSeconds(request->id, m_flowSymbol.toStdString(), request->toMs-1000,
                                    int((request->toMs-request->fromMs)/1000));
    const auto wake = m_flowSeconds.wakeAt(now);
    if (wake != INT64_MAX) m_flowSecondsTimer.start(int(std::clamp<int64_t>(wake-now, 1, INT_MAX)));
    else m_flowSecondsTimer.stop();
    publishFlowSeconds();
}
void FlowStreamController::onFlowSeconds(SentinelStreamClient::FlowBatchPtr batch) {
    if (m_flowTimeframeMs != 1000 || batch->timeframeMs != 1000 || batch->symbol != m_flowSymbol ||
        !m_flowSeconds.matches(batch->id)) return;
    if (batch->status == SentinelStreamClient::FlowStatus::Refused) {
        failFlowSeconds(batch->id, batch->error); return;
    }
    if (batch->secondRevision < m_flowSeconds.revision()) {
        failFlowSeconds(batch->id, "stale second revision"); return;
    }
    const auto request = *m_flowSeconds.flight();
    const bool outside = batch->oldestMs != request.fromMs ||
        std::any_of(batch->bars.begin(), batch->bars.end(), [&](const auto& r) {
            return r.bar.startMs < request.fromMs || r.bar.startMs >= request.toMs;
        }) || std::any_of(batch->ranges.begin(), batch->ranges.end(), [&](const auto& r) {
            return r.fromMs < request.fromMs || r.toMs > request.toMs;
        });
    if (outside) { failFlowSeconds(batch->id, "invalid second history window"); return; }
    if (m_flowSeconds.revise(batch->secondRevision, true)) m_flowBuffer.clear();
    m_flowBuffer.apply(*batch, m_clock(), m_flowSeconds.from(), m_flowSeconds.to());
    m_flowBuffer.retain(1000, m_flowSeconds.from(), m_flowSeconds.to());
    m_flowSeconds.accepted(m_clock(), batch->status == SentinelStreamClient::FlowStatus::Building);
    m_flowProbe.fetched();
    requestNextFlowSecondPage();
}
void FlowStreamController::failFlowSeconds(quint64 id, const QString& message) {
    if (m_flowTimeframeMs != 1000 || !m_flowSeconds.matches(id)) return;
    sLog_Warning("Flow second history failed symbol=" << m_flowSymbol << " req=" << id << " reason=" << message);
    const bool oversized = message.contains("15 MiB") || message.contains("too large");
    const bool fatal = message.contains("invalid") || message.contains("unsupported");
    m_flowSeconds.failed(m_clock(), oversized, fatal);
    requestNextFlowSecondPage();
}
void FlowStreamController::publishFlowSeconds() {
    if (m_flowProbe.on()) m_flowProbe.applied(m_flowBuffer, m_flowClock.elapsed(), m_clock());
    auto notice = std::make_shared<SentinelStreamClient::FlowBatch>();
    notice->symbol = m_flowSymbol; notice->timeframeMs = 1000;
    emit flowBarsReceived(std::move(notice));
}
