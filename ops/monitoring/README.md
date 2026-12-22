# Sentinel monitoring

Metrics, dashboards and phone alerts for the always-on services. The approved plan is
`../Sentinel-Private/research/2026-10-observability.md`; read it only for a task that needs it.
Logs remain the detailed view
(`AGENTS.md` section 4a). Metrics answer the quick questions: is the service up, is it
recording, and did anything drop.

## What runs

| Service | launchd label | Listens | Data | Logs |
|---|---|---|---|---|
| sentinel-server `/metrics`, `/ping` | `com.sentinel.recorder` (already there) | `127.0.0.1:8090` | - | `~/Library/Logs/Sentinel/sentinel-server-latest.log` |
| sentinel-capture `/metrics`, `/ping` | `com.sentinel.capture` (already there) | `127.0.0.1:8091` | - | `~/Library/Logs/Sentinel/sentinel-capture-latest.log` |
| VictoriaMetrics (scrapes every 15 s, keeps 1 year) | `com.sentinel.metrics` | `127.0.0.1:8428` | `~/Sentinel-runtime/monitoring/vmdata` | `~/Library/Logs/Sentinel/monitoring-victoriametrics.err` |
| Grafana (dashboards, alerting) | `com.sentinel.grafana` | `127.0.0.1:3000` | `~/Sentinel-runtime/monitoring/grafana/` | `~/Library/Logs/Sentinel/monitoring-grafana.err` |
| node_exporter (CPU, memory, filesystems, disk I/O, load) | `com.sentinel.node-exporter` | `127.0.0.1:9100` | - | `~/Library/Logs/Sentinel/monitoring-node-exporter.err` |

- Every service listens on 127.0.0.1 only and has no auth. Do not put secrets, peer
  addresses or paths in labels.
- The server endpoint accepts at most 8 open connections. A local flood of unfinished
  requests can hold all 8 sockets, so a scrape is refused while the flood lasts (each
  socket is closed 5 s after accept). This is accepted, because the endpoint is
  loopback-only and A3 pages on a failed scrape.
- The data is on the internal disk, never on T7. The monitor must keep running when T7 is
  the component that failed.
- VictoriaMetrics reads `ops/monitoring/prometheus.yml`. Grafana reads
  `ops/monitoring/grafana/provisioning/` (datasource, dashboards, alerts) from the main
  checkout. A change in git takes effect after 60 s (scrape config), after 30 s
  (dashboards), or when Grafana restarts (alerts and datasource).
- The server's `/metrics` port follows `SENTINEL_HEALTH_PORT` (default 8090), the same as
  `/ping`; explicit 0 binds an OS-assigned port (logged at startup) for isolated tests.
  There is no config key. The capture's port is `sentinel-capture --metrics-port`
  (default 8091, 0 = no listener); the launchd plist does not pass it.
- `sentinel-capture` is a required A3 job. Its scrape job is active in `prometheus.yml`,
  so landing the change makes VictoriaMetrics scrape 8091 within 60 s. Deploy the capture
  build that serves `/metrics` right after landing, and only then restart Grafana so it
  loads the new rules (see "Capture metrics: first deploy" below). Until the deploy,
  `up{job="sentinel-capture"}` is 0 on the dashboard; it pages only after Grafana has
  loaded the new A3 rule.

## Install (orchestrator, with the owner's OK)

The install loads three new launchd agents. It does not touch the recorder or the
capture.

1. Land the branch. Build `main` (`cmake --build --preset mac-clang`), then deploy the
   server (maintainer: deploy procedure in `_private`). The deploy restarts the recorder, which
   leaves one short gap in the recording.
2. Check the endpoint: `curl -s 127.0.0.1:8090/metrics | head`.
3. Choose a random ntfy topic, for example `sentinel-$(openssl rand -hex 8)`. Subscribe to
   it in the ntfy phone app (server ntfy.sh). Give the topic to the install in one of two
   ways:
   - put `SENTINEL_NTFY_TOPIC=<topic>` in `ops/monitoring/ntfy.env` (gitignored; the
     script refuses the file if git does not ignore it), or
   - set `SENTINEL_NTFY_TOPIC=<topic>` in the environment of the install command.
4. Run `ops/monitoring/install.sh` from the main checkout on the internal disk. The script
   resolves physical paths and refuses a checkout or a `~/Sentinel-runtime` that is on
   `/Volumes` (for example an agent worktree on T7). The script does these steps:
   - It runs `brew install victoriametrics grafana node_exporter`.
   - It renders the plists into `~/Library/LaunchAgents` with umask 077 (mode 600 from
     creation, because the Grafana plist holds the ntfy URL).
   - It renders `grafana.ini` into `~/Sentinel-runtime/monitoring/grafana/`.
   - It runs `launchctl bootstrap` for each of the three agents.
   - It waits until all four checks pass: VictoriaMetrics health, node_exporter, Grafana
     health and `up{job="sentinel-server"} == 1`.

   Use `--no-brew` when the formulae are already installed. Use `--dry-run <dir>` to render
   and lint the plists without installing anything. A dry run always uses a dummy topic
   and never reads the real one.
5. Open http://127.0.0.1:3000. The home page is "Sentinel health". To edit, log in as
   admin/admin; Grafana asks for a new password at the first login.
6. Test the alert path. In Grafana, open Alerting > Contact points > ntfy > Test. The phone
   must get a message. Then stop node_exporter (not the recorder) to fire A3:
   `launchctl bootout gui/$(id -u)/com.sentinel.node-exporter`. Wait about 3 minutes for
   the "A3 service down" and "A3b T7 absent" messages. Then restore it:
   `launchctl bootstrap gui/$(id -u) ~/Library/LaunchAgents/com.sentinel.node-exporter.plist`.
