#include "ShadowRoller.hpp"
#include "CandleRestore.hpp"
#include "FanoutPacketBuffer.hpp"
#include "ResnapshotPolicy.hpp"
#include "SentinelLogging.hpp"
#include "capture/CaptureFanout.hpp"
#include <QDir>
#include <QLocalSocket>
#include <algorithm>
#include <charconv>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <fstream>
#include <map>
#include <thread>
#include <unordered_set>

namespace sentinel::roller {
namespace fs = std::filesystem;
using json = nlohmann::json;
namespace {
constexpr int64_t Hour = 3600000, Day = 86400000;
struct ShadowStopped {};
int64_t nowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}
JournalPos position(const json &j, const std::string &product) {
  const auto p = capture::parsePosition(j);
  if (p.product != product)
    throw std::runtime_error("fanout product mismatch");
  return {p.product, p.runId, p.block, p.record};
}
bool beforeOrEqual(const JournalPos &a, const JournalPos &b) {
  return a.run == b.run &&
         std::pair(a.block, a.record) <= std::pair(b.block, b.record);
}
uint64_t little(const char *p, size_t n) {
  uint64_t v = 0;
  for (size_t i = 0; i < n; ++i)
    v |= uint64_t(uint8_t(p[i])) << (8 * i);
  return v;
}
// Probe only (evaluated when roller.live is enabled): lowest native row price.
double lowestPrice(const recording::Hmc2Record &r) {
  int64_t low = INT64_MAX;
  for (const auto &e : r.entries)
    low = std::min(low, e.row);
  return r.entries.empty() ? 0.0
                           : double(low) * double(r.header.rowTickUnits) /
                                 r.header.priceScale;
}
// Roller worker thread only. History applies durable fan-out prefixes and publishes Finals only;
// the lead is a non-persisting fork that also applies provisional records as they arrive. On any
// discard (retract, disconnect, EOF, socket failure) or day end, drop the lead, then retract its
// provisional output (committed minutes stay); the next fork republishes from durable history.
class LiveLead {
  const ShadowConfig &cfg;
  const std::string product;
  metrics::Counter &forks;
  std::function<int64_t()> committedThrough;
  bool waitLogged = false;
  bool published = false; // lead worker writes; read after the worker joined
  recording::BookRecorder *history = nullptr;
  const JournalFeed *historyFeed = nullptr;
  std::unique_ptr<JournalFeed> feed;
  std::unique_ptr<recording::BookRecorder> lead;
  int64_t lastTickMs = 0, nextFailureLogMs = 0, nextForkMs = 0;
  int64_t now() const {
    return cfg.liveNowForTest ? cfg.liveNowForTest() : nowMs();
  }
  void failed(const char *where, const std::exception &e) {
    discard();
    const auto t = nowMs();
    if (t >= nextFailureLogMs) {
      nextFailureLogMs = t + 10000;
      sLog_Warning("Roller live lead dropped product="
                   << product << " at=" << where << " error=" << e.what());
    }
  }
  void tick() {
    const auto t = now();
    if (t - lastTickMs < 250)
      return;
    lastTickMs = t;
    lead->onTick(t);
  }
  // A withdrawal reaches a client only with a committed minute to resend.
  // After a restart history republishes none (replay below the commit floor):
  // seed the newest persisted minute of each layer, or wait for the first.
  bool finalsCached() {
    if (!cfg.ensureLiveFinal)
      return true;
    for (const auto *layer : {"near", "deep"}) {
      if (cfg.ensureLiveFinal(product, layer, nullptr))
        continue;
      const auto end = committedThrough();
      std::shared_ptr<recording::Hmc2Record> newest;
      for (const auto back : {Hour, Day}) {
        if (end <= recording::kHmc2MinMs)
          break;
        auto rows = recording::Hmc2Store::readRange(
            cfg.outputRoot, product, layer, 60000,
            std::max(recording::kHmc2MinMs, end - back), end);
        if (!rows.empty()) {
          newest =
              std::make_shared<recording::Hmc2Record>(std::move(rows.back()));
          newest->committedThroughMs = newest->bucketStartMs + 60000;
          break;
        }
      }
      if (!newest || !cfg.ensureLiveFinal(product, layer, newest))
        return false;
    }
    return true;
  }

public:
  LiveLead(const ShadowConfig &c, std::string p, metrics::Counter &f,
           std::function<int64_t()> committed)
      : cfg(c), product(std::move(p)), forks(f),
        committedThrough(std::move(committed)) {}
  ~LiveLead() { discard(); }
  bool enabled() const { return bool(cfg.publisher); }
  void attach(recording::BookRecorder *h, const JournalFeed *f) {
    history = h;
    historyFeed = f;
    if (!h)
      discard();
  }
  // Joins the lead worker first: no publication of withdrawn input follows
  // the withdrawal.
  void discard() {
    lead.reset();
    feed.reset();
    if (!std::exchange(published, false) || !cfg.retractLive)
      return;
    try {
      cfg.retractLive(product);
      sLog_Data("Roller live provisional withdrawn product=" << product);
    } catch (const std::exception &e) {
      sLog_Error("Roller live withdrawal failed product="
                 << product << " error=" << e.what());
    }
  }
  // At the socket, after every returned record reached history: fork from the
  // durable state, then apply the provisional suffix received so far.
  void ensure(const std::deque<JournalRecord> &pending) {
    if (!enabled() || lead || !history || !historyFeed || nowMs() < nextForkMs)
      return;
    try {
      if (!finalsCached()) {
        if (!std::exchange(waitLogged, true))
          sLog_Data("Roller live lead waits for a committed minute product="
                    << product);
        nextForkMs = nowMs() + 1000;
        return;
      }
      auto publish = [this, sink = cfg.publisher, name = product](
                         std::shared_ptr<const recording::Hmc2Record> r) {
        published = true;
        sLog_Probe("roller.live",
                   "product=" << name << " layer=" << r->header.layer
                              << " bucket=" << r->bucketStartMs
                              << " observed=" << r->observedMs
                              << " entries=" << r->entries.size() << " ageMs="
                              << nowMs() - (r->bucketStartMs + r->observedMs)
                              << " lowPrice=" << lowestPrice(*r));
        sink(std::move(r));
      };
      const auto began = std::chrono::steady_clock::now();
      lead = history->forkLead(std::move(publish), cfg.livePublishMs);
      feed = std::make_unique<JournalFeed>(*historyFeed);
      feed->onSnapshot = [this](int64_t e, int64_t l,
                                std::vector<recording::Level> v) {
        lead->onSnapshotAt(product, e, l, std::move(v));
      };
      feed->onUpdates = [this](int64_t e, int64_t l,
                               std::vector<recording::Level> v) {
        lead->onUpdatesAt(product, e, l, std::move(v));
      };
      feed->onInvalid = [this](int64_t t, const std::string &reason) {
        lead->onInvalid(product, t, reason);
      };
      feed->onTick = [this](int64_t t) { lead->onTick(t); };
      feed->onTrade = {};
      feed->onDuplicateTrade = {};
      feed->onConnection = {};
      feed->onConnectionChange = {};
      forks.inc();
      sLog_Data("Roller live lead forked product="
                << product << " provisional=" << pending.size() << " forkUs="
                << std::chrono::duration_cast<std::chrono::microseconds>(
                       std::chrono::steady_clock::now() - began)
                       .count());
      for (const auto &r : pending)
        feed->apply(r);
      lastTickMs = 0;
      tick();
    } catch (const std::exception &e) {
      failed("fork", e);
      nextForkMs = nowMs() + 1000; // never a fork per socket read
    }
  }
  void apply(const JournalRecord &r) {
    if (!lead)
      return;
    try {
      feed->apply(r);
      tick();
    } catch (const std::exception &e) {
      failed("apply", e);
    }
  }
  // Socket waits: wall-clock ticks advance the forming minute using the
  // recorder's 250 ms timer.
  void idle() {
    if (!lead)
      return;
    try {
      tick();
    } catch (const std::exception &e) {
      failed("tick", e);
    }
  }
};
// Journal live feed, roller worker thread only. The
// server's live model follows this product's journal through cfg.model:
// - `durable` follows the history feed (durable records, catch-up included;
//   RollOptions::onFeed chains its callbacks, so nothing is parsed twice);
// - at the socket tip `live` starts as a copy of it and applies every
//   provisional record on arrival through its own fork of the history feed.
// Nothing reaches the model before the tip. Each seed (first tip, recovery, day
// rotation, silence) hands over the header metadata and one synthesized
// snapshot, then one queued hand-off per provisional record. A failure, a
// provisional discard or tipSilenceMs without a socket record invalidates the
// model's book and reports connected=false; the next tip re-seeds from durable
// state. A day rotation re-seeds without invalidating. Trades reach the model
// once per journal position: provisional ones on arrival; durable ones only to
// fill a gap after the model was live (never the day's history at a restart).
class ModelTap {
  using Book = JournalBook;
  const ShadowConfig &cfg;
  const std::string product;
  std::atomic<bool> &reseed; // set by ShadowRoller::requestReseed
  Book durable, live;
  bool durableUp = true, liveUp = false;
  bool seeded = false;   // live follows the socket tip
  bool shown = false;    // the model holds a book from this tap
  bool reported = false; // last connection state handed to the model
  int64_t sentSecond = INT64_MIN; // last ModelSink::watermark journal second
  int64_t flowReceiveMax = INT64_MIN; // exact M before this record's trades
  bool tradeHere = false; // the record being applied carries new trades
  const JournalFeed *history = nullptr;
  std::unique_ptr<JournalFeed> feed;
  // Newest journal position whose trades reached the model.
  std::optional<JournalPos> delivered;
  // After a candle restore: the restored trade ids plus every nonempty id
  // delivered since, until TradeIdWindowCapacity nonempty ids were delivered.
  // Survives feed replacement (retries, day rotation, recovery); inactive it
  // passes every trade, as without a restore.
  struct TradeGate {
    std::unordered_set<std::string> ids;
    uint64_t delivered = 0;
    bool active = false;
    uint64_t drops = 0;
  } gate;
  std::string lastRun;
  json sentMetadata;
  int64_t lastRecordMs = 0;
  // Bound by the current LiveSource (run order and header metadata).
  std::function<bool(const JournalPos &, const JournalPos &)> older;
  std::function<const json *(const std::string &)> metadataOf;
  int64_t now() const {
    return cfg.liveNowForTest ? cfg.liveNowForTest() : nowMs();
  }
  // Strictly newer than the delivered position; unknown order is not newer.
  bool undelivered(const JournalPos &p) const {
    if (!delivered)
      return false;
    if (!older)
      return false;
    try {
      return !older(p, *delivered);
    } catch (const std::exception &) {
      return false;
    }
  }
  void sendMetadata(const std::string &run) {
    lastRun = run;
    if (!metadataOf)
      return;
    try {
      const auto *m = metadataOf(run);
      if (!m || *m == sentMetadata)
        return;
      sentMetadata = *m;
      cfg.model.metadata(product, *m);
    } catch (const std::exception &e) {
      sLog_Warning("Journal live metadata unavailable product="
                   << product << " run=" << run << " error=" << e.what());
    }
  }
  void show(const Book &b) {
    std::vector<OrderBookLevel> bids, asks;
    bids.reserve(b.bids.size());
    asks.reserve(b.asks.size());
    for (auto it = b.bids.rbegin(); it != b.bids.rend(); ++it)
      bids.push_back({it->first, it->second});
    for (const auto &[price, size] : b.asks)
      asks.push_back({price, size});
    cfg.model.snapshot(product, std::move(bids), std::move(asks),
                       b.envelopeMs);
    shown = true;
  }
  void hide(const std::string &reason) {
    if (!std::exchange(shown, false))
      return;
    cfg.model.invalidate(product, reason);
  }
  void report() {
    const bool connected = seeded && liveUp;
    if (connected == std::exchange(reported, connected))
      return;
    cfg.model.connection(product, connected);
  }
  // Candles close on journal time: the newest delivered record's receive
  // time, after its trades, once per journal second (ModelSink::watermark).
  void sendWatermark(const JournalRecord &r) {
    const int64_t ms = r.record.time.systemNs / 1000000;
    const int64_t second = ms / 1000 - (ms % 1000 < 0);
    if (second <= sentSecond)
      return;
    sentSecond = second;
    if (cfg.model.watermark)
      cfg.model.watermark(product, ms);
  }
  void advanceFlowReceive(const JournalRecord &r) {
    flowReceiveMax = std::max(flowReceiveMax, r.record.time.systemNs / 1000000);
  }
  void handOffFlowReceive() {
    if (cfg.model.flowReceive) cfg.model.flowReceive(product, flowReceiveMax);
  }
  void duplicate(const Trade &t) {
    if (tradeHere && cfg.model.flowDuplicate) cfg.model.flowDuplicate(t);
  }
  // Every trade of an applied record goes through here (history and live).
  void deliver(const Trade &t) {
    if (!tradeHere)
      return;
    if (gate.active && !t.trade_id.empty()) {
      if (!gate.ids.insert(t.trade_id).second) {
        ++gate.drops;
        duplicate(t);
        sLog_Probe("journal.gate", "product=" << product << " drop=" << t.trade_id
                                              << " drops=" << gate.drops);
        return;
      }
      if (++gate.delivered >= JournalFeed::TradeIdWindowCapacity) {
        gate.active = false;
        gate.ids = {};
        sLog_Data("Journal trade gate expired product="
                  << product << " delivered=" << gate.delivered
                  << " drops=" << gate.drops);
      }
    }
    if (cfg.model.flowTrade) cfg.model.flowTrade(t, flowReceiveMax);
    else cfg.model.trade(t);
  }
  void unseed() {
    seeded = false;
    feed.reset();
    live.clear();
  }
  void serviceReseed() {
    if (!reseed.load(std::memory_order_relaxed) || !reseed.exchange(false))
      return;
    if (!seeded || !live.valid)
      return; // the next seed sends a snapshot anyway
    show(live);
    sLog_Data("Journal live re-seed product=" << product << " bids="
                                              << live.bids.size()
                                              << " asks=" << live.asks.size());
  }

public:
  ModelTap(const ShadowConfig &c, std::string p, std::atomic<bool> &r)
      : cfg(c), product(std::move(p)), reseed(r) {}
  bool enabled() const { return bool(cfg.model); }
  void bind(std::function<bool(const JournalPos &, const JournalPos &)> o,
            std::function<const json *(const std::string &)> m) {
    older = std::move(o);
    metadataOf = std::move(m);
  }
  // RollOptions::onFeed: follow the day's history feed. A new day replays
  // from its anchor, so the durable book starts empty.
  void observe(JournalFeed &f) {
    history = &f;
    durable.clear();
    durableUp = true;
    f.onSnapshot = [this, next = std::move(f.onSnapshot)](
                       int64_t e, int64_t l, std::vector<recording::Level> v) {
      durable.snapshot(e, v);
      if (next)
        next(e, l, std::move(v));
    };
    f.onUpdates = [this, next = std::move(f.onUpdates)](
                      int64_t e, int64_t l, std::vector<recording::Level> v) {
      durable.apply(e, v);
      if (next)
        next(e, l, std::move(v));
    };
    f.onInvalid = [this, next = std::move(f.onInvalid)](
                      int64_t t, const std::string &reason) {
      durable.clear();
      if (next)
        next(t, reason);
    };
    f.onTrade = [this](const Trade &t) { deliver(t); };
    f.onDuplicateTrade = [this](const Trade &t) { duplicate(t); };
    f.onConnection = [this](bool up) { durableUp = up; };
  }
  // Once per process, before roll(): the model holds the rebuilt window
  // through r.through, so trades start right after it and the restored ids
  // are not delivered again.
  void handoff(CandleRestore &r) {
    if (!delivered)
      delivered = r.through;
    sentSecond = std::max(sentSecond, r.sentSecond);
    gate.ids = std::move(r.tradeIds);
    gate.delivered = 0;
    gate.active = true;
    gate.drops = 0;
  }
  std::pair<JournalBook,bool> anchorBook() const { return {durable,durableUp}; }
  void restoreAnchor(const JournalBook& book, bool up) {
    durable = book; durableUp = up;
  }
  // onRecorder(nullptr): the day's feed goes away (day end or failure). Quiet:
  // the model keeps its book until the next seed or drop().
  void detach() {
    history = nullptr;
    unseed();
  }
  // Before history applies a durable record (RollOptions::nextRecord).
  void durableRecord(const JournalRecord &r) {
    tradeHere = !seeded && undelivered(r.pos);
    if (tradeHere)
      delivered = r.pos;
    // Initial catch-up only feeds the durable recorder. The model is seeded
    // at the tip, so it must not see catch-up receive time without its trades.
    if (tradeHere) advanceFlowReceive(r);
  }
  // After history applied a durable record: a gap-fill record (its trades
  // were delivered) also advances the candle watermark.
  void durableApplied(const JournalRecord &r) {
    if (tradeHere && !seeded) {
      handOffFlowReceive();
      sendWatermark(r);
    }
  }
  // At the socket tip, after every returned record reached history.
  void ensure(const std::deque<JournalRecord> &pending,
              const JournalPos &applied) {
    if (seeded || !history)
      return;
    const auto began = std::chrono::steady_clock::now();
    sendMetadata(applied.run);
    live = durable;
    liveUp = durableUp;
    feed = std::make_unique<JournalFeed>(*history);
    feed->onSnapshot = [this](int64_t e, int64_t,
                              std::vector<recording::Level> v) {
      live.snapshot(e, v);
      show(live);
    };
    feed->onUpdates = [this](int64_t e, int64_t,
                             std::vector<recording::Level> v) {
      live.apply(e, v);
      if (!shown)
        return;
      std::vector<BookLevelUpdate> updates;
      updates.reserve(v.size());
      for (const auto &l : v)
        updates.push_back({l.isBid, l.price, l.size});
      cfg.model.updates(product, std::move(updates), e);
    };
    feed->onInvalid = [this](int64_t, const std::string &reason) {
      live.clear();
      hide(reason);
    };
    feed->onTrade = [this](const Trade &t) { deliver(t); };
    feed->onDuplicateTrade = [this](const Trade &t) { duplicate(t); };
    feed->onConnection = [this](bool up) {
      liveUp = up;
      report();
    };
    feed->onTick = {};
    feed->onConnectionChange = {}; // the history feed's copy
    seeded = true;
    if (!delivered || undelivered(applied))
      delivered = applied; // the durable tip's trades are history
    lastRecordMs = now();
    if (live.valid)
      show(live);
    else
      hide("journal book invalid at the tip");
    sLog_Data("Journal live seed product="
              << product << " valid=" << live.valid
              << " bids=" << live.bids.size() << " asks=" << live.asks.size()
              << " provisional=" << pending.size()
              << " gate=" << (gate.active ? gate.ids.size() : 0)
              << " gateDrops=" << gate.drops << " seedUs="
              << std::chrono::duration_cast<std::chrono::microseconds>(
                     std::chrono::steady_clock::now() - began)
                     .count());
    for (const auto &r : pending)
      apply(r);
    if (seeded) // else a replayed record failed: dropped
      report();
  }
  // A provisional record at the tip, on arrival.
  void apply(const JournalRecord &r) {
    if (!seeded)
      return;
    lastRecordMs = now();
    if (r.pos.run != lastRun)
      sendMetadata(r.pos.run);
    tradeHere = undelivered(r.pos);
    if (tradeHere)
      delivered = r.pos;
    advanceFlowReceive(r);
    sLog_Probe("journal.live",
               "product=" << product << " kind=" << int(r.record.kind)
                          << " ageMs="
                          << nowMs() - r.record.time.systemNs / 1000000);
    try {
      feed->apply(r);
    } catch (const std::exception &e) {
      drop(std::string("journal live feed failed: ") + e.what());
      return;
    }
    handOffFlowReceive();
    sendWatermark(r);
    serviceReseed();
  }
  // Socket waits: the tip-age guard and re-seed requests.
  void idle() {
    if (!seeded)
      return;
    if (now() - lastRecordMs >= cfg.tipSilenceMs) {
      sLog_Warning("Journal live tip silent product="
                   << product << " ms=" << now() - lastRecordMs);
      drop("journal tip silent");
      return;
    }
    serviceReseed();
  }
  // Failure or provisional discard: the model's book is invalid until the
  // next seed.
  void drop(const std::string &reason) {
    unseed();
    if (shown)
      sLog_Data("Journal live book invalidated product=" << product
                                                        << " reason=" << reason);
    hide(reason);
    report();
  }
};
// Serving path only, roller worker thread only (FM-121). LiveSource polls it
// at the live socket tip, never during replay or a handshake, and writes the
// command it returns on this product's fan-out connection. The decision is
// ResnapshotPolicy's, from the day's history recorder (the production column
// writer; none yet means no usable snapshot), the history feed's connection
// changes and records arriving at the live tip. History replays, the hourly
// oracle and shadow-only runs construct no requester.
class Resnapshots {
  using Clock = ResnapshotPolicy::Clock;
  const std::string product;
  metrics::Counter &requests;
  metrics::Gauge &waiting;
  ResnapshotPolicy policy;
  recording::BookRecorder *history = nullptr;
  Clock::time_point lastPoll{};
  std::string reason;
  unsigned attempts = 0;
  bool live = false; // LiveSource is at the live tip

public:
  Resnapshots(const ShadowConfig &c, std::string p, metrics::Counter &r,
              metrics::Gauge &w)
      : product(std::move(p)), requests(r), waiting(w),
        policy({c.resnapshotRetryMin, c.resnapshotRetryMax, c.resnapshotReset,
                c.resnapshotGrace, c.resnapshotLiveWindow}) {}
  void attach(recording::BookRecorder *h) { history = h; }
  void connectionChanged() { policy.connectionChanged(Clock::now()); }
  // Activity evidence: a durable record the history feed applied while the
  // source is live, the same ordered stream that reports connection changes
  // (a provisional record can precede its connection change by ~1 s).
  void applied() {
    if (live)
      policy.frame(Clock::now());
  }
  void online() { live = true; }
  // Leaving the live tip: publish "not waiting"; the policy keeps its state.
  void offline() {
    live = false;
    waiting.set(0);
  }
  // The command to write now, if one is due. Polls at most every 250 ms.
  std::optional<std::string> due() {
    const auto now = Clock::now();
    if (now - lastPoll < std::chrono::milliseconds(250))
      return std::nullopt;
    lastPoll = now;
    auto wait = history ? history->snapshotWait(product)
                        : recording::BookRecorder::SnapshotWait{
                              "no usable snapshot", true};
    const bool waits = !wait.reason.empty();
    if (waits && !policy.waiting())
      attempts = 0;
    const auto action = policy.poll(now, waits);
    waiting.set(policy.waiting() ? 1 : 0);
    if (action == ResnapshotPolicy::Action::Satisfied && attempts)
      sLog_Data("Recording resnapshot satisfied: symbol="
                << product << " requests=" << attempts);
    if (action != ResnapshotPolicy::Action::Request)
      return std::nullopt;
    reason = (wait.upstream ? "upstream " : "recorder ") + wait.reason;
    return json({{"type", "resnapshot"}, {"product", product}}).dump() + "\n";
  }
  // After the write of the command due() returned.
  void sent(bool ok, const QString &error) {
    if (!ok) {
      sLog_Warning("Recording resnapshot request write failed symbol="
                   << product << " error=" << error.toStdString());
      return;
    }
    ++attempts;
    requests.inc();
    sLog_Warning("Recording resnapshot request: symbol="
                 << product << " reason=" << reason << " attempt=" << attempts
                 << " nextRetryMs=" << policy.retryDelay().count());
  }
  void reply(const std::string &status) {
    sLog_Data("Recording resnapshot reply: symbol=" << product
                                                    << " status=" << status);
    if (status == "forwarded")
      policy.forwarded();
  }
};
// A bounded synchronous socket, owned by this product's worker only. Timeouts
// periodically check cancellation; no Qt event loop or main-thread invocation.
class LiveSource {
  const ShadowConfig &cfg;
  const std::string product;
  const std::atomic<bool> &stopping;
  QLocalSocket socket;
  FanoutPacketBuffer buffer;
  std::deque<JournalRecord> pending;
  size_t pendingSize = 0;
  std::optional<JournalPos> ceiling, diskTarget, applied, received;
  bool diskDone = false, initialDetached = true, recovering = false;
  // At the socket with every returned record applied by history: the lead
  // may fork there.
  bool atTip = false;
  // Handshake done and durable replay finished: the source is live.
  bool live = false;
  // Connection of the newest applied / received record (unknown after an
  // anchor restore), and the newest received record that starts a capture
  // connection transition: a lifecycle record, or a new connection or run.
  // While it is still provisional no resnapshot is sent (O(1) per poll).
  std::optional<std::pair<std::string, uint64_t>> appliedConnection,
      receivedConnection;
  std::optional<JournalPos> pendingTransition;
  std::function<void(const std::string &)> retry;
  LiveLead *lead;
  ModelTap *tap;
  Resnapshots *resnapshots;
  std::unique_ptr<JournalReader> catchup;
  std::map<std::string, json> metadata;
  std::map<std::string, size_t> runOrder;
  void inventory() {
    JournalReader r(cfg.journalRoot, product);
    runOrder.clear();
    // The last file of each run wins. The catalog shares one metadata object
    // across files and runs with identical values: copy it once per run, and
    // again only where it changes inside a run.
    const JournalFile *last = nullptr;
    for (const auto &f : r.files()) {
      const std::string &run = f.run;
      if (!runOrder.contains(run))
        runOrder[run] = runOrder.size();
      if (!last || last->run != run || last->metadata != f.metadata)
        metadata[run] = *f.metadata;
      last = &f;
    }
  }
  bool older(const JournalPos &a, const JournalPos &b) {
    if (a.run == b.run)
      return beforeOrEqual(a, b);
    if (!runOrder.contains(a.run) || !runOrder.contains(b.run))
      inventory();
    return runOrder.at(a.run) < runOrder.at(b.run);
  }
  std::pair<json, std::string> packet() {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (!stopping) {
      // Bound both Qt's buffer and ours, even for a peer that never frames.
      if (auto p = buffer.take())
        return std::move(*p);
      if (socket.state() == QLocalSocket::UnconnectedState)
        throw std::runtime_error("fanout EOF; resume journal");
      if (std::chrono::steady_clock::now() > deadline)
        throw std::runtime_error("fanout idle timeout");
      if (lead) {
        if (atTip) // quiet socket: retry a fork the final-minute gate deferred
          lead->ensure(pending);
        lead->idle();
      }
      if (tap)
        tap->idle();
      requestResnapshot();
      if (socket.bytesAvailable() == 0)
        socket.waitForReadyRead(50);
      buffer.readFrom(socket);
    }
    throw ShadowStopped{};
  }
  void controlOrRecord() {
    auto [j, raw] = packet();
    const auto type = j.at("type").get<std::string>();
    if (type == "record") {
      const auto p = position(j.at("pos"), product);
      if (!j.at("provisional").get<bool>() || raw.size() < 32 ||
          raw.size() > capture::MaxRecordBytes + 4 ||
          little(raw.data(), 4) != raw.size() - 4)
        throw std::runtime_error("malformed fanout RAWL2 record");
      const auto kind = little(raw.data() + 4, 4);
      if (kind < 1 || kind > 9)
        throw std::runtime_error("fanout record kind");
      JournalRecord r{{capture::Kind(kind),
                       {int64_t(little(raw.data() + 8, 8)),
                        int64_t(little(raw.data() + 16, 8))},
                       little(raw.data() + 24, 8),
                       raw.substr(32)},
                      p,
                      {},
                      false,
                      1};
      const auto local = r.record.time.systemNs / 1000000;
      if (local < recording::kHmc2MinMs || local >= recording::kHmc2EndMs ||
          r.record.time.steadyNs < 0)
        throw std::runtime_error("fanout receive clock out of range");
      if (cfg.observeForTest)
        cfg.observeForTest(r, false);
      // Handshake replay overlaps the file prefix. Skip only a proven
      // applied prefix, never positions newer than the durable ceiling.
      if (applied && older(p, *applied))
        return;
      if (received &&
          (p.run != received->run ||
           !((p.block == received->block && p.record == received->record + 1) ||
             (p.block == received->block + 1 && p.record == 0))))
        throw std::runtime_error("fanout discontinuity; resume journal");
      received = p;
      {
        const auto k = capture::Kind(kind);
        const std::pair<std::string, uint64_t> connection{p.run,
                                                          r.record.connection};
        if (k == capture::Kind::TransportUp ||
            k == capture::Kind::TransportDown ||
            k == capture::Kind::CaptureStopped || !receivedConnection ||
            *receivedConnection != connection)
          pendingTransition = p;
        receivedConnection = connection;
      }
      pendingSize += raw.size();
      if (pendingSize > cfg.pendingBytes)
        throw std::runtime_error("shadow pending queue full");
      pending.push_back(std::move(r));
      if (lead)
        lead->apply(pending.back());
      if (tap)
        tap->apply(pending.back());
    } else {
      if (!raw.empty())
        throw std::runtime_error("fanout control with raw suffix");
      if (type == "durable") {
        auto p = position(j.at("through"), product);
        if (ceiling && p.run == ceiling->run && !beforeOrEqual(*ceiling, p))
          throw std::runtime_error("durability regression");
        ceiling = p;
      } else if (type == "resnapshot" && resnapshots) {
        if (j.at("product").get<std::string>() != product)
          throw std::runtime_error("fanout product mismatch");
        resnapshots->reply(j.at("status").get<std::string>());
      } else if (type == "retract" || type == "disconnect") {
        // Recovery discards provisional state and retains the fully applied
        // durable prefix in the existing JournalFeed/BookRecorder.
        throw std::runtime_error("fanout " + type + "; resume journal");
      } else
        throw std::runtime_error("unexpected fanout control: " + type);
    }
  }
  // Never during replay or a handshake: capture drops a client that asks
  // before it subscribed. A failed write is retried after the delay; the read
  // path detects a broken socket.
  // A capture connection transition that history has not applied yet: the
  // durable connection change (and its grace) is still to come.
  bool transitionPending() {
    if (!pendingTransition)
      return false;
    try {
      if (applied && older(*pendingTransition, *applied)) {
        pendingTransition.reset();
        return false;
      }
    } catch (const std::exception &) {
    }
    return true;
  }
  void requestResnapshot() {
    if (!resnapshots || !live)
      return;
    resnapshots->online();
    if (transitionPending())
      return;
    const auto command = resnapshots->due();
    if (!command)
      return;
    const bool ok = socket.write(command->data(), command->size()) ==
                        qint64(command->size()) &&
                    socket.waitForBytesWritten(1000);
    resnapshots->sent(ok, socket.errorString());
  }
  void discardProvisional() {
    live = false;
    if (resnapshots)
      resnapshots->offline();
    atTip = false;
    pending.clear();
    pendingSize = 0;
    pendingTransition.reset();
    receivedConnection = appliedConnection;
    if (lead)
      lead->discard();
  }
  void handshake(const std::optional<JournalPos> &checkpoint) {
    socket.abort();
    buffer.clear();
    discardProvisional();
    pendingSize = 0;
    ceiling.reset();
    received = applied;
    socket.setReadBufferSize(FanoutPacketBuffer::Limit);
    const auto path =
        cfg.socketPath.empty()
            ? QDir::homePath() + "/Sentinel-runtime/run/capture.sock"
            : QString::fromStdString(cfg.socketPath);
    socket.connectToServer(path);
    if (!socket.waitForConnected(1000))
      throw std::runtime_error("capture socket unavailable: " +
                               socket.errorString().toStdString());
    json hello = {{"type", "hello"}, {"version", 1}, {"product", product}};
    if (checkpoint)
      hello["pos"] = *checkpoint;
    const auto command = hello.dump() + "\n";
    if (socket.write(command.data(), command.size()) !=
            qint64(command.size()) ||
        !socket.waitForBytesWritten(1000))
      throw std::runtime_error("fanout handshake write failed");
    auto [tip, raw] = packet();
    if (tip.at("type") == "gap")
      std::tie(tip, raw) = packet();
    if (!raw.empty() || tip.at("type") != "tip" || tip.at("version") != 1 ||
        tip.at("product") != product)
      throw std::runtime_error("invalid fanout handshake");
    if (!tip.at("durable").is_null())
      ceiling = position(tip.at("durable"), product);
    // With no durability yet, wait for the first watermark. Never infer
    // catch-up completeness from a provisional tip or a temporary file EOF.
    while (!ceiling)
      controlOrRecord();
    diskTarget = ceiling;
    inventory();
  }

public:
  LiveSource(const ShadowConfig &c, std::string p,
             const std::atomic<bool> &stop,
             const std::optional<JournalPos> &checkpoint,
             std::function<void(const std::string &)> onRetry,
             LiveLead *liveLead = nullptr, ModelTap *modelTap = nullptr,
             Resnapshots *requests = nullptr)
      : cfg(c), product(std::move(p)), stopping(stop),
        retry(std::move(onRetry)), lead(liveLead), tap(modelTap),
        resnapshots(requests) {
    handshake(checkpoint);
    if (tap)
      tap->bind(
          [this](const JournalPos &a, const JournalPos &b) {
            return older(a, b);
          },
          [this](const std::string &run) -> const json * {
            if (!metadata.contains(run))
              inventory();
            const auto it = metadata.find(run);
            return it == metadata.end() ? nullptr : &it->second;
          });
    // A day-anchor rebuild can exceed the bounded server backlog. Hold no
    // socket during that replay; reconnect at the fully applied durable tip.
    socket.abort();
    buffer.clear();
    discardProvisional();
    received.reset();
  }
  ~LiveSource() {
    if (resnapshots)
      resnapshots->offline();
    if (tap)
      tap->bind({}, {});
  }
  LiveSource(const LiveSource &) = delete;
  LiveSource &operator=(const LiveSource &) = delete;
  // The durable handshake ceiling: roll() replays exactly through it.
  const JournalPos &durableCeiling() const { return *diskTarget; }
  bool beyond(const JournalPos &p) { return !older(p, *diskTarget); }
  bool anchorAllowed(const JournalPos& p) {
    return diskTarget && older(p,*diskTarget);
  }
  void restoreAnchor(const JournalPos& p, bool cursorApplied) {
    if (!anchorAllowed(p)) throw std::runtime_error("anchor crosses durable handshake ceiling");
    appliedConnection.reset();
    if (!cursorApplied) { applied.reset(); diskDone = false; return; }
    applied = p;
    diskDone = p == *diskTarget;
    if (diskDone) received = p;
  }
  bool next(JournalReader &disk, JournalRecord &out) {
    while (!stopping) {
      try {
        if (recovering) {
          handshake(applied);
          if (!older(*applied, *ceiling))
            throw std::runtime_error("durable tip precedes applied cursor");
          catchup.reset();
          diskDone = *ceiling == *applied;
          if (!diskDone) {
            catchup = std::make_unique<JournalReader>(cfg.journalRoot, product,
                                                      applied);
            catchup->skipApplied(*applied);
          }
          initialDetached = false;
          recovering = false;
        }
        if (!nextImpl(disk, out))
          return false;
        // next() is called again only after JournalFeed applied this record.
        // Retaining that state allows transport recovery without anchor replay.
        applied = out.pos;
        appliedConnection.emplace(out.pos.run, out.record.connection);
        return true;
      } catch (const ShadowStopped &) {
        return false;
      } catch (const std::exception &e) {
        if (!applied)
          throw;
        socket.abort();
        // Retract/disconnect/EOF: the lead held withdrawn input. History keeps
        // its applied prefix; the next fork republishes from durable state.
        discardProvisional();
        recovering = true;
        retry(e.what());
      }
    }
    return false;
  }

private:
  bool nextImpl(JournalReader &disk, JournalRecord &out) {
    if (stopping)
      return false;
    if (diskDone && initialDetached) {
      initialDetached = false;
      handshake(applied);
      if (*ceiling != *applied) {
        catchup =
            std::make_unique<JournalReader>(cfg.journalRoot, product, applied);
        catchup->skipApplied(*applied);
        diskDone = false;
      }
    }
    if (!diskDone) {
      if (!(catchup ? catchup->next(out) : disk.next(out)))
        throw std::runtime_error(
            "durable handshake prefix not visible in journal");
      if (!older(out.pos, *diskTarget))
        throw std::runtime_error(
            "journal replay crossed handshake durable ceiling");
      if (out.pos == *diskTarget) {
        diskDone = true;
        applied = out.pos;
        received = pending.empty() ? out.pos : pending.back().pos;
      }
      return true;
    }
    while (!stopping) {
      while (!pending.empty() && applied &&
             older(pending.front().pos, *applied)) {
        pendingSize -= pending.front().record.payload.size() + 32;
        pending.pop_front();
      }
      if (!pending.empty() && ceiling && older(pending.front().pos, *ceiling)) {
        out = std::move(pending.front());
        pending.pop_front();
        pendingSize -= out.record.payload.size() + 32;
        if (!metadata.contains(out.pos.run))
          inventory();
        out.metadata = metadata.at(out.pos.run);
        applied = out.pos;
        return true;
      }
      if (lead) {
        atTip = true;
        lead->ensure(pending);
      }
      if (tap && applied)
        tap->ensure(pending, *applied);
      live = true;
      requestResnapshot();
      controlOrRecord();
    }
    return false;
  }
};
// Unknown when the journal root itself is unavailable (volume not mounted):
// that is a retryable fault, not evidence that the product is not captured.
std::optional<bool> journalHasProduct(const std::string &root,
                                      const std::string &product) {
  std::error_code ec;
  if (!fs::is_directory(root, ec))
    return std::nullopt;
  const auto dir = fs::path(root) / product;
  if (!fs::is_directory(dir, ec))
    return false;
  for (auto it = fs::recursive_directory_iterator(dir, ec);
       !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
    if (!it->is_regular_file() || it->path().extension() != ".rawl2")
      continue;
    try {
      const auto h =
          capture::readHeader(QString::fromStdString(it->path().string()));
      if (h.at("product_metadata").at("product_id") == product)
        return true;
    } catch (const std::exception &) {
    }
  }
  return false;
}
bool overlaps(const fs::path &a, const fs::path &b) {
  auto x = fs::weakly_canonical(a), y = fs::weakly_canonical(b);
  auto prefix = [](const auto &p, const auto &q) {
    return std::mismatch(p.begin(), p.end(), q.begin(), q.end()).first ==
           p.end();
  };
  return prefix(x, y) || prefix(y, x);
}
} // namespace

