#include "CaptureMetrics.hpp"
#include "CaptureSession.hpp"
#include "metrics/MetricsRegistry.hpp"
#include <algorithm>
#include <chrono>
#include <optional>

namespace sentinel::capture {
// Scrape only atomic mirrors, never session locks or I/O-thread state.
// Sessions share an accounting-only pool (512 MiB total, 2 MiB floor by default);
// failure logging and backlog destruction must remain outside their mutexes.
void registerCaptureMetrics(metrics::MetricsRegistry& r, std::shared_ptr<const QueuePool> pool,
                            std::vector<CaptureMetricsSource> sources, std::function<int64_t()> steadyNowNs) {
    using Value = std::optional<double>;
    if (!steadyNowNs) steadyNowNs = [] {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    r.gauge("sentinel_capture_queue_pool_bytes", "Shared capture queue pool (--queue-mib).").set(double(pool->total()));
    r.gauge("sentinel_capture_queue_floor_bytes", "Per-product floor inside the pool (--queue-floor-mib).").set(double(pool->floor()));
    r.gaugeFn("sentinel_capture_queue_used_bytes", "Bytes queued for disk across all products.", {},
              [pool]() -> Value { return double(pool->used()); });
    for (const auto& source : sources) {
        const metrics::Labels labels{{"product", source.product}};
        const auto* feed = source.feed;
        const auto* session = source.session;
        r.gaugeFn("sentinel_capture_feed_up", "1 while this product's upstream WebSocket is up.", labels,
                  [feed]() -> Value { return feed->up() ? 1.0 : 0.0; });
        r.gaugeFn("sentinel_capture_feed_down_seconds",
                  "Seconds this product's feed has been down (0 while up; since process start if never up).", labels,
                  [feed, steadyNowNs]() -> Value { return feed->downSeconds(steadyNowNs()); });
        r.gaugeFn("sentinel_capture_connection", "Established connection id of this product (reconnects = id - 1).", labels,
                  [feed]() -> Value { return double(feed->connection.load(std::memory_order_relaxed)); });
        r.gaugeFn("sentinel_capture_queue_bytes", "Bytes this product has queued for the disk worker.", labels,
                  [session]() -> Value { return double(session->queuedBytes()); });
        r.counterFn("sentinel_capture_stored_frames_total", "WebSocket frames written to this product's RAWL2 files.", labels,
                    [session]() -> Value { return double(session->storedFrames()); });
        r.counterFn("sentinel_capture_file_bytes_total", "Bytes written to this product's RAWL2 files.", labels,
                    [session]() -> Value { return double(session->storedFileBytes()); });
        using Continuity = marketdata::SequenceContinuity;
        // Direct (v1) reasons only: a receipt gap belongs to routed replay.
        for (const auto reason : {Continuity::Reason::Missing, Continuity::Reason::Malformed, Continuity::Reason::OutOfDomain,
                                  Continuity::Reason::Gap, Continuity::Reason::Duplicate, Continuity::Reason::Regression}) {
            auto reasonLabels = labels;
            reasonLabels.push_back({"reason", Continuity::name(reason)});
            const auto* count = &feed->sequenceRejects[size_t(reason)];
            r.counterFn("sentinel_capture_sequence_rejects_total",
                        "Live frames the sequence validator rejected; each one invalidates the book and reconnects.", reasonLabels,
                        [count]() -> Value { return double(count->load(std::memory_order_relaxed)); });
        }
        r.counterFn("sentinel_capture_unanchored_starts_total",
                    "Connections whose first sequenced frame was not a snapshot (the first one in a row reconnects).", labels,
                    [feed]() -> Value { return double(feed->unanchoredStarts.load(std::memory_order_relaxed)); });
        r.counterFn("sentinel_capture_unanchored_kept_total",
                    "Unanchored starts right after an unanchored reconnect, kept with the book withheld (alert).", labels,
                    [feed]() -> Value { return double(feed->unanchoredKept.load(std::memory_order_relaxed)); });
        r.counterFn("sentinel_capture_baseline_starts_total",
                    "Connections whose first frame was a snapshot at a non-zero sequence (accepted baseline).", labels,
                    [feed]() -> Value { return double(feed->baselineStarts.load(std::memory_order_relaxed)); });
    }
}
} // namespace sentinel::capture