7. node_exporter reads the mount table (`getmntinfo`). It does not read files on T7, so
   macOS must not ask for Full Disk Access. Check this on the first run while the owner is
   at the Mac (FM-127 rule).

To remove the three agents: `ops/monitoring/install.sh --uninstall`. The data in
`~/Sentinel-runtime/monitoring` stays.

## How agents read metrics

```sh
# The instant value, straight from the process:
curl -s 127.0.0.1:8090/metrics | rg '^sentinel_recorder'
curl -s 127.0.0.1:8091/metrics | rg '^sentinel_capture'
# PromQL over history (VictoriaMetrics, Prometheus API):
curl -s 'http://127.0.0.1:8428/api/v1/query' --data-urlencode 'query=up'
curl -s 'http://127.0.0.1:8428/api/v1/query' \
  --data-urlencode 'query=max by (product,layer) (sentinel_recorder_column_overdue_seconds)'
curl -s 'http://127.0.0.1:8428/api/v1/query_range' --data-urlencode 'query=increase(sentinel_roller_invalidations_total[1h])' \
  --data-urlencode "start=$(date -v-24H +%s)" --data-urlencode "end=$(date +%s)" --data-urlencode 'step=1h'
```

Ad hoc exploration: http://127.0.0.1:8428/vmui. Firing alerts:
`curl -s http://127.0.0.1:3000/api/prometheus/grafana/api/v1/alerts`. This endpoint may
need the admin login (`-u admin:<password>`); this is not verified yet.

## sentinel-server metrics (`GET 127.0.0.1:8090/metrics`)

Prometheus text format 0.0.4. A sample marked "absent when ..." is left out of that
scrape. VictoriaMetrics adds `job` and `instance` to every series.