nlohmann::json rollShadowOracleHour(const fs::path &journalRoot,
                                   const fs::path &shadowRoot,
                                   const std::string &product, int64_t dayMs,
                                   int64_t toMs,
                                   std::function<bool()> cancelled) {
  capture::validateSymbol(product);
  if (dayMs % Day || toMs <= dayMs || toMs > dayMs + Day || toMs % Hour)
    throw std::runtime_error("invalid shadow oracle hour");
  const auto productRoot = shadowRoot / "shadow-oracle" / product;
  const auto dayRoot = productRoot / std::to_string(dayMs);
  for (const auto &path : {shadowRoot / "shadow-oracle", productRoot, dayRoot})
    if (fs::is_symlink(path))
      throw std::runtime_error("shadow oracle directory is a symlink");
  if (fs::exists(productRoot)) {
    for (const auto &entry : fs::directory_iterator(productRoot)) {
      const auto name = entry.path().filename().string();
      int64_t previous = 0;
      const auto [last, error] = std::from_chars(name.data(), name.data() + name.size(), previous);
      if (error != std::errc{} || last != name.data() + name.size() ||
          std::to_string(previous) != name || previous >= dayMs)
        continue;
      if (entry.is_symlink() || !entry.is_directory()) {
        sLog_Warning("Shadow oracle cleanup skipped product=" << product
                                                             << " entry=" << name);
        continue;
      }
      fs::remove_all(entry.path());
    }
  }
  RollOptions o{journalRoot, dayRoot, product, dayMs, toMs};
  o.allowGrowingEnd = true;
  o.cancelled = std::move(cancelled);
  const bool hadOracle = fs::exists(dayRoot);
  const auto reset = [&](std::string_view reason) {
    sLog_Warning("Shadow oracle reset product=" << product << " day=" << dayMs
                                                << " error=" << std::string(reason));
    fs::remove_all(dayRoot);
    return roll(o);
  };
  const auto checkpointPath = dayRoot / product / "roller.json";
  if (hadOracle && fs::exists(checkpointPath)) {
    std::ifstream in(checkpointPath);
    if (!in)
      throw std::runtime_error("shadow oracle checkpoint open failed");
    std::optional<std::string> checkpointFault;
    try {
      json checkpoint;
      in >> checkpoint;
      (void)checkpoint.at("rollerVersion").get<int>();
      (void)checkpoint.at("product").get<std::string>();
      const auto &days = checkpoint.at("days");
      if (!days.is_object())
        checkpointFault = "checkpoint days schema mismatch";
      else if (const auto key = std::to_string(dayMs); days.contains(key)) {
        const auto &saved = days.at(key);
        (void)saved.at("pos").get<JournalPos>();
        (void)saved.at("committedThroughMs").get<int64_t>();
        (void)saved.at("configHash").get<uint64_t>();
        (void)saved.at("fromMs").get<int64_t>();
        if (saved.contains("receiveThroughMs"))
          (void)saved.at("receiveThroughMs").get<int64_t>();
      }
    } catch (const json::exception &e) {
      checkpointFault = e.what();
    }
    if (checkpointFault)
      return reset(*checkpointFault);
  }
  try {
    return roll(o);
  } catch (const std::exception &e) {
    const std::string_view error = e.what();
    const bool brokenState = error.starts_with("checkpoint version/product mismatch") ||
                             error.starts_with("checkpoint policy/range mismatch") ||
                             error.starts_with("checkpoint journal position unavailable") ||
                             error.starts_with("refusing HMC2 product without roller.json");
    if (!hadOracle || !brokenState || (o.cancelled && o.cancelled()))
      throw;
    return reset(error);
  }
}