| Metric | Type | Labels | Meaning |
|---|---|---|---|
| `sentinel_recorder_running` | gauge | - | 1 when recording is served: serving roller attached. |
| `sentinel_recorder_last_column_timestamp_seconds` | gauge | product, layer | Start of the newest committed minute column. Absent until the first column. Age = `time() - x`; normal age is 60-125 s. |
| `sentinel_recorder_column_overdue_seconds` | gauge | product, layer | Seconds that the next column is past due, by the stall monitor's deadline: last column bucket (or the connect minute) + 2 min + lateness. 0 means on time. 60 is when the log warns `Recording v2 stalled`. Absent while that product's upstream is disconnected. |
| `sentinel_roller_invalidations_total` | counter | product | Journal book invalidations counted at ShadowRoller journal invalidation handling; retained across daily recorders/retries, resets with the process. |
| `sentinel_roller_write_errors_total` | counter | product | Failed HMC2 appends (minutes and hourly rollups), counted once at the append failure; excludes setup, checkpoint and socket errors (see shadow setup failures). Retained across daily recorders/retries, resets with the process. |
| `sentinel_roller_rollup_invalidation_failures_total` | counter | product | Serving ShadowRoller attempts to delete a closed day's derived rollups but cannot. The error is logged; durable minute checkpointing continues and server reads bypass stale rollups to compose current minutes. Each failed fence attempt increments the counter; it resets with the process. |
| `sentinel_recorder_columns_written_total` | counter | - | Serving roller: committed minute appends across products/layers, excluding rollups and checkpoint replay. Process lifetime; present at zero before first commit. |
| `sentinel_recorder_live_publish_drops_total` | counter | - | Live publications that were refused (series limit or stale). |
| `sentinel_recorder_resnapshot_requests_total` | counter | product | Serving roller: capture resnapshot commands written to the fan-out connection while the history book waits for a snapshot (any invalidation without a later accepted snapshot, or no usable snapshot yet), 10 s after the wait began and after the newest connection change, while records still arrive at the live tip. Growth means retries; read `Recording resnapshot request` / `reply` in the server log. Present at zero from start. |
| `sentinel_flow_late_trades_total` | counter | instrument | Trades excluded when an hour first seals in this process; rebuilding an already sealed hour does not add them again. The day header records the deterministic count for its sealed hours. |
| `sentinel_flow_live_late_trades_total` | counter | instrument | Trades excluded when the live receive maximum reaches the 1 m bar's seal point. |
| `sentinel_flow_live_seal_mismatch_total` | counter | instrument | Live-final 1 m bars held at disk seal that differ from the decoded sealed bar. |
| `sentinel_flow_receive_regressions_total` | counter | instrument | Receive times below the prior running maximum in newly sealed hour scans, including warmup. Diagnostic only. |
| `sentinel_flow_chunk_hours_sealed_total` | counter | instrument | Hour sections first sealed in this process; retries and restarts do not count stored sections again. |
| `sentinel_flow_chunk_build_failures_total` | counter | instrument | Failed chunk day builds, including grid lookup; retries back off per day from 60 s to 32 min. See `Flow chunk build failed`. |
| `sentinel_flow_chunk_pending_days` | gauge | instrument | Discovered days awaiting build or validation, including the first backfill without an epoch file and restart validation. Counts down as work completes; failed days stay pending. A checked forming day awaiting its next durable seal is caught up. No scrape-time disk access or builder mutex. |
| `sentinel_flow_missing_grid_trades_total` | counter | - | Live trades dropped when the bounded day-grid hold overflows or expires; held and later applied trades do not increment it. Affected minutes are incomplete. |
| `sentinel_flow_chunk_cache_hits_total` | counter | - | Finished SCK1 frame cache hits, including matching-hash replies. |
| `sentinel_flow_chunk_cache_misses_total` | counter | - | Servable keys absent from the finished-frame cache. |
| `sentinel_flow_chunk_cache_bytes` | gauge | - | Encoded frame bytes held by the LRU; excludes history jobs and socket queues. Atomic, no scrape-time locking. |
| `sentinel_flow_chunk_cache_evictions_total` | counter | - | Cached frames removed by byte pressure; day withdrawal and epoch invalidation are not counted. |
| `sentinel_rollup_days_built_total` | counter | - | Rollup days built (one product, layer and UTC day: its 1h and 1d files) by the server's background rollup builder. Grows by 2 per product a day, more during a backfill. Resets with the process. Absent when recording is not served. |
| `sentinel_rollup_build_failures_total` | counter | - | Rollup day or series builds that failed (logged `Rollup day build failed`); they are retried every pass (1 min). Expected 0. |
| `sentinel_rollup_build_seconds_total` | counter | - | Elapsed wall seconds of successful rollup day builds (read, compose, encode, write), including time the background-priority thread spent waiting for CPU or disk; failed builds are not counted. Not CPU time: `rate(x[1h])` is the fraction of wall time spent building, not a share of a core. |
| `sentinel_rollup_fallback_serves_total` | counter | - | Rollup chunk requests for a day whose file was missing or corrupt, served by composing minutes (correct, slower) and queued for rebuild. Expected 0 except right after the rollup directory was deleted. |
| `sentinel_rollup_pending_days` | gauge | - | Closed product/layer-days with minutes and no current rollup. During a pass, each series is counted before its builds and successful days count down; failed or skipped days remain after the pass. Normal: 0. |
| `sentinel_recorder_resnapshot_waiting` | gauge | product | Serving roller: 1 while it is live at the socket tip and the history book waits for a snapshot; 0 otherwise, including off the live tip (handshake, replay, fan-out recovery). Staying 1 for minutes with growing requests means capture's resnapshots do not produce a usable snapshot. |
| `sentinel_live_feed_up` | gauge | product | 1 while the captured product's live journal feed is up; follows transport records and the 30 s tip-silence guard. |
| `sentinel_live_feed_up_total` / `sentinel_live_feed_down_total` | counter | product | Live journal feed transitions in this server process. |
| `sentinel_candle_late_trades_total` | counter | product, timeframe_ms | Trades the candle aggregator dropped as older than the open bucket of that timeframe (out of order, or below a bucket the journal watermark already closed). One series per traded product and trade-built timeframe (100, 1000, 60000 when configured); resets with the process. |
| `sentinel_candle_history_warming` | gauge | product | 1 while the product's startup candle rebuild (100 ms / 1 s window and the 1 m .. 1 d open bars) has not ended (100 ms / 1 s history requests reply `warming`); 0 after. Absent when the rebuild is off. Normal: 0 for every product within about 25 s of start (the read grows with the time since UTC midnight when 1 d is served). |
| `sentinel_candle_history_restore_failures_total` | counter | product | Startup candle rebuilds that failed, refused products included (the product serves an empty window). Expected 0; resets with the process. |
| `sentinel_candle_history_restore_partial_total` | counter | product | Startup candle rebuilds whose single replay (from 2 h before the oldest needed bucket, at most 4 files for the 100 ms / 1 s window, 32 with open bars) holds no bar before the window or the oldest open bucket (installed; bars begin at the first trade the read holds). Expected 0 except on a journal younger than that or a product with no trade in the margin. |
| `sentinel_exchange_clock_offset_ms` | gauge | - | Smoothed local clock minus exchange clock. 0 means not yet measured. |
| `sentinel_stream_listening` | gauge | - | 1 while the client stream listener is serving; 0 before start, after setup failure, after listener closure or during stop. Present even without recording. |
| `sentinel_stream_sessions` | gauge | - | Open client stream sessions (GUIs). |
| `sentinel_server_event_loop_lag_ms` | gauge | quantile | Main-thread queue wait in ms over the last 60 s; quantile=`0.5`, `0.95`, `0.99` or `max`. Absent until a probe is delivered, or if no delivered sample remains in the window. |
| `sentinel_server_event_loop_late_ticks_total` | counter | - | Delivered probe calls with queue wait greater than 100 ms; resets on server restart. |
| `sentinel_server_event_loop_skipped_ticks_total` | counter | - | Helper wakes skipped because a previous probe is still outstanding; resets on server restart. |
| `process_resident_memory_bytes` | gauge | - | RSS. |
| `process_cpu_seconds_total` | counter | - | User + system CPU seconds. |
| `process_start_time_seconds` | gauge | - | Time when the metrics were set up at startup. Restarts = `changes(x[1h])`. |
| `sentinel_build_info` | gauge | version | Always 1. |

Live feed product labels name the fixed captured product set (upper case).
Chart subscribe/unsubscribe does not change those series or reset their counters.
Uncaptured products never create a series. Recorder series name the recorded
products and layers (`near` and `deep`).

Threading: the HTTP listener and the scrape-time samplers run on the server's main thread.
That thread reads the roller's watermarks and atomic process counters. The recorder worker
and the market-data I/O thread only do relaxed atomic stores. No new lock, allocation or
signal is on a hot path.

### Main-thread lag: the D-b1 journal flip gate

The sampler runs with the journal feed. A small
helper thread wakes every 100 ms and uses `Qt::QueuedConnection` to post its
`steady_clock` send time to a private main-thread receiver. The slot records
`max(0, delivery time - send time)`. This measures the queue wait that journal
`ModelSink` hand-offs also experience, so it is the relevant D-b1 gate. It
uses no timer-deadline estimate and is independent of Qt timer rescheduling.
The slot stores samples in a fixed ring without allocating or taking a lock;
scrapes compute quantiles over samples delivered in the preceding 60 s.

At most one probe is outstanding. A helper wake while that call is pending
increments `sentinel_server_event_loop_skipped_ticks_total` instead of adding
another event. Stop wakes and joins the helper, then cancels its pending call
before destroying the receiver. Skipped wakes produce no latency sample;
quantiles describe delivered probes, not every 100 ms period or every model
hand-off, and are not time-weighted. Rising skipped counts make that reduced
sampling visible during sustained main-thread congestion.

Read p50 (`quantile="0.5"`) as typical sampled queue wait, p95/p99 as the tail,
and `max` as the worst delivered probe still in the window. A brief block can
raise `max` without moving p99. The late-tick counter increments once per
delivered probe whose queue wait exceeds 100 ms; it does not count every
skipped wake. This measures queue wait rather than exchange latency, the age
of a journal record, or the time spent executing a model hand-off. Since
`/metrics` also runs on the main thread, a block can delay the scrape itself;
a missing scrape is not evidence of zero queue wait.

Before the owner-approved D-b1 flip, record an **engine baseline** with this
metric enabled. Use the queue-latency build for both measurements; historical
timer-based samples under these names are not comparable. Let the 60 s window
fill, then retain a representative
interval (for example, 30 minutes) with the build, time range, product set,
client/session load and capture/roller state. Include ordinary streaming
and the relevant reconnect/catch-up workload. After the conductor performs
the approved switch to **journal**, let its window fill and measure the
same duration under comparable load. Compare p50/p95/p99, window maxima
and late/skipped ticks per minute; use CPU, feed connectivity and journal catch-up
metrics to explain differences. Keep startup/recovery observations separate
from steady streaming so a quiet interval cannot hide a catch-up stall.

The gate is a recorded engine-versus-journal comparison reviewed by the
owner, not merely the presence of the series. Investigate sustained tail
growth, repeated large maxima or higher late/skipped-tick rates before accepting
the flip. This metric supplies no universal pass threshold and does not
authorize a service restart or configuration cutover.

Suggested **non-paging Grafana panel**: a time-series panel titled
"Server main-thread queue latency (60 s window)", unit milliseconds, with
`sentinel_server_event_loop_lag_ms{job="sentinel-server"}` and legend
`{{instance}} / {{quantile}}`. Show all four series, including `max`, keep
missing samples as gaps, and annotate the engine and journal measurement
ranges and restart/flip time. A companion series or panel can show late
ticks per minute with
`60 * rate(sentinel_server_event_loop_late_ticks_total{job="sentinel-server"}[5m])`.
Show skipped wakes per minute alongside it with
`60 * rate(sentinel_server_event_loop_skipped_ticks_total{job="sentinel-server"}[5m])`.
Use `increase(sentinel_server_event_loop_late_ticks_total{job="sentinel-server"}[30m])`
for the comparison interval's reset-aware count. The lag series are already
window quantiles: do not apply `rate` or `histogram_quantile` to them, or
average quantiles across instances. These panels are diagnostic only; no
lag alert or notification rule is added.

## sentinel-capture metrics (`GET 127.0.0.1:8091/metrics`)

One upstream connection and one RAWL2 stream per product; one shared disk queue pool
(`--queue-mib`, default 512 MiB) with a per-product floor (`--queue-floor-mib`, default
2 MiB). The pool is accounting only: bytes are allocated as frames queue, so the steady
state is about 0 bytes.

| Metric | Type | Labels | Meaning |
|---|---|---|---|
| `sentinel_capture_feed_up` | gauge | product | 1 while the product's WebSocket is up. |
| `sentinel_capture_feed_down_seconds` | gauge | product | Seconds the product's WebSocket has been down. 0 while up. Counts from process start for a product that never connected. |
| `sentinel_capture_connection` | gauge | product | Established connection id, the same number as the RAWL2 record `connection`. Reconnects = id - 1. |
| `sentinel_capture_queue_bytes` | gauge | product | Bytes this product has queued for its disk worker. |
| `sentinel_capture_queue_used_bytes` | gauge | - | Bytes queued across all products. |
| `sentinel_capture_queue_pool_bytes` / `_floor_bytes` | gauge | - | The pool total and the per-product floor. |
| `sentinel_capture_stored_frames_total` | counter | product | WebSocket frames written to the product's RAWL2 files. A silent product is a flat line. |
| `sentinel_capture_file_bytes_total` | counter | product | Bytes written to the product's RAWL2 files. |
| `sentinel_capture_sequence_rejects_total` | counter | product, reason | Live frames the sequence validator rejected (`missing`, `malformed`, `out_of_domain`, `gap`, `duplicate`, `regression`). Each one invalidates the book and reconnects. |
| `sentinel_capture_unanchored_starts_total` | counter | product | Connections whose first sequenced frame was not a snapshot. The first one in a row reconnects. |
| `sentinel_capture_unanchored_kept_total` | counter | product | A second unanchored start in a row, kept with the book withheld (logged as an error). |
| `sentinel_capture_baseline_starts_total` | counter | product | Connections whose first snapshot had a non-zero sequence (accepted). |
| `process_resident_memory_bytes`, `process_cpu_seconds_total`, `process_start_time_seconds`, `sentinel_build_info` | | | As for the server. |

Threading: the listener and the samplers run on the capture's main thread and read only
relaxed atomics. The ingest observer (mdc-io thread) writes the feed state; each disk
worker publishes its stored frames and bytes. A scrape never takes a session mutex and
never waits on the I/O thread, so it answers while T7 I/O is frozen (FM-127).

### Capture metrics: first deploy

1. Land the branch and build `main`.
2. Deploy the capture (maintainer: deploy procedure in `_private`).
3. Check: `curl -s 127.0.0.1:8091/metrics | rg '^sentinel_capture_feed_up'` shows one line
   per product, all 1 within about 10 s (connects are paced at 1/s).