struct ShadowRoller::Impl {
  struct Product {
    std::string name;
    metrics::Gauge *running, *lastComparison, *cooldown, *retryExhausted;
    metrics::Counter *records, *failures, *compareFailures, *cooldowns,
        *leadForks, *invalidations, *writeErrors;
    metrics::Counter *rollupInvalidationFailures = nullptr; // serving only
    metrics::Counter *minuteColumns = nullptr;
    metrics::Counter *resnapshotRequests = nullptr; // serving only
    metrics::Gauge *resnapshotWaiting = nullptr;    // serving only
    metrics::Counter *candleRestoreFailures = nullptr,
                     *candleRestorePartial = nullptr;
    bool refused = false;
    // The one candle rebuild of this process reached a terminal outcome or
    // started (worker only after construction).
    bool candlesRestored = false;
    bool healthy = false; // readyMutex
    // Journal live feed: the model asked for a fresh snapshot.
    std::atomic<bool> reseed{false};
    // Served watermarks (chunk workers): the current day's history recorder
    // while it exists, merged into the newest values ever served.
    mutable std::mutex historyMutex;
    recording::BookRecorder *history = nullptr;
    int64_t historyEndMs = 0;
    mutable std::map<std::string, recording::BookRecorder::Watermarks> served;
    struct ComparisonMetrics {
      std::atomic<bool> ready{false};
      std::atomic<uint64_t> near{0}, deep{0};
    };
    std::shared_ptr<ComparisonMetrics> comparison =
        std::make_shared<ComparisonMetrics>();
    std::shared_ptr<std::atomic<int64_t>> last =
        std::make_shared<std::atomic<int64_t>>(0);
    std::atomic<int64_t> committed{0};
    int64_t compared = 0;
    bool comparisonCheckpointSeen = false; // checker thread only
    std::thread worker;
  };
  ShadowConfig cfg;
  std::vector<std::unique_ptr<Product>> products;
  std::atomic<bool> stopping{false};
  std::mutex readyMutex;
  size_t healthyCount = 0; // readyMutex
  std::mutex mutex;
  std::condition_variable wake;
  std::thread checker;
  // Shadow-only runs must not duplicate the primary recorder column metric.
  // Invalidation and append-error counters outlive recorder retries.
  Impl(ShadowConfig c, std::vector<std::string> names,
       metrics::MetricsRegistry &registry)
      : cfg(std::move(c)) {
    for (auto &name : names) {
      auto p = std::make_unique<Product>();
      p->name = std::move(name);
      // Register journal corruption metrics for every product at startup; decoder
      // tests registering their own metrics do not protect this production wiring.
      registerJournalMetrics(registry, p->name);
      registerAnchorMetrics(registry, p->name);
      const metrics::Labels labels = {{"product", p->name}};
      p->running = &registry.gauge(
          "sentinel_roller_shadow_running",
          "Shadow product is consuming the durable journal/socket.", labels);
      p->lastComparison = &registry.gauge(
          "sentinel_roller_shadow_last_comparison_timestamp_seconds",
          "Completion time of the latest successful hourly parity report.",
          labels);
      p->records = &registry.counter(
          "sentinel_roller_shadow_records_applied_total",
          "Durable records applied, including deterministic restart warmup.",
          labels);
      p->failures = &registry.counter(
          "sentinel_roller_shadow_setup_failures_total",
          "Shadow setup/stream/write failures requiring retry.", labels);
      p->invalidations = &registry.counter(
          "sentinel_roller_invalidations_total",
          "Journal book invalidations applied by the roller.", labels);
      p->writeErrors = &registry.counter(
          "sentinel_roller_write_errors_total",
          "Roller HMC2 append failures (minutes and rollups).", labels);
      // Only serving runs contribute to recording throughput.
      if (cfg.publisher) {
        p->rollupInvalidationFailures = &registry.counter(
            "sentinel_roller_rollup_invalidation_failures_total",
            "Failed closed-day derived rollup deletions while recording continues.", labels);
        p->minuteColumns = &registry.counter(
            "sentinel_recorder_columns_written_total",
            "Minute columns the serving roller committed across products and layers.");
        p->resnapshotRequests = &registry.counter(
            "sentinel_recorder_resnapshot_requests_total",
            "Capture resnapshot commands the serving roller wrote to its "
            "fan-out connection for a history book that waits for a snapshot.",
            labels);
        p->resnapshotWaiting = &registry.gauge(
            "sentinel_recorder_resnapshot_waiting",
            "1 while the serving roller is live at the socket tip and its "
            "history book waits for a snapshot.",
            labels);
      }
      p->cooldown = &registry.gauge(
          "sentinel_roller_shadow_fault_cooldown",
          "Product is probing a persistent fault at slow cadence.", labels);
      p->retryExhausted = &registry.gauge(
          "sentinel_roller_shadow_retry_exhausted",
          "Retry budget exhausted without new committed progress; slow probes continue.", labels);
      p->cooldowns =
          &registry.counter("sentinel_roller_shadow_fault_cooldowns_total",
                            "Entries into persistent-fault cooldown.", labels);
      p->compareFailures = &registry.counter(
          "sentinel_roller_shadow_comparison_failures_total",
          "Hourly parity checks that could not complete.", labels);
      p->candleRestoreFailures = &registry.counter(
          "sentinel_candle_history_restore_failures_total",
          "Startup candle rebuilds that failed (product ready with an empty "
          "100 ms / 1 s window), refused products included.",
          labels);
      p->candleRestorePartial = &registry.counter(
          "sentinel_candle_history_restore_partial_total",
          "Startup candle rebuilds without an initial state inside the file "
          "cap (installed; history begins at the first trade in the window).",
          labels);
      p->leadForks = &registry.counter(
          "sentinel_roller_shadow_live_lead_forks_total",
          "Live forming-minute leads forked from durable history state "
          "(serving path; one per start, day and provisional discard).",
          labels);
      for (const auto *layer : {"near", "deep"}) {
        registry.counterFn(
            "sentinel_roller_shadow_mismatch_total",
            "Strict same-journal mismatching buckets, persisted across "
            "restarts.",
            {{"product", p->name}, {"layer", layer}},
            [state = p->comparison, near = std::string_view(layer) ==
                                           "near"]() -> std::optional<double> {
              // Do not expose zero during restore and manufacture an increase.
              if (!state->ready.load())
                return std::nullopt;
              return near ? state->near.load() : state->deep.load();
            });
      }
      registry.gaugeFn(
          "sentinel_roller_shadow_lag_seconds",
          "Age of last applied durable record; -1 before first record.", labels,
          [last = p->last]() -> std::optional<double> {
            const auto t = last->load();
            return t ? std::max(0., (nowMs() - t) / 1000.) : -1.;
          });
      publishCheckpoint(*p);
      // Owner decision 2: a product the capture does not journal is refused.
      if (journalHasProduct(cfg.journalRoot, p->name) == false) {
        p->refused = true;
        p->failures->inc();
        sLog_Error("Roller refused product="
                   << p->name << " reason=no journal with product_id under "
                   << cfg.journalRoot);
        if (restoreEnabled()) {
          // Never attempted: the product is ready with an empty window.
          p->candlesRestored = true;
          p->candleRestoreFailures->inc();
          cfg.model.candleRestore(p->name, std::nullopt);
        }
      }
      products.push_back(std::move(p));
    }
    // Allocate/register first. A partial thread launch is joined safely.
    try {
      for (auto &p : products)
        if (!p->refused)
          p->worker = std::thread([this, p = p.get()] { run(*p); });
      checker = std::thread([this] { check(); });
    } catch (...) {
      stop();
      throw;
    }
  }
  ~Impl() { stop(); }
  // Seal authority for the durable prefix, published at startup for every
  // configured product whether or not its worker starts: the cutoff of a
  // checkpoint roll() would accept (output and checkpoint identity checks).
  // Anything else publishes nothing; the series stays Unknown.
  void publishCheckpoint(Product &p) {
    if (cfg.outputRoot.empty())
      return;
    try {
      validateOutputProduct(cfg.outputRoot, p.name);
      const auto cp = loadCheckpoint(cfg.outputRoot, p.name);
      if (!cp)
        return;
      const auto committed = cp->value("committedThroughMs", int64_t{0});
      std::lock_guard lock(p.historyMutex);
      for (const auto *layer : {"near", "deep"}) {
        auto &served = p.served[layer];
        served.minuteThroughMs = std::max(served.minuteThroughMs, committed);
      }
    } catch (const std::exception &e) {
      sLog_Error("Roller checkpoint not served product="
                 << p.name << " error=" << e.what());
    }
  }
  bool restoreEnabled() const {
    return cfg.model.candleRestore && cfg.candleRestoreForTest &&
           !cfg.candleTimeframesMs.empty();
  }
  static const char *outcomeName(RestoreOutcome o) {
    return o == RestoreOutcome::complete ? "complete" : "partial";
  }
  // One rebuild through the handshake ceiling, before roll() replays to it.
  // Ends complete or partial (installed, then the tap continues after
  // `through`), cancelled (nothing posted) or failed (an empty window).
  // Never throws.
  void restoreCandles(Product &p, LiveSource &source, ModelTap &tap) noexcept {
    bool posted = false, counted = false;
    try {
      CandleRestoreInput in;
      in.root = cfg.journalRoot;
      in.product = p.name;
      in.through = source.durableCeiling();
      in.beyond = [&source](const JournalPos &pos) { return source.beyond(pos); };
      in.stopping = &stopping;
      in.timeframesMs = cfg.candleTimeframesMs;
      in.historyBars = cfg.candleHistoryBars;
      if (cfg.candleRestoreAfterRecordForTest)
        in.afterRecordForTest = [this](const JournalRecord &r) {
          cfg.candleRestoreAfterRecordForTest(r, stopping);
        };
      std::string failure;
      in.failure = &failure;
      sLog_App("Candle history restore start product="
               << p.name << " through=" << in.through.run << "/"
               << in.through.block << "/" << in.through.record);
      auto restore = rebuildCandles(in);
      if (!restore && stopping) {
        sLog_App("Candle history restore cancelled product=" << p.name);
        return;
      }
      if (!restore) {
        p.candleRestoreFailures->inc();
        counted = true;
        sLog_Error("Candle history restore failed product="
                   << p.name << " reason=" << failure);
        cfg.model.candleRestore(p.name, std::nullopt);
        posted = true;
        return;
      }
      if (restore->outcome == RestoreOutcome::partial)
        p.candleRestorePartial->inc();
      const auto bars = [&](int64_t tf) {
        const auto it = restore->series.find(tf);
        return it == restore->series.end() ? size_t(0) : it->second.closed.size();
      };
      sLog_App("Candle history restored product="
               << p.name << " outcome=" << outcomeName(restore->outcome)
               << " through=" << restore->through.run << "/"
               << restore->through.block << "/" << restore->through.record
               << " throughMs=" << restore->throughMs
               << " startFile=" << restore->startFile
               << " files=" << restore->files << " reads=" << restore->reads
               << " records=" << restore->records
               << " trades=" << restore->trades
               << " lateDrops=" << restore->lateDrops
               << " clockRegressions=" << restore->clockRegressions
               << " deepRegressions=" << restore->deepRegressions
               << " bars100=" << bars(100) << " bars1000=" << bars(1000)
               << " openBarsFromMs=" << restore->openBarsFromMs
               << " tradeIds=" << restore->tradeIds.size()
               << " readMs=" << restore->readMs);
      // The gate takes the ids; the model takes the bars. Both precede
      // roll(), so the install reaches the model before any trade.
      if (tap.enabled())
        tap.handoff(*restore);
      cfg.model.candleRestore(p.name, std::move(restore));
      posted = true;
    } catch (...) {
      sLog_Error("Candle history restore failed product="
                 << p.name << " reason=exception");
      if (posted || stopping)
        return;
      // Never leave the product warming.
      if (!counted)
        p.candleRestoreFailures->inc();
      try {
        cfg.model.candleRestore(p.name, std::nullopt);
      } catch (...) {
      }
    }
  }
  void stop() {
    {
      // The predicate and wait transition share this mutex: never lose a stop
      // between a false predicate and the condition variable releasing the
      // lock.
      std::lock_guard lock(mutex);
      stopping = true;
    }
    wake.notify_all();
    for (auto &p : products)
      if (p->worker.joinable())
        p->worker.join();
    if (checker.joinable())
      checker.join();
  }
  void wait(std::chrono::milliseconds delay, bool comparison = false) {
    std::unique_lock lock(mutex);
    wake.wait_for(lock, delay, [&] {
      const bool stopped = stopping.load();
      if (!stopped && comparison && cfg.beforeCompareWaitForTest)
        cfg.beforeCompareWaitForTest();
      return stopped;
    });
  }
  void validate() {
    if (cfg.outputRoot.empty() || cfg.journalRoot.empty() ||
        overlaps(cfg.outputRoot, cfg.journalRoot))
      throw std::runtime_error(
          "roller output must be disjoint from the journal root");
    for (const auto &root : cfg.protectedRoots)
      if (!root.empty() && overlaps(cfg.outputRoot, root))
        throw std::runtime_error(
            "shadow output aliases a configured recorder root");
    if (cfg.retryMin.count() <= 0 || cfg.retryMax < cfg.retryMin ||
        cfg.compareInterval.count() <= 0 || cfg.failureThreshold == 0 ||
        cfg.maxFailuresWithoutProgress == 0 ||
        cfg.failureMinDuration.count() <= 0 ||
        cfg.failureCooldown < cfg.retryMax ||
        cfg.resnapshotRetryMin.count() <= 0 ||
        cfg.resnapshotRetryMax < cfg.resnapshotRetryMin ||
        cfg.resnapshotReset.count() < 0 ||
        cfg.resnapshotGrace.count() <= 0 ||
        cfg.resnapshotLiveWindow.count() <= 0 ||
        cfg.resnapshotLiveWindow >= cfg.resnapshotGrace)
      throw std::runtime_error("invalid shadow retry/comparison interval");
  }
  void run(Product &p) noexcept {
    auto backoff = cfg.retryMin;
    std::string lastFailure;
    unsigned consecutive = 0, failuresWithoutProgress = 0;
    std::optional<std::chrono::steady_clock::time_point> failureSince;
    bool coolingDown = false, retryExhausted = false;
    int64_t furthestCommitted = 0;
    // Outlives each day's source and feed: a day rotation re-seeds the model
    // without invalidating it.
    ModelTap tap(cfg, p.name, p.reseed);
    std::optional<Resnapshots> resnapshots;
    if (p.resnapshotRequests)
      resnapshots.emplace(cfg, p.name, *p.resnapshotRequests,
                          *p.resnapshotWaiting);
    const auto retry = [&](const std::string &reason) {
      if (tap.enabled())
        tap.drop(reason);
      unhealthy(p, reason);
      if (stopping)
        return;
      p.running->set(0);
      p.failures->inc();
      if (!retryExhausted && ++failuresWithoutProgress >= cfg.maxFailuresWithoutProgress) {
        retryExhausted = true;
        p.retryExhausted->set(1);
        sLog_Error("Shadow roller retry limit reached product=" << p.name
                   << " failures=" << failuresWithoutProgress << " error=" << reason
                   << " action=continue_cooldown_probes retryMs=" << cfg.failureCooldown.count());
      }
      const auto now = cfg.nowForTest ? cfg.nowForTest()
                                      : std::chrono::steady_clock::now();
      if (!failureSince || reason != lastFailure) {
        lastFailure = reason;
        consecutive = 0;
        failureSince = now;
        coolingDown = false;
        p.cooldown->set(0);
      }
      ++consecutive;
      if (!coolingDown && consecutive >= cfg.failureThreshold &&
          now - *failureSince >= cfg.failureMinDuration) {
        coolingDown = true;
        p.cooldown->set(1);
        p.cooldowns->inc();
      }
      const auto delay = (retryExhausted || coolingDown) ? cfg.failureCooldown : backoff;
      sLog_Warning("Shadow roller retry product="
                   << p.name << " error=" << reason << " consecutive="
                   << consecutive << " retryMs=" << delay.count());
      wait(delay);
      backoff = std::min(cfg.retryMax, backoff * 2);
    };
    while (!stopping) {
      try {
        validate();
        capture::validateSymbol(p.name);
        const auto first = parseTime(cfg.from);
        if (first % Day)
          throw std::runtime_error("shadow from must be UTC midnight");
        auto day = first;
        std::optional<JournalPos> checkpoint;
        // Validated before anything is published: a rejected checkpoint fails
        // this attempt here, as roll() would, and serves nothing.
        validateOutputProduct(cfg.outputRoot, p.name);
        if (const auto loaded = loadCheckpoint(cfg.outputRoot, p.name)) {
          const auto &cp = *loaded;
          const auto committed = cp.value("committedThroughMs", int64_t{0});
          p.committed = committed;
          furthestCommitted = std::max(furthestCommitted, committed);
          if (cp.contains("pos"))
            checkpoint = cp.at("pos").get<JournalPos>();
          while (cp.at("days").contains(std::to_string(day)) &&
                 cp["days"][std::to_string(day)]
                         .at("committedThroughMs")
                         .get<int64_t>() >= day + Day)
            day += Day;
        }
        {
          std::lock_guard lock(p.historyMutex);
          auto &near = p.served["near"];
          near.minuteThroughMs =
              std::max(near.minuteThroughMs, p.committed.load());
          auto &deep = p.served["deep"];
          deep.minuteThroughMs =
              std::max(deep.minuteThroughMs, p.committed.load());
        }
        LiveLead lead(cfg, p.name, *p.leadForks,
                      [&p] { return p.committed.load(); });
        LiveSource source(cfg, p.name, stopping, checkpoint, retry,
                          lead.enabled() ? &lead : nullptr,
                          tap.enabled() ? &tap : nullptr,
                          resnapshots ? &*resnapshots : nullptr);
        if (restoreEnabled() && !std::exchange(p.candlesRestored, true))
          restoreCandles(p, source, tap);
        RollOptions o{cfg.journalRoot, cfg.outputRoot, p.name, day, day + Day};
        o.rollupRoot = cfg.rollupRoot;
        o.rollupInvalidationBestEffort = bool(cfg.publisher);
        o.rollupInvalidationFailuresCounter = p.rollupInvalidationFailures;
        o.publisher = cfg.publisher;
        if (tap.enabled() && cfg.model.grid)
          o.onGrid = [&, product = p.name](int64_t dayStartMs, const Grid& grid,
                                           const json& metadata) {
            cfg.model.grid(product, dayStartMs, grid, metadata);
          };
        o.minuteColumnsCounter = p.minuteColumns;
        o.writeErrorsCounter = p.writeErrors;
        o.onRecorder = [&](recording::BookRecorder *h, const JournalFeed *f,
                           int64_t end) {
          {
            std::lock_guard lock(p.historyMutex);
            if (p.history)
              mergeServed(p); // keep the values of the recorder going away
            p.history = h;
            p.historyEndMs = end;
          }
          if (h) {
            if (cfg.publisher)
              sLog_App("Roller writer open product=" << p.name);
          } else
            unhealthy(p, "writer closed");
          lead.attach(h, f);
          if (resnapshots)
            resnapshots->attach(h);
          if (!h && !f)
            tap.detach();
        };
        if (tap.enabled() || resnapshots)
          o.onFeed = [&](JournalFeed &f) {
            if (tap.enabled())
              tap.observe(f);
            if (resnapshots)
              f.onConnectionChange = [r = &*resnapshots] {
                r->connectionChanged();
              };
          };
        o.anchorAllowed = [&](const JournalPos& pos) { return source.anchorAllowed(pos); };
        o.onAnchorRestore = [&](const JournalPos& pos, const JournalBook& book, bool up, bool cursorApplied, int64_t receiveMs) {
          source.restoreAnchor(pos,cursorApplied);
          if (tap.enabled()) tap.restoreAnchor(book,up);
          p.last->store(receiveMs);
          p.running->set(1);
        };
        if (tap.enabled()) o.anchorBook = [&] { return tap.anchorBook(); };
        o.cancelled = [&] { return stopping.load(); };
        o.productWriterLease = true;
        o.onInvalid = [&](const std::string &reason) {
          // Match batch: invalidate the book, then continue to the next
          // snapshot.
          p.invalidations->inc();
          sLog_Warning("Shadow journal invalidated product="
                       << p.name << " reason=" << reason);
        };
        o.nextRecord = [&](JournalReader &reader, JournalRecord &input) {
          if (!source.next(reader, input))
            return false;
          if (tap.enabled())
            tap.durableRecord(input);
          return true;
        };
        o.onApplied = [&](const JournalRecord &input) {
          if (resnapshots)
            resnapshots->applied();
          if (tap.enabled())
            tap.durableApplied(input);
          p.last->store(input.record.time.systemNs / 1000000);
          p.running->set(1);
          p.records->inc();
          if (cfg.observeForTest)
            cfg.observeForTest(input, true);
        };
        o.onCommitted = [&](int64_t through) {
          p.committed = through;
          healthy(p);
          // Replaying the old checkpoint is not recovery from a persistent
          // fault.
          if (through > furthestCommitted) {
            furthestCommitted = through;
            backoff = cfg.retryMin;
            consecutive = 0;
            failuresWithoutProgress = 0;
            if (std::exchange(retryExhausted, false)) {
              p.retryExhausted->set(0);
              sLog_App("Shadow roller retry budget recovered product=" << p.name
                       << " committedThroughMs=" << through);
            }
            lastFailure.clear();
            failureSince.reset();
            coolingDown = false;
            p.cooldown->set(0);
          }
        };
        sLog_App("Roller started product="
                 << p.name << " mode=" << (cfg.publisher ? "live" : "shadow")
                 << " day=" << day << " root=" << cfg.outputRoot);
        roll(o);
        // Midnight rotates through the same anchor/replay path as batch.
      } catch (const std::exception &e) {
        retry(e.what());
      } catch (...) {
        retry("unknown shadow failure");
      }
      p.running->set(0);
    }
  }
  // Deploy readiness (read from the run log after a deploy), serving only: a product is healthy
  // from the first durable checkpoint of its current writer (after the policy
  // check, leases and a committed minute) until a failure or the writer
  // closes (also at day end). "Roller serving ready" is logged when every
  // configured product is healthy at once, "Roller serving not ready" on each
  // loss; the deploy check takes the latest of the two.
  void healthy(Product &p) {
    if (!cfg.publisher)
      return;
    std::lock_guard lock(readyMutex);
    if (std::exchange(p.healthy, true))
      return;
    sLog_App("Roller writer healthy product=" << p.name);
    if (++healthyCount == products.size())
      sLog_App("Roller serving ready products=" << products.size()
                                                << " root=" << cfg.outputRoot);
  }
  void unhealthy(Product &p, const std::string &reason) {
    if (!cfg.publisher)
      return;
    std::lock_guard lock(readyMutex);
    if (!std::exchange(p.healthy, false))
      return;
    --healthyCount;
    sLog_App("Roller serving not ready product=" << p.name
                                                 << " reason=" << reason);
  }
  // Under historyMutex. Watermarks never regress: a new day's recorder starts
  // from its anchor, and the old one runs past its commit ceiling.
  static void mergeServed(const Product &p) {
    for (const auto *layer : {"near", "deep"}) {
      auto w = p.history->watermarks(p.name, layer);
      w.minuteThroughMs = std::min(w.minuteThroughMs, p.historyEndMs);
      w.hourThroughMs = std::min(w.hourThroughMs, p.historyEndMs);
      auto &s = p.served[layer];
      s.minuteThroughMs = std::max(s.minuteThroughMs, w.minuteThroughMs);
      s.hourThroughMs = std::max(s.hourThroughMs, w.hourThroughMs);
      s.lastColumnMs = std::max(s.lastColumnMs, w.lastColumnMs);
    }
  }
  const Product *find(const std::string &name) const {
    for (const auto &p : products)
      if (p->name == name)
        return p.get();
    return nullptr;
  }
  void check() noexcept {
    while (!stopping) {
      for (auto &p : products) {
        if (stopping)
          break;
        if (p->refused)
          continue;
        try {
          validate();
          const auto first = parseTime(cfg.from);
          const auto progressPath =
              fs::path(cfg.outputRoot) / p->name / "comparison.json";
          p->compared = first;
          uint64_t nearTotal = 0, deepTotal = 0;
          if (fs::exists(progressPath)) {
            json saved;
            std::ifstream in(progressPath);
            in >> saved;
            if (saved.at("version") != 1 || saved.at("product") != p->name ||
                saved.at("fromMs") != first)
              throw std::runtime_error(
                  "comparison checkpoint identity mismatch");
            p->compared = saved.at("comparedThroughMs").get<int64_t>();
            if (p->compared < first || p->compared % Hour)
              throw std::runtime_error("invalid comparison watermark");
            nearTotal = saved.at("nearMismatch").get<uint64_t>();
            deepTotal = saved.at("deepMismatch").get<uint64_t>();
            p->lastComparison->set(
                saved.at("completedAtSeconds").get<double>());
            p->comparisonCheckpointSeen = true;
          } else {
            if (p->comparisonCheckpointSeen)
              throw std::runtime_error("comparison checkpoint disappeared");
            // An unavailable volume is not evidence of a new output root.
            // Wait for recorder provenance before exposing initial zero totals.
            if (!fs::exists(progressPath.parent_path() / "roller.json"))
              continue;
          }
          // Reload also covers an interrupted publication after atomic rename.
          p->comparison->near = nearTotal;
          p->comparison->deep = deepTotal;
          p->comparison->ready = true;
          const auto end =
              std::min(p->committed.load(), nowMs() - 2000) / Hour * Hour;
          // One hour at a time, sequential across products; no work on
          // the source workers or metrics scrape thread.
          while (p->compared < end && !stopping) {
            const auto begin = p->compared;
            const auto day = begin / Day * Day;
            const auto batchEnd = std::min(end, day + Day);
            const auto oracleRoot = fs::path(cfg.outputRoot) / "shadow-oracle" /
                                    p->name / std::to_string(day);
            rollShadowOracleHour(cfg.journalRoot, cfg.outputRoot, p->name, day,
                                 batchEnd, [&] { return stopping.load(); });
            if (stopping)
              break;
            while (p->compared < batchEnd && !stopping) {
              metrics::Counter nearDelta, deepDelta;
              for (const auto *layer : {"near", "deep"}) {
                auto report = compareShadow(
                    cfg.outputRoot, oracleRoot, p->name, layer,
                    p->compared, p->compared + Hour,
                    std::string_view(layer) == "near" ? nearDelta : deepDelta);
                sLog_Data("Shadow roller comparison " << report.dump());
              }
              const auto completed = nowMs() / 1000.;
              // Atomically save comparison.json with the watermark and both near/deep totals
              // before publishing metrics; never expose transient zero mismatch totals.
              // A failed comparison never counts twice.
              writeCheckpoint(progressPath,
                              {{"version", 1},
                               {"product", p->name},
                               {"fromMs", first},
                               {"comparedThroughMs", p->compared + Hour},
                               {"nearMismatch", nearTotal + nearDelta.value()},
                               {"deepMismatch", deepTotal + deepDelta.value()},
                               {"completedAtSeconds", completed}});
              p->comparisonCheckpointSeen = true;
              nearTotal += nearDelta.value();
              deepTotal += deepDelta.value();
              p->comparison->near = nearTotal;
              p->comparison->deep = deepTotal;
              p->compared += Hour;
              p->lastComparison->set(completed);
            }
          }
        } catch (const std::exception &e) {
          p->compareFailures->inc();
          sLog_Warning("Shadow comparison failed product="
                       << p->name << " error=" << e.what());
        } catch (...) {
          p->compareFailures->inc();
          sLog_Error("Shadow comparison unknown failure product=" << p->name);
        }
      }
      wait(cfg.compareInterval, true);
    }
  }
};
ShadowRoller::ShadowRoller(ShadowConfig c, std::vector<std::string> p,
                           metrics::MetricsRegistry &r) {
  if (c.enabled)
    m = std::make_unique<Impl>(std::move(c), std::move(p), r);
}
ShadowRoller::~ShadowRoller() = default;
// Scrape readers may take short map locks only, never a lock held across disk I/O.
recording::BookRecorder::Watermarks
ShadowRoller::watermarks(const std::string &product,
                         const std::string &layer) const {
  const auto *p = m ? m->find(product) : nullptr;
  if (!p)
    return {};
  std::lock_guard lock(p->historyMutex);
  if (p->history)
    Impl::mergeServed(*p);
  const auto it = p->served.find(layer);
  return it == p->served.end() ? recording::BookRecorder::Watermarks{}
                               : it->second;
}
void ShadowRoller::requestReseed(const std::string &product) {
  if (!m)
    return;
  for (auto &p : m->products)
    if (p->name == product)
      p->reseed.store(true);
}
bool ShadowRoller::running(const std::string &product) const {
  const auto *p = m ? m->find(product) : nullptr;
  return p && p->running->value() > 0;
}
void ShadowRoller::stop() {
  if (m)
    m->stop();
}
} // namespace sentinel::roller