4. Check VictoriaMetrics: `up{job="sentinel-capture"}` is 1 in vmui.
5. Restart Grafana to load the A3 change and the A4/A4b rules:
   `launchctl kickstart -k gui/$(id -u)/com.sentinel.grafana`.

## Optional storage dashboard

[Sentinel storage](grafana/dashboards/sentinel-storage.json) reads VictoriaMetrics.
An external collector supplies the `storage_` metrics below about once a minute.
Give each collection one sample timestamp and use stable, non-identifying labels.
Emit `device_online` for every drive each time. Omit unsupported measurements.
Current readings must match the latest collection and be less than three minutes old.

| Metric suffix after `storage_` | Labels | Meaning |
|---|---|---|
| `sample_timestamp_seconds`, `build_processes`, `copy_processes` | None | Collection time in Unix seconds and sampled compiler and rsync process counts. |
| `device_online`, `filesystem_{available,size}_bytes`, `temperature_celsius` | drive | Online (1) or offline (0), filesystem space and temperature. |
| `device_{read_bytes,written_bytes,reads,writes}_total` | drive | Paired OS byte and operation counters. Detaching a drive can reset them. |
| `apfs_{data_bytes,metadata_bytes,checkpoint_bytes,file_bytes,flushes}_total` | drive | APFS block writes by type, application file writes and flush counts. |
| `recording_sampler_up` | drive | 1 running, 0 stopped. |
| `recording_bytes_total` | drive, stream | Cumulative observed growth of open files. Rotation can hide final bytes. |
| `smart_{available,passed,unsafe_shutdowns_total}` | drive | Availability and pass flags (0 or 1) and a separate unsafe shutdown count. |
| `smart_lifetime_{read,written}_bytes` | drive | Firmware totals, which can lag the OS counters. |
| `smart_{wear_percent,spare_percent,spare_threshold_percent}` | drive | Endurance consumed, remaining spare capacity and its low threshold. |
| `smart_faults` | drive, kind | Absolute count per error type. |
| `backup_status` | drive, dataset | Latest attempt (−1 failed, 0 started, 1 verified). |
| `backup_{attempt,verified}_timestamp_seconds` | drive, dataset | Unix start times of the latest attempt and the last verified one. Retain the verified time until the next success. |
| `backup_last_{transferred,source}_bytes` | drive, dataset | Transferred bytes and eligible source bytes. |

The rolling 24-hour totals use [MetricsQL](https://docs.victoriametrics.com/victoriametrics/metricsql/#increase_prometheus)
counter changes between samples within the window. They account for detected resets
without projecting a partial day. Coverage sums intervals up to two minutes between
paired device byte samples. A surviving counter can include activity across a longer
gap. APFS and recording totals each cover their own samples, which can start later.
Units are decimal (1 GB = 10⁹ bytes). Device I/O, APFS blocks, file writes and
recording growth overlap. Compare them separately. Process counts and
`node_memory_swapped_out_bytes_total{job="node"}` give system context only.

## Alerts (Grafana, to ntfy)

| Alert | Fires when | For |
|---|---|---|
| A1 recorder stalled | `max by (product,layer) (sentinel_recorder_column_overdue_seconds) > 60` (only while that product is connected) | 1 m |
| A1b live feed down | `min by (product) (sentinel_live_feed_up) < 1`. Covers a dark live book even while history catches up from files and capture is healthy. | 5 m |
| A3 service down | `up{job=~"sentinel-server\|sentinel-capture\|node"} or (absent(up{job="sentinel-server"}) - 1) or (absent(up{job="sentinel-capture"}) - 1) or (absent(up{job="node"}) - 1)` is below 1. This gives one sample per required job: a failed scrape (up 0) and a job whose `up` series is missing (absent - 1 = 0) both fire for that job. When VictoriaMetrics does not answer, Grafana sends its DatasourceError notification. | 2 m |
| A3b T7 absent | `absent(node_filesystem_avail_bytes{mountpoint="/Volumes/T7"})` | 5 m |
| A4 capture product down | `max by (product) (sentinel_capture_feed_down_seconds) > 120`. The gauge is the down time, so there is no pending period. | 0 s |
| A4b capture queue backing up | `100 * sum(sentinel_capture_queue_used_bytes) / max(sentinel_capture_queue_pool_bytes) > 50`. The disk worker is behind (FM-127); the capture exits when the pool is full. | 2 m |

The rules are in `grafana/provisioning/alerting/rules.yaml`. The contact point and policy
are in `contact-points.yaml`: one ntfy webhook, an inline ntfy template (`template=yes&title={{.title}}&message={{.message}}&priority=high`; the built-in `template=grafana` drops the priority, and iOS hides default-priority pushes), grouped by alert
name, repeated every 4 h while an alert fires. Grafana expands environment variables in
provisioning files. For this reason the annotation templates use `{{ .Labels.x }}` and do
not use `$labels`.

A2 (per-product L2 silence) and the rest of A4 (T7 below 50 GB, recorder disk errors) come
later. See the plan, section 4.

## Add a panel or a metric

- Panel: edit the dashboard in Grafana (log in as admin). Grafana does not save UI edits
  to provisioned dashboards. Use Share > Export, and keep "Export for sharing externally"
  off. Then replace the file in `grafana/dashboards/` with the JSON. Keep the `uid` and use
  datasource uid `sentinel-vm`. Commit the file. Grafana reloads it within 30 s.
- Metric: register it at startup with `sentinel::metrics::MetricsRegistry`
  (`libs/core/metrics/MetricsRegistry.hpp`):
  - Use `counter()` or `gauge()` for a value that a hot path updates. The update is one
    relaxed atomic operation.
  - Use `counterFn()` or `gaugeFn()` for a value that is read at scrape time on the main
    thread. The sampler reads only atomics or state that the main thread owns. It never
    reads non-atomic state from another thread.
  - Add the metric to the table above, and to a dashboard if it matters.
- Scrape target: add a job to `prometheus.yml`. VictoriaMetrics reloads the file within
  60 s.


### Server per-product metrics deploy

The conductor deploys the server before reloading Grafana alert provisioning.
Check `sentinel_live_feed_up{product}` for every captured product, plus its
`sentinel_live_feed_up_total` / `sentinel_live_feed_down_total` counters.
The server exports no `sentinel_mdc_*` series. A1b retains each product label;
A1 remains the recorder's per-product/layer deadline alert. Subscribing or
closing a GUI chart does not create or remove a feed or its health series.

### Capture fan-out metrics (slice B)

The existing capture endpoint and scrape job expose these additional series;
no new listener, scrape job or monitoring service restart is required.

| Metric | Type | Labels | Meaning |
|---|---|---|---|
| `sentinel_fanout_running` | gauge | - | 1 while serving; 0 during setup backoff, stop or service failure |
| `sentinel_fanout_setup_failures_total` | counter | - | Setup/service failures; retries back off 30 s to 10 min while journaling continues |
| `sentinel_fanout_clients` | gauge | - | Connected sockets, at most 8 (includes pending handshakes) |
| `sentinel_fanout_queue_bytes` | gauge | client | Bounded pending wire bytes, including partial record and queue pointer; stable slot 0..7, zero when unused |
| `sentinel_fanout_disconnects_total` | counter | reason | `slow_client`, `ingress_overflow`, `peer_closed`, `protocol`, `shutdown`, `capacity`, `internal_error`, `handshake_timeout`, `malformed_ingress` |
| `sentinel_fanout_ring_bytes` | gauge | product | Retained wire bytes plus entry accounting; independent of disk QueuePool |
| `sentinel_fanout_ring_oldest_age_seconds` | gauge | product | Monotonic age of oldest retained publication; 0 when empty; sampled at least once per second |
| `sentinel_fanout_ingress_bytes` | gauge | product | Pending writer-to-fanout record/control bytes and object accounting; separate 32 MiB/product cap |
| `sentinel_fanout_ingress_drops_total` | counter | product | Record/control events refused by fanout ingress; forces socket resume, does not drop journal records |
| `sentinel_fanout_resume_hits_total` / `_misses_total` | counter | product | Retained cursor versus explicit journal catch-up |

All scrape reads are atomic. Client labels reuse bounded slots; they are not
permanent consumer identities and never contain peer addresses, paths or secrets.
Memory budgets charge shared wire records in each referring client queue, so
summing these metrics is a conservative accounting bound, not process RSS.
Watch any increase in `slow_client`, `ingress_overflow`, `internal_error` or ingress
drops during deploy. A resnapshot or an ordinary reconnect should not affect
another product's feed gauge or disk queue.

Grafana **Capture fan-out down** alerts when `sentinel_fanout_running < 1` for
5 minutes. Missing series do not trigger this rule: the service-down rule covers
capture scrape failure. Inspect the logged setup reason and repair the socket
path/permissions or listener conflict; capture retries without a service restart.

## Shadow roller (server :8090)

Opt in with `roller_shadow.enabled` in the server YAML. Defaults are off;
`journal_dir` is the RAWL2 root, `dir` is the separate HMC2 shadow root
(deployment: `/Volumes/T7/sentinel-data/hmc2`), `socket` defaults to
`~/Sentinel-runtime/run/capture.sock`, and `from` is a required UTC-midnight
ISO timestamp for the first journal day. Set the start deliberately before
turning it on. Existing per-day `roller.json` checkpoints retain the replay
policy/range and select the first incomplete day. The output must be disjoint from the journal and
configured archival recording/fallback roots, including symlink aliases.
`fault_min_duration_ms` defaults to 120000 and must be positive. It is the
minimum elapsed time for an identical-failure streak before slow probes begin.

| Metric | Type | Labels | Meaning |
| --- | --- | --- | --- |
| `sentinel_roller_anchor_failures_total` | counter | product | Failed optional anchor writes/exports (including degraded skips), candidate enumeration or pruning attempts. Normal rolling continues; explicit anchor rebuilds fail. Registered idempotently at roller startup. |
| `sentinel_roller_journal_corrupt_blocks_total` | counter | product | Distinct (run, segment, offset) payload, header, framing or index failures encountered by journal readers in this process, including anchor searches and batch comparisons. Replays do not count the same block again. |
| `sentinel_roller_shadow_running` | gauge | product | 1 while applying durable records; 0 during setup/retry/stop. Present only when enabled. |
| `sentinel_roller_shadow_lag_seconds` | gauge | product | Scrape-time age of last applied durable record, -1 before the first record. |
| `sentinel_roller_shadow_records_applied_total` | counter | product | Applied durable records, including deterministic restart/day warmup replay. |
| `sentinel_roller_shadow_setup_failures_total` | counter | product | Setup, socket framing, continuity or write failures that trigger backoff. Malformed journal payloads invalidate and continue like batch. |
| `sentinel_roller_rollup_invalidation_failures_total` | counter | product | Failed derived-rollup deletion attempts in serving mode; these do not stop the product worker or its checkpoint. Expected 0. |
| `sentinel_roller_shadow_fault_cooldown` | gauge | product | 1 after at least three identical consecutive faults spanning `fault_min_duration_ms` without new committed progress; 0 after new durable checkpoint progress or a different fault. |
| `sentinel_roller_shadow_retry_exhausted` | gauge | product | 1 after 32 failures without new committed progress, across error reasons; cooldown probes continue. New committed progress clears it to 0. |
| `sentinel_roller_shadow_fault_cooldowns_total` | counter | product | Entries into the persistent-fault slow probe loop. |
| `sentinel_roller_shadow_start_failures_total` | counter | - | Supervisor construction failure, such as inability to create worker threads. |
| `sentinel_roller_shadow_mismatch_total` | counter | product, layer | Persisted count of strict same-journal mismatching buckets, including one-sided missing and partial buckets. Series absent until checkpoint restore completes; restart does not re-count old hours. |
| `sentinel_roller_shadow_last_comparison_timestamp_seconds` | gauge | product | Completion time of last successful hourly report; 0 before the first. |
| `sentinel_roller_shadow_comparison_failures_total` | counter | product | Hourly oracle/report failures; failed hours retry at the next pass. |

The independent comparison worker runs hourly over fully committed completed
UTC hours, with persistent per-product/day oracle output and sequential
product/hour processing.
It calls the same diff implementation as `hmc2_diff`. Strict live-vs-batch
mismatches increment the gate metric. This hourly self-check is retained, including
checkpointed progress and mismatch totals across restarts. It compares only the
live roller and a re-roll of the same journal; no primary recorder is read.

`sentinel-roller-journal-corruption` pages when the per-product corruption
counter increases over two hours, matching the shadow mismatch rule. It resolves
when that window contains no new counted damage. Repeated reads of the same
damaged region do not increment the counter again. Damage discovered before the
first scrape may not produce an observed increase; the error log still records it.
Read `Roller journal corrupt block` for product, file, offset and reason. The
roller skips corrupt payloads and framing using a validated closing index or a
bounded successor-header scan, and invalidates observation until a new exchange
snapshot. A damaged/missing index is treated as unsealed. `capture-verify` remains
strict. Preserve RAWL2 files; do not repair them in place. Product startup registers
`registerJournalMetrics(registry, product)` idempotently in the server registry.

Grafana provisions `sentinel-roller-shadow-mismatch` (increase over 2 h) and
`sentinel-roller-shadow-down` (product down for 5 min); absence is OK while
the roller is disabled. The live-feed and recorder health rules cover serving.
Read `Shadow roller retry` for the error and 1 s to 60 s exponential backoff.
After **three identical consecutive failures spanning at least two minutes by
default without a newer committed watermark**, that product probes once every
**ten minutes**, including storage faults and unavailable journal volumes.
`sentinel-roller-shadow-fault-cooldown` pages after the gauge remains set for
another **two minutes**. Replaying the old checkpoint does not reset
the streak. After 32 failures without new committed progress (even with changing
errors), `Shadow roller retry limit reached` logs one error per exhaustion episode,
sets `sentinel_roller_shadow_retry_exhausted` to 1, and keeps probing every
`failureCooldown` (ten minutes by default), even if the error changes.
`sentinel-roller-shadow-retry-exhausted` pages immediately while that gauge is 1:
check capture, the journal volume and the log. New committed progress clears
the gauge and logs `Shadow roller retry budget recovered`; no restart is needed.
Socket/retract/EOF recovery keeps the applied durable book in memory
and resumes the journal at its exclusive applied cursor. Recorder failures and
process restarts reconstruct from the first incomplete day's anchor with the
persisted commit floor; resuming a stateless book at a position alone is invalid.
No additional book-state snapshot format is introduced.

`<shadow>/<product>/comparison.json` atomically persists the exclusive compared
hour, both mismatch totals, start-day identity and report completion time. Both
layers must finish before that transaction; metrics publish only after it is
durable. Restarts restore totals without exposing a transient zero. Already
compared hours are skipped even if a later run changes those historical files;
use a fresh shadow root for an intentional full re-audit. Do not delete this
checkpoint to silence alerts. If a previously observed comparison checkpoint
disappears, the checker retains its totals and reports a comparison failure
until the checkpoint is restored; it does not start a fresh audit.

The hourly oracle persists its output, checkpoint and replay anchors under
`<shadow>/shadow-oracle/<product>/<dayMs>`, outside the served product trees.
A stable day ceiling and an anchor at each completed hour let the next pass
resume at its checkpoint and process the new hour. Missing or incompatible
anchors still fall back to journal replay. Corrupt oracle checkpoint state resets
only that day's derived oracle and re-rolls it; journal errors propagate without
wiping the oracle. At day rollover, older oracle day directories are removed;
symlinks and non-directory entries are left untouched. These oracle caches are
separate from `comparison.json`, whose persisted totals and audit watermark
retain the behavior described above.

`roller_shadow.products` lists the rolled products (default: the server's
`default_symbols`). A listed product with no RAWL2 file whose header
`product_metadata.product_id` matches under `journal_dir/<product>` is refused
at startup: an `E` line `Roller refused product=...`, one
`setup_failures_total` increment, `running 0`, lag -1, and no worker. An
unmounted `journal_dir` is not a refusal; the worker retries as usual.

### Serving (`recording.source: roller`, slice D-a)

`recording.source` must explicitly be `roller`, the only accepted source (requires
`recording.enabled` and `roller_shadow.enabled`). Chunks, availability,
`recording.available` and the live minute come from `roller_shadow.dir` and
the roller. Committed minutes are published from the history recorder, which
still applies only durable fan-out prefixes. The forming minute comes from a
**live lead**: a non-persisting fork of the day's history state that also
applies each provisional fan-out record as it arrives and ticks every 250 ms
on the wall clock. A retract, disconnect, EOF, socket failure or day end drops
the lead and withdraws every provisional minute it published from the live
cache (`LiveService::retractProvisional`; committed minutes stay). The next
raw-tail frame omits them, and the client drops omitted provisional minutes
(`LiveEdge`); when no provisional minute is left the frame resends the newest
final so it still reaches the client. A lead therefore publishes only while
the live cache holds a committed minute of both layers: after a restart (whose
replay republishes no final) it seeds the newest persisted minute from the
served root, and on a root with none yet it waits for the first commit
(`Roller live lead waits for a committed minute`). The next fork republishes the forming
minute from durable history.
The lead is forked once per start, per UTC day (about 2 s without a forming
minute at 00:01 UTC while the new day replays from its anchor) and per
provisional discard.

| Metric | Type | Labels | Meaning |
| --- | --- | --- | --- |
| `sentinel_roller_shadow_live_lead_forks_total` | counter | product | Live leads forked from durable history (serving only). Steady growth beyond one per day means repeated provisional discards: read `Shadow roller retry`. |
| `sentinel_recorder_running` | gauge | - | 1 when recording is served: serving roller attached. |
| `sentinel_recorder_last_column_timestamp_seconds`, `sentinel_recorder_column_overdue_seconds` | gauge | product, layer | Same series, from the roller's committed watermarks for `roller_shadow.products`; overdue is present while that product's worker is running. |
| `sentinel_recorder_live_publish_drops_total` | counter | - | Roller publications the live cache refused. |

The columns-written counter measures serving roller minute appends. Dashboards use
`sentinel_roller_invalidations_total` and `sentinel_roller_write_errors_total`.
There are no primary queue-drop, late-event, backward-step, invalidation or disk-error
series. Served watermarks never move back across the daily anchor replay.

`sentinel-roll` refuses a roller-served `roller_shadow.dir` for unscoped
batch, judged on each config file and on their merge (the private
`config/.server_config.yaml` overrides per key, as in the server). `--product-lease` takes the shared root lease plus the product's
exclusive lease (INV-115): it may repair a product the live roller is not
rolling, and fails on the product lock for one it is rolling.

Startup lines: `Roller started ... mode=shadow`, or `mode=live` when serving
(diagnostic only: it precedes the checkpoint policy check and the leases).
When serving, `Roller writer open product=...` follows each product's history
writer (diagnostic). A product is healthy (`Roller writer healthy`) from the
first durable checkpoint of that writer, which follows a committed minute at
the next minute boundary, until any failure or the writer closing (also each
UTC midnight): then `Roller serving not ready product=... reason=...`.
`Roller serving ready products=N` is logged whenever all N configured products
are healthy at once; a refused product, a held lease, a policy mismatch or a
failing checkpoint keeps it absent. `deploy-runtime.sh` accepts `Recording v2
started`, or a roller log whose latest readiness line is `ready`, read once
from the regular (non-symlink) log file named for the PID launchd reports
after the restart (never the replaced PID), headed with that PID and `exe=`
the deployed binary, and only if launchd still reports that PID after the
read. The server window is 150 s (capture 60 s): readiness needs the catch-up
and the next minute boundary after a commit. `deploy-runtime.sh
check-server-log <log dir> <pid> <exe>` runs the same log check. Probe `roller.live` logs every forming-minute publication
with `ageMs` (now minus bucket start plus observed time) and the lowest
native price in it.

### Live feed from the journal

The server requires `recording.source: roller` and `roller_shadow.enabled`.
`primary` is refused at startup. The server opens no Coinbase
WebSocket. Each roller worker keeps a whole raw book following its history feed
and, at the socket tip, a live copy that applies provisional fan-out records.
The model receives journal-header metadata, one synthesized snapshot and then
updates and trades as queued hand-offs. Admission accepts only `rollerProducts()`
(`roller_shadow.products`, or normalized `default_symbols` when empty); other
products get `invalid_product`. REST serves candle history only.

There is no `recording.live_feed` setting. The deployed S8b loader (`110e970`)
already ignores that key, so deleting its YAML line preserves every effective
setting on that binary. The old MDC WebSocket/cap keys are also ignored; only
`ssl_ca_bundle` is still read for REST TLS.

A retract, disconnect, EOF or worker failure invalidates the product's book
(`Journal live book invalidated`, status `invalidated` on the wire); the next
tip re-seeds it from durable state (`Journal live seed`). So does 30 s without
a socket record at the tip (`Journal live tip silent`): a frozen capture
(FM-127) shows as an invalid book and `sentinel_live_feed_up 0`, not as a
quiet book. A UTC midnight re-seeds once without invalidating. The model's
"wait for the next upstream snapshot" paths (raw band exceeded, raw BBO
unavailable) ask the worker for a fresh snapshot instead (`Live book re-seed
requested`, at most once per product per second; a request inside that second
is kept and sent at the deadline, `Live book re-seed deferred`); nothing asks
capture to resubscribe. Trades reach the model once per journal position;
after a recovery the gap is filled from the journal, but a restart never
replays the day's trades. Candles of a captured product close on its own
journal time, never on this process's wall clock: the worker hands over the
receive time of the newest delivered record (heartbeats included, so a quiet
product still advances, about once per second) and the model closes buckets
that ended 1 s before it; each trade also closes the buckets before its own
time, and a bucket already closed is never reopened by a late trade. Bars are
therefore a function of the delivered record sequence only: a stall followed
by a journal catch-up (however late it is detected) builds exactly the bars
uninterrupted delivery would. Quiet buckets are carried up to the watermark,
at most 300 per timeframe (1 s and 1 m alike) per advance; an advance jumps
that far only across a journal gap with no records at all (capture down),
which uninterrupted delivery shares.

`sentinel_live_feed_up{product}` and its transition counters follow TransportUp /
TransportDown records and the 30 s tip-silence guard. Capture's own
`sentinel_capture_feed_up` reports the upstream connection. Probe `journal.live`
logs every provisional record handed to the model with `ageMs` (now minus
capture receive time).
