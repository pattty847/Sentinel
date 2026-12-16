#include "../../apps/sentinel-server/SentinelServerApp.hpp"
#include "ConfigLoader.hpp"
#include "capture/CaptureFanout.hpp"
#include "capture/CaptureSession.hpp"
#include "heatmap/ChunkCodec.hpp"
#include "heatmap/LiveEdge.hpp"
#include "Crc32.hpp"
#include "roller/CandleRestore.hpp"
#include "roller/ShadowRoller.hpp"
#include "../support/SequencedWriter.hpp"
#include "servermodel/ChunkService.hpp"
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QHostAddress>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QScopeGuard>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <sys/resource.h>
#include <future>
#include <gtest/gtest.h>
#include <iostream>
#include <map>
#include <mutex>
#include <set>
#include <thread>
using namespace sentinel;
using namespace sentinel::roller;
using json = nlohmann::json;
namespace fs = std::filesystem;
using namespace std::chrono_literals;
// Assemble the production process ownership graph without sockets, credentials,
// upstream feeds, metrics HTTP listener, or a bare server executable.
struct ShadowServerTestAccess {
  static void prepare(SentinelServerApp &app, const fs::path &temp) {
    app.m_serverModel = std::make_unique<ServerDataModel>(app.m_serverConfig);
    app.m_serverModel->registerMetrics(app.m_metrics);
    app.m_authenticator =
        std::make_unique<Authenticator>((temp / "no-credentials").string());
    app.m_server = std::make_unique<SentinelStreamServer>(
        *app.m_serverModel, *app.m_authenticator, app.m_serverConfig, 0);
    app.m_serverModel->m_recorderTimer
        .stop(); // explicit deterministic ticks below
  }
  static void start(SentinelServerApp &app) { app.startShadow({"BTC-USD"}); }
  static void checkProgress(SentinelServerApp &app, int64_t nowMs) {
    app.m_serverModel->checkRecorderProgress(nowMs);
  }
  static ServerDataModel &model(SentinelServerApp &app) {
    return *app.m_serverModel;
  }
  static size_t retainedTradesAt(const ServerDataModel &model, int64_t exchangeMs, double price) {
    // Inspect the tape directly: the history coverage floor can hide a duplicate
    // restored execution and must not weaken the restore-gate assertion.
    std::lock_guard lock(model.m_tradeMutex);
    const auto it = model.m_recentTrades.find("PEPE-USD");
    if (it == model.m_recentTrades.end()) return 0;
    return std::count_if(it->second.begin(), it->second.end(), [&](const auto &trade) {
      return trade.timestampMs >= exchangeMs - 1 && trade.timestampMs < exchangeMs + 1 &&
             std::abs(trade.price - price) < 1e-12;
    });
  }
  static std::string metrics(SentinelServerApp &app) {
    return app.m_metrics.render();
  }
  static quint16 healthPort(SentinelServerApp &app) { return app.m_httpServer->port(); }
  static SentinelStreamServer &server(SentinelServerApp &app) {
    return *app.m_server;
  }
};
namespace {
const int64_t Epoch = parseTime("2026-10-01T00:00:00Z");
const std::string Product = "BTC-USD";
bool eventually(auto f) {
  const auto until = std::chrono::steady_clock::now() + 8s;
  do {
    if (f())
      return true;
    std::this_thread::sleep_for(5ms);
  } while (std::chrono::steady_clock::now() < until);
  return f();
}
json meta(const std::string &p = Product) {
  return {{"product_metadata",
           {{"product_id", p},
            {"quote_increment", "0.01"},
            {"base_increment", "0.00000001"}}}};
}
// One-level change; offer side keeps the book uncrossed above the 100001 ask.
std::string offer(const std::string &price, const std::string &size,
                  const std::string &product = Product) {
  return json({{"channel", "l2_data"},
               {"events",
                json::array(
                    {{{"type", "update"},
                      {"product_id", product},
                      {"updates", json::array({{{"side", "offer"},
                                                {"price_level", price},
                                                {"new_quantity", size}}})}}})}})
      .dump();
}
// PEPE-like: native prices far below $0.005 on the 1e-8 quote grid.
json pepeMeta(const std::string &p = "PEPE-USD") {
  return {{"product_metadata",
           {{"product_id", p},
            {"quote_increment", "0.00000001"},
            {"base_increment", "1"}}}};
}
std::string pepeSnapshot(const std::string &product = "PEPE-USD") {
  return json({{"channel", "l2_data"},
               {"events",
                json::array(
                    {{{"type", "snapshot"},
                      {"product_id", product},
                      {"updates",
                       json::array({{{"side", "bid"},
                                     {"price_level", "0.00000999"},
                                     {"new_quantity", "500000000"}},
                                    {{"side", "bid"},
                                     {"price_level", "0.00000980"},
                                     {"new_quantity", "70000000"}},
                                    {{"side", "offer"},
                                     {"price_level", "0.00001001"},
                                     {"new_quantity", "400000000"}}})}}})}})
      .dump();
}
std::string snapshot(const std::string &product = Product) {
  return json({{"channel", "l2_data"},
               {"events",
                json::array(
                    {{{"type", "snapshot"},
                      {"product_id", product},
                      {"updates", json::array({{{"side", "bid"},
                                                {"price_level", "99999"},
                                                {"new_quantity", "2"}},
                                               {{"side", "offer"},
                                                {"price_level", "100001"},
                                                {"new_quantity", "3"}}})}}})}})
      .dump();
}
capture::Record record(int64_t ms,
                       std::string payload = "{\"channel\":\"heartbeats\"}") {
  return {capture::Kind::Frame,
          {Epoch * 1000000 + ms * 1000000, capture::Stamp::now().steadyNs},
          1,
          std::move(payload)};
}
std::string frame(const capture::Record &r) {
  std::string s;
  const auto put = [&](uint64_t v, int n) {
    for (int i = 0; i < n; ++i)
      s += char(v >> (8 * i));
  };
  put(28 + r.payload.size(), 4);
  put(uint32_t(r.kind), 4);
  put(r.time.systemNs, 8);
  put(r.time.steadyNs, 8);
  put(r.connection, 8);
  return s + r.payload;
}
json load(const fs::path &p) {
  json j;
  std::ifstream in(p);
  in >> j;
  return j;
}
std::map<std::string, std::string> contents(const fs::path &root) {
  std::map<std::string, std::string> result;
  if (fs::exists(root))
    for (const auto &e : fs::recursive_directory_iterator(root))
      if (e.path().extension() == ".hmc2") {
        std::ifstream in(e.path(), std::ios::binary);
        result[fs::relative(e.path(), root).string()] = {
            std::istreambuf_iterator<char>(in), {}};
      }
  return result;
}
struct ShadowTest : testing::Test {
  QTemporaryDir temp{"/tmp/sr-XXXXXX"};
  fs::path root = temp.path().toStdString();
  std::unique_ptr<metrics::MetricsRegistry> metrics =
      std::make_unique<metrics::MetricsRegistry>();
  std::unique_ptr<metrics::MetricsRegistry> fanoutMetrics;
  std::unique_ptr<capture::CaptureFanout> fanout;
  std::unique_ptr<testsupport::SequencedWriter> writer;
  std::unique_ptr<ShadowRoller> shadow;
  ShadowConfig cfg;
  std::mutex mutex;
  std::vector<JournalPos> applied;
  capture::JournalPosition durable;
  bool publish = true;
  void SetUp() override {
    static int argc = 1;
    static char name[] = "test_shadow";
    static char *argv[] = {name, nullptr};
    if (!QCoreApplication::instance()) {
      static QCoreApplication app(argc, argv);
    }
    cfg.enabled = true;
    cfg.journalRoot = (root / "raw").string();
    cfg.outputRoot = (root / "shadow").string();
    cfg.socketPath = (root / "capture.sock").string();
    cfg.from = "2026-10-01T00:00:00Z";
    cfg.retryMin = 20ms;
    cfg.retryMax = 100ms;
    cfg.observeForTest = [this](const auto &r, bool didApply) {
      if (didApply) {
        std::lock_guard lock(mutex);
        applied.push_back(r.pos);
      }
    };
    startFanout();
    startWriter();
  }
  void TearDown() override {
    shadow.reset();
    writer.reset();
    fanout.reset();
  }
  // Fan-out "resnapshot" requests (capture reconnects); the roller sends none.
  std::atomic<int> resnapshots{0};
  std::atomic<size_t> appliedAtFirstResnapshot{0};
  void startFanout(size_t ringBytes = 32 * 1024 * 1024,
                   size_t clientBytes = 16 * 1024 * 1024) {
    capture::FanoutConfig c;
    c.socketPath = QString::fromStdString(cfg.socketPath);
    c.ringBytes = ringBytes;
    c.clientBytes = clientBytes;
    fanoutMetrics = std::make_unique<metrics::MetricsRegistry>();
    fanout = std::make_unique<capture::CaptureFanout>(
        c, std::vector{Product}, *fanoutMetrics,
        [this](const auto &) {
          // Observe first, then publish the count the tests wait on.
          const auto applied = count();
          if (resnapshots.load() == 0)
            appliedAtFirstResnapshot = applied;
          ++resnapshots;
        });
  }
  void startWriter(const json &metadata = meta()) {
    capture::WriterConfig c;
    c.root = QString::fromStdString(cfg.journalRoot);
    c.fsyncBlocks = 1;
    c.onJournal = [this](const capture::JournalEvent &e) {
      if (e.kind == capture::JournalEventKind::Durable)
        durable = {Product, std::string(e.runId), e.block, e.record};
      if (fanout && publish)
        fanout->publish(0, e);
    };
    writer = std::make_unique<testsupport::SequencedWriter>(c, metadata);
  }
  // A fan-out packet that is not (yet) durable continues the writer's
  // sequence; consecutive packets continue each other.
  testsupport::SequenceStamp liveStamp;
  uint64_t liveBase = UINT64_MAX;
  std::string liveFrame(capture::Record r) {
    const auto durableNext = writer->next().peek(r.connection);
    if (durableNext != liveBase) { liveStamp = writer->next(); liveBase = durableNext; }
    return frame(liveStamp(std::move(r)));
  }
  void initial(int seconds = 63) {
    writer->append(record(0, snapshot()));
    for (int t = 1; t <= seconds; ++t)
      writer->append(record(t * 1000));
    writer->flush();
  }
  void start() {
    metrics = std::make_unique<metrics::MetricsRegistry>();
    shadow = std::make_unique<ShadowRoller>(cfg, std::vector{Product},
                                            *metrics);
  }
  bool has(const std::string &line) {
    return metrics->render().find(line + "\n") != std::string::npos;
  }
  size_t count() {
    std::lock_guard lock(mutex);
    return applied.size();
  }
  void parity(int64_t end) {
    roll({cfg.journalRoot, root / "batch", Product, Epoch, Epoch + end});
    EXPECT_EQ(contents(cfg.outputRoot), contents(root / "batch"));
  }
  // Serving path: the sink stands in for LiveService::publish. The lead's
  // wall clock stays at liveNow (Epoch: ticks never move its integration clock,
  // so its finished minutes must equal history's committed ones exactly).
  std::mutex liveMutex;
  std::vector<std::shared_ptr<const recording::Hmc2Record>> live;
  std::atomic<int64_t> liveNow{Epoch};
  void serve() {
    cfg.liveNowForTest = [this] { return liveNow.load(); };
    cfg.publisher = [this](std::shared_ptr<const recording::Hmc2Record> r) {
      std::lock_guard lock(liveMutex);
      live.push_back(std::move(r));
    };
    cfg.retractLive = [this](const std::string &) {
      std::lock_guard lock(liveMutex);
      retracts.push_back(live.size());
    };
  }
  // Production wiring into a real LiveService (as SentinelServerApp does).
  void serveTo(std::shared_ptr<recording::LiveService> service) {
    cfg.liveNowForTest = [this] { return liveNow.load(); };
    cfg.publisher = [service](std::shared_ptr<const recording::Hmc2Record> r) {
      service->publish(std::move(r));
    };
    cfg.retractLive = [service](const std::string &p) {
      service->retractProvisional(p);
    };
    cfg.ensureLiveFinal =
        [service](const std::string &p, const std::string &l,
                  std::shared_ptr<const recording::Hmc2Record> r) {
          return service->ensureFinal(p, l, std::move(r));
        };
  }
  std::vector<size_t> retracts; // live.size() at each withdrawal
  size_t retractCount() {
    std::lock_guard lock(liveMutex);
    return retracts.size();
  }
  std::vector<std::shared_ptr<const recording::Hmc2Record>> published() {
    std::lock_guard lock(liveMutex);
    return live;
  }
  static bool provisional(const recording::Hmc2Record &r) {
    return r.flags & recording::kProvisional;
  }
  static bool hasRow(const recording::Hmc2Record &r, int64_t row, bool ask) {
    return std::any_of(r.entries.begin(), r.entries.end(), [&](const auto &e) {
      return e.row == row && e.isAsk == ask && e.peakCode > 0;
    });
  }
  // The withdrawn/provisional test level: ask 100500 x 7, near row 100500.
  bool livePublishedRow(int64_t row, size_t from = 0) {
    const auto all = published();
    for (size_t i = from; i < all.size(); ++i)
      if (provisional(*all[i]) && all[i]->header.layer == "near" &&
          hasRow(*all[i], row, true))
        return true;
    return false;
  }
  bool liveBucket(int64_t bucket, size_t from = 0) {
    const auto all = published();
    for (size_t i = from; i < all.size(); ++i)
      if (provisional(*all[i]) && all[i]->bucketStartMs == bucket)
        return true;
    return false;
  }
  double counter(const std::string &series) {
    const auto text = metrics->render();
    const auto at = text.find(series + " ");
    return at == std::string::npos
               ? -1
               : std::stod(text.substr(at + series.size() + 1));
  }
  double forks(const std::string &product = Product) {
    return counter("sentinel_roller_shadow_live_lead_forks_total{product=\"" +
                   product + "\"}");
  }
  // No duplicate or out-of-order live record: within one lead (between
  // withdrawals) the forming minute never moves back, and each committed
  // minute is handed over once, in order.
  void expectOrderedLive() {
    std::map<std::pair<std::string, std::string>, int64_t> forming, finals;
    const auto all = published();
    std::set<size_t> cuts;
    {
      std::lock_guard lock(liveMutex);
      cuts.insert(retracts.begin(), retracts.end());
    }
    for (size_t i = 0; i < all.size(); ++i) {
      if (cuts.contains(i))
        forming.clear();
      const auto &r = all[i];
      const auto key = std::pair(r->header.symbol, r->header.layer);
      if (provisional(*r)) {
        EXPECT_GE(r->bucketStartMs, forming[key])
            << key.first << " " << key.second;
        forming[key] = std::max(forming[key], r->bucketStartMs);
      } else {
        if (finals.contains(key))
          EXPECT_GT(r->bucketStartMs, finals[key])
              << key.first << " " << key.second;
        finals[key] = r->bucketStartMs;
        EXPECT_EQ(r->committedThroughMs, r->bucketStartMs + 60000);
      }
    }
  }
  static void expectSameColumn(const recording::Hmc2Record &a,
                               const recording::Hmc2Record &b) {
    EXPECT_EQ(a.bucketStartMs, b.bucketStartMs);
    EXPECT_EQ(a.observedMs, b.observedMs);
    EXPECT_EQ(a.flags & ~recording::kProvisional,
              b.flags & ~recording::kProvisional);
    EXPECT_EQ(std::tie(a.bidRowLo, a.bidRowHi, a.askRowLo, a.askRowHi),
              std::tie(b.bidRowLo, b.bidRowHi, b.askRowLo, b.askRowHi));
    EXPECT_EQ(std::tie(a.midOpen, a.midClose, a.midMin, a.midMax),
              std::tie(b.midOpen, b.midClose, b.midMin, b.midMax));
    ASSERT_EQ(a.entries.size(), b.entries.size()) << a.bucketStartMs;
    for (size_t i = 0; i < a.entries.size(); ++i)
      EXPECT_EQ(std::tie(a.entries[i].row, a.entries[i].isAsk,
                         a.entries[i].twapCode, a.entries[i].peakCode),
                std::tie(b.entries[i].row, b.entries[i].isAsk,
                         b.entries[i].twapCode, b.entries[i].peakCode));
  }
  // Every committed publication is the batch column of its bucket.
  size_t expectFinalsMatch(const fs::path &batch) {
    size_t n = 0;
    for (const auto &r : published()) {
      if (provisional(*r))
        continue;
      const auto rows = recording::Hmc2Store::readRange(
          batch, r->header.symbol, r->header.layer, 60000, r->bucketStartMs,
          r->bucketStartMs + 60000);
      if (rows.empty())
        continue; // committed after the batch range
      expectSameColumn(*r, rows.front());
      ++n;
    }
    return n;
  }
  // recording.live_feed: journal. The sink stands in for the
  // queued hand-offs into ServerDataModel; each event notes how many durable
  // records history had applied when the worker handed it over.
  struct ModelEvent {
    std::string kind, product, reason;
    std::vector<OrderBookLevel> bids, asks;
    std::vector<BookLevelUpdate> updates;
    Trade trade{};
    bool connected = false;
    json metadata;
    size_t applied = 0;
    int64_t receiveMax = INT64_MIN;
  };
  std::mutex modelMutex;
  std::vector<ModelEvent> modelEvents;
  void tapModel() {
    const auto push = [this](ModelEvent e) {
      e.applied = count();
      std::lock_guard lock(modelMutex);
      modelEvents.push_back(std::move(e));
    };
    cfg.model.snapshot = [push](const std::string &p,
                                std::vector<OrderBookLevel> bids,
                                std::vector<OrderBookLevel> asks, int64_t) {
      ModelEvent e;
      e.kind = "snapshot";
      e.product = p;
      e.bids = std::move(bids);
      e.asks = std::move(asks);
      push(std::move(e));
    };
    cfg.model.updates = [push](const std::string &p,
                               std::vector<BookLevelUpdate> updates, int64_t) {
      ModelEvent e;
      e.kind = "updates";
      e.product = p;
      e.updates = std::move(updates);
      push(std::move(e));
    };
    cfg.model.invalidate = [push](const std::string &p,
                                  const std::string &reason) {
      ModelEvent e;
      e.kind = "invalidate";
      e.product = p;
      e.reason = reason;
      push(std::move(e));
    };
    cfg.model.trade = [push](const Trade &t) {
      ModelEvent e;
      e.kind = "trade";
      e.product = t.product_id;
      e.trade = t;
      push(std::move(e));
    };
    cfg.model.flowTrade = [push](const Trade &t, int64_t receiveMax) {
      ModelEvent e;
      e.kind = "trade";
      e.product = t.product_id;
      e.trade = t;
      e.receiveMax = receiveMax;
      push(std::move(e));
    };
    cfg.model.flowReceive = [push](const std::string &p, int64_t receiveMax) {
      ModelEvent e;
      e.kind = "flow_receive";
      e.product = p;
      e.receiveMax = receiveMax;
      push(std::move(e));
    };
    cfg.model.connection = [push](const std::string &p, bool connected) {
      ModelEvent e;
      e.kind = "connection";
      e.product = p;
      e.connected = connected;
      push(std::move(e));
    };
    cfg.model.watermark = [push](const std::string &p, int64_t ms) {
      ModelEvent e;
      e.kind = "watermark";
      e.product = p;
      e.trade.timestamp = std::chrono::system_clock::time_point(std::chrono::milliseconds(ms));
      push(std::move(e));
    };
    cfg.model.metadata = [push](const std::string &p, const json &m) {
      ModelEvent e;
      e.kind = "metadata";
      e.product = p;
      e.metadata = m;
      push(std::move(e));
    };
    // Rebuilds only with cfg.candleTimeframesMs set (else bypassed).
    cfg.model.candleRestore = [push](const std::string &p,
                                     std::optional<CandleRestore> r) {
      ModelEvent e;
      e.kind = "candleRestore";
      e.product = p;
      e.reason = r ? "restored" : "none";
      push(std::move(e));
    };
  }
  std::vector<ModelEvent> modelLog(const std::string &kind = {},
                                   const std::string &product = Product) {
    std::lock_guard lock(modelMutex);
    std::vector<ModelEvent> out;
    for (const auto &e : modelEvents)
      if ((kind.empty() || e.kind == kind) && e.product == product)
        out.push_back(e);
    return out;
  }
  size_t modelCount(const std::string &kind,
                    const std::string &product = Product) {
    return modelLog(kind, product).size();
  }
  // Position in the product's event log of the first update setting
  // price to qty, or npos.
  size_t updateAt(double price, double qty,
                  const std::string &product = Product) {
    const auto log = modelLog({}, product);
    for (size_t i = 0; i < log.size(); ++i)
      for (const auto &u : log[i].updates)
        if (log[i].kind == "updates" && u.price == price && u.quantity == qty)
          return i;
    return std::string::npos;
  }
  using RawBook = std::pair<std::map<double, double>, std::map<double, double>>;
  // Batch reference: every journal record on disk through a fresh JournalFeed.
  RawBook batchBook(const std::string &product = Product) {
    RawBook b;
    JournalFeed f(product);
    const auto apply = [&b](const std::vector<recording::Level> &v) {
      for (const auto &l : v) {
        auto &side = l.isBid ? b.first : b.second;
        if (l.size > 0)
          side[l.price] = l.size;
        else
          side.erase(l.price);
      }
    };
    f.onSnapshot = [&](int64_t, int64_t, std::vector<recording::Level> v) {
      b = {};
      apply(v);
    };
    f.onUpdates = [&](int64_t, int64_t, std::vector<recording::Level> v) {
      apply(v);
    };
    f.onInvalid = [&](int64_t, const std::string &) { b = {}; };
    JournalReader reader(cfg.journalRoot, product);
    JournalRecord r;
    while (reader.next(r))
      f.apply(r);
    return b;
  }
  static RawBook eventBook(const ModelEvent &e) {
    RawBook b;
    for (const auto &l : e.bids)
      b.first[l.price] = l.size;
    for (const auto &l : e.asks)
      b.second[l.price] = l.size;
    return b;
  }
};
TEST_F(ShadowTest, CatchupLiveResumeNoGapsOrDuplicates) {
  initial();
  start();
  ASSERT_TRUE(eventually([&] { return count() == 64; }));
  for (int t = 64; t <= 125; ++t)
    writer->append(record(t * 1000));
  writer->flush();
  ASSERT_TRUE(eventually([&] { return count() == 126; }));
  {
    std::lock_guard lock(mutex);
    std::set<std::string> unique;
    for (const auto &p : applied)
      unique.insert(json(p).dump());
    EXPECT_EQ(unique.size(), applied.size());
  }
  shadow.reset();
  const auto checkpoint = load(root / "shadow" / Product / "roller.json");
  EXPECT_EQ(
      checkpoint.at("pos").get<JournalPos>(),
      (JournalPos{Product, durable.runId, durable.block, durable.record}));
  {
    std::lock_guard lock(mutex);
    applied.clear();
  }
  start();
  ASSERT_TRUE(eventually([&] { return count() == 125; }));
  for (int t = 126; t <= 185; ++t)
    writer->append(record(t * 1000));
  writer->flush();
  ASSERT_TRUE(eventually([&] { return count() == 185; }));
  shadow.reset();
  writer->close();
  parity(180000);
}
TEST_F(ShadowTest, NeverCrossesHandshakeDurableCeilingWhenAnchorIsNewer) {
  writer->append(record(-1000, snapshot()));
  writer->flush();
  publish = false;
  writer->append(record(0, snapshot()));
  writer->append(record(63000));
  writer->flush();
  start();
  ASSERT_TRUE(eventually([&] {
    return !has(
        "sentinel_roller_shadow_setup_failures_total{product=\"BTC-USD\"} 0");
  }));
  EXPECT_EQ(count(), 0);
  EXPECT_TRUE(contents(cfg.outputRoot).empty());
  publish = true;
  writer->append(record(64000));
  writer->flush();
  ASSERT_TRUE(eventually([&] { return count() >= 3; }));
}
TEST_F(ShadowTest, CatchupJoinsSocketOverlapExactlyOnce) {
  serve(); // reconnect with the live publisher attached
  initial();
  bool injected = false;
  cfg.observeForTest = [&](const JournalRecord &r, bool apply) {
    if (!apply)
      return;
    if (!injected) {
      injected = true;
      // Arrive after the first durable-tip handshake, during day replay.
      for (int t = 64; t <= 125; ++t)
        writer->append(record(t * 1000));
      writer->flush();
    }
    std::lock_guard lock(mutex);
    applied.push_back(r.pos);
  };
  start();
  ASSERT_TRUE(eventually([&] { return count() == 126; }));
  writer->append(record(126000));
  writer->flush();
  ASSERT_TRUE(eventually([&] { return count() == 127; }));
  EXPECT_TRUE(has(
      "sentinel_roller_shadow_setup_failures_total{product=\"BTC-USD\"} 0"));
  shadow.reset();
  writer->close();
  std::set<std::string> unique;
  for (const auto &p : applied)
    unique.insert(json(p).dump());
  EXPECT_EQ(unique.size(), 127);
  parity(120000);
  expectOrderedLive();
  EXPECT_GT(expectFinalsMatch(root / "batch"), 0u);
}
TEST_F(ShadowTest, RingMissCatchesUpToDurableTip) {
  serve();
  fanout.reset();
  startFanout(256);
  initial(125);
  start();
  ASSERT_TRUE(eventually([&] { return count() == 126; }));
  shadow.reset();
  for (int t = 126; t <= 185; ++t)
    writer->append(record(t * 1000));
  writer->flush();
  {
    std::lock_guard lock(mutex);
    applied.clear();
  }
  start();
  ASSERT_TRUE(eventually([&] { return count() == 185; }));
  ASSERT_TRUE(eventually([&] { return liveBucket(Epoch + 180000); }));
  shadow.reset();
  writer->close();
  parity(180000);
  expectOrderedLive();
  EXPECT_GT(expectFinalsMatch(root / "batch"), 0u);
}
TEST_F(ShadowTest, RetractNeverAppliesOrCheckpointsProvisionalSuffix) {
  initial();
  start();
  ASSERT_TRUE(eventually([&] { return count() == 64; }));
  const auto withdrawn = frame(record(125000, snapshot()));
  fanout->publish(0, {capture::JournalEventKind::Record, durable.runId,
                      durable.block + 1, 0, true, withdrawn});
  std::this_thread::sleep_for(100ms);
  EXPECT_EQ(count(), 64);
  fanout->publish(0, {capture::JournalEventKind::Retract,
                      durable.runId,
                      durable.block,
                      durable.record,
                      true,
                      {}});
  ASSERT_TRUE(eventually([&] {
    return metrics->render().find("sentinel_roller_shadow_setup_failures_total{"
                                  "product=\"BTC-USD\"} 0\n") ==
           std::string::npos;
  }));
  for (int t = 64; t <= 125; ++t)
    writer->append(record(t * 1000));
  writer->flush();
  ASSERT_TRUE(eventually([&] {
    return has("sentinel_roller_shadow_running{product=\"BTC-USD\"} 1");
  }));
  std::this_thread::sleep_for(150ms);
  shadow.reset();
  writer->close();
  parity(120000);
  const auto cp = load(root / "shadow" / Product / "roller.json");
  EXPECT_EQ(
      cp["pos"].get<JournalPos>(),
      (JournalPos{Product, durable.runId, durable.block, durable.record}));
}
TEST_F(ShadowTest, NullRetractBeforeAnyDurabilityLeavesNoOutput) {
  const auto raw = frame(record(0, snapshot()));
  fanout->publish(
      0, {capture::JournalEventKind::Record, "withdrawn-run", 0, 0, true, raw});
  start();
  std::this_thread::sleep_for(100ms);
  EXPECT_EQ(count(), 0);
  EXPECT_FALSE(fs::exists(root / "shadow" / Product / "roller.json"));
  fanout->publish(
      0,
      {capture::JournalEventKind::Retract, "withdrawn-run", 0, 0, false, {}});
  ASSERT_TRUE(eventually([&] {
    return !has(
        "sentinel_roller_shadow_setup_failures_total{product=\"BTC-USD\"} 0");
  }));
  initial();
  ASSERT_TRUE(eventually([&] { return count() == 64; }));
  shadow.reset();
  writer->close();
  parity(60000);
}
TEST_F(ShadowTest, IndependentProductsShareRootWithTheirOwnGrids) {
  fanout.reset();
  fanoutMetrics = std::make_unique<metrics::MetricsRegistry>();
  capture::FanoutConfig fc;
  fc.socketPath = QString::fromStdString(cfg.socketPath);
  fanout = std::make_unique<capture::CaptureFanout>(
      fc, std::vector<std::string>{Product, "ETH-USD"}, *fanoutMetrics,
      [](const auto &) {});
  initial();
  capture::WriterConfig wc;
  wc.root = QString::fromStdString(cfg.journalRoot);
  wc.symbol = "ETH-USD";
  wc.onJournal = [&](const capture::JournalEvent &e) { fanout->publish(1, e); };
  testsupport::SequencedWriter eth(wc, meta("ETH-USD"));
  eth.append(record(0, snapshot("ETH-USD")));
  for (int t = 1; t <= 63; ++t)
    eth.append(record(t * 1000));
  eth.flush();
  shadow = std::make_unique<ShadowRoller>(
      cfg, std::vector<std::string>{Product, "ETH-USD"}, *metrics);
  ASSERT_TRUE(eventually([&] { return count() == 128; }));
  shadow.reset();
  writer->close();
  eth.close();
  roll({cfg.journalRoot, root / "batch", Product, Epoch, Epoch + 60000});
  roll({cfg.journalRoot, root / "batch", "ETH-USD", Epoch, Epoch + 60000});
  EXPECT_EQ(contents(cfg.outputRoot), contents(root / "batch"));
  EXPECT_TRUE(has(
      "sentinel_roller_shadow_setup_failures_total{product=\"BTC-USD\"} 0"));
  EXPECT_TRUE(has(
      "sentinel_roller_shadow_setup_failures_total{product=\"ETH-USD\"} 0"));
}
TEST_F(ShadowTest, EofDiscardsProvisionalAndRecoversJournal) {
  serve();
  initial();
  start();
  ASSERT_TRUE(eventually([&] { return count() == 64; }));
  const auto withdrawn = frame(record(200000, snapshot()));
  fanout->publish(0, {capture::JournalEventKind::Record, durable.runId,
                      durable.block + 1, 0, true, withdrawn});
  std::this_thread::sleep_for(50ms);
  EXPECT_EQ(count(), 64);
  fanout.reset();
  for (int t = 64; t <= 125; ++t)
    writer->append(record(t * 1000));
  writer->flush();
  startFanout(); // empty ring: first new durable watermark supplies the ceiling
  writer->append(record(126000));
  writer->flush();
  ASSERT_TRUE(eventually([&] {
    return has("sentinel_roller_shadow_running{product=\"BTC-USD\"} 1") &&
           count() == 127;
  }));
  std::this_thread::sleep_for(100ms);
  EXPECT_EQ(count(), 127);
  ASSERT_TRUE(eventually([&] { return forks() == 2; }));
  shadow.reset();
  writer->close();
  parity(120000);
  expectOrderedLive();
  EXPECT_GT(expectFinalsMatch(root / "batch"), 0u);
}
TEST_F(ShadowTest, MalformedRecordInvalidatesAndContinuesLikeBatch) {
  initial();
  start();
  ASSERT_TRUE(eventually([&] { return count() == 64; }));
  writer->append(record(64000, "not JSON"));
  writer->append(record(
      65000,
      R"({"channel":"l2_data","events":[{"type":"snapshot","product_id":"BTC-USD","updates":"bad"}]})"));
  writer->append(record(66000, snapshot()));
  for (int t = 67; t <= 185; ++t)
    writer->append(record(t * 1000));
  writer->flush();
  ASSERT_TRUE(eventually([&] { return count() == 186; }));
  EXPECT_TRUE(has(
      "sentinel_roller_shadow_setup_failures_total{product=\"BTC-USD\"} 0"));
  shadow.reset();
  writer->close();
  parity(180000);
  EXPECT_FALSE(fs::exists(root / "primary"));
}
TEST_F(ShadowTest, StopWakesCheckerAcrossPredicateWaitTransition) {
  std::atomic<bool> entered{false}, stopping{false};
  cfg.compareInterval = 2s; // a lost wake exceeds the one-second stop budget
  cfg.beforeCompareWaitForTest = [&] {
    entered = true;
    while (!stopping.load())
      std::this_thread::yield();
    // stop is now contending for the wait mutex. The broken version sets the
    // predicate and notifies here, before wait_for has actually gone to sleep.
    std::this_thread::sleep_for(100ms);
  };
  shadow = std::make_unique<ShadowRoller>(cfg, std::vector<std::string>{},
                                          *metrics);
  ASSERT_TRUE(eventually([&] { return entered.load(); }));
  const auto began = std::chrono::steady_clock::now();
  auto done = std::async(std::launch::async, [&] {
    stopping = true;
    shadow->stop();
  });
  EXPECT_EQ(done.wait_for(1s), std::future_status::ready);
  done.get();
  EXPECT_LT(std::chrono::steady_clock::now() - began, 1s);
}
TEST_F(ShadowTest, PersistentWriteFaultEntersCooldownAndRecovers) {
  initial(125);
  cfg.failureMinDuration = 40ms;
  cfg.failureCooldown = 900ms;
  fs::create_directories(root / "shadow");
  {
    std::ofstream out(root / "shadow" / Product);
    out << "blocked";
  }
  start();
  ASSERT_TRUE(eventually([&] {
    return has("sentinel_roller_shadow_fault_cooldown{product=\"BTC-USD\"} 1");
  }));
  EXPECT_TRUE(has(
      "sentinel_roller_shadow_fault_cooldowns_total{product=\"BTC-USD\"} 1"));
  EXPECT_TRUE(has(
      "sentinel_roller_shadow_setup_failures_total{product=\"BTC-USD\"} 3"));
  std::this_thread::sleep_for(250ms);
  EXPECT_TRUE(has(
      "sentinel_roller_shadow_setup_failures_total{product=\"BTC-USD\"} 3"));
  EXPECT_EQ(count(), 0);
  fs::remove(root / "shadow" / Product);
  ASSERT_TRUE(eventually([&] { return count() == 126; }));
  ASSERT_TRUE(eventually([&] {
    return has("sentinel_roller_shadow_fault_cooldown{product=\"BTC-USD\"} 0");
  }));
}
TEST_F(ShadowTest, JournalUnavailableResumesAppliedCursorWithoutReplay) {
  serve();
  initial();
  cfg.failureMinDuration = 40ms;
  cfg.failureCooldown = 900ms;
  start();
  ASSERT_TRUE(eventually([&] { return count() == 64; }));
  // Keep capture's durable tip ahead while its files are unavailable.
  publish = false;
  for (int t = 64; t <= 125; ++t)
    writer->append(record(t * 1000));
  writer->flush();
  fs::rename(root / "raw", root / "unmounted");
  fanout->publish(0, {capture::JournalEventKind::Durable,
                      durable.runId,
                      durable.block,
                      durable.record,
                      true,
                      {}});
  fanout->publish(0, {capture::JournalEventKind::Retract,
                      durable.runId,
                      durable.block,
                      durable.record,
                      true,
                      {}});
  ASSERT_TRUE(eventually([&] {
    return has("sentinel_roller_shadow_fault_cooldown{product=\"BTC-USD\"} 1");
  }));
  EXPECT_EQ(count(), 64); // no day-anchor reapplication on each transport retry
  std::this_thread::sleep_for(250ms);
  EXPECT_EQ(count(), 64);
  fs::rename(root / "unmounted", root / "raw");
  publish = true;
  ASSERT_TRUE(eventually([&] { return count() == 126; }));
  EXPECT_TRUE(eventually([&] {
    return has("sentinel_roller_shadow_fault_cooldown{product=\"BTC-USD\"} 0");
  }));
  ASSERT_TRUE(eventually([&] { return liveBucket(Epoch + 120000); }));
  shadow.reset();
  writer->close();
  parity(120000);
  expectOrderedLive();
  EXPECT_GT(expectFinalsMatch(root / "batch"), 0u);
}
TEST_F(ShadowTest, ThirtySecondOutageNeverEntersCooldown) {
  serve();
  initial(125);
  cfg.failureCooldown = 900ms;
  std::atomic<int64_t> elapsedMs{0};
  const auto base = std::chrono::steady_clock::now();
  cfg.nowForTest = [&] { return base + std::chrono::milliseconds(elapsedMs.load()); };
  fs::create_directories(root / "shadow");
  { std::ofstream out(root / "shadow" / Product); out << "blocked"; }
  start();
  ASSERT_TRUE(eventually([&] { return has("sentinel_roller_shadow_setup_failures_total{product=\"BTC-USD\"} 3"); }));
  elapsedMs = 30000;
  ASSERT_TRUE(eventually([&] { return has("sentinel_roller_shadow_setup_failures_total{product=\"BTC-USD\"} 4"); }));
  EXPECT_TRUE(has("sentinel_roller_shadow_fault_cooldown{product=\"BTC-USD\"} 0"));
  EXPECT_TRUE(has("sentinel_roller_shadow_fault_cooldowns_total{product=\"BTC-USD\"} 0"));
  fs::remove(root / "shadow" / Product);
  ASSERT_TRUE(eventually([&] { return count() == 126; }));
  // Live publication resumes at the durable tip, with no missing minute.
  ASSERT_TRUE(eventually([&] { return liveBucket(Epoch + 120000); }));
  shadow.reset();
  writer->close();
  parity(120000);
  expectOrderedLive();
  EXPECT_EQ(expectFinalsMatch(root / "batch"),
            2u * 2u); // minutes 0 and 1, both layers
}
TEST_F(ShadowTest, PersistentFaultWaitsForMinimumElapsedTime) {
  initial(125);
  std::atomic<int64_t> elapsedMs{0};
  const auto base = std::chrono::steady_clock::now();
  cfg.nowForTest = [&] { return base + std::chrono::milliseconds(elapsedMs.load()); };
  cfg.failureCooldown = 900ms;
  fs::create_directories(root / "shadow");
  { std::ofstream out(root / "shadow" / Product); out << "blocked"; }
  start();
  ASSERT_TRUE(eventually([&] { return has("sentinel_roller_shadow_setup_failures_total{product=\"BTC-USD\"} 3"); }));
  EXPECT_TRUE(has("sentinel_roller_shadow_fault_cooldown{product=\"BTC-USD\"} 0"));
  elapsedMs = 120000;
  ASSERT_TRUE(eventually([&] { return has("sentinel_roller_shadow_fault_cooldown{product=\"BTC-USD\"} 1"); }));
  EXPECT_TRUE(has("sentinel_roller_shadow_fault_cooldowns_total{product=\"BTC-USD\"} 1"));
}
TEST_F(ShadowTest, ComparisonWatermarkAndMismatchTotalsSurviveRestart) {
  initial(3661);
  start();
  ASSERT_TRUE(eventually([&] { return count() == 3662; }));
  shadow.reset();
  auto rows = recording::Hmc2Store::readRange(root / "shadow", Product, "near",
                                              60000, Epoch, Epoch + 3600000);
  ASSERT_FALSE(rows.empty());
  ASSERT_FALSE(rows.front().entries.empty());
  ++rows.front().entries.front().twapCode;
  {
    recording::Hmc2Store divergent(root / "shadow");
    divergent.append(rows.front());
  }
  cfg.compareInterval = 50ms;
  start();
  ASSERT_TRUE(eventually([&] {
    return has("sentinel_roller_shadow_mismatch_total{product=\"BTC-USD\","
               "layer=\"near\"} 1");
  }));
  shadow.reset();
  const auto checkpointPath = root / "shadow" / Product / "comparison.json";
  const auto saved = load(checkpointPath);
  EXPECT_EQ(saved.at("comparedThroughMs"), Epoch + 3600000);
  auto waits = std::make_shared<std::atomic<unsigned>>(0);
  cfg.beforeCompareWaitForTest = [waits] { ++*waits; };
  const auto previous = count();
  start();
  ASSERT_TRUE(eventually([&] { return count() == previous + 61; }));
  const auto pass = waits->load();
  // Observe completed checker passes after warmup, not a short sleep that
  // could cancel a wrongly restarted oracle before it publishes its result.
  ASSERT_TRUE(eventually([&] { return waits->load() >= pass + 4; }));
  const auto hidden = checkpointPath.string() + ".unavailable";
  fs::rename(checkpointPath, hidden);
  const auto beforeMissing = waits->load();
  ASSERT_TRUE(eventually([&] { return waits->load() >= beforeMissing + 4; }));
  EXPECT_FALSE(
      fs::exists(checkpointPath)); // no fresh audit/rewrite of old hours
  EXPECT_TRUE(has("sentinel_roller_shadow_mismatch_total{product=\"BTC-USD\","
                  "layer=\"near\"} 1"));
  EXPECT_FALSE(has("sentinel_roller_shadow_comparison_failures_total{product="
                   "\"BTC-USD\"} 0"));
  fs::rename(hidden, checkpointPath);
  const auto afterRestore = waits->load();
  ASSERT_TRUE(eventually([&] { return waits->load() >= afterRestore + 4; }));
  shadow.reset();
  EXPECT_EQ(load(checkpointPath),
            saved); // not even the completion time rewrites
  EXPECT_TRUE(has("sentinel_roller_shadow_mismatch_total{product=\"BTC-USD\","
                  "layer=\"near\"} 1"));
}
TEST_F(ShadowTest, OracleAdvancesOnlyNewHour) {
  writer->append(record(0, snapshot()));
  for (int64_t t = 30000; t <= 2 * 3600000 + 90000; t += 30000)
    writer->append(record(t));
  writer->flush();
  const auto oracle = root / "shadow" / "shadow-oracle" / Product /
                      std::to_string(Epoch);
  const auto first = rollShadowOracleHour(cfg.journalRoot, cfg.outputRoot,
                                          Product, Epoch, Epoch + 3600000);
  ASSERT_TRUE(fs::exists(oracle / Product / "roller.json"));
  EXPECT_FALSE(fs::exists(root / "shadow" / Product));
  EXPECT_EQ(load(oracle / Product / "roller.json")["days"]
                [std::to_string(Epoch)]["committedThroughMs"], Epoch + 3600000);
  const auto second = rollShadowOracleHour(cfg.journalRoot, cfg.outputRoot,
                                           Product, Epoch, Epoch + 7200000);
  EXPECT_EQ(second.at("days").at(0).at("anchorBoundaryMs"), Epoch + 3600000);
  EXPECT_EQ(load(oracle / Product / "roller.json")["days"]
                [std::to_string(Epoch)]["committedThroughMs"], Epoch + 7200000);
  // The completed-hour anchor resumes at the checkpoint. A fresh oracle
  // applies the full two-hour journal here.
  EXPECT_LT(second.at("records").get<uint64_t>(), 200);
  EXPECT_LT(second.at("columnsWritten").get<uint64_t>(),
            first.at("columnsWritten").get<uint64_t>() + 10);
}
// docs/ROLLER.md: deterministic resume preserves physical HMC2 bytes; missing
// anchors fall back to snapshots, and unavailable historical books are not
// invented. Retrying a completed range must preserve its durable output even
// when the first remaining snapshot is beyond that range. No sockets needed.
TEST(ShadowOracle, SnapshotFallbackPastEndPreservesDeterministicOutput) {
  QTemporaryDir temp;
  ASSERT_TRUE(temp.isValid());
  const fs::path root = temp.path().toStdString();
  constexpr int64_t Hour = 3'600'000;
  const auto end = Epoch + 2 * Hour;
  capture::WriterConfig config;
  config.root = QString::fromStdString((root / "raw").string());
  config.fsyncBlocks = 0;
  testsupport::SequencedWriter writer(config, meta());
  writer.append(record(0, snapshot()));
  writer.flush();
  const fs::path originalSnapshot = writer.currentPath().toStdString();
  writer.sealSegment();
  for (int64_t t = 30'000; t <= 2 * Hour + 300'000; t += 30'000)
    writer.append(record(t, t == 2 * Hour + 120'000
                                ? snapshot() : "{\"channel\":\"heartbeats\"}"));
  writer.close();

  const auto oracleAt = [&](const char *name) {
    return root / name / "shadow-oracle" / Product / std::to_string(Epoch);
  };
  rollShadowOracleHour(root / "raw", root / "clean", Product, Epoch, end);
  const auto expected = contents(oracleAt("clean"));
  ASSERT_FALSE(expected.empty());
  rollShadowOracleHour(root / "raw", root / "resumed", Product, Epoch, Epoch + Hour);
  rollShadowOracleHour(root / "raw", root / "resumed", Product, Epoch, end);
  const auto oracle = oracleAt("resumed");
  ASSERT_EQ(contents(oracle), expected);
  const auto checkpointPath = oracle / Product / "roller.json";
  const auto checkpoint = load(checkpointPath);
  ASSERT_EQ(checkpoint["days"][std::to_string(Epoch)]["committedThroughMs"], end);

  ASSERT_TRUE(fs::remove(originalSnapshot)); // synthetic QTemporaryDir input only
  ASSERT_GT(fs::remove_all(oracle / Product / "anchors"), 0u);
  JournalReader remaining(root / "raw", Product);
  ASSERT_FALSE(JournalFeed::coldEntry(remaining, Epoch));
  JournalFeed feed(Product);
  std::optional<int64_t> firstSnapshotMs;
  feed.onSnapshot = [&](int64_t, int64_t local, auto) { firstSnapshotMs = local; };
  JournalRecord input;
  while (!firstSnapshotMs && remaining.next(input)) feed.apply(input);
  ASSERT_EQ(firstSnapshotMs, end + 120'000);
  // The durable cursor still exists: this is snapshot fallback, not the
  // oracle's separate corrupt-checkpoint reset path.
  JournalReader cursor(root / "raw", Product, checkpoint.at("pos").get<JournalPos>());
  ASSERT_TRUE(cursor.next(input));
  ASSERT_EQ(input.pos, checkpoint.at("pos").get<JournalPos>());

  const auto replay = rollShadowOracleHour(root / "raw", root / "resumed", Product, Epoch, end);
  ASSERT_EQ(replay.at("days").size(), 1u);
  const auto &day = replay.at("days").at(0);
  EXPECT_FALSE(day.contains("anchorBoundaryMs"));
  EXPECT_TRUE(day.contains("grid")); // the late fallback snapshot initialized the recorder
  EXPECT_EQ(day.at("committedThroughMs"), end);
  EXPECT_EQ(replay.at("columnsWritten"), 0);
  EXPECT_EQ(contents(oracle), expected);
  EXPECT_EQ(load(checkpointPath), checkpoint);
}
TEST_F(ShadowTest, CorruptOracleCheckpointResetsAndStillCompares) {
  writer->append(record(0, snapshot()));
  for (int64_t t = 30000; t <= 2 * 3600000 + 90000; t += 30000)
    writer->append(record(t));
  writer->flush();
  const auto oracle = root / "shadow" / "shadow-oracle" / Product /
                      std::to_string(Epoch);
  rollShadowOracleHour(cfg.journalRoot, cfg.outputRoot, Product, Epoch,
                       Epoch + 3600000);
  { std::ofstream(oracle / Product / "roller.json") << "{broken"; }
  const auto replay = rollShadowOracleHour(cfg.journalRoot, cfg.outputRoot,
                                           Product, Epoch, Epoch + 7200000);
  EXPECT_GT(replay.at("decodedRecords").get<uint64_t>(), 200);
  roll({cfg.journalRoot, root / "clean", Product, Epoch, Epoch + 7200000});
  for (const auto *layer : {"near", "deep"}) {
    metrics::Counter mismatch;
    compareShadow(root / "clean", oracle, Product, layer,
                  Epoch, Epoch + 7200000, mismatch);
    EXPECT_EQ(mismatch.value(), 0);
  }
}
TEST_F(ShadowTest, JournalErrorDoesNotWipeOracle) {
  writer->append(record(0, snapshot()));
  for (int64_t t = 30000; t <= 3690000; t += 30000)
    writer->append(record(t));
  writer->close();
  const auto oracle = root / "shadow" / "shadow-oracle" / Product /
                      std::to_string(Epoch);
  rollShadowOracleHour(cfg.journalRoot, cfg.outputRoot, Product, Epoch,
                       Epoch + 3600000);
  const auto checkpointPath = oracle / Product / "roller.json";
  const auto saved = load(checkpointPath);
  fs::path segment;
  for (const auto &entry : fs::recursive_directory_iterator(cfg.journalRoot))
    if (entry.path().extension() == ".rawl2") {
      segment = entry.path();
      break;
    }
  ASSERT_FALSE(segment.empty());
  fs::copy_file(segment, segment.parent_path() / "duplicate.rawl2");
  try {
    rollShadowOracleHour(cfg.journalRoot, cfg.outputRoot, Product, Epoch,
                         Epoch + 7200000);
    FAIL() << "duplicate journal segment was accepted";
  } catch (const std::runtime_error &e) {
    EXPECT_STREQ(e.what(), "duplicate journal segment");
  }
  EXPECT_TRUE(fs::is_directory(oracle));
  EXPECT_EQ(load(checkpointPath), saved);
}
TEST_F(ShadowTest, OracleRemovesPreviousDayAtRollover) {
  const auto next = Epoch + 86400000;
  writer->append(record(86400000, snapshot()));
  for (int64_t t = 86430000; t <= 86400000 + 3690000; t += 30000)
    writer->append(record(t));
  writer->flush();
  const auto productOracle = root / "shadow" / "shadow-oracle" / Product;
  const auto previous = productOracle / std::to_string(Epoch);
  fs::create_directories(previous);
  std::ofstream(previous / "stale") << "prior day";
  const auto strayFile = productOracle / std::to_string(Epoch - 86400000);
  const auto strayLink = productOracle / std::to_string(Epoch - 2 * 86400000);
  std::ofstream(strayFile) << "keep";
  fs::create_directory_symlink(previous, strayLink);
  rollShadowOracleHour(cfg.journalRoot, cfg.outputRoot, Product, next,
                       next + 3600000);
  EXPECT_FALSE(fs::exists(previous));
  EXPECT_TRUE(fs::is_regular_file(strayFile));
  EXPECT_TRUE(fs::is_symlink(strayLink));
  EXPECT_TRUE(fs::exists(productOracle / std::to_string(next) / Product /
                         "roller.json"));
}
// The hourly checker crosses a UTC day boundary by itself: it rolls the new day's oracle, which
// removes the previous day's, and keeps comparing without a failure or a mismatch.
TEST_F(ShadowTest, CheckerThreadCrossesTheUtcDayAndDropsThePreviousDayOracle) {
  constexpr int64_t Day = 86400000, Hour = 3600000;
  writer->append(record(0, snapshot()));
  for (int64_t t = 30000; t <= Day + Hour + 90000; t += 30000)
    writer->append(record(t));
  writer->flush();
  cfg.compareInterval = 50ms;
  start();
  const auto checkpointPath = root / "shadow" / Product / "comparison.json";
  const auto comparedThrough = [&]() -> int64_t {
    try {
      return load(checkpointPath).at("comparedThroughMs").get<int64_t>();
    } catch (const std::exception &) {
      return 0; // not written yet
    }
  };
  const auto until = std::chrono::steady_clock::now() + 90s;
  while (comparedThrough() < Epoch + Day + Hour &&
         std::chrono::steady_clock::now() < until)
    std::this_thread::sleep_for(20ms);
  shadow.reset();
  ASSERT_GE(comparedThrough(), Epoch + Day + Hour)
      << "the checker did not compare the first hour of the next day";
  const auto productOracle = root / "shadow" / "shadow-oracle" / Product;
  EXPECT_FALSE(fs::exists(productOracle / std::to_string(Epoch)))
      << "the previous day's oracle outlived the rollover";
  EXPECT_TRUE(fs::exists(productOracle / std::to_string(Epoch + Day) / Product /
                         "roller.json"));
  const auto saved = load(checkpointPath);
  EXPECT_EQ(saved.at("nearMismatch").get<uint64_t>(), 0);
  EXPECT_EQ(saved.at("deepMismatch").get<uint64_t>(), 0);
  EXPECT_TRUE(has("sentinel_roller_shadow_comparison_failures_total{product="
                  "\"BTC-USD\"} 0"));
}
TEST_F(ShadowTest, RefusesAliasedProtectedRoot) {
  initial();
  fs::create_directories(root / "primary");
  fs::create_directory_symlink(root / "primary", root / "alias");
  cfg.outputRoot = (root / "alias").string();
  cfg.protectedRoots = {(root / "primary").string()};
  start();
  ASSERT_TRUE(eventually([&] {
    return !has(
        "sentinel_roller_shadow_setup_failures_total{product=\"BTC-USD\"} 0");
  }));
  EXPECT_TRUE(fs::is_empty(root / "primary"));
}
TEST_F(ShadowTest, MismatchMetricChecksOnlySameJournal) {
  initial(125);
  writer->close();
  roll({cfg.journalRoot, root / "batch", Product, Epoch, Epoch + 120000});
  fs::copy(root / "batch", root / "shadow", fs::copy_options::recursive);
  auto &mismatch =
      metrics->counter("sentinel_roller_shadow_mismatch_total", "test",
                       {{"product", Product}, {"layer", "near"}});
  const auto report = compareShadow(root / "shadow", root / "batch", Product,
                "near", Epoch, Epoch + 120000, mismatch);
  EXPECT_FALSE(report.contains("crossConnectionInformational"));
  EXPECT_EQ(mismatch.value(), 0);
  // An actual decoded-content difference also increments the strict gate.
  auto rows = recording::Hmc2Store::readRange(root / "shadow", Product, "near",
                                              60000, Epoch, Epoch + 120000);
  ASSERT_EQ(rows.size(), 2);
  ASSERT_FALSE(rows.back().entries.empty());
  ++rows.back().entries.front().twapCode;
  {
    recording::Hmc2Store divergent(root / "shadow");
    divergent.append(rows.back());
  }
  compareShadow(root / "shadow", root / "batch", Product,
                "near", Epoch, Epoch + 120000, mismatch);
  EXPECT_EQ(mismatch.value(), 1);
  // Missing shadow buckets count, even though legacy diff excluded them.
  fs::remove_all(root / "shadow" / Product / "near-60000");
  compareShadow(root / "shadow", root / "batch", Product,
                "near", Epoch, Epoch + 120000, mismatch);
  EXPECT_EQ(mismatch.value(), 3);
}
TEST(ShadowStorage, DeepParityIgnoresOneSidedHourRecords) {
  QTemporaryDir temp;
  ASSERT_TRUE(temp.isValid());
  const fs::path root = temp.path().toStdString();
  constexpr int64_t Hour = 3'600'000;
  recording::Hmc2Record minute;
  minute.header.symbol = Product;
  minute.header.layer = "deep";
  minute.observedMs = 60'000;
  {
    recording::Hmc2Store shadow(root / "shadow"), oracle(root / "oracle");
    for (int64_t t = Epoch; t < Epoch + Hour; t += 60'000) {
      minute.bucketStartMs = t;
      ASSERT_TRUE(shadow.append(minute));
      ASSERT_TRUE(oracle.append(minute));
    }
    auto hour = minute;
    hour.header.tfMs = Hour;
    hour.bucketStartMs = Epoch;
    hour.observedMs = Hour;
    ASSERT_TRUE(shadow.append(hour));
  }
  // Retained hours may exist on only one side of a minute-identical replay.
  ASSERT_EQ(diff(root / "shadow", root / "oracle", Product, "deep", Epoch,
                 Epoch + Hour, Hour, true).at("mismatching"), 1);
  metrics::MetricsRegistry registry;
  auto &mismatch = registry.counter("sentinel_roller_shadow_mismatch_total", "test",
                                   {{"product", Product}, {"layer", "deep"}});
  mismatch.inc(7); // Historical totals, including old hour mismatches, survive.
  const auto report = compareShadow(root / "shadow", root / "oracle", Product,
                                    "deep", Epoch, Epoch + Hour, mismatch);
  EXPECT_EQ(report.at("strictMismatching"), 0);
  EXPECT_EQ(report.at("strictMatching"), 60);
  EXPECT_FALSE(report.contains("strictHourMismatching"));
  EXPECT_EQ(mismatch.value(), 7);

  // Deep minute differences must still add to the existing total.
  minute.midClose = 1;
  {
    recording::Hmc2Store divergent(root / "shadow");
    ASSERT_TRUE(divergent.append(minute));
  }
  const auto changed = compareShadow(root / "shadow", root / "oracle", Product,
                                     "deep", Epoch, Epoch + Hour, mismatch);
  EXPECT_EQ(changed.at("strictMismatching"), 1);
  EXPECT_EQ(changed.at("strictMatching"), 59);
  EXPECT_EQ(mismatch.value(), 8);
}
TEST(ShadowStorage, ScopedWritersExcludeSameProductAndUnscopedOwners) {
  QTemporaryDir temp;
  fs::path root = temp.path().toStdString();
  recording::Hmc2Store btc(root, true, "BTC-USD");
  recording::Hmc2Store eth(root, true, "ETH-USD");
  EXPECT_THROW(recording::Hmc2Store(root, true, "BTC-USD"), std::runtime_error);
  EXPECT_THROW((void)recording::Hmc2Store(root), std::runtime_error);
  recording::Hmc2Record r;
  r.header.symbol = "ETH-USD";
  r.header.layer = "near";
  EXPECT_THROW(btc.append(r), std::runtime_error);
}
TEST_F(ShadowTest, HourlyWorkerChecksOnlyCompletedHours) {
  initial(3661);
  cfg.compareInterval = 50ms;
  start();
  ASSERT_TRUE(eventually([&] {
    return !has("sentinel_roller_shadow_last_comparison_timestamp_seconds{"
                "product=\"BTC-USD\"} 0");
  }));
  EXPECT_TRUE(has("sentinel_roller_shadow_mismatch_total{product=\"BTC-USD\","
                  "layer=\"near\"} 0"));
  EXPECT_TRUE(has("sentinel_roller_shadow_mismatch_total{product=\"BTC-USD\","
                  "layer=\"deep\"} 0"));
  EXPECT_TRUE(has("sentinel_roller_shadow_comparison_failures_total{product="
                  "\"BTC-USD\"} 0"));
}
TEST_F(ShadowTest, DISABLED_HandoffLatencyBenchmark) {
  // Timestamp at feed submission, before Session queue admission. Use the
  // production default 1 s block interval/fsync policy and real fan-out.
  writer.reset();
  capture::WriterConfig wc;
  wc.root = QString::fromStdString(cfg.journalRoot);
  wc.onJournal = [&](const capture::JournalEvent &e) { fanout->publish(0, e); };
  capture::Session session(wc, meta());
  ASSERT_TRUE(session.submit(record(0, snapshot())));
  for (int t = 1; t <= 63; ++t)
    ASSERT_TRUE(session.submit(record(t * 1000)));
  std::mutex samplesMutex;
  std::vector<double> received, committed;
  cfg.observeForTest = [&](const auto &r, bool apply) {
    const auto ms = r.record.time.systemNs / 1000000;
    if (ms < Epoch + 64000 || ms >= Epoch + 64200)
      return;
    const auto us =
        (capture::Stamp::now().steadyNs - r.record.time.steadyNs) / 1000.;
    std::lock_guard lock(samplesMutex);
    (apply ? committed : received).push_back(us);
  };
  start();
  ASSERT_TRUE(eventually([&] {
    return has("sentinel_roller_shadow_running{product=\"BTC-USD\"} 1");
  }));
  const auto begin = std::chrono::steady_clock::now();
  for (int i = 0; i < 200; ++i) {
    ASSERT_TRUE(session.submit(record(64000 + i)));
    std::this_thread::sleep_until(begin + (i + 1) * 10ms);
  }
  ASSERT_TRUE(eventually([&] {
    std::lock_guard lock(samplesMutex);
    return committed.size() == 200;
  }));
  shadow.reset();
  session.close();
  ASSERT_TRUE(session.error().empty());
  for (auto *v : {&received, &committed})
    std::sort(v->begin(), v->end());
  ASSERT_EQ(received.size(), 200);
  ASSERT_EQ(committed.size(), 200);
  std::cout << "SHADOW_HANDOFF samples=200 feed_to_receive_us p50="
            << received[99] << " p95=" << received[189]
            << " feed_to_durable_apply_us p50=" << committed[99]
            << " p95=" << committed[189] << '\n';
}
TEST(ShadowConfig, DefaultOffAndExplicitKeys) {
  EXPECT_FALSE(ServerConfig{}.rollerShadow.enabled);
  EXPECT_EQ(ServerConfig{}.rollerShadow.failureMinDuration, 120000ms);
  QTemporaryDir tmp;
  const auto p = fs::path(tmp.path().toStdString()) / "config.yaml";
  {
    std::ofstream out(p);
    out << "roller_shadow:\n  enabled: true\n  journal_dir: /tmp/raw\n  dir: "
           "/tmp/shadow\n  socket: /tmp/feed.sock\n  from: "
           "'2026-10-01T00:00:00Z'\n  fault_min_duration_ms: 45000\n";
  }
  ServerConfig c;
  ASSERT_TRUE(ConfigLoader::loadServerConfig(p.string(), &c));
  EXPECT_TRUE(c.rollerShadow.enabled);
  EXPECT_EQ(c.rollerShadow.outputRoot, "/tmp/shadow");
  EXPECT_EQ(c.rollerShadow.journalRoot, "/tmp/raw");
  EXPECT_EQ(c.rollerShadow.socketPath, "/tmp/feed.sock");
  EXPECT_EQ(c.rollerShadow.failureMinDuration, 45000ms);
}
// A10: option C. The forming minute reflects a fan-out record before (here:
// without) its durable marker; history never applies it.
TEST_F(ShadowTest, LeadPublishesProvisionalRecordBeforeItsDurableMarker) {
  serve();
  initial();
  start();
  ASSERT_TRUE(eventually([&] { return count() == 64 && forks() == 1; }));
  EXPECT_FALSE(livePublishedRow(100500));
  fanout->publish(0, {capture::JournalEventKind::Record, durable.runId,
                      durable.block + 1, 0, true,
                      liveFrame(record(64000, offer("100500", "7")))});
  ASSERT_TRUE(eventually([&] { return livePublishedRow(100500); }));
  EXPECT_EQ(count(), 64); // durable-only history
  shadow.reset();
  writer->close();
  parity(60000);
  expectOrderedLive();
  // The forming minute carries no committed claim; history's finals do.
  for (const auto &r : published())
    if (provisional(*r))
      EXPECT_EQ(r->committedThroughMs, 0);
}
// FM-121 (2026-10-20 incident): a self-invalidated history book only recovers
// with a fresh snapshot. The serving roller asks capture for one over its
// fan-out connection: the malformed update at 64 s breaks continuity.
void selfInvalidJournal(ShadowTest &t) {
  t.writer->append(record(64000, json({{"channel", "l2_data"},
      {"events", json::array({{{"type", "update"}, {"product_id", Product},
          {"updates", json::array({{{"side", "bid"}, {"price_level", "99999"},
                                    {"new_quantity", "-1"}}})}}})}}).dump()));
  for (int s = 65; s <= 72; ++s)
    t.writer->append(record(s * 1000));
  t.writer->flush();
}
double resnapshotRequests(ShadowTest &t) {
  return t.counter("sentinel_recorder_resnapshot_requests_total{product=\"" +
                   Product + "\"}");
}
double resnapshotWaiting(ShadowTest &t) {
  return t.counter("sentinel_recorder_resnapshot_waiting{product=\"" +
                   Product + "\"}");
}
capture::Record recordOn(int64_t ms, uint64_t connection,
                         std::string payload = "{\"channel\":\"heartbeats\"}",
                         capture::Kind kind = capture::Kind::Frame) {
  auto r = record(ms, std::move(payload));
  r.connection = connection;
  r.kind = kind;
  return r;
}
// Liveness evidence for the requester: one durable heartbeat at the live tip
// every 100 ms of wall time (one journal second each) until pred() holds or
// `limit` passes. Returns pred().
template <class F>
bool pumpUntil(ShadowTest &t, int64_t &ms, F pred,
               std::chrono::milliseconds limit = 8s, uint64_t connection = 1) {
  const auto until = std::chrono::steady_clock::now() + limit;
  auto next = std::chrono::steady_clock::now();
  while (std::chrono::steady_clock::now() < until) {
    if (pred())
      return true;
    if (std::chrono::steady_clock::now() >= next) {
      t.writer->append(recordOn(ms += 1000, connection));
      t.writer->flush();
      next += 100ms;
    }
    std::this_thread::sleep_for(5ms);
  }
  return pred();
}
// Keeps the tip live for `span` and reports whether `pred` ever held.
template <class F>
bool pumpFor(ShadowTest &t, int64_t &ms, std::chrono::milliseconds span, F pred,
             uint64_t connection = 1) {
  bool seen = false;
  pumpUntil(t, ms, [&] { seen = seen || pred(); return false; }, span,
            connection);
  return seen;
}
TEST_F(ShadowTest, ServingRollerRequestsResnapshotForSelfInvalidBook) {
  serve();
  cfg.resnapshotRetryMin = 100ms;
  cfg.resnapshotRetryMax = 200ms;
  cfg.resnapshotGrace = 400ms;
  cfg.resnapshotLiveWindow = 300ms;
  initial();
  start();
  ASSERT_TRUE(eventually([&] { return count() == 64; }));
  EXPECT_EQ(resnapshotRequests(*this), 0);
  EXPECT_EQ(resnapshotWaiting(*this), 0);
  selfInvalidJournal(*this);
  ASSERT_TRUE(eventually([&] { return count() == 73; }));
  int64_t ms = 72000;
  // Capture forwards one request per product per 20 s; the roller keeps
  // asking after each rate_limited reply on the same connection.
  ASSERT_TRUE(pumpUntil(*this, ms, [&] { return resnapshots.load() == 1; }));
  ASSERT_TRUE(pumpUntil(*this, ms, [&] { return resnapshotRequests(*this) >= 3; }));
  EXPECT_EQ(resnapshots.load(), 1);
  EXPECT_EQ(counter("sentinel_roller_shadow_setup_failures_total{product=\"" +
                    Product + "\"}"),
            0); // replies parsed; the socket was never recovered
  // The journaled snapshot ends the episode.
  writer->append(record(ms += 1000, snapshot()));
  writer->flush();
  // Fence: the requester saw the recorder accept the snapshot.
  ASSERT_TRUE(pumpUntil(*this, ms, [&] { return resnapshotWaiting(*this) == 0; }));
  const auto settled = resnapshotRequests(*this);
  EXPECT_FALSE(pumpFor(*this, ms, 1s, [&] { // live, five retry delays
    return resnapshotRequests(*this) != settled;
  }));
  EXPECT_EQ(resnapshots.load(), 1);
  shadow.reset();
  writer->close();
}
// A suspect continuous book satisfies the same requester by refilling in updates.
TEST_F(ShadowTest, OneSidedSuspectRefillStopsRequestsWithoutSnapshot) {
  serve();
  cfg.resnapshotRetryMin = 100ms;
  cfg.resnapshotRetryMax = 200ms;
  cfg.resnapshotGrace = 400ms;
  cfg.resnapshotLiveWindow = 300ms;
  initial();
  start();
  ASSERT_TRUE(eventually([&] { return count() == 64; }));
  auto clear = json::parse(snapshot());
  clear["events"][0]["type"] = "update";
  for (auto &level : clear["events"][0]["updates"])
    if (level["side"] == "bid") level["new_quantity"] = "0";
  writer->append(record(64000, clear.dump()));
  for (int s = 65; s <= 95; ++s) writer->append(record(s * 1000));
  writer->flush();
  int64_t ms = 95000;
  ASSERT_TRUE(pumpUntil(*this, ms, [&] { return resnapshotRequests(*this) >= 1; }));
  auto refill = json::parse(snapshot());
  refill["events"][0]["type"] = "update";
  writer->append(record(ms += 1000, refill.dump()));
  writer->flush();
  ASSERT_TRUE(pumpUntil(*this, ms, [&] { return resnapshotWaiting(*this) == 0; }));
  const auto settled = resnapshotRequests(*this);
  EXPECT_FALSE(pumpFor(*this, ms, 1s, [&] { return resnapshotRequests(*this) != settled; }));
  shadow.reset();
  writer->close();
}
// A restart replays the invalidation from the journal; no later snapshot
// exists, so the request goes out once replay hands over to the live tip.
TEST_F(ShadowTest, ServingReplayThatEndsSelfInvalidRequestsResnapshotAtTheTip) {
  serve();
  cfg.resnapshotGrace = 400ms;
  cfg.resnapshotLiveWindow = 300ms;
  initial();
  selfInvalidJournal(*this);
  start();
  int64_t ms = 72000;
  ASSERT_TRUE(pumpUntil(*this, ms, [&] { return resnapshots.load() == 1; }));
  // Coarse smoke check only (the fixture holds no socket during replay, so
  // this cannot prove the live-tip gate): the prefix was applied by then.
  EXPECT_GE(appliedAtFirstResnapshot.load(), 73u);
  EXPECT_EQ(resnapshotRequests(*this), 1); // next retry after 30 s
  shadow.reset();
  writer->close();
}
namespace {
// A raw-CRC flip in one block, its header re-checksummed (test_corrupt_blocks).
void corruptBlock(const fs::path &p, const capture::BlockIndex &block) {
  std::string b;
  {
    std::ifstream in(p, std::ios::binary);
    b.assign(std::istreambuf_iterator<char>(in), {});
  }
  b[block.offset + 40] ^= 1;
  const uint32_t crc = sentinel::crc32(reinterpret_cast<const uint8_t *>(b.data() + block.offset), 44);
  for (int i = 0; i < 4; ++i)
    b[block.offset + 44 + i] = static_cast<char>(crc >> (8 * i));
  std::ofstream out(p, std::ios::binary);
  out.write(b.data(), b.size());
}
void corruptOrdinal(const fs::path &p, uint64_t ordinal) {
  const auto scan = capture::scan(QString::fromStdString(p.string()));
  const auto it = std::find_if(scan.index.begin(), scan.index.end(),
                               [&](const auto &b) { return b.ordinal == ordinal; });
  ASSERT_NE(it, scan.index.end());
  corruptBlock(p, *it);
}
}
// Journal-local loss: a damaged block makes the reader report a gap, the feed
// drops continuity, and the healthy capture connection never resends a
// snapshot. After the grace the serving roller asks.
TEST_F(ShadowTest, ServingRollerRequestsResnapshotAfterJournalGapWithoutSnapshot) {
  serve();
  cfg.resnapshotGrace = 400ms;
  cfg.resnapshotLiveWindow = 300ms;
  writer->append(record(0, snapshot()));
  writer->flush();
  for (int t = 1; t <= 63; ++t) {
    writer->append(record(t * 1000, offer(std::to_string(100100 + t), "1")));
    writer->flush();
  }
  const fs::path sealed = writer->currentPath().toStdString();
  writer->sealSegment();
  for (int t = 64; t <= 70; ++t)
    writer->append(record(t * 1000));
  writer->flush();
  const auto scan = capture::scan(QString::fromStdString(sealed.string()));
  ASSERT_GT(scan.index.size(), 40u);
  corruptBlock(sealed, scan.index[30]);
  start();
  int64_t ms = 70000;
  ASSERT_TRUE(pumpUntil(*this, ms, [&] { return resnapshots.load() == 1; }));
  EXPECT_EQ(resnapshotRequests(*this), 1);
  EXPECT_EQ(resnapshotWaiting(*this), 1);
  shadow.reset();
  writer->close();
}
// r2 A: the damaged block held the next connection's TransportUp and its
// first snapshot; healthy updates of that connection follow. No transport-up
// event is ever seen, yet the product is live: the roller asks.
TEST_F(ShadowTest, ServingRollerRequestsResnapshotWhenTheNewConnectionsUpIsLost) {
  serve();
  cfg.resnapshotGrace = 400ms;
  cfg.resnapshotLiveWindow = 300ms;
  writer->append(record(0, snapshot()));
  writer->flush();
  for (int t = 1; t <= 20; ++t) {
    writer->append(record(t * 1000, offer(std::to_string(100100 + t), "1")));
    writer->flush();
  }
  writer->append(recordOn(21000, 1, "{}", capture::Kind::TransportDown));
  writer->flush();
  writer->append(recordOn(22000, 2, "{}", capture::Kind::TransportUp));
  writer->append(recordOn(22500, 2, snapshot()));
  writer->flush();
  const auto lost = durable.block;
  for (int t = 23; t <= 40; ++t) {
    writer->append(recordOn(t * 1000, 2, offer(std::to_string(100200 + t), "1")));
    writer->flush();
  }
  const fs::path sealed = writer->currentPath().toStdString();
  writer->sealSegment();
  corruptOrdinal(sealed, lost);
  start();
  int64_t ms = 40000;
  ASSERT_TRUE(pumpUntil(*this, ms, [&] { return resnapshots.load() == 1; }, 8s, 2));
  EXPECT_EQ(resnapshotRequests(*this), 1);
  shadow.reset();
  writer->close();
}
// r2 B1: a restart from an anchor whose book an ordinary disconnect
// invalidated (imported as a recorder wait); catch-up ends after the new
// connection's TransportUp but before its snapshot, which then arrives. The
// grace runs from the wait's start at the tip.
TEST_F(ShadowTest, ServingRestartAfterTransportUpWaitsForTheReconnectSnapshot) {
  serve();
  cfg.resnapshotGrace = 1500ms;
  cfg.resnapshotLiveWindow = 300ms;
  writer->append(record(0, snapshot()));
  for (int t = 1; t <= 850; ++t)
    writer->append(record(t * 1000));
  writer->append(recordOn(851000, 1, "{}", capture::Kind::TransportDown));
  writer->append(recordOn(905000, 2, "{}", capture::Kind::TransportUp));
  writer->flush();
  // Batch writes the 00:15 anchor; serving restores it, then replays the up.
  roll({cfg.journalRoot, cfg.outputRoot, Product, Epoch, Epoch + 86400000});
  start();
  ASSERT_TRUE(eventually([&] { return resnapshotWaiting(*this) == 1; }));
  EXPECT_LE(count(), 1u); // restored at or just before the TransportUp
  int64_t ms = 905000;
  // Live and waiting for 1 s (four polls): the grace, not the live window,
  // holds the request.
  EXPECT_FALSE(pumpFor(*this, ms, 1s, [&] { return resnapshots.load() != 0; }, 2));
  EXPECT_EQ(resnapshotRequests(*this), 0);
  writer->append(recordOn(ms += 1000, 2, snapshot()));
  writer->flush();
  ASSERT_TRUE(pumpUntil(*this, ms, [&] { return resnapshotWaiting(*this) == 0; }, 8s, 2));
  EXPECT_FALSE(pumpFor(*this, ms, 2s, [&] { return resnapshots.load() != 0; }, 2));
  EXPECT_EQ(resnapshotRequests(*this), 0);
  shadow.reset();
  writer->close();
}
// r2 B2: a retry falls due during a reconnect. The new connection's first
// records restart the grace; its snapshot arrives inside it.
TEST_F(ShadowTest, ServingRetryWaitsForTheGraceAfterAReconnect) {
  serve();
  cfg.resnapshotRetryMin = 300ms;
  cfg.resnapshotRetryMax = 300ms;
  cfg.resnapshotGrace = 1000ms;
  cfg.resnapshotLiveWindow = 400ms;
  initial();
  start();
  ASSERT_TRUE(eventually([&] { return count() == 64; }));
  selfInvalidJournal(*this);
  int64_t ms = 72000;
  ASSERT_TRUE(pumpUntil(*this, ms, [&] { return resnapshotRequests(*this) == 1; }));
  writer->append(recordOn(ms += 1000, 1, "{}", capture::Kind::TransportDown));
  writer->flush();
  std::this_thread::sleep_for(1s); // reconnecting: no records; retry now due
  EXPECT_EQ(resnapshotRequests(*this), 1);
  writer->append(recordOn(ms += 1000, 2, "{}", capture::Kind::TransportUp));
  writer->flush();
  EXPECT_FALSE(pumpFor(*this, ms, 600ms, [&] { return resnapshotRequests(*this) != 1; }, 2));
  writer->append(recordOn(ms += 1000, 2, snapshot()));
  writer->flush();
  ASSERT_TRUE(pumpUntil(*this, ms, [&] { return resnapshotWaiting(*this) == 0; }, 8s, 2));
  EXPECT_FALSE(pumpFor(*this, ms, 1500ms, [&] { return resnapshotRequests(*this) != 1; }, 2));
  EXPECT_EQ(resnapshots.load(), 1);
  shadow.reset();
  writer->close();
}
// r3: the new connection's TransportUp and records reach the roller
// provisionally (published, not yet durable) after a retry fell due. They are
// no activity evidence: the connection change is seen only with durability, so
// no command goes out before it, and the grace then starts from it.
TEST_F(ShadowTest, ServingRetryIgnoresProvisionalRecordsOfANewConnection) {
  serve();
  cfg.resnapshotRetryMin = 300ms;
  cfg.resnapshotRetryMax = 300ms;
  cfg.resnapshotGrace = 1000ms;
  cfg.resnapshotLiveWindow = 600ms; // below the grace, as in production
  initial();
  start();
  ASSERT_TRUE(eventually([&] { return count() == 64; }));
  selfInvalidJournal(*this);
  int64_t ms = 72000;
  ASSERT_TRUE(pumpUntil(*this, ms, [&] { return resnapshotRequests(*this) == 1; }));
  writer->append(recordOn(ms += 1000, 1, "{}", capture::Kind::TransportDown));
  writer->flush();
  std::this_thread::sleep_for(1200ms); // retry due; grace and window lapsed
  const auto applied = count();
  // Provisional only: append publishes to the fan-out, flush makes durable.
  // One steady stamp keeps the writer's 1 s block interval from closing it.
  const auto frozen = capture::Stamp::now().steadyNs;
  const auto provisional = [&](capture::Record r) {
    r.time.steadyNs = frozen;
    writer->append(r);
  };
  provisional(recordOn(ms += 1000, 2, "{}", capture::Kind::TransportUp));
  for (int i = 0; i < 12; ++i) { // 1.2 s: several polls
    provisional(recordOn(ms += 1000, 2));
    std::this_thread::sleep_for(100ms);
    EXPECT_EQ(resnapshotRequests(*this), 1) << "poll " << i;
  }
  EXPECT_EQ(count(), applied); // nothing became durable
  const auto durableAt = std::chrono::steady_clock::now();
  writer->flush();
  ASSERT_TRUE(pumpUntil(*this, ms, [&] { return resnapshotRequests(*this) == 2; }, 8s, 2));
  EXPECT_GE(std::chrono::steady_clock::now() - durableAt, 1000ms);
  shadow.reset();
  writer->close();
}
// r4: recent durable activity of the old connection, no durable TransportDown,
// and the new connection's TransportUp still provisional across the retry
// deadline. No command until it is durable; the grace then restarts from it.
TEST_F(ShadowTest, ServingRetryWaitsWhileANewConnectionIsProvisional) {
  serve();
  cfg.resnapshotRetryMin = 1500ms;
  cfg.resnapshotRetryMax = 1500ms;
  cfg.resnapshotGrace = 1000ms;
  cfg.resnapshotLiveWindow = 600ms;
  initial();
  start();
  ASSERT_TRUE(eventually([&] { return count() == 64; }));
  selfInvalidJournal(*this);
  int64_t ms = 72000;
  ASSERT_TRUE(pumpUntil(*this, ms, [&] { return resnapshotRequests(*this) == 1; }));
  // Old connection, durable: activity stays eligible ~600 ms past the pump.
  EXPECT_FALSE(pumpFor(*this, ms, 1200ms, [&] { return resnapshotRequests(*this) != 1; }));
  const auto frozen = capture::Stamp::now().steadyNs;
  const auto provisional = [&](capture::Record r) {
    r.time.steadyNs = frozen; // keeps the writer's block open (not durable)
    writer->append(r);
  };
  const auto applied = count();
  provisional(recordOn(ms += 1000, 2, "{}", capture::Kind::TransportUp));
  for (int i = 0; i < 15; ++i) { // 1.5 s: spans the retry deadline
    provisional(recordOn(ms += 1000, 2));
    std::this_thread::sleep_for(100ms);
    EXPECT_EQ(resnapshotRequests(*this), 1) << "poll " << i;
  }
  EXPECT_EQ(count(), applied); // nothing became durable
  const auto durableAt = std::chrono::steady_clock::now();
  writer->flush();
  ASSERT_TRUE(pumpUntil(*this, ms, [&] { return resnapshotRequests(*this) == 2; }, 8s, 2));
  EXPECT_GE(std::chrono::steady_clock::now() - durableAt, 1000ms);
  shadow.reset();
  writer->close();
}
// The live window must be shorter than the grace, and the grace positive:
// otherwise a connection change's own record is activity when its grace ends.
TEST_F(ShadowTest, ResnapshotTimingRuleIsValidated) {
  serve();
  for (const auto &[grace, window] :
       {std::pair{1000ms, 1000ms}, std::pair{1000ms, 2000ms},
        std::pair{0ms, 1ms}}) {
    cfg.resnapshotGrace = grace;
    cfg.resnapshotLiveWindow = window;
    start();
    EXPECT_TRUE(eventually([&] {
      return counter("sentinel_roller_shadow_setup_failures_total{product=\"" +
                     Product + "\"}") >= 1;
    })) << grace.count() << "/" << window.count();
    EXPECT_FALSE(shadow->running(Product));
    shadow.reset();
  }
}
// r2 C: leaving the live tip publishes "not waiting"; the wait itself remains.
TEST_F(ShadowTest, ResnapshotWaitingGaugeClearsWhenTheFanoutDisconnects) {
  serve();
  cfg.resnapshotGrace = 400ms;
  cfg.resnapshotLiveWindow = 300ms;
  initial();
  start();
  ASSERT_TRUE(eventually([&] { return count() == 64; }));
  selfInvalidJournal(*this);
  int64_t ms = 72000;
  ASSERT_TRUE(pumpUntil(*this, ms, [&] {
    return resnapshots.load() == 1 && resnapshotWaiting(*this) == 1;
  }));
  fanout.reset();
  EXPECT_TRUE(eventually([&] { return resnapshotWaiting(*this) == 0; }));
  shadow.reset();
  writer->close();
}
// No usable snapshot since the replay start (the first one has asks only), so
// no history recorder exists; updates keep flowing on the same connection.
TEST_F(ShadowTest, ServingRollerRequestsResnapshotWithoutAUsableFirstSnapshot) {
  serve();
  cfg.resnapshotGrace = 400ms;
  cfg.resnapshotLiveWindow = 300ms;
  writer->append(record(0, json({{"channel", "l2_data"},
      {"events", json::array({{{"type", "snapshot"}, {"product_id", Product},
          {"updates", json::array({{{"side", "offer"}, {"price_level", "100001"},
                                    {"new_quantity", "3"}}})}}})}}).dump()));
  for (int t = 1; t <= 20; ++t)
    writer->append(record(t * 1000, offer(std::to_string(100100 + t), "1")));
  writer->flush();
  start();
  int64_t ms = 20000;
  ASSERT_TRUE(pumpUntil(*this, ms, [&] { return resnapshots.load() == 1; }));
  EXPECT_EQ(resnapshotRequests(*this), 1);
  shadow.reset();
  writer->close();
}
// Shadow-only runs never write production columns and never ask capture. The
// same journal makes the serving roller ask (the tests above): this guards the
// serving gate, so it can fail only against code that asks.
TEST_F(ShadowTest, ShadowOnlyRollerNeverRequestsResnapshot) {
  cfg.resnapshotRetryMin = 100ms;
  cfg.resnapshotRetryMax = 200ms;
  cfg.resnapshotGrace = 400ms;
  cfg.resnapshotLiveWindow = 300ms;
  initial();
  selfInvalidJournal(*this);
  start();
  ASSERT_TRUE(eventually([&] { return count() == 73; }));
  int64_t ms = 72000;
  EXPECT_FALSE(pumpFor(*this, ms, 1500ms, [&] { return resnapshots.load() != 0; }));
  EXPECT_EQ(resnapshotRequests(*this), -1); // not registered
  shadow.reset();
  writer->close();
}
// A quiet product's forming minute still advances: wall-clock ticks every
// 250 ms, like the primary recorder's timer (live age, owner gate).
TEST_F(ShadowTest, LeadWallTicksAdvanceQuietFormingMinute) {
  serve();
  initial();
  start();
  ASSERT_TRUE(eventually([&] { return count() == 64 && forks() == 1; }));
  liveNow = Epoch + 75000; // no record after 63 s
  ASSERT_TRUE(eventually([&] {
    for (const auto &r : published())
      if (provisional(*r) && r->bucketStartMs == Epoch + 60000 &&
          r->observedMs >= 15000)
        return true;
    return false;
  }));
  EXPECT_EQ(count(), 64);
  shadow.reset();
  writer->close();
  parity(60000);
}
// The lead is an exact fork: without wall ticks its finished minutes are the
// committed history columns, byte for byte in content.
TEST_F(ShadowTest, LeadForkFinishesMinutesExactlyLikeHistory) {
  serve();
  initial();
  start();
  ASSERT_TRUE(eventually([&] { return count() == 64 && forks() == 1; }));
  for (int t = 64; t <= 185; ++t)
    writer->append(record(t * 1000, t % 5 ? "{\"channel\":\"heartbeats\"}"
                                          : offer(std::to_string(100100 + t),
                                                  std::to_string(t % 7))));
  writer->flush();
  ASSERT_TRUE(eventually([&] { return count() == 186; }));
  shadow.reset();
  writer->close();
  parity(180000);
  size_t compared = 0;
  const auto all = published();
  for (const auto &final : all) {
    if (provisional(*final) || final->bucketStartMs < Epoch + 60000)
      continue;
    // The lead's finished (held) copy: full observation, published before
    // commit.
    const recording::Hmc2Record *held = nullptr;
    for (const auto &r : all)
      if (provisional(*r) && r->header.layer == final->header.layer &&
          r->bucketStartMs == final->bucketStartMs && r->observedMs == 60000)
        held = r.get();
    ASSERT_NE(held, nullptr) << final->bucketStartMs;
    expectSameColumn(*held, *final);
    ++compared;
  }
  EXPECT_EQ(compared, 4u); // minutes 1 and 2, both layers
  expectOrderedLive();
}
// A11: retract. The withdrawn record reached the forming minute; recovery
// drops the lead, forks again from durable history and rebuilds that minute.
TEST_F(ShadowTest, RetractRebuildsLiveMinuteFromDurableState) {
  serve();
  initial();
  start();
  ASSERT_TRUE(eventually([&] { return count() == 64 && forks() == 1; }));
  fanout->publish(0, {capture::JournalEventKind::Record, durable.runId,
                      durable.block + 1, 0, true,
                      liveFrame(record(64000, offer("100500", "7")))});
  ASSERT_TRUE(eventually([&] { return livePublishedRow(100500); }));
  fanout->publish(0, {capture::JournalEventKind::Retract,
                      durable.runId,
                      durable.block,
                      durable.record,
                      true,
                      {}});
  ASSERT_TRUE(eventually([&] { return forks() == 2; }));
  EXPECT_EQ(count(), 64);
  const auto mark = published().size();
  for (int t = 64; t <= 125; ++t)
    writer->append(record(t * 1000));
  writer->flush();
  ASSERT_TRUE(eventually(
      [&] { return count() == 126 && liveBucket(Epoch + 120000, mark); }));
  shadow.reset();
  writer->close();
  // The forming minute 1 republished from durable state, never the withdrawn
  // level.
  EXPECT_TRUE(liveBucket(Epoch + 60000, mark));
  EXPECT_FALSE(livePublishedRow(100500, mark));
  expectOrderedLive();
  parity(120000);
  EXPECT_EQ(expectFinalsMatch(root / "batch"), 2u * 2u);
}
// A11, withdrawn suffix crossing a minute: the dropped lead's publications are
// withdrawn before the rebuilt lead publishes, and the rebuilt lead may then
// correct the earlier minute.
TEST_F(ShadowTest, RetractAcrossMinuteWithdrawsBeforeRebuilding) {
  serve();
  initial();
  start();
  ASSERT_TRUE(eventually([&] { return count() == 64 && forks() == 1; }));
  fanout->publish(0, {capture::JournalEventKind::Record, durable.runId,
                      durable.block + 1, 0, true,
                      liveFrame(record(64000, offer("100500", "7")))});
  fanout->publish(0, {capture::JournalEventKind::Record, durable.runId,
                      durable.block + 1, 1, true, liveFrame(record(121000))});
  ASSERT_TRUE(eventually([&] { return liveBucket(Epoch + 120000); }));
  fanout->publish(0, {capture::JournalEventKind::Retract,
                      durable.runId,
                      durable.block,
                      durable.record,
                      true,
                      {}});
  ASSERT_TRUE(eventually([&] { return forks() == 2; }));
  ASSERT_EQ(retractCount(), 1u);
  size_t mark = 0; // first publication after the withdrawal
  {
    std::lock_guard lock(liveMutex);
    mark = retracts.front();
  }
  for (int t = 64; t <= 185; ++t)
    writer->append(record(t * 1000));
  writer->flush();
  ASSERT_TRUE(eventually(
      [&] { return count() == 186 && liveBucket(Epoch + 180000, mark); }));
  shadow.reset();
  writer->close();
  EXPECT_TRUE(
      liveBucket(Epoch + 60000, mark)); // the earlier minute is corrected
  EXPECT_FALSE(livePublishedRow(100500, mark));
  expectOrderedLive();
  parity(180000);
  EXPECT_EQ(expectFinalsMatch(root / "batch"), 3u * 2u);
}
// A raw-tail client: every frame decoded into the client's own LiveEdge.
struct LiveClient {
  std::mutex mutex;
  heatmap::ChunkStore store;
  heatmap::LiveEdge edge{Product, "hmc2.near"};
  std::vector<std::shared_ptr<const heatmap::ChunkFrame>> frames;
};
using Client = LiveClient;
std::shared_ptr<recording::LiveService::RawSubscription>
subscribeClient(recording::LiveService &service,
                std::shared_ptr<LiveClient> client) {
  return service.subscribeRaw({Product, {"hmc2.near"}, 1, 0},
                              [client](const auto &, const std::string &,
                                       const recording::RawTailFrame &f) {
                                auto frame =
                                    std::make_shared<const heatmap::ChunkFrame>(
                                        heatmap::decodeChunk(*f.bytes));
                                std::lock_guard lock(client->mutex);
                                client->edge.accept(frame, client->store);
                                client->frames.push_back(std::move(frame));
                                return true;
                              });
}
// Withdrawn input in these tests: the recovery snapshot's ask 100500 and every
// column from minute 2 on (the durable book is unobserved there).
bool withdrawnColumn(const heatmap::SparseColumn &c) {
  if (c.bucketStartMs >= Epoch + 120000)
    return true;
  for (const auto &n : c.native)
    for (const auto &e : n.entries)
      if (e.isAsk() && (n.baseRow + int64_t(e.row())) * n.grid.rowTickUnits /
                               n.grid.priceScale ==
                           100500)
        return true;
  return false;
}
bool frameShows(const heatmap::ChunkFrame &f) {
  return std::any_of(f.columns.columns.begin(), f.columns.columns.end(),
                     withdrawnColumn);
}
bool edgeShows(LiveClient &c) {
  std::lock_guard lock(c.mutex);
  for (const auto &[bucket, column] : c.edge.snapshot()->minutes)
    if (withdrawnColumn(*column))
      return true;
  return false;
}
// Clean baseline frames may come first; after the first frame carrying the
// withdrawn data, a clearing frame follows and nothing withdrawn reappears.
void expectShownThenCleared(LiveClient &c) {
  std::lock_guard lock(c.mutex);
  const auto shown = std::find_if(c.frames.begin(), c.frames.end(),
                                  [](const auto &f) { return frameShows(*f); });
  ASSERT_NE(shown, c.frames.end());
  const auto cleared = std::find_if(
      shown, c.frames.end(), [](const auto &f) { return !frameShows(*f); });
  ASSERT_NE(cleared, c.frames.end());
  EXPECT_TRUE(std::none_of(cleared, c.frames.end(),
                           [](const auto &f) { return frameShows(*f); }));
}
// A withdrawn provisional recovery snapshot, across a
// minute boundary, on an invalid durable book that no replacement snapshot
// revalidates. Real LiveService raw subscribers decode every frame into the
// client's LiveEdge: the existing subscriber drops the withdrawn minutes, a
// subscriber that connects after the withdrawal never receives them.
TEST_F(ShadowTest, WithdrawnRecoverySnapshotLeavesLiveServiceSubscribers) {
  auto service = std::make_shared<recording::LiveService>();
  serveTo(service);
  const auto subscribe = [&](std::shared_ptr<Client> client) {
    return subscribeClient(*service, client);
  };
  auto existing = std::make_shared<Client>();
  auto existingSub = subscribe(existing);
  ASSERT_TRUE(existingSub);
  // Durable: valid book, invalid from 64 s, heartbeats into minute 2.
  writer->append(record(0, snapshot()));
  for (int t = 1; t <= 125; ++t)
    writer->append(record(t * 1000, t == 64 ? "not JSON"
                                            : "{\"channel\":\"heartbeats\"}"));
  writer->flush();
  start();
  ASSERT_TRUE(eventually([&] { return count() == 126 && forks() == 1; }));
  // Provisional recovery snapshot in minute 2, then a record in minute 3.
  auto recovery = json::parse(snapshot());
  recovery["events"][0]["updates"].push_back(
      {{"side", "offer"}, {"price_level", "100500"}, {"new_quantity", "7"}});
  fanout->publish(0, {capture::JournalEventKind::Record, durable.runId,
                      durable.block + 1, 0, true,
                      liveFrame(record(170000, recovery.dump()))});
  fanout->publish(0, {capture::JournalEventKind::Record, durable.runId,
                      durable.block + 1, 1, true, liveFrame(record(181000))});
  ASSERT_TRUE(eventually(
      [&] { return edgeShows(*existing); })); // option C: shown early
  fanout->publish(0, {capture::JournalEventKind::Retract,
                      durable.runId,
                      durable.block,
                      durable.record,
                      true,
                      {}});
  ASSERT_TRUE(eventually([&] { return forks() == 2; }));
  // No replacement snapshot: only durable heartbeats follow.
  for (int t = 126; t <= 200; ++t)
    writer->append(record(t * 1000));
  writer->flush();
  ASSERT_TRUE(eventually([&] { return count() == 201; }));
  auto late = std::make_shared<Client>();
  auto lateSub = subscribe(late);
  ASSERT_TRUE(lateSub);
  ASSERT_TRUE(eventually([&] {
    std::lock_guard lock(late->mutex);
    return !late->frames.empty();
  }));
  ASSERT_TRUE(eventually([&] { return !edgeShows(*existing); }));
  std::this_thread::sleep_for(500ms); // further worker turns change nothing
  shadow.reset();
  EXPECT_FALSE(edgeShows(*existing));
  EXPECT_FALSE(edgeShows(*late));
  expectShownThenCleared(*existing); // once withdrawn, never shown again
  {
    std::lock_guard lock(existing->mutex);
    // The committed minute 1 stays (final, durable observation only).
    EXPECT_TRUE(existing->edge.snapshot()->minutes.contains(Epoch + 60000));
  }
  {
    std::lock_guard lock(late->mutex);
    for (const auto &f : late->frames)
      EXPECT_FALSE(frameShows(*f));
  }
  writer->close();
  parity(180000);
}
// The deploy marker follows every product's history writer
// (leases and checkpoint policy), never just the "Roller started" line.
namespace logcapture {
std::mutex mutex;
std::vector<std::string> lines;
QtMessageHandler previous = nullptr;
void handler(QtMsgType type, const QMessageLogContext &context,
             const QString &message) {
  {
    std::lock_guard lock(mutex);
    lines.push_back(message.toStdString());
  }
  if (previous)
    previous(type, context, message);
}
bool seen(const std::string &text) {
  std::lock_guard lock(mutex);
  return std::any_of(lines.begin(), lines.end(), [&](const auto &l) {
    return l.find(text) != std::string::npos;
  });
}
} // namespace logcapture
TEST_F(ShadowTest, ServingReadinessWaitsForEveryProductWriter) {
  {
    std::lock_guard lock(logcapture::mutex);
    logcapture::lines.clear();
  }
  logcapture::previous = qInstallMessageHandler(logcapture::handler);
  struct Restore {
    ~Restore() { qInstallMessageHandler(logcapture::previous); }
  } restore;
  serve();
  initial(125); // a checkpoint follows the first commit at the next minute
  // Another writer holds the product lease (for example a repair roll).
  auto holder =
      std::make_unique<recording::Hmc2Store>(root / "shadow", true, Product);
  start();
  ASSERT_TRUE(eventually([&] {
    return !has(
        "sentinel_roller_shadow_setup_failures_total{product=\"BTC-USD\"} 0");
  }));
  EXPECT_TRUE(logcapture::seen("Roller started product=BTC-USD mode=live"));
  EXPECT_FALSE(logcapture::seen("Roller writer open product=BTC-USD"));
  EXPECT_FALSE(logcapture::seen("Roller serving ready"));
  holder.reset();
  ASSERT_TRUE(eventually(
      [&] { return logcapture::seen("Roller serving ready products=1"); }));
  EXPECT_TRUE(logcapture::seen("Roller writer open product=BTC-USD"));
  shadow.reset();
}
// Zero cached finals. After a restart history replays
// below its commit floor and republishes no final, so the live cache is empty.
// An existing subscriber receives a provisional minute that is then withdrawn
// (invalid durable book, no replacement snapshot): it must drop it. The lead
// first seeds the newest persisted minute, so the withdrawal frame can resend
// it.
TEST_F(ShadowTest, RestartWithdrawalWithZeroCachedFinalsReachesSubscriber) {
  writer->append(record(0, snapshot()));
  for (int t = 1; t <= 185; ++t)
    writer->append(record(t * 1000, t == 64 ? "not JSON"
                                            : "{\"channel\":\"heartbeats\"}"));
  writer->flush();
  serveTo(std::make_shared<recording::LiveService>());
  start();
  ASSERT_TRUE(eventually([&] {
    return fs::exists(root / "shadow" / Product / "roller.json") &&
           load(root / "shadow" / Product / "roller.json")
                   .value("committedThroughMs", int64_t{0}) >= Epoch + 120000;
  }));
  shadow.reset();
  // Restarted process: a new, empty live cache with an existing subscriber.
  auto service = std::make_shared<recording::LiveService>();
  serveTo(service);
  auto existing = std::make_shared<LiveClient>();
  auto sub = subscribeClient(*service, existing);
  ASSERT_TRUE(sub);
  start();
  ASSERT_TRUE(eventually([&] { return forks() == 1; }));
  auto recovery = json::parse(snapshot());
  recovery["events"][0]["updates"].push_back(
      {{"side", "offer"}, {"price_level", "100500"}, {"new_quantity", "7"}});
  fanout->publish(0, {capture::JournalEventKind::Record, durable.runId,
                      durable.block + 1, 0, true,
                      liveFrame(record(190000, recovery.dump()))});
  fanout->publish(0, {capture::JournalEventKind::Record, durable.runId,
                      durable.block + 1, 1, true, liveFrame(record(195000))});
  ASSERT_TRUE(eventually([&] { return edgeShows(*existing); }));
  fanout->publish(0, {capture::JournalEventKind::Retract,
                      durable.runId,
                      durable.block,
                      durable.record,
                      true,
                      {}});
  ASSERT_TRUE(eventually([&] { return forks() == 2; }));
  ASSERT_TRUE(eventually([&] { return !edgeShows(*existing); }));
  shadow.reset();
  expectShownThenCleared(*existing);
}
// On a root with no committed minute yet the lead does not
// publish (nothing could carry a withdrawal) until history commits one.
TEST_F(ShadowTest, LeadWaitsForACommittedMinuteOnANewRoot) {
  auto service = std::make_shared<recording::LiveService>();
  serveTo(service);
  auto client = std::make_shared<LiveClient>();
  auto sub = subscribeClient(*service, client);
  ASSERT_TRUE(sub);
  writer->append(record(0, snapshot()));
  for (int t = 1; t <= 30; ++t)
    writer->append(record(t * 1000));
  writer->flush();
  start();
  ASSERT_TRUE(eventually([&] { return count() == 31; }));
  std::this_thread::sleep_for(1500ms); // past the 1 s gate retry
  EXPECT_EQ(forks(), 0);
  {
    std::lock_guard lock(client->mutex);
    EXPECT_TRUE(client->frames.empty());
  }
  for (int t = 31; t <= 70; ++t)
    writer->append(record(t * 1000));
  writer->flush();
  ASSERT_TRUE(eventually([&] { return forks() == 1; }));
  ASSERT_TRUE(eventually([&] {
    std::lock_guard lock(client->mutex);
    return std::any_of(
        client->frames.begin(), client->frames.end(), [](const auto &f) {
          return std::any_of(
              f->columns.columns.begin(), f->columns.columns.end(),
              [](const auto &c) { return c.flags & recording::kProvisional; });
        });
  }));
  shadow.reset();
  std::lock_guard lock(client->mutex);
  // The first frame already carries a committed minute.
  const auto &first = client->frames.front()->columns.columns;
  EXPECT_TRUE(std::any_of(first.begin(), first.end(), [](const auto &c) {
    return !(c.flags & recording::kProvisional);
  }));
}
// Readiness is current durable health of every product at
// once. BTC opens, checkpoints, then its checkpoint fails; ETH opens only
// after that: no ready line until BTC recovers.
TEST_F(ShadowTest, ServingReadinessNeedsEveryProductHealthyAtOnce) {
  {
    std::lock_guard lock(logcapture::mutex);
    logcapture::lines.clear();
  }
  logcapture::previous = qInstallMessageHandler(logcapture::handler);
  struct Restore {
    ~Restore() { qInstallMessageHandler(logcapture::previous); }
  } restore;
  serve();
  fanout.reset();
  fanoutMetrics = std::make_unique<metrics::MetricsRegistry>();
  capture::FanoutConfig fc;
  fc.socketPath = QString::fromStdString(cfg.socketPath);
  fanout = std::make_unique<capture::CaptureFanout>(
      fc, std::vector<std::string>{Product, "ETH-USD"}, *fanoutMetrics,
      [](const auto &) {});
  initial(125);
  capture::WriterConfig wc;
  wc.root = QString::fromStdString(cfg.journalRoot);
  wc.symbol = "ETH-USD";
  wc.onJournal = [&](const capture::JournalEvent &e) { fanout->publish(1, e); };
  testsupport::SequencedWriter eth(wc, meta("ETH-USD"));
  eth.append(record(0, snapshot("ETH-USD")));
  for (int t = 1; t <= 125; ++t)
    eth.append(record(t * 1000));
  eth.flush();
  auto ethLease =
      std::make_unique<recording::Hmc2Store>(root / "shadow", true, "ETH-USD");
  shadow = std::make_unique<ShadowRoller>(
      cfg, std::vector<std::string>{Product, "ETH-USD"}, *metrics);
  ASSERT_TRUE(eventually([&] {
    return logcapture::seen("Roller writer healthy product=BTC-USD");
  }));
  // BTC's next durable checkpoint fails (persistence failure after open).
  const auto checkpoint = root / "shadow" / Product / "roller.json";
  const auto saved = [&] {
    std::ifstream in(checkpoint);
    return std::string(std::istreambuf_iterator<char>(in), {});
  }();
  ASSERT_TRUE(fs::remove(checkpoint));
  fs::create_directory(checkpoint);
  {
    std::ofstream(checkpoint / "blocker") << "blocked";
  }
  for (int t = 126; t <= 185; ++t)
    writer->append(record(t * 1000));
  writer->flush();
  ASSERT_TRUE(eventually([&] {
    return logcapture::seen("Roller serving not ready product=BTC-USD");
  }));
  ethLease.reset();
  ASSERT_TRUE(eventually([&] {
    return logcapture::seen("Roller writer healthy product=ETH-USD");
  }));
  std::this_thread::sleep_for(300ms);
  EXPECT_FALSE(logcapture::seen("Roller serving ready"));
  fs::remove_all(checkpoint);
  {
    std::ofstream(checkpoint) << saved;
  }
  ASSERT_TRUE(eventually(
      [&] { return logcapture::seen("Roller serving ready products=2"); }));
  shadow.reset();
  eth.close();
}
// A writer that opens but cannot persist its first
// checkpoint is not healthy (fresh root, read-only product directory).
TEST_F(ShadowTest, ServingReadinessNeedsADurableCheckpointAfterOpen) {
  {
    std::lock_guard lock(logcapture::mutex);
    logcapture::lines.clear();
  }
  logcapture::previous = qInstallMessageHandler(logcapture::handler);
  struct Restore {
    ~Restore() { qInstallMessageHandler(logcapture::previous); }
  } restore;
  serve();
  initial(125);
  const auto dir = root / "shadow" / Product;
  fs::create_directories(dir);
  fs::permissions(dir, fs::perms::owner_read | fs::perms::owner_exec);
  start();
  ASSERT_TRUE(eventually(
      [&] { return logcapture::seen("Roller writer open product=BTC-USD"); }));
  ASSERT_TRUE(eventually([&] {
    return !has(
        "sentinel_roller_shadow_setup_failures_total{product=\"BTC-USD\"} 0");
  }));
  EXPECT_FALSE(logcapture::seen("Roller writer healthy product=BTC-USD"));
  EXPECT_FALSE(logcapture::seen("Roller serving ready"));
  fs::permissions(dir, fs::perms::owner_all);
  ASSERT_TRUE(eventually(
      [&] { return logcapture::seen("Roller serving ready products=1"); }));
  shadow.reset();
}
// A11: socket disconnect (capture restart) with a provisional suffix applied
// live.
TEST_F(ShadowTest, DisconnectRebuildsLiveFromDurableState) {
  serve();
  initial();
  start();
  ASSERT_TRUE(eventually([&] { return count() == 64 && forks() == 1; }));
  fanout->publish(0, {capture::JournalEventKind::Record, durable.runId,
                      durable.block + 1, 0, true,
                      liveFrame(record(64000, offer("100500", "7")))});
  ASSERT_TRUE(eventually([&] { return livePublishedRow(100500); }));
  fanout.reset(); // EOF
  for (int t = 64; t <= 125; ++t)
    writer->append(record(t * 1000));
  writer->flush();
  startFanout();
  writer->append(record(126000));
  writer->flush();
  ASSERT_TRUE(eventually([&] { return count() == 127 && forks() == 2; }));
  const auto mark = published().size();
  for (int t = 127; t <= 185; ++t)
    writer->append(record(t * 1000));
  writer->flush();
  ASSERT_TRUE(eventually(
      [&] { return count() == 186 && liveBucket(Epoch + 180000, mark); }));
  shadow.reset();
  writer->close();
  EXPECT_FALSE(livePublishedRow(100500, mark));
  expectOrderedLive();
  parity(180000);
  EXPECT_EQ(expectFinalsMatch(root / "batch"), 3u * 2u);
}
// Restart 20 s into a minute: the straddled minute commits once,
// batch-identical.
TEST_F(ShadowTest, RestartMidMinuteCommitsStraddledMinuteOnce) {
  serve();
  initial(80);
  start();
  ASSERT_TRUE(eventually([&] { return count() == 81 && forks() == 1; }));
  shadow.reset();
  {
    std::lock_guard lock(mutex);
    applied.clear();
  }
  start();
  ASSERT_TRUE(eventually([&] { return count() == 80 && forks() == 1; }));
  for (int t = 81; t <= 185; ++t)
    writer->append(record(t * 1000));
  writer->flush();
  ASSERT_TRUE(eventually([&] { return count() == 185; }));
  shadow.reset();
  writer->close();
  parity(180000);
  expectOrderedLive();
  EXPECT_EQ(expectFinalsMatch(root / "batch"),
            3u * 2u); // minute 1 once, after the restart
}
// A1 and owner decision 2: a listed product without a journal is refused (no
// worker), but its existing history is served through its validated checkpoint
// cutoff: the hour before it seals with its true columns, nothing after it does.
TEST_F(ShadowTest, ListedProductWithoutJournalIsRefusedWithoutWorker) {
  fanout.reset();
  fanoutMetrics = std::make_unique<metrics::MetricsRegistry>();
  capture::FanoutConfig fc;
  fc.socketPath = QString::fromStdString(cfg.socketPath);
  fanout = std::make_unique<capture::CaptureFanout>(
      fc, std::vector<std::string>{Product, "ETH-USD"}, *fanoutMetrics,
      [](const auto &) {});
  initial();
  // ADA-USD: history and checkpoint from a journal that is gone now.
  const auto adaRaw = root / "ada-raw";
  {
    capture::WriterConfig ac;
    ac.root = QString::fromStdString(adaRaw.string());
    ac.symbol = "ADA-USD";
    testsupport::SequencedWriter ada(ac, meta("ADA-USD"));
    ada.append(record(0, snapshot("ADA-USD")));
    for (int t = 1; t <= 3720; ++t)
      ada.append(record(t * 1000));
    ada.close();
  }
  constexpr int64_t hour = 3'600'000;
  roll({adaRaw, cfg.outputRoot, "ADA-USD", Epoch, Epoch + 24 * hour});
  const auto adaCheckpoint = fs::path(cfg.outputRoot) / "ADA-USD" / "roller.json";
  const int64_t adaThrough = load(adaCheckpoint).at("committedThroughMs");
  ASSERT_GT(adaThrough, Epoch + hour);
  ASSERT_LT(adaThrough, Epoch + 2 * hour);
  const auto adaFiles = contents(cfg.outputRoot);
  capture::WriterConfig wc;
  wc.root = QString::fromStdString(cfg.journalRoot);
  wc.symbol = "ETH-USD";
  wc.onJournal = [&](const capture::JournalEvent &e) { fanout->publish(1, e); };
  testsupport::SequencedWriter eth(wc, meta("ETH-USD"));
  eth.append(record(0, snapshot("ETH-USD")));
  for (int t = 1; t <= 63; ++t)
    eth.append(record(t * 1000));
  eth.flush();
  shadow = std::make_unique<ShadowRoller>(
      cfg, std::vector<std::string>{Product, "ETH-USD", "ADA-USD"},
      *metrics);
  ASSERT_TRUE(eventually([&] {
    return has("sentinel_roller_shadow_running{product=\"BTC-USD\"} 1") &&
           has("sentinel_roller_shadow_running{product=\"ETH-USD\"} 1");
  }));
  std::this_thread::sleep_for(
      300ms); // a retrying worker would count many failures
  EXPECT_TRUE(has("sentinel_roller_shadow_running{product=\"ADA-USD\"} 0"));
  EXPECT_TRUE(has(
      "sentinel_roller_shadow_setup_failures_total{product=\"ADA-USD\"} 1"));
  EXPECT_TRUE(
      has("sentinel_roller_shadow_lag_seconds{product=\"ADA-USD\"} -1"));
  EXPECT_FALSE(shadow->running("ADA-USD"));
  EXPECT_TRUE(shadow->running("ETH-USD"));
  for (const auto *layer : {"near", "deep"})
    EXPECT_EQ(shadow->watermarks("ADA-USD", layer).minuteThroughMs, adaThrough)
        << layer;
  recording::ChunkService chunks(
      cfg.outputRoot, [&](const std::string &s, const std::string &l) {
        return shadow->watermarks(s, l);
      });
  const heatmap::ChunkKey first{"ADA-USD", "hmc2.deep", 60000, Epoch};
  const auto sealed = heatmap::decodeChunk(*chunks.serve(first, 0));
  ASSERT_EQ(sealed.kind, heatmap::ChunkKind::Chunk) << sealed.message;
  EXPECT_TRUE(sealed.state.sealed);
  recording::Hmc2Reader reader(cfg.outputRoot);
  const auto truth = recording::buildChunk(reader, first);
  EXPECT_EQ(heatmap::encodeChunk({heatmap::ChunkKind::Chunk, first,
                                  sealed.state, truth}),
            heatmap::encodeChunk({heatmap::ChunkKind::Chunk, first,
                                  sealed.state, sealed.columns}));
  EXPECT_FALSE(sealed.columns.columns.empty());
  const heatmap::ChunkKey second{"ADA-USD", "hmc2.deep", 60000, Epoch + hour};
  const auto open = heatmap::decodeChunk(*chunks.serve(second, 0));
  ASSERT_EQ(open.kind, heatmap::ChunkKind::Chunk) << open.message;
  EXPECT_FALSE(open.state.sealed);
  EXPECT_EQ(open.state.committedThroughMs, adaThrough);
  ASSERT_EQ(open.columns.scannedRanges.size(), 1u);
  EXPECT_LE(open.columns.scannedRanges[0].endMs, adaThrough);
  EXPECT_EQ(heatmap::bucketState(open.columns, adaThrough / 60000 * 60000),
            heatmap::BucketState::NotLoaded);
  for (const auto &[name, bytes] : adaFiles)
    if (name.starts_with("ADA-USD"))
      EXPECT_EQ(contents(cfg.outputRoot).at(name), bytes) << "refused: no writes";
  shadow.reset();
  eth.close();
}
// A checkpoint roll() would reject publishes no cutoff, even before the worker
// reaches roll(): the startup publication and the worker share loadCheckpoint.
TEST_F(ShadowTest, RejectedCheckpointPublishesNothing) {
  initial(); // the product is journalled: its worker starts and retries
  for (const auto &[field, value] :
       std::vector<std::pair<std::string, json>>{{"product", "ETH-USD"},
                                                 {"rollerVersion", 99}}) {
    SCOPED_TRACE(field);
    json cp = {{"rollerVersion", 1},
               {"product", Product},
               {"days", json::object()},
               {"committedThroughMs", Epoch + 600000}};
    cp[field] = value;
    fs::create_directories(fs::path(cfg.outputRoot) / Product);
    writeCheckpoint(fs::path(cfg.outputRoot) / Product / "roller.json", cp);
    start();
    ASSERT_TRUE(eventually([&] {
      return !has("sentinel_roller_shadow_setup_failures_total{product=\"" +
                  Product + "\"} 0");
    }));
    for (const auto *layer : {"near", "deep"})
      EXPECT_EQ(shadow->watermarks(Product, layer).minuteThroughMs, 0) << layer;
    shadow.reset();
  }
}
// A worker that fails before it reads its checkpoint still serves the
// validated durable prefix (published at startup).
TEST_F(ShadowTest, WorkerFailingBeforeItsPublicationServesTheValidatedPrefix) {
  initial(150);
  roll({cfg.journalRoot, cfg.outputRoot, Product, Epoch, Epoch + 86'400'000});
  const int64_t through =
      load(fs::path(cfg.outputRoot) / Product / "roller.json")
          .at("committedThroughMs");
  ASSERT_GT(through, Epoch);
  cfg.from = "2026-10-01T00:01:00Z"; // every worker attempt fails first
  start();
  ASSERT_TRUE(eventually([&] {
    return !has("sentinel_roller_shadow_setup_failures_total{product=\"" +
                Product + "\"} 0");
  }));
  EXPECT_FALSE(shadow->running(Product));
  for (const auto *layer : {"near", "deep"})
    EXPECT_EQ(shadow->watermarks(Product, layer).minuteThroughMs, through)
        << layer;
}
// Pins the real roller.json shape of a capture outage (2026-10-03, six live
// products): one day committed only to about 08:10, the next two days absent,
// later days complete. roller.json cannot tell that from days rolled out of
// order, so serving trusts the flat cutoff and the history after the outage
// seals normally. A contiguous-prefix rule would stop at 08:10 and leave months
// of sealed history open; do not reintroduce one without journal evidence.
TEST_F(ShadowTest, CheckpointAfterACaptureOutageServesItsFlatCutoff) {
  constexpr int64_t day = 86'400'000, hour = 3'600'000, minute = 60'000;
  const std::string product = "ADA-USD"; // not journalled: refused, no worker
  const int64_t outage = Epoch + 2 * day, after = outage + 3 * day;
  const int64_t flat = after + 2 * day;
  const auto entry = [](int64_t from, int64_t through) {
    return json{{"fromMs", from}, {"committedThroughMs", through}, {"configHash", "x"}};
  };
  const json cp = {{"rollerVersion", 1},
                   {"product", product},
                   {"committedThroughMs", flat},
                   {"days",
                    {{std::to_string(outage), entry(outage, outage + 8 * hour + 10 * minute)},
                     {std::to_string(after), entry(after, after + day)},
                     {std::to_string(after + day), entry(after + day, after + 2 * day)}}}};
  fs::create_directories(fs::path(cfg.outputRoot) / product);
  writeCheckpoint(fs::path(cfg.outputRoot) / product / "roller.json", cp);
  const int64_t sealedHour = after + 10 * hour;
  {
    recording::Hmc2Store store(cfg.outputRoot);
    for (int i = 0; i < 60; ++i) {
      recording::Hmc2Record r;
      r.header = {product, "deep", minute, 100., 100, {}, 1};
      r.bucketStartMs = sealedHour + i * minute;
      r.observedMs = minute;
      r.bidRowLo = r.askRowLo = 100;
      r.bidRowHi = r.askRowHi = 105;
      r.entries = {{101, false, recording::encodeSize(2.), 0, uint32_t(minute)},
                   {104, true, recording::encodeSize(3.), 0, uint32_t(minute)}};
      ASSERT_TRUE(store.append(r));
    }
  }
  metrics = std::make_unique<metrics::MetricsRegistry>();
  shadow = std::make_unique<ShadowRoller>(cfg, std::vector{product}, *metrics);
  EXPECT_FALSE(shadow->running(product));
  for (const auto *layer : {"near", "deep"})
    EXPECT_EQ(shadow->watermarks(product, layer).minuteThroughMs, flat) << layer;
  recording::ChunkService chunks(
      cfg.outputRoot, [&](const std::string &s, const std::string &l) {
        return shadow->watermarks(s, l);
      });
  const heatmap::ChunkKey key{product, "hmc2.deep", minute, sealedHour};
  const auto sealed = heatmap::decodeChunk(*chunks.serve(key, 0));
  ASSERT_EQ(sealed.kind, heatmap::ChunkKind::Chunk) << sealed.message;
  EXPECT_TRUE(sealed.state.sealed);
  EXPECT_EQ(sealed.columns.columns.size(), 60u);
  recording::Hmc2Reader reader(cfg.outputRoot);
  EXPECT_EQ(heatmap::encodeChunk({heatmap::ChunkKind::Chunk, key, sealed.state,
                                  recording::buildChunk(reader, key)}),
            heatmap::encodeChunk({heatmap::ChunkKind::Chunk, key, sealed.state,
                                  sealed.columns}));
}
// Day boundary, two products, live across midnight: both days checkpointed, no
// missing 23:59/00:00 column, history batch-identical, live forks once per day.
TEST_F(ShadowTest, MidnightRotationKeepsHistoryAndLiveForTwoProducts) {
  serve();
  fanout.reset();
  fanoutMetrics = std::make_unique<metrics::MetricsRegistry>();
  capture::FanoutConfig fc;
  fc.socketPath = QString::fromStdString(cfg.socketPath);
  fanout = std::make_unique<capture::CaptureFanout>(
      fc, std::vector<std::string>{Product, "ETH-USD"}, *fanoutMetrics,
      [](const auto &) {});
  writer.reset();
  capture::WriterConfig bc, ec;
  bc.root = ec.root = QString::fromStdString(cfg.journalRoot);
  ec.symbol = "ETH-USD";
  bc.fsyncBlocks = ec.fsyncBlocks = 1;
  bc.onJournal = [&](const capture::JournalEvent &e) { fanout->publish(0, e); };
  ec.onJournal = [&](const capture::JournalEvent &e) { fanout->publish(1, e); };
  testsupport::SequencedWriter btc(bc, meta()), eth(ec, meta("ETH-USD"));
  const int64_t Day = 86400000, from = Day - 120000;
  // Day-2 anchor replay re-applies 23:58..: served watermarks must not regress.
  std::atomic<int64_t> newest{0}, servedDuringReplay{INT64_MAX};
  std::atomic<int> replayed{0};
  std::atomic<ShadowRoller *> roller{nullptr};
  cfg.observeForTest = [&](const JournalRecord &r, bool didApply) {
    if (!didApply || r.pos.product != Product)
      return;
    const auto t = r.record.time.systemNs / 1000000;
    if (t < newest.load() && roller.load()) {
      ++replayed;
      servedDuringReplay =
          std::min(servedDuringReplay.load(),
                   roller.load()->watermarks(Product, "near").minuteThroughMs);
    }
    newest = std::max(newest.load(), t);
    std::lock_guard lock(mutex);
    applied.push_back(r.pos);
  };
  const auto append = [&](int64_t t0, int64_t t1) {
    for (auto t = t0; t <= t1; t += 1000) {
      btc.append(
          record(t, t == from ? snapshot() : "{\"channel\":\"heartbeats\"}"));
      eth.append(record(t, t == from ? snapshot("ETH-USD")
                                     : "{\"channel\":\"heartbeats\"}"));
    }
    btc.flush();
    eth.flush();
  };
  append(from, Day - 30000);
  shadow = std::make_unique<ShadowRoller>(
      cfg, std::vector<std::string>{Product, "ETH-USD"}, *metrics);
  roller = shadow.get();
  ASSERT_TRUE(
      eventually([&] { return forks() == 1 && forks("ETH-USD") == 1; }));
  append(Day - 29000, Day + 179000); // live across midnight
  ASSERT_TRUE(eventually([&] {
    for (const auto &p : {Product, std::string("ETH-USD")})
      for (const auto *layer : {"near", "deep"})
        if (shadow->watermarks(p, layer).minuteThroughMs < Epoch + Day + 120000)
          return false;
    return forks() == 2 && forks("ETH-USD") == 2 &&
           liveBucket(Epoch + Day + 120000);
  }));
  EXPECT_GT(replayed.load(), 0);
  EXPECT_GE(servedDuringReplay.load(), Epoch + Day);
  roller = nullptr;
  shadow.reset();
  btc.close();
  eth.close();
  for (const auto &p : {Product, std::string("ETH-USD")}) {
    roll({cfg.journalRoot, root / "batch", p, Epoch, Epoch + Day + 120000});
    const auto days = load(root / "shadow" / p / "roller.json").at("days");
    EXPECT_TRUE(days.contains(std::to_string(Epoch)));
    EXPECT_TRUE(days.contains(std::to_string(Epoch + Day)));
    for (const auto *layer : {"near", "deep"})
      EXPECT_EQ(recording::Hmc2Store::readRange(root / "shadow", p, layer,
                                                60000, Epoch + Day - 60000,
                                                Epoch + Day + 60000)
                    .size(),
                2u)
          << p << " " << layer;
  }
  EXPECT_EQ(contents(cfg.outputRoot), contents(root / "batch"));
  expectOrderedLive();
  EXPECT_EQ(expectFinalsMatch(root / "batch"), 2u * 2u * 4u); // 23:58..00:01
}
TEST_F(ShadowTest, LowPriceProductLiveAndHistoryRowsBelowHalfACent) {
  serve();
  fanout.reset();
  writer.reset();
  fanoutMetrics = std::make_unique<metrics::MetricsRegistry>();
  capture::FanoutConfig fc;
  fc.socketPath = QString::fromStdString(cfg.socketPath);
  fanout = std::make_unique<capture::CaptureFanout>(
      fc, std::vector<std::string>{"PEPE-USD"}, *fanoutMetrics,
      [](const auto &) {});
  capture::WriterConfig wc;
  wc.root = QString::fromStdString(cfg.journalRoot);
  wc.symbol = "PEPE-USD";
  wc.fsyncBlocks = 1;
  wc.onJournal = [&](const capture::JournalEvent &e) { fanout->publish(0, e); };
  testsupport::SequencedWriter pepe(wc, pepeMeta());
  pepe.append(record(0, pepeSnapshot()));
  for (int t = 1; t <= 63; ++t)
    pepe.append(record(t * 1000));
  pepe.flush();
  shadow = std::make_unique<ShadowRoller>(
      cfg, std::vector<std::string>{"PEPE-USD"}, *metrics);
  ASSERT_TRUE(eventually([&] { return forks("PEPE-USD") == 1; }));
  for (int t = 64; t <= 125; ++t)
    pepe.append(record(t * 1000));
  pepe.flush();
  ASSERT_TRUE(eventually([&] {
    return liveBucket(Epoch + 120000) &&
           shadow->watermarks("PEPE-USD", "deep").minuteThroughMs >=
               Epoch + 120000 &&
           shadow->watermarks("PEPE-USD", "near").minuteThroughMs >=
               Epoch + 120000;
  }));
  shadow.reset();
  pepe.close();
  const auto price = [](const recording::Hmc2Record &r,
                        const recording::Hmc2Entry &e) {
    return double(e.row) * double(r.header.rowTickUnits) / r.header.priceScale;
  };
  bool liveLow = false, historyLow = false;
  for (const auto &r : published())
    for (const auto &e : r->entries)
      liveLow = liveLow || (provisional(*r) && e.peakCode &&
                            price(*r, e) < 0.005 && price(*r, e) > 0);
  for (const auto &r : recording::Hmc2Store::readRange(
           root / "shadow", "PEPE-USD", "near", 60000, Epoch, Epoch + 120000))
    for (const auto &e : r.entries)
      historyLow = historyLow || (price(r, e) < 0.005 && price(r, e) > 0);
  EXPECT_TRUE(liveLow);
  EXPECT_TRUE(historyLow);
  roll({cfg.journalRoot, root / "batch", "PEPE-USD", Epoch, Epoch + 120000});
  EXPECT_EQ(contents(cfg.outputRoot), contents(root / "batch"));
  expectOrderedLive();
}
// A2-A5: recording.source: roller in the server ownership graph. No primary
// recorder; the model serves the roller root (output root == served root),
// live from the roller for a non-default product, watermarks from the roller.
TEST_F(ShadowTest, ServingRollerReplacesPrimaryRecorderForNonDefaultProduct) {
  fanout.reset();
  writer.reset();
  fanoutMetrics = std::make_unique<metrics::MetricsRegistry>();
  capture::FanoutConfig fc;
  fc.socketPath = QString::fromStdString(cfg.socketPath);
  fanout = std::make_unique<capture::CaptureFanout>(
      fc, std::vector<std::string>{"PEPE-USD"}, *fanoutMetrics,
      [](const auto &) {});
  capture::WriterConfig wc;
  wc.root = QString::fromStdString(cfg.journalRoot);
  wc.symbol = "PEPE-USD";
  wc.fsyncBlocks = 1;
  wc.onJournal = [&](const capture::JournalEvent &e) { fanout->publish(0, e); };
  testsupport::SequencedWriter pepe(wc, pepeMeta());
  pepe.append(record(0, pepeSnapshot()));
  for (int t = 1; t <= 63; ++t)
    pepe.append(record(t * 1000));
  pepe.flush();
  struct Cwd {
    QString old = QDir::currentPath();
    ~Cwd() { QDir::setCurrent(old); }
  } cwd;
  ASSERT_TRUE(QDir::setCurrent(temp.path()));
  ServerConfig config;
  config.defaultSymbols = {Product};
  config.recording.enabled = true;
  config.recording.source = "roller";
  config.recording.dir = (root / "primary").string();
  config.recording.fallbackDir.clear();
  config.rollerShadow = cfg;
  config.rollerShadow.products = {"PEPE-USD"};
  config.rollerShadow.liveNowForTest = [this] { return liveNow.load(); };
  SentinelServerApp app(config);
  ShadowServerTestAccess::prepare(app, root);
  auto &model = ShadowServerTestAccess::model(app);
  ASSERT_TRUE(model.recordingDir());
  EXPECT_EQ(*model.recordingDir(),
            fs::path(cfg.outputRoot)); // served == roller output
  ASSERT_NE(model.recordingLive(), nullptr);
  EXPECT_FALSE(model.recordingAvailable()); // until the roller attaches
  std::mutex framesMutex;
  std::vector<heatmap::ChunkFrame> frames;
  auto raw = model.recordingLive()->subscribeRaw(
      {"PEPE-USD", {"hmc2.near"}, 1, 0},
      [&](const auto &, const std::string &, const recording::RawTailFrame &f) {
        if (f.bytes) {
          std::lock_guard lock(framesMutex);
          frames.push_back(heatmap::decodeChunk(*f.bytes));
        }
        return true;
      });
  ASSERT_TRUE(raw);
  ShadowServerTestAccess::start(app);
  EXPECT_TRUE(model.recordingAvailable()); // A4: no primary recorder
  const auto text = [&] { return ShadowServerTestAccess::metrics(app); };
  // A5: no self-alias refusal of the served root.
  ASSERT_TRUE(eventually([&] {
    return text().find(
               "sentinel_roller_shadow_running{product=\"PEPE-USD\"} 1\n") !=
           std::string::npos;
  }));
  EXPECT_NE(text().find("sentinel_roller_shadow_setup_failures_total{product="
                        "\"PEPE-USD\"} 0\n"),
            std::string::npos);
  EXPECT_NE(text().find("sentinel_recorder_running 1\n"), std::string::npos);
  // Stall monitoring follows the roller's own worker state, not the engine
  // feed.
  ShadowServerTestAccess::checkProgress(app, Epoch + 63000);
  EXPECT_NE(text().find("sentinel_recorder_column_overdue_seconds{product="
                        "\"PEPE-USD\",layer=\"near\"}"),
            std::string::npos);
  // Throughput is exported in serving roller mode, including non-default
  // products. Registration can precede the first durable minute append.
  EXPECT_NE(text().find("# TYPE sentinel_recorder_columns_written_total counter\n"),
            std::string::npos);
  // A3: watermarks and availability from the roller's hmc2 root.
  ASSERT_TRUE(eventually([&] {
    return model.recordingWatermarks("PEPE-USD", "near").minuteThroughMs >=
               Epoch + 60000 &&
           model.recordingWatermarks("PEPE-USD", "deep").minuteThroughMs >=
               Epoch + 60000;
  }));
  EXPECT_NE(text().find("\nsentinel_recorder_columns_written_total 2\n"),
            std::string::npos);
  recording::ChunkService chunks(
      *model.recordingDir(),
      [&model](const std::string &s, const std::string &l) {
        return model.recordingWatermarks(s, l);
      });
  const auto sources = chunks.availability("PEPE-USD");
  ASSERT_FALSE(sources.empty());
  bool minuteLevel = false;
  for (const auto &level : sources.front().levels)
    if (level.levelMs == 60000) {
      minuteLevel = true;
      EXPECT_GE(level.committedThroughMs, Epoch + 60000);
      EXPECT_TRUE(level.latestMs.has_value());
    }
  EXPECT_TRUE(minuteLevel);
  // A2: a LiveService subscriber receives the roller's forming minute, with
  // native rows far below $0.005.
  for (int t = 64; t <= 70; ++t)
    pepe.append(record(t * 1000));
  pepe.flush();
  ASSERT_TRUE(eventually([&] {
    std::lock_guard lock(framesMutex);
    for (const auto &f : frames)
      for (const auto &c : f.columns.columns)
        if (c.bucketStartMs == Epoch + 60000 &&
            (c.flags & recording::kProvisional))
          for (const auto &n : c.native)
            for (const auto &e : n.entries) {
              const auto price = double(n.baseRow + e.row()) *
                                 n.grid.rowTickUnits / n.grid.priceScale;
              if (price > 0 && price < 0.005)
                return true;
            }
    return false;
  }));
  EXPECT_FALSE(fs::exists(root / "primary" / "PEPE-USD"));
  EXPECT_FALSE(fs::exists(root / "primary" / Product));
}
TEST(ShadowConfig, ProductsAndRecordingSourceKeys) {
  QTemporaryDir tmp;
  const auto p = fs::path(tmp.path().toStdString()) / "config.yaml";
  {
    std::ofstream out(p);
    out << "default_symbols: [BTC-USD]\nrecording:\n  source: "
           "roller\nroller_shadow:\n"
           "  products: [btc-usd, PEPE-USD, PEPE-USD]\n";
  }
  ServerConfig c;
  EXPECT_TRUE(c.recording.source.empty());
  EXPECT_EQ(rollerProducts(c), std::vector<std::string>{"BTC-USD"});
  ASSERT_TRUE(ConfigLoader::loadServerConfig(p.string(), &c));
  EXPECT_EQ(c.recording.source, "roller");
  EXPECT_EQ(c.rollerShadow.products,
            (std::vector<std::string>{"BTC-USD", "PEPE-USD"}));
  EXPECT_EQ(rollerProducts(c),
            (std::vector<std::string>{"BTC-USD", "PEPE-USD"}));
}
// A8: --require-recording checks the root the configured source serves.
TEST(ShadowConfig, RequireRecordingChecksTheServedRoot) {
  QTemporaryDir tmp;
  const fs::path root = tmp.path().toStdString();
  fs::create_directories(root / "hmc2");
  fs::create_directories(root / "primary");
  ServerConfig c;
  c.recording.enabled = true;
  c.recording.source = "roller";
  c.recording.dir = (root / "absent-primary").string();
  c.recording.fallbackDir = (root / "primary").string();
  c.rollerShadow.enabled = true;
  c.rollerShadow.outputRoot = (root / "hmc2").string();
  auto copy = c;
  EXPECT_EQ(SentinelServerApp::requiredRecordingProblem(copy), "");
  EXPECT_TRUE(copy.recording.fallbackDir.empty()); // never the system disk
  copy = c;
  copy.rollerShadow.outputRoot = (root / "absent-hmc2").string();
  EXPECT_NE(SentinelServerApp::requiredRecordingProblem(copy), "");
  copy = c;
  copy.rollerShadow.enabled = false;
  EXPECT_NE(SentinelServerApp::requiredRecordingProblem(copy), "");
  copy = c;
  copy.recording.source = "primary";
  EXPECT_NE(SentinelServerApp::requiredRecordingProblem(copy), "");
  copy.recording.dir = (root / "primary").string();
  EXPECT_NE(SentinelServerApp::requiredRecordingProblem(copy), "");
  copy.recording.source = "rolling";
  EXPECT_NE(SentinelServerApp::requiredRecordingProblem(copy), "");
}

// ---------------------------------------------------------------------------
// recording.live_feed: journal. The roller workers feed the
// server's live model (ModelSink) from the journal and fan-out.
// ---------------------------------------------------------------------------
std::string trades(const std::string &side, const std::string &id,
                   const std::string &product = Product,
                   const std::string &price = "100000") {
  return json({{"channel", "market_trades"},
               {"events",
                json::array({{{"type", "update"},
                              {"trades", json::array({{{"trade_id", id},
                                                       {"product_id", product},
                                                       {"price", price},
                                                       {"size", "0.5"},
                                                       {"side", side},
                                                       {"time",
                                                        "2026-10-01T00:01:"
                                                        "05Z"}}})}}})}})
      .dump();
}
capture::Record lifecycle(int64_t ms, capture::Kind kind) {
  return {kind,
          {Epoch * 1000000 + ms * 1000000, capture::Stamp::now().steadyNs},
          1,
          "{}"};
}
std::string heartbeat() { return "{\"channel\":\"heartbeats\"}"; }
// A1: the first tip hands over one synthesized snapshot equal to a batch
// replay of the durable journal (anchor plus durable updates), then every
// provisional record's updates on arrival, before its durable marker.
TEST_F(ShadowTest, JournalTapSeedsOneSnapshotEqualToBatchThenProvisionalUpdates) {
  tapModel();
  writer->append(record(0, snapshot()));
  for (int t = 1; t <= 63; ++t)
    writer->append(record(t * 1000, t == 10   ? offer("100002", "4")
                                    : t == 20 ? offer("100001", "0")
                                              : heartbeat()));
  writer->flush();
  start();
  ASSERT_TRUE(eventually([&] { return modelCount("snapshot") == 1; }));
  const auto seed = modelLog("snapshot").front();
  EXPECT_EQ(seed.applied, 64u); // after catch-up, at the durable tip
  const auto batch = batchBook();
  EXPECT_EQ(eventBook(seed), batch);
  EXPECT_TRUE(batch.second.contains(100002));
  EXPECT_FALSE(batch.second.contains(100001));
  EXPECT_EQ(modelCount("metadata"), 1u);
  ASSERT_EQ(modelCount("connection"), 1u);
  EXPECT_TRUE(modelLog("connection").front().connected);
  // Provisional (published, not yet durable): handed over on arrival.
  writer->append(record(64000, offer("100500", "7")));
  writer->append(record(65000, offer("100500", "0")));
  ASSERT_TRUE(eventually([&] {
    return updateAt(100500, 0) != std::string::npos;
  }));
  EXPECT_EQ(count(), 64u); // neither is durable yet
  EXPECT_LT(updateAt(100500, 7), updateAt(100500, 0)); // arrival order
  for (const auto &e : modelLog("updates"))
    EXPECT_EQ(e.applied, 64u);
  writer->flush();
  ASSERT_TRUE(eventually([&] { return count() == 66; }));
  std::this_thread::sleep_for(100ms);
  // The durable marker adds nothing: one seed, two updates, no invalidation.
  EXPECT_EQ(modelCount("snapshot"), 1u);
  EXPECT_EQ(modelCount("updates"), 2u);
  EXPECT_EQ(modelCount("invalidate"), 0u);
  EXPECT_EQ(resnapshots.load(), 0);
  shadow.reset();
  writer->close();
}
// Every record of the product on disk, through a fresh catalog.
size_t journalRecords(const ShadowTest &t) {
  JournalReader reader(t.cfg.journalRoot, Product);
  JournalRecord r;
  size_t n = 0;
  while (reader.next(r))
    ++n;
  return n;
}
// A capture restart with unchanged product metadata: the catalog shares one
// metadata object across both runs, yet the live source must know the later run
// (the model's metadata, and every durable socket record's metadata by run).
TEST_F(ShadowTest, LaterRunWithIdenticalMetadataServesMetadataAndAppliesLiveRecords) {
  tapModel();
  initial();
  writer->close();
  startWriter(); // run B, same metadata
  writer->append(record(64000, snapshot()));
  for (int t = 65; t <= 70; ++t)
    writer->append(record(t * 1000));
  writer->flush();
  const auto onDisk = journalRecords(*this);
  start(); // cold start: the applied cursor is in run B
  ASSERT_TRUE(eventually([&] { return count() == onDisk; }));
  EXPECT_TRUE(eventually([&] { return modelCount("metadata") == 1; }));
  for (const auto &e : modelLog("metadata"))
    EXPECT_EQ(e.metadata, meta()["product_metadata"]);
  ASSERT_TRUE(eventually([&] { return modelCount("connection") >= 1; }));
  // At the socket tip: run B records become durable over several watermarks.
  int t = 71;
  for (int watermark = 0; watermark < 4; ++watermark) {
    for (int i = 0; i < 5; ++i, ++t)
      writer->append(record(t * 1000));
    writer->flush();
    const auto expected = journalRecords(*this);
    ASSERT_TRUE(eventually([&] { return count() == expected; })) << watermark;
  }
  EXPECT_TRUE(has("sentinel_roller_shadow_setup_failures_total{product=\"BTC-USD\"} 0"));
  EXPECT_EQ(modelCount("metadata"), 1u);
  EXPECT_EQ(modelCount("invalidate"), 0u);
  shadow.reset();
  writer->close();
}
// Metadata that changes inside a run: the run's last file wins, as the live
// source always read it.
TEST_F(ShadowTest, MetadataChangedInsideARunServesItsLastFile) {
  tapModel();
  writer.reset();
  auto tagged = meta();
  tagged["product_metadata"]["tag"] = "aaaa";
  startWriter(tagged);
  writer->append(record(0, snapshot()));
  writer->append(record(1000));
  writer->append(record(3600000, snapshot())); // hour rotation: segment 1
  writer->append(record(3601000));
  writer->flush();
  // Segment 0 says "bbbb" (same length, header CRC re-signed); segment 1 "aaaa".
  const auto first = JournalReader(cfg.journalRoot, Product).files().front().path;
  std::string bytes;
  {
    std::ifstream in(first, std::ios::binary);
    bytes.assign(std::istreambuf_iterator<char>(in), {});
  }
  const auto length = uint32_t(uint8_t(bytes[8])) | uint32_t(uint8_t(bytes[9])) << 8 |
                      uint32_t(uint8_t(bytes[10])) << 16 | uint32_t(uint8_t(bytes[11])) << 24;
  auto header = bytes.substr(16, length);
  const auto at = header.find("\"aaaa\"");
  ASSERT_NE(at, std::string::npos);
  header.replace(at, 6, "\"bbbb\"");
  const auto crc = sentinel::crc32(header.data(), header.size());
  for (int i = 0; i < 4; ++i)
    bytes[12 + i] = char(crc >> (8 * i));
  bytes.replace(16, length, header);
  {
    std::ofstream out(first, std::ios::binary | std::ios::trunc);
    out << bytes;
  }
  ASSERT_EQ(JournalReader(cfg.journalRoot, Product).files().front().metadata->at("tag"), "bbbb");
  start();
  ASSERT_TRUE(eventually([&] { return count() == 4; }));
  ASSERT_TRUE(eventually([&] { return modelCount("metadata") >= 1; }));
  EXPECT_EQ(modelLog("metadata").back().metadata.at("tag"), "aaaa");
  writer->append(record(3602000));
  writer->flush();
  ASSERT_TRUE(eventually([&] { return count() == 5; }));
  EXPECT_TRUE(has("sentinel_roller_shadow_setup_failures_total{product=\"BTC-USD\"} 0"));
  shadow.reset();
  writer->close();
}
// A2 shared check: the provisional level reached the model, then recovery
// invalidated the book and re-seeded it from durable state only.
void expectReseededFromDurable(ShadowTest &t, size_t updateIndex) {
  const auto log = t.modelLog();
  size_t invalid = std::string::npos, reseed = std::string::npos;
  for (size_t i = updateIndex + 1; i < log.size(); ++i) {
    if (invalid == std::string::npos && log[i].kind == "invalidate")
      invalid = i;
    if (invalid != std::string::npos && log[i].kind == "snapshot") {
      reseed = i;
      break;
    }
  }
  ASSERT_NE(invalid, std::string::npos);
  ASSERT_NE(reseed, std::string::npos);
  EXPECT_EQ(t.eventBook(log[reseed]), t.batchBook());
  EXPECT_FALSE(t.eventBook(log[reseed]).second.contains(100500));
  EXPECT_EQ(t.resnapshots.load(), 0); // never asks capture to reconnect
}
// Scenario tail: after the re-seed the book is live again (a new provisional
// level arrives before its durable marker) and history is batch-identical.
void expectLiveAgainWithHistoryUnchanged(ShadowTest &t, int64_t fromSecond) {
  for (int s = int(fromSecond); s <= 125; ++s)
    t.writer->append(record(s * 1000, s == 100 ? offer("100004", "2") : heartbeat()));
  ASSERT_TRUE(eventually([&] { return t.updateAt(100004, 2) != std::string::npos; }));
  EXPECT_LT(t.modelLog("updates").back().applied, 126u);
  t.writer->flush();
  ASSERT_TRUE(eventually([&] { return t.count() == 126; }));
  t.shadow.reset();
  t.writer->close();
  t.parity(120000);
}
TEST_F(ShadowTest, JournalTapRetractInvalidatesThenReseedsDurableState) {
  tapModel();
  initial();
  start();
  ASSERT_TRUE(eventually([&] { return modelCount("snapshot") == 1; }));
  fanout->publish(0, {capture::JournalEventKind::Record, durable.runId,
                      durable.block + 1, 0, true,
                      liveFrame(record(64000, offer("100500", "7")))});
  ASSERT_TRUE(eventually([&] {
    return updateAt(100500, 7) != std::string::npos;
  }));
  const auto update = updateAt(100500, 7);
  fanout->publish(0, {capture::JournalEventKind::Retract, durable.runId,
                      durable.block, durable.record, true, {}});
  ASSERT_TRUE(eventually([&] { return modelCount("snapshot") == 2; }));
  expectReseededFromDurable(*this, update);
  EXPECT_EQ(count(), 64u);
  expectLiveAgainWithHistoryUnchanged(*this, 64);
}
TEST_F(ShadowTest, JournalTapDisconnectInvalidatesThenReseedsDurableState) {
  tapModel();
  fanout.reset();
  startFanout(32 * 1024 * 1024, 64 * 1024);
  initial();
  start();
  ASSERT_TRUE(eventually([&] { return modelCount("snapshot") == 1; }));
  fanout->publish(0, {capture::JournalEventKind::Record, durable.runId,
                      durable.block + 1, 0, true,
                      liveFrame(record(64000, offer("100500", "7")))});
  ASSERT_TRUE(eventually([&] {
    return updateAt(100500, 7) != std::string::npos;
  }));
  const auto update = updateAt(100500, 7);
  // Larger than the client budget: the fan-out sends "disconnect" and closes.
  fanout->publish(0, {capture::JournalEventKind::Record, durable.runId,
                      durable.block + 1, 1, true,
                      liveFrame(record(64001, std::string(128 * 1024, ' ')))});
  // Withdraw both from the ring, so the reconnect resumes at the durable tip.
  fanout->publish(0, {capture::JournalEventKind::Retract, durable.runId,
                      durable.block, durable.record, true, {}});
  ASSERT_TRUE(eventually([&] { return modelCount("snapshot") >= 2; }));
  EXPECT_EQ(fanoutMetrics->render().find(
                "sentinel_fanout_disconnects_total{reason=\"slow_client\"} 0\n"),
            std::string::npos);
  expectReseededFromDurable(*this, update);
  expectLiveAgainWithHistoryUnchanged(*this, 64);
}
TEST_F(ShadowTest, JournalTapEofInvalidatesThenReseedsDurableState) {
  serve(); // with the live heatmap lead, as served
  tapModel();
  initial();
  start();
  ASSERT_TRUE(eventually([&] { return modelCount("snapshot") == 1; }));
  fanout->publish(0, {capture::JournalEventKind::Record, durable.runId,
                      durable.block + 1, 0, true,
                      liveFrame(record(64000, offer("100500", "7")))});
  ASSERT_TRUE(eventually([&] {
    return updateAt(100500, 7) != std::string::npos;
  }));
  const auto update = updateAt(100500, 7);
  fanout.reset(); // EOF
  ASSERT_TRUE(eventually([&] { return modelCount("invalidate") == 1; }));
  for (int t = 64; t <= 125; ++t)
    writer->append(record(t * 1000, t == 70 ? offer("100003", "5") : heartbeat()));
  writer->flush();
  startFanout(); // empty ring: file catch-up to the first new durable marker
  writer->append(record(126000));
  writer->flush();
  ASSERT_TRUE(eventually([&] { return modelCount("snapshot") == 2; }));
  EXPECT_EQ(modelLog("snapshot").back().applied, 127u);
  EXPECT_TRUE(eventBook(modelLog("snapshot").back()).second.contains(100003));
  expectReseededFromDurable(*this, update);
  // The new fan-out held no resume cursor: journal catch-up (ring miss).
  EXPECT_EQ(fanoutMetrics->render().find(
                "sentinel_fanout_resume_misses_total{product=\"BTC-USD\"} 0\n"),
            std::string::npos);
  for (int s = 127; s <= 185; ++s)
    writer->append(record(s * 1000, s == 130 ? offer("100004", "2") : heartbeat()));
  ASSERT_TRUE(eventually([&] { return updateAt(100004, 2) != std::string::npos; }));
  writer->flush();
  ASSERT_TRUE(eventually([&] { return count() == 186; }));
  shadow.reset();
  writer->close();
  parity(180000);
  expectOrderedLive();
}
// A capture freeze at the tip (FM-127) on the fake wall clock: 30 s without a
// socket record invalidates the book and reports disconnected; when records
// return the book re-seeds and is live, and history is untouched.
TEST_F(ShadowTest, JournalTapThirtySecondTipSilenceInvalidatesThenReseeds) {
  serve();
  tapModel();
  initial();
  start();
  ASSERT_TRUE(eventually([&] {
    return modelCount("snapshot") == 1 && modelCount("connection") == 1;
  }));
  liveNow = Epoch + 29000;
  std::this_thread::sleep_for(200ms);
  EXPECT_EQ(modelCount("invalidate"), 0u); // 29 s is not silence
  liveNow = Epoch + 30000;
  ASSERT_TRUE(eventually([&] { return modelCount("invalidate") == 1; }));
  ASSERT_TRUE(eventually([&] { return modelCount("connection") == 2; }));
  EXPECT_FALSE(modelLog("connection").back().connected);
  EXPECT_EQ(modelLog("invalidate").front().reason, "journal tip silent");
  writer->append(record(64000)); // capture is back
  ASSERT_TRUE(eventually([&] {
    return modelCount("snapshot") == 2 && modelCount("connection") == 3;
  }));
  EXPECT_TRUE(modelLog("connection").back().connected);
  EXPECT_EQ(eventBook(modelLog("snapshot").back()), batchBook());
  expectLiveAgainWithHistoryUnchanged(*this, 65);
  expectOrderedLive();
}
// A7: after a restart the model gets nothing from the day's catch-up replay;
// the seed arrives at the durable tip, equal to batch.
TEST_F(ShadowTest, JournalTapRestartSeedsOnlyAfterCatchup) {
  serve();
  tapModel();
  writer->append(record(0, snapshot()));
  for (int t = 1; t <= 80; ++t)
    writer->append(record(t * 1000, t % 11 == 0 ? trades("BUY", "h" + std::to_string(t))
                                    : t % 7      ? heartbeat()
                                                 : offer(std::to_string(100001 + t),
                                                         std::to_string(t % 5))));
  writer->flush();
  start();
  ASSERT_TRUE(eventually([&] { return modelCount("snapshot") == 1; }));
  std::this_thread::sleep_for(100ms);
  EXPECT_EQ(modelCount("snapshot"),1u); // no early snapshot during initial catch-up
  for (const auto& e : modelLog()) if (e.kind != "connection")
    EXPECT_EQ(e.applied,81u) << e.kind;
  EXPECT_EQ(modelCount("trade"), 0u); // a fresh process never replays the day
  shadow.reset();
  {
    std::lock_guard lock(modelMutex);
    modelEvents.clear();
  }
  {
    std::lock_guard lock(mutex);
    applied.clear();
  }
  start();
  ASSERT_TRUE(eventually([&] { return modelCount("snapshot") == 1; }));
  const auto log = modelLog();
  ASSERT_FALSE(log.empty());
  for (const auto &e : log)
    if (e.kind != "connection")
      EXPECT_EQ(e.applied, 80u) << e.kind; // midnight snapshot restored, not replayed
  EXPECT_EQ(eventBook(modelLog("snapshot").front()), batchBook());
  EXPECT_EQ(modelCount("trade"), 0u);
  shadow.reset();
  writer->close();
}
// A8: the day rotation replays the new day from its anchor without telling
// the model: no invalidation, one re-seed at the new tip.
TEST_F(ShadowTest, JournalTapMidnightReseedsOnceWithoutInvalidation) {
  serve();
  tapModel();
  fanout.reset();
  fanoutMetrics = std::make_unique<metrics::MetricsRegistry>();
  capture::FanoutConfig fc;
  fc.socketPath = QString::fromStdString(cfg.socketPath);
  fanout = std::make_unique<capture::CaptureFanout>(
      fc, std::vector<std::string>{Product, "ETH-USD"}, *fanoutMetrics,
      [](const auto &) {});
  writer.reset();
  capture::WriterConfig bc, ec;
  bc.root = ec.root = QString::fromStdString(cfg.journalRoot);
  ec.symbol = "ETH-USD";
  bc.fsyncBlocks = ec.fsyncBlocks = 1;
  bc.onJournal = [&](const capture::JournalEvent &e) { fanout->publish(0, e); };
  ec.onJournal = [&](const capture::JournalEvent &e) { fanout->publish(1, e); };
  testsupport::SequencedWriter btc(bc, meta()), eth(ec, meta("ETH-USD"));
  const int64_t Day = 86400000, from = Day - 120000;
  const auto append = [&](int64_t t0, int64_t t1) {
    for (auto t = t0; t <= t1; t += 1000) {
      const bool level = t % 13000 == 0;
      btc.append(record(t, t == from ? snapshot()
                           : level   ? offer(std::to_string(100100 + t / 1000 % 50), "1")
                                     : heartbeat()));
      eth.append(record(t, t == from ? snapshot("ETH-USD")
                           : level   ? offer(std::to_string(100100 + t / 1000 % 50), "2", "ETH-USD")
                                     : heartbeat()));
    }
    btc.flush();
    eth.flush();
  };
  append(from, Day - 30000);
  shadow = std::make_unique<ShadowRoller>(
      cfg, std::vector<std::string>{Product, "ETH-USD"}, *metrics);
  ASSERT_TRUE(eventually([&] {
    return modelCount("snapshot") == 1 && modelCount("snapshot", "ETH-USD") == 1;
  }));
  append(Day - 29000, Day + 179000);
  ASSERT_TRUE(eventually([&] {
    for (const auto &p : {Product, std::string("ETH-USD")})
      if (shadow->watermarks(p, "near").minuteThroughMs < Epoch + Day + 120000)
        return false;
    return modelCount("snapshot") == 2 && modelCount("snapshot", "ETH-USD") == 2;
  }));
  std::this_thread::sleep_for(100ms);
  for (const auto &p : {Product, std::string("ETH-USD")}) {
    EXPECT_EQ(modelCount("invalidate", p), 0u) << p;
    EXPECT_EQ(modelCount("snapshot", p), 2u) << p; // the seed and one re-seed
    ASSERT_EQ(modelCount("connection", p), 1u) << p;
    EXPECT_EQ(eventBook(modelLog("snapshot", p).back()), batchBook(p)) << p;
  }
  shadow.reset();
  btc.close();
  eth.close();
}
// The model's "await the next upstream snapshot" paths become a re-seed
// request: the worker answers with its current live book (provisional too).
TEST_F(ShadowTest, JournalTapReseedRequestSendsTheCurrentLiveBook) {
  tapModel();
  initial();
  start();
  ASSERT_TRUE(eventually([&] { return modelCount("snapshot") == 1; }));
  writer->append(record(64000, offer("100500", "7"))); // provisional
  ASSERT_TRUE(eventually([&] {
    return updateAt(100500, 7) != std::string::npos;
  }));
  shadow->requestReseed(Product);
  ASSERT_TRUE(eventually([&] { return modelCount("snapshot") == 2; }));
  auto expected = batchBook();
  expected.second[100500] = 7;
  EXPECT_EQ(eventBook(modelLog("snapshot").back()), expected);
  EXPECT_EQ(modelCount("invalidate"), 0u);
  shadow.reset();
  writer->close();
}
// Trades reach the model once per journal position: on arrival, never again
// when recovery reads the same record from the journal, and from durable
// catch-up only to fill a gap after the model was live.
TEST_F(ShadowTest, JournalTapDeliversEachTradeOnceAcrossRecovery) {
  tapModel();
  initial();
  start();
  ASSERT_TRUE(eventually([&] { return modelCount("snapshot") == 1; }));
  writer->append(record(64000, trades("BUY", "t1"))); // provisional
  ASSERT_TRUE(eventually([&] { return modelCount("trade") == 1; }));
  // EOF before t1 is durable; capture keeps journaling (t1, then the gap t2).
  fanout.reset();
  ASSERT_TRUE(eventually([&] { return modelCount("invalidate") == 1; }));
  writer->append(record(65000));
  writer->flush();
  writer->append(record(66000, trades("SELL", "t2")));
  writer->flush();
  startFanout();
  writer->append(record(67000));
  writer->flush();
  ASSERT_TRUE(eventually([&] { return modelCount("snapshot") == 2; }));
  EXPECT_EQ(count(), 68u);
  writer->append(record(68000, trades("BUY", "t3"))); // provisional again
  ASSERT_TRUE(eventually([&] { return modelCount("trade") == 3; }));
  writer->flush();
  ASSERT_TRUE(eventually([&] { return count() == 69; }));
  std::this_thread::sleep_for(150ms);
  std::vector<std::string> ids;
  for (const auto &e : modelLog("trade"))
    ids.push_back(e.trade.trade_id);
  EXPECT_EQ(ids, (std::vector<std::string>{"t1", "t2", "t3"}));
  // The candle watermark follows journal time: strictly increasing, at most
  // one per journal second, and the gap record carrying t2 (66 s) advances it
  // after that trade.
  const auto log = modelLog();
  int64_t lastSecond = INT64_MIN;
  size_t gap = std::string::npos, gapMark = std::string::npos;
  for (size_t i = 0; i < log.size(); ++i) {
    if (log[i].kind == "trade" && log[i].trade.trade_id == "t2")
      gap = i;
    if (log[i].kind != "watermark")
      continue;
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        log[i].trade.timestamp.time_since_epoch()).count();
    EXPECT_GT(ms / 1000, lastSecond) << i;
    lastSecond = ms / 1000;
    if (ms == Epoch + 66000)
      gapMark = i;
  }
  ASSERT_NE(gap, std::string::npos);
  ASSERT_NE(gapMark, std::string::npos);
  EXPECT_LT(gap, gapMark);
  // Provisional records at the tip advance it too (t1 at 64 s, t3 at 68 s).
  for (const int64_t ms : {Epoch + 64000, Epoch + 68000})
    EXPECT_TRUE(std::any_of(log.begin(), log.end(), [&](const ModelEvent &e) {
      return e.kind == "watermark" &&
             std::chrono::duration_cast<std::chrono::milliseconds>(
                 e.trade.timestamp.time_since_epoch()).count() == ms;
    })) << ms;
  // Coinbase reports the maker; the model gets the aggressor (A4).
  EXPECT_EQ(modelLog("trade")[0].trade.side, AggressorSide::Sell);
  EXPECT_EQ(modelLog("trade")[1].trade.side, AggressorSide::Buy);
  EXPECT_EQ(modelLog("trade")[0].receiveMax, Epoch + 64000);
  EXPECT_EQ(modelLog("trade")[1].receiveMax, Epoch + 66000);
  EXPECT_EQ(modelLog("trade")[2].receiveMax, Epoch + 68000);
  EXPECT_EQ(resnapshots.load(), 0);
  shadow.reset();
  writer->close();
}
TEST_F(ShadowTest, JournalTapCarriesExactReceiveMaximumThroughSameSecondAndClockStep) {
  tapModel();
  initial();
  start();
  ASSERT_TRUE(eventually([&] { return modelCount("snapshot") == 1; }));
  writer->append(record(64'000, trades("BUY", "first")));
  writer->append(record(64'001));
  writer->append(record(64'002, trades("SELL", "second")));
  auto recentReceives = [&] {
    const auto log = modelLog("flow_receive");
    return std::count_if(log.begin(), log.end(), [](const ModelEvent& event) {
      return event.receiveMax >= Epoch + 64'000;
    });
  };
  ASSERT_TRUE(eventually([&] { return modelCount("trade") == 2 && recentReceives() >= 3; }));
  const auto first = modelLog("trade");
  ASSERT_EQ(first.size(), 2u);
  EXPECT_EQ(first[0].receiveMax, Epoch + 64'000);
  EXPECT_EQ(first[1].receiveMax, Epoch + 64'002);
  const auto received = modelLog("flow_receive");
  std::vector<int64_t> current;
  for (const auto& event : received)
    if (event.receiveMax >= Epoch + 64'000) current.push_back(event.receiveMax);
  ASSERT_GE(current.size(), 3u);
  EXPECT_EQ(current[0], Epoch + 64'000);
  EXPECT_EQ(current[1], Epoch + 64'001);
  EXPECT_EQ(current[2], Epoch + 64'002);
  writer->append(record(63'500)); // diagnostic receive-time regression
  writer->append(record(420'000, trades("BUY", "at-seal")));
  ASSERT_TRUE(eventually([&] { return modelCount("trade") == 3 && recentReceives() >= 5; }));
  const auto afterStep = modelLog("flow_receive");
  current.clear();
  for (const auto& event : afterStep)
    if (event.receiveMax >= Epoch + 64'000) current.push_back(event.receiveMax);
  ASSERT_GE(current.size(), 5u);
  EXPECT_EQ(current[3], Epoch + 64'002);
  EXPECT_EQ(current[4], Epoch + 420'000);
  EXPECT_EQ(modelLog("trade")[2].receiveMax, Epoch + 420'000);
  shadow.reset(); writer->close();
}
TEST_F(ShadowTest, DISABLED_JournalTapReceiveHandoffCostBenchmark) {
  // Isolates the record-side logic: the old once-per-second candle callback
  // and the new maximum plus preallocated, allocation-free atomic hand-off.
  constexpr int records = 5'000'000;
  const std::string product = "BTC-USD";
  std::map<std::string, std::atomic<int64_t>> receive;
  receive.try_emplace(product, INT64_MIN);
  std::function<void(const std::string&, int64_t)> callback =
      [&](const std::string& id, int64_t ms) {
        auto& value = receive.find(id)->second;
        auto old = value.load(std::memory_order_relaxed);
        while (old < ms && !value.compare_exchange_weak(old, ms,
                std::memory_order_release, std::memory_order_relaxed)) {}
      };
  auto measure = [&](bool flow) {
    int64_t maximum = INT64_MIN, sentSecond = INT64_MIN;
    const auto begin = std::chrono::steady_clock::now();
    for (int i = 0; i < records; ++i) {
      const int64_t ms = Epoch + i / 1000;
      if (flow) {
        maximum = std::max(maximum, ms);
        callback(product, maximum);
      } else if (ms / 1000 > sentSecond) {
        sentSecond = ms / 1000;
        callback(product, ms);
      }
    }
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - begin).count();
    return double(ns) / records;
  };
  const auto before = measure(false);
  receive.at(product).store(INT64_MIN, std::memory_order_relaxed);
  const auto after = measure(true);
  EXPECT_EQ(receive.at(product).load(), Epoch + (records - 1) / 1000);
  std::cout << "FLOW_RECEIVE_COST records=" << records
            << " before_ns_per_record=" << before
            << " after_ns_per_record=" << after << '\n';
}
// A reconnect that resumes from the fan-out ring replays provisional records
// the model already has: their trades are not delivered again.
TEST_F(ShadowTest, JournalTapRingReplayNeverRedeliversATrade) {
  tapModel();
  cfg.pendingBytes = 600; // two provisional records overflow: ring resume
  initial();
  start();
  ASSERT_TRUE(eventually([&] { return modelCount("snapshot") == 1; }));
  writer->append(record(64000, trades("BUY", "t1"))); // provisional
  ASSERT_TRUE(eventually([&] { return modelCount("trade") == 1; }));
  writer->append(record(65000, json({{"channel", "heartbeats"},
                                     {"pad", std::string(400, 'x')}})
                                   .dump()));
  // Each resume replays t1 and the padding from the ring and overflows again.
  ASSERT_TRUE(eventually([&] { return modelCount("snapshot") >= 3; }));
  writer->flush(); // durable: the resume catches up from the journal instead
  ASSERT_TRUE(eventually([&] { return count() == 66; }));
  writer->append(record(66000, trades("SELL", "t2")));
  writer->flush();
  ASSERT_TRUE(eventually([&] { return modelCount("trade") == 2; }));
  std::this_thread::sleep_for(150ms);
  std::vector<std::string> ids;
  for (const auto &e : modelLog("trade"))
    ids.push_back(e.trade.trade_id);
  EXPECT_EQ(ids, (std::vector<std::string>{"t1", "t2"}));
  shadow.reset();
  writer->close();
}
// Hot-path evidence (AGENTS 5): capture publish -> model hand-off latency for
// provisional records at the tip, and the per-record worker CPU of the tap.
TEST_F(ShadowTest, DISABLED_JournalTapHandoffLatencyBenchmark) {
  writer.reset();
  capture::WriterConfig wc;
  wc.root = QString::fromStdString(cfg.journalRoot);
  wc.onJournal = [&](const capture::JournalEvent &e) { fanout->publish(0, e); };
  capture::Session session(wc, meta());
  ASSERT_TRUE(session.submit(record(0, snapshot())));
  for (int t = 1; t <= 63; ++t)
    ASSERT_TRUE(session.submit(record(t * 1000)));
  std::mutex samplesMutex;
  std::vector<double> handed;
  std::atomic<bool> seeded{false};
  cfg.model.snapshot = [&](const std::string &, std::vector<OrderBookLevel>,
                           std::vector<OrderBookLevel>, int64_t) { seeded = true; };
  cfg.model.updates = [&](const std::string &, std::vector<BookLevelUpdate> u,
                          int64_t) {
    // The level size carries the submit time (steady us).
    const auto us = capture::Stamp::now().steadyNs / 1000. - u.front().quantity;
    std::lock_guard lock(samplesMutex);
    handed.push_back(us);
  };
  cfg.model.invalidate = [](const std::string &, const std::string &) {};
  cfg.model.trade = [](const Trade &) {};
  cfg.model.connection = [](const std::string &, bool) {};
  cfg.model.metadata = [](const std::string &, const json &) {};
  start();
  ASSERT_TRUE(eventually([&] { return seeded.load(); }));
  const auto begin = std::chrono::steady_clock::now();
  for (int i = 0; i < 200; ++i) {
    const auto stamp = std::to_string(capture::Stamp::now().steadyNs / 1000);
    ASSERT_TRUE(session.submit(record(64000 + i, offer(std::to_string(100100 + i % 50), stamp))));
    std::this_thread::sleep_until(begin + (i + 1) * 10ms);
  }
  ASSERT_TRUE(eventually([&] {
    std::lock_guard lock(samplesMutex);
    return handed.size() == 200;
  }));
  shadow.reset();
  session.close();
  std::sort(handed.begin(), handed.end());
  std::cout << "JOURNAL_TAP_HANDOFF samples=200 submit_to_model_us p50="
            << handed[99] << " p95=" << handed[189] << '\n';
}
// A7 cost evidence (run with --gtest_also_run_disabled_tests): process CPU for
// the day catch-up of 7 synthetic products, with and without the model tap.
TEST_F(ShadowTest, DISABLED_JournalTapCatchupCostSevenProducts) {
  const std::vector<std::string> products = {"BTC-USD", "ETH-USD", "SOL-USD", "FARTCOIN-USD",
                                             "PEPE-USD", "DOGE-USD", "AVAX-USD"};
  const int records = std::getenv("TAP_BENCH_RECORDS") ? std::atoi(std::getenv("TAP_BENCH_RECORDS")) : 20000;
  fanout.reset();
  writer.reset();
  fanoutMetrics = std::make_unique<metrics::MetricsRegistry>();
  capture::FanoutConfig fc;
  fc.socketPath = QString::fromStdString(cfg.socketPath);
  fanout = std::make_unique<capture::CaptureFanout>(fc, products, *fanoutMetrics, [](const auto &) {});
  std::vector<std::unique_ptr<testsupport::SequencedWriter>> writers;
  for (size_t i = 0; i < products.size(); ++i) {
    capture::WriterConfig wc;
    wc.root = QString::fromStdString(cfg.journalRoot);
    wc.symbol = products[i];
    wc.fsyncBlocks = 0;
    wc.onJournal = [this, i](const capture::JournalEvent &e) { fanout->publish(i, e); };
    writers.push_back(std::make_unique<testsupport::SequencedWriter>(wc, meta(products[i])));
    auto &w = *writers.back();
    w.append(record(0, snapshot(products[i])));
    for (int r = 1; r < records; ++r) {
      const auto ms = int64_t(r) * 3000000 / records * 1; // ~50 minutes
      if (r % 10 == 0)
        w.append(record(ms, trades(r % 20 ? "BUY" : "SELL", std::to_string(r), products[i])));
      else
        w.append(record(ms, json({{"channel", "l2_data"},
                                  {"events", json::array({{{"type", "update"},
                                    {"product_id", products[i]},
                                    {"updates", json::array({
                                      {{"side", "offer"}, {"price_level", std::to_string(100002 + r % 40)}, {"new_quantity", std::to_string(r % 9)}},
                                      {{"side", "bid"}, {"price_level", std::to_string(99998 - r % 40)}, {"new_quantity", std::to_string(r % 7)}},
                                      {{"side", "offer"}, {"price_level", std::to_string(100050 + r % 13)}, {"new_quantity", "1.5"}}})}}})}})
                                .dump()));
    }
    w.flush();
  }
  const auto cpu = [] {
    rusage u{};
    getrusage(RUSAGE_SELF, &u);
    return u.ru_utime.tv_sec + u.ru_stime.tv_sec + (u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1e6;
  };
  for (int round = 0; round < 3; ++round)
    for (const bool tapped : {false, true}) {
      cfg.outputRoot = (root / ("out-" + std::to_string(round) + (tapped ? "-tap" : "-plain"))).string();
      cfg.model = {};
      std::atomic<int> seeds{0};
      if (tapped) {
        cfg.model.snapshot = [&](const std::string &, std::vector<OrderBookLevel>,
                                 std::vector<OrderBookLevel>, int64_t) { ++seeds; };
        cfg.model.updates = [](const std::string &, std::vector<BookLevelUpdate>, int64_t) {};
        cfg.model.invalidate = [](const std::string &, const std::string &) {};
        cfg.model.trade = [](const Trade &) {};
        cfg.model.connection = [](const std::string &, bool) {};
        cfg.model.metadata = [](const std::string &, const json &) {};
      }
      {
        std::lock_guard lock(mutex);
        applied.clear();
      }
      const auto c0 = cpu();
      const auto w0 = std::chrono::steady_clock::now();
      metrics = std::make_unique<metrics::MetricsRegistry>();
      shadow = std::make_unique<ShadowRoller>(cfg, products, *metrics);
      const auto until = std::chrono::steady_clock::now() + 120s;
      while ((count() < products.size() * records ||
              (tapped && seeds.load() < int(products.size()))) &&
             std::chrono::steady_clock::now() < until)
        std::this_thread::sleep_for(2ms);
      ASSERT_EQ(count(), products.size() * records);
      const auto wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - w0).count();
      const auto used = cpu() - c0;
      shadow.reset();
      std::cout << "JOURNAL_TAP_CATCHUP round=" << round << " tap=" << tapped
                << " products=" << products.size() << " records=" << count()
                << " cpuS=" << used << " wallS=" << wall << '\n';
    }
  for (auto &w : writers)
    w->close();
}
// Production server graph: PEPE-USD captured, a real queued hand-off into
// ServerDataModel on this (main) thread.
bool eventuallyQt(auto f, std::chrono::seconds timeout = 8s) {
  const auto until = std::chrono::steady_clock::now() + timeout;
  do {
    QCoreApplication::processEvents();
    if (f())
      return true;
    std::this_thread::sleep_for(5ms);
  } while (std::chrono::steady_clock::now() < until);
  QCoreApplication::processEvents();
  return f();
}
std::string pepeLevel(const std::string &side, const std::string &price,
                      const std::string &size) {
  return json({{"channel", "l2_data"},
               {"events",
                json::array({{{"type", "update"},
                              {"product_id", "PEPE-USD"},
                              {"updates", json::array({{{"side", side},
                                                        {"price_level", price},
                                                        {"new_quantity",
                                                         size}}})}}})}})
      .dump();
}
struct JournalServer {
  ShadowTest &t;
  std::unique_ptr<testsupport::SequencedWriter> pepe;
  struct Cwd {
    QString old = QDir::currentPath();
    ~Cwd() { QDir::setCurrent(old); }
  } cwd;
  ServerConfig config;
  std::unique_ptr<SentinelServerApp> app;
  struct Book {
    std::string product, status;
    double tick;
    size_t bids, asks;
    std::chrono::steady_clock::time_point at = std::chrono::steady_clock::now();
  };
  std::vector<Book> books;
  std::vector<Trade> trades;
  int bars = 0, bookUpdates = 0;
  explicit JournalServer(ShadowTest &test,
                         std::vector<std::string> products = {"PEPE-USD"}) : t(test) {
    t.fanout.reset();
    t.writer.reset();
    t.fanoutMetrics = std::make_unique<metrics::MetricsRegistry>();
    capture::FanoutConfig fc;
    fc.socketPath = QString::fromStdString(t.cfg.socketPath);
    t.fanout = std::make_unique<capture::CaptureFanout>(
        fc, std::move(products), *t.fanoutMetrics,
        [this](const auto &) { ++t.resnapshots; });
    capture::WriterConfig wc;
    wc.root = QString::fromStdString(t.cfg.journalRoot);
    wc.symbol = "PEPE-USD";
    wc.fsyncBlocks = 1;
    wc.onJournal = [this](const capture::JournalEvent &e) {
      if (t.fanout)
        t.fanout->publish(0, e);
    };
    pepe = std::make_unique<testsupport::SequencedWriter>(wc, pepeMeta());
    pepe->append(record(0, pepeSnapshot()));
    for (int s = 1; s <= 63; ++s)
      pepe->append(record(s * 1000));
    pepe->flush();
    EXPECT_TRUE(QDir::setCurrent(t.temp.path())); // isolate relative config/credential lookup
    config.defaultSymbols = {Product};
    config.streamPort = 0;
    config.recording.enabled = true;
    config.recording.source = "roller";
    config.recording.dir = (t.root / "primary").string();
    config.recording.fallbackDir.clear();
    config.rollerShadow = t.cfg;
    config.rollerShadow.products = {"PEPE-USD"};
    config.rollerShadow.liveNowForTest = [&test] { return test.liveNow.load(); };
    qputenv("SENTINEL_HEALTH_PORT", "0"); // bind an ephemeral port without a probe/close race
  }
  bool initialize(bool listen = true) {
    app = std::make_unique<SentinelServerApp>(config);
    if (listen) {
      if (!app->initialize()) return false;
      EXPECT_GT(ShadowServerTestAccess::healthPort(*app), 0);
    } else {
      ShadowServerTestAccess::prepare(*app, t.root);
      ShadowServerTestAccess::start(*app);
    }
    auto &m = model();
    QObject::connect(&m, &ServerDataModel::bookSnapshotBroadcast,
                     [this](const QString &id,
                            const std::vector<OrderBookLevel> &bids,
                            const std::vector<OrderBookLevel> &asks, double tick,
                            const QString &status, uint64_t) {
                       books.push_back({id.toStdString(), status.toStdString(),
                                        tick, bids.size(), asks.size()});
                     });
    QObject::connect(&m, &ServerDataModel::bookUpdateBroadcast,
                     [this](const QString &, const std::vector<BookDelta> &,
                            double, double, uint64_t) { ++bookUpdates; });
    QObject::connect(&m, &ServerDataModel::barUpdated,
                     [this](const QString &, int64_t, const OHLCVBar &) {
                       ++bars;
                     });
    QObject::connect(&m, &ServerDataModel::tradeBroadcast,
                     [this](const Trade &trade) { trades.push_back(trade); });
    return true;
  }
  ~JournalServer() {
    app.reset();
    pepe->close();
    qunsetenv("SENTINEL_HEALTH_PORT");
  }
  ServerDataModel &model() { return ShadowServerTestAccess::model(*app); }
  std::string metrics() { return ShadowServerTestAccess::metrics(*app); }
  std::string scrape() {
    QTcpSocket client;
    QByteArray response;
    QObject::connect(&client, &QTcpSocket::connected, &client, [&] {
      client.write("GET /metrics HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
    });
    QObject::connect(&client, &QTcpSocket::readyRead, &client,
                     [&] { response += client.readAll(); });
    client.connectToHost(QHostAddress::LocalHost, ShadowServerTestAccess::healthPort(*app));
    // Both HTTP endpoints run on this thread: pump their events until the
    // entire response arrives, without a blocking socket wait or fixed delay.
    const bool complete = eventuallyQt([&] {
      const auto headersEnd = response.indexOf("\r\n\r\n");
      if (headersEnd < 0) return false;
      for (const auto &line : response.left(headersEnd).split('\n')) {
        if (!line.startsWith("Content-Length: ")) continue;
        bool ok = false;
        const auto length = line.mid(16).trimmed().toLongLong(&ok);
        return ok && length >= 0 && response.size() - headersEnd - 4 == length;
      }
      return false;
    });
    EXPECT_TRUE(complete) << client.errorString().toStdString() << "; response=" << response.toStdString();
    EXPECT_TRUE(response.startsWith("HTTP/1.1 200 OK\r\n")) << response.toStdString();
    return response.toStdString();
  }
  bool connected(bool up) {
    return metrics().find(std::string("sentinel_live_feed_up{product=\"PEPE-"
                                      "USD\"} ") +
                          (up ? "1" : "0") + "\n") != std::string::npos;
  }
  // Index of the first PEPE book status `status` at or after `from`.
  size_t status(const std::string &status, size_t from = 0) {
    for (size_t i = from; i < books.size(); ++i)
      if (books[i].product == "PEPE-USD" && books[i].status == status)
        return i;
    return std::string::npos;
  }
};
TEST_F(ShadowTest, StalledRollerWorkerDoesNotBlockOtherProductModelAndLiveDelivery) {
  JournalServer s(*this, {"PEPE-USD", Product});
  // BTC has its own durable input but its worker will stop on the first record.
  capture::WriterConfig wc;
  wc.root = QString::fromStdString(cfg.journalRoot);
  wc.fsyncBlocks = 1;
  wc.onJournal = [&](const capture::JournalEvent &e) { fanout->publish(1, e); };
  testsupport::SequencedWriter btc(wc, meta());
  btc.append(record(0, snapshot()));
  for (int t = 1; t <= 63; ++t) btc.append(record(t * 1000));
  btc.close();
  s.config.rollerShadow.products = {Product, "PEPE-USD"};
  std::promise<void> release;
  const auto gate = release.get_future().share();
  std::atomic<bool> stalled{false}, delivered{false};
  s.config.rollerShadow.observeForTest = [&](const JournalRecord &r, bool applied) {
    if (applied && r.pos.product == Product && !stalled.exchange(true))
      gate.wait();
  };
  // Release before app teardown even when an assertion fails; no timeout ends
  // the stall and accidentally permits the delivery assertions to pass.
  struct Unblock {
    std::promise<void> &release;
    std::unique_ptr<SentinelServerApp> &app;
    ~Unblock() { release.set_value(); app.reset(); }
  } unblock{release, s.app};
  ASSERT_TRUE(s.initialize(false));
  ASSERT_TRUE(eventually([&] { return stalled.load(); }));
  ASSERT_TRUE(eventuallyQt([&] {
    return s.status("ready") != std::string::npos && s.connected(true);
  }));
  auto subscription = s.model().recordingLive()->subscribeRaw(
      {"PEPE-USD", {"hmc2.near"}, 1, 0},
      [&](const auto &, const std::string &, const recording::RawTailFrame &f) {
        if (f.bytes)
          for (const auto &c : heatmap::decodeChunk(*f.bytes).columns.columns)
            if (c.bucketStartMs == Epoch + 120000) delivered = true;
        return true;
      });
  ASSERT_TRUE(subscription);
  const auto updates = s.bookUpdates;
  s.pepe->append(record(64000, pepeLevel("offer", "0.00001002", "123")));
  for (int t = 65; t <= 125; ++t) s.pepe->append(record(t * 1000));
  s.pepe->flush();
  ASSERT_TRUE(eventuallyQt([&] { return s.bookUpdates > updates; }));
  ASSERT_TRUE(eventuallyQt([&] { return delivered.load(); }));
  EXPECT_TRUE(stalled.load());
}
// A5 and A3: no MarketDataFeeds; captured products only; PEPE's tick comes
// from the journal header (no REST) and a far move re-seeds instead of
// waiting for an upstream snapshot.
TEST_F(ShadowTest, JournalLiveFeedServerHasNoEngineAndServesCapturedProducts) {
  JournalServer s(*this);
  ASSERT_TRUE(s.initialize());
  auto &server = ShadowServerTestAccess::server(*s.app);
  using Admission = SentinelStreamServer::FeedAdmission;
  EXPECT_EQ(server.notifyClientSubscribed("PEPE-USD"), Admission::Accepted);
  EXPECT_EQ(server.notifyClientSubscribed("XRP-USD"), Admission::InvalidProduct);
  EXPECT_EQ(server.notifyClientSubscribed(Product), Admission::InvalidProduct);
  ASSERT_TRUE(eventuallyQt([&] {
    return s.status("ready") != std::string::npos && s.connected(true);
  }));
  const auto &ready = s.books[s.status("ready")];
  EXPECT_EQ(ready.tick,
            deriveGrid(pepeMeta()["product_metadata"], 0.00001).nearTick);
  EXPECT_LT(ready.tick, 0.005);
  EXPECT_EQ(ready.bids, 2u);
  EXPECT_EQ(ready.asks, 1u);
  // The main-thread lag sampler runs in this mode too (D-b1 flip gate).
  EXPECT_TRUE(eventuallyQt([&] {
    return s.metrics().find("sentinel_server_event_loop_lag_ms{quantile=\"max\"} ") !=
           std::string::npos;
  }));
  EXPECT_NE(s.metrics().find("sentinel_server_event_loop_late_ticks_total "), std::string::npos);
  EXPECT_EQ(s.metrics().find("sentinel_mdc_"), std::string::npos);
  // Provisional updates below $0.005 reach the live book.
  s.pepe->append(record(64000, pepeLevel("offer", "0.00001002", "123")));
  ASSERT_TRUE(eventuallyQt([&] { return s.bookUpdates > 0; }));
  // A 50 % move leaves the model's bounded raw band: re-seed, not "await".
  s.pepe->append(record(
      65000,
      json({{"channel", "l2_data"},
            {"events",
             json::array({{{"type", "update"},
                           {"product_id", "PEPE-USD"},
                           {"updates",
                            json::array({{{"side", "bid"},
                                          {"price_level", "0.00000999"},
                                          {"new_quantity", "0"}},
                                         {{"side", "bid"},
                                          {"price_level", "0.00000980"},
                                          {"new_quantity", "0"}},
                                         {{"side", "offer"},
                                          {"price_level", "0.00001001"},
                                          {"new_quantity", "0"}},
                                         {{"side", "offer"},
                                          {"price_level", "0.00001002"},
                                          {"new_quantity", "0"}},
                                         {{"side", "bid"},
                                          {"price_level", "0.00001500"},
                                          {"new_quantity", "10"}},
                                         {{"side", "offer"},
                                          {"price_level", "0.00001510"},
                                          {"new_quantity", "10"}}})}}})}})
          .dump()));
  ASSERT_TRUE(eventuallyQt([&] {
    const auto lost = s.status("aggregation_unavailable");
    return lost != std::string::npos &&
           s.status("ready", lost + 1) != std::string::npos;
  }));
  const auto &moved = s.books[s.status("ready", s.status("aggregation_unavailable") + 1)];
  EXPECT_EQ(moved.bids, 1u);
  EXPECT_EQ(moved.asks, 1u);
  EXPECT_EQ(resnapshots.load(), 0);
}
// A4: a journal market_trades BUY (Coinbase maker side) reaches the model as
// the aggressor Sell; the retained trade tape and candles follow it.
TEST_F(ShadowTest, JournalLiveFeedServerTradesCarryTheAggressorSide) {
  JournalServer s(*this);
  ASSERT_TRUE(s.initialize());
  ASSERT_TRUE(eventuallyQt([&] { return s.status("ready") != std::string::npos; }));
  s.pepe->append(record(65000, trades("BUY", "p1", "PEPE-USD", "0.00001")));
  ASSERT_TRUE(eventuallyQt([&] { return !s.trades.empty() && s.bars > 0; }));
  EXPECT_EQ(s.trades.front().trade_id, "p1");
  EXPECT_EQ(s.trades.front().side, AggressorSide::Sell);
  const auto retained = s.model().tradeHistorySnapshot(
      "PEPE-USD", Epoch + 64000, Epoch + 66000, 100).rows;
  ASSERT_EQ(retained.size(), 1u);
  EXPECT_EQ(retained.front().side, AggressorSide::Sell);
}
// A6: TransportDown invalidates; 30 s without a socket record reports the
// product disconnected (and invalid); TransportUp plus a snapshot is ready.
TEST_F(ShadowTest, JournalLiveFeedServerConnectionFollowsTransportAndTipAge) {
  JournalServer s(*this);
  ASSERT_TRUE(s.initialize());
  ASSERT_TRUE(eventuallyQt([&] {
    return s.status("ready") != std::string::npos && s.connected(true);
  }));
  EXPECT_NE(s.scrape().find("sentinel_live_feed_up{product=\"PEPE-USD\"} 1\n"), std::string::npos);
  s.pepe->append(lifecycle(64000, capture::Kind::TransportDown));
  ASSERT_TRUE(eventuallyQt([&] {
    return s.status("invalidated") != std::string::npos && s.connected(false);
  }));
  const auto down = s.books.size();
  s.pepe->append(lifecycle(65000, capture::Kind::TransportUp));
  ASSERT_TRUE(eventuallyQt([&] { return s.connected(true); }));
  EXPECT_EQ(s.status("ready", down), std::string::npos); // no book yet
  s.pepe->append(record(66000, pepeSnapshot()));
  ASSERT_TRUE(eventuallyQt([&] { return s.status("ready", down) != std::string::npos; }));
  // Tip-age guard: a frozen capture (FM-127) shows as invalid and down.
  const auto quiet = s.books.size();
  liveNow = Epoch + 66000 + 30000;
  ASSERT_TRUE(eventuallyQt([&] {
    return s.connected(false) && s.status("invalidated", quiet) != std::string::npos;
  }));
  const auto downMetrics = s.scrape();
  EXPECT_NE(downMetrics.find("sentinel_live_feed_up{product=\"PEPE-USD\"} 0\n"), std::string::npos);
  EXPECT_EQ(downMetrics.find("sentinel_mdc_"), std::string::npos);
  // Records again: re-seed from durable plus the provisional suffix.
  const auto silent = s.books.size();
  s.pepe->append(record(67000));
  ASSERT_TRUE(eventuallyQt([&] {
    return s.connected(true) && s.status("ready", silent) != std::string::npos;
  }));
  EXPECT_EQ(s.books.back().status, "ready");
}
// Synthetic service sequence, entirely inside the fixture's journal and socket.
TEST_F(ShadowTest, JournalLiveFeedServerRecoversAfterCaptureStopsAndRestarts) {
  JournalServer s(*this);
  ASSERT_TRUE(s.initialize());
  ASSERT_TRUE(eventuallyQt([&] { return s.status("ready") != std::string::npos && s.connected(true); }));
  s.pepe->append(lifecycle(64000, capture::Kind::CaptureStopped));
  s.pepe->flush();
  ASSERT_TRUE(eventuallyQt([&] { return s.status("invalidated") != std::string::npos && s.connected(false); }));
  s.pepe->close();
  s.pepe.reset();
  capture::WriterConfig wc;
  wc.root = QString::fromStdString(cfg.journalRoot);
  wc.symbol = "PEPE-USD";
  wc.fsyncBlocks = 1;
  wc.onJournal = [&](const capture::JournalEvent &e) { fanout->publish(0, e); };
  s.pepe = std::make_unique<testsupport::SequencedWriter>(wc, pepeMeta());
  const auto before = s.books.size();
  s.pepe->append(lifecycle(65000, capture::Kind::TransportUp));
  s.pepe->append(record(66000, pepeSnapshot()));
  s.pepe->flush();
  ASSERT_TRUE(eventuallyQt([&] { return s.connected(true) && s.status("ready", before) != std::string::npos; }));
  s.pepe->append(record(67000, trades("BUY", "restarted-capture", "PEPE-USD", "0.00001")));
  ASSERT_TRUE(eventuallyQt([&] { return !s.trades.empty(); }));
  EXPECT_EQ(s.trades.back().trade_id, "restarted-capture");
  EXPECT_EQ(s.trades.back().side, AggressorSide::Sell);
  EXPECT_EQ(resnapshots.load(), 0);
}

TEST_F(ShadowTest, JournalLiveFeedServerRestartSeedsBookAndResumesNewTrades) {
  JournalServer s(*this);
  ASSERT_TRUE(s.initialize());
  ASSERT_TRUE(eventuallyQt([&] { return s.status("ready") != std::string::npos; }));
  s.pepe->append(record(64000, trades("BUY", "before-restart", "PEPE-USD", "0.00001")));
  ASSERT_TRUE(eventuallyQt([&] { return s.trades.size() == 1; }));
  s.pepe->flush();
  s.app.reset();
  s.books.clear();
  s.trades.clear();
  const auto start = std::chrono::steady_clock::now();
  ASSERT_TRUE(s.initialize());
  ASSERT_TRUE(eventuallyQt([&] { return s.status("ready") != std::string::npos && s.connected(true); }));
  EXPECT_TRUE(s.trades.empty()); // a fresh process never replays old trades
  s.pepe->append(record(65000, trades("SELL", "after-restart", "PEPE-USD", "0.00001")));
  ASSERT_TRUE(eventuallyQt([&] { return s.trades.size() == 1; }));
  EXPECT_EQ(s.trades.front().trade_id, "after-restart");
  EXPECT_EQ(s.trades.front().side, AggressorSide::Buy);
  std::cout << "DB2_SYNTHETIC_SERVER_RESTART ready_and_trade_ms="
            << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count()
            << std::endl;
  EXPECT_EQ(resnapshots.load(), 0);
}

// A5: the journal feed needs the roller-served recording; anything else is
// refused at startup with the reason logged.
TEST_F(ShadowTest, JournalLiveFeedRefusedWithoutTheRollerSource) {
  JournalServer s(*this);
  for (const auto* source : {"primary", "unknown"}) {
    s.config.recording.source = source;
    EXPECT_NE(recordingSourceProblem(s.config), "");
    EXPECT_NE(SentinelServerApp::requiredRecordingProblem(s.config), "");
    EXPECT_FALSE(s.initialize());
  }
  s.config.recording.source = "roller";
  EXPECT_EQ(recordingSourceProblem(s.config), "");
  s.config.rollerShadow.enabled = false;
  EXPECT_NE(recordingSourceProblem(s.config), "");
  EXPECT_FALSE(s.initialize());
}

// Two invalidation/recovery cycles inside the 1 s
// re-seed throttle. The second request is coalesced and delivered at the
// deadline, so ordinary deltas find a ready book again (no upstream snapshot).
TEST_F(ShadowTest, JournalLiveFeedServerCoalescesReseedsInsideTheThrottle) {
  JournalServer s(*this);
  ASSERT_TRUE(s.initialize());
  ASSERT_TRUE(eventuallyQt([&] { return s.status("ready") != std::string::npos; }));
  const auto move = [&](int64_t ms, std::vector<std::array<std::string, 3>> levels) {
    json updates = json::array();
    for (const auto &[side, price, size] : levels)
      updates.push_back({{"side", side}, {"price_level", price}, {"new_quantity", size}});
    s.pepe->append(record(ms, json({{"channel", "l2_data"},
                                    {"events", json::array({{{"type", "update"},
                                                             {"product_id", "PEPE-USD"},
                                                             {"updates", updates}}})}})
                                  .dump()));
  };
  move(64000, {{"bid", "0.00000999", "0"}, {"bid", "0.00000980", "0"},
               {"offer", "0.00001001", "0"}, {"bid", "0.00001500", "10"},
               {"offer", "0.00001510", "10"}});
  ASSERT_TRUE(eventuallyQt([&] {
    const auto lost = s.status("aggregation_unavailable");
    return lost != std::string::npos && s.status("ready", lost + 1) != std::string::npos;
  }));
  const auto first = s.status("aggregation_unavailable");
  const auto recovered = s.status("ready", first + 1);
  move(65000, {{"bid", "0.00001500", "0"}, {"offer", "0.00001510", "0"},
               {"bid", "0.00002500", "10"}, {"offer", "0.00002510", "10"}});
  ASSERT_TRUE(eventuallyQt([&] {
    return s.status("aggregation_unavailable", recovered + 1) != std::string::npos;
  }));
  const auto second = s.status("aggregation_unavailable", recovered + 1);
  // Inside the throttle window of the first request.
  EXPECT_LT(s.books[second].at - s.books[first].at, 900ms);
  ASSERT_TRUE(eventuallyQt([&] { return s.status("ready", second + 1) != std::string::npos; }));
  const auto again = s.status("ready", second + 1);
  EXPECT_EQ(s.books[again].bids, 1u);
  EXPECT_EQ(s.books[again].asks, 1u);
  const auto updates = s.bookUpdates;
  s.pepe->append(record(66000, pepeLevel("offer", "0.00002520", "5")));
  ASSERT_TRUE(eventuallyQt([&] { return s.bookUpdates > updates; }));
  EXPECT_EQ(resnapshots.load(), 0);
}
// Admission is membership only, regardless of how many products are captured.
TEST_F(ShadowTest, JournalLiveFeedAdmissionAcceptsAllCapturedProducts) {
  JournalServer s(*this);
  s.config.rollerShadow.products = {"PEPE-USD", "ETH-USD", "SOL-USD", "DOGE-USD",
      "AVAX-USD", "FARTCOIN-USD", "ADA-USD", "LTC-USD", "LINK-USD"};
  ASSERT_TRUE(s.initialize());
  auto &server = ShadowServerTestAccess::server(*s.app);
  using Admission = SentinelStreamServer::FeedAdmission;
  for (const auto& product : s.config.rollerShadow.products)
    EXPECT_EQ(server.notifyClientSubscribed(product), Admission::Accepted) << product;
  EXPECT_EQ(server.notifyClientSubscribed("XRP-USD"), Admission::InvalidProduct);
  EXPECT_EQ(s.metrics().find("sentinel_mdc_"), std::string::npos);
}
// Candles of a journal product close on its journal
// time only. Two production models are stepped every 250 ms; one
// gets every record on time, the other loses the fan-out at +50 s without
// noticing (capture journals trades at +55 s and +65 s; the wall clock passes
// +60 s) and recovers the journal gap at +80 s. Closed 1 s / 1 m / 5 m bars are
// unique, ordered and identical.
struct JournalCandles {
  ServerConfig config;
  QTemporaryDir temp;
  struct Cwd {
    QString old = QDir::currentPath();
    ~Cwd() { QDir::setCurrent(old); }
  } cwd;
  std::unique_ptr<ServerDataModel> steady, outage;
  static constexpr int64_t T0 = 1'800'000'000'000 / 300'000 * 300'000;
  struct Rec { int64_t receiveMs; std::optional<Trade> trade; };
  std::vector<Rec> journal;
  JournalCandles() {
    static int argc = 1;
    static char name[] = "test_shadow";
    static char *argv[] = {name, nullptr};
    if (!QCoreApplication::instance())
      static QCoreApplication app(argc, argv);
    EXPECT_TRUE(QDir::setCurrent(temp.path()));
    config.defaultSymbols = {"PEPE-USD"};
    config.rollerShadow.products = {"PEPE-USD"};
    config.chart.timeframesMs = {1000, 60000, 300000};
    steady = std::make_unique<ServerDataModel>(config);
    outage = std::make_unique<ServerDataModel>(config);
  }
  // Capture journals a heartbeat every second and each trade 80 ms after its
  // exchange time; the tap hands over the watermark once per journal second.
  void record(std::vector<std::pair<int64_t, double>> trades, int64_t until) {
    for (int64_t s = 0; s <= until; s += 1000)
      journal.push_back({T0 + s + 120, std::nullopt});
    for (const auto &[ms, price] : trades)
      journal.push_back({T0 + ms + 80, Trade{std::chrono::system_clock::time_point(
                                                 std::chrono::milliseconds(T0 + ms)),
                                             "PEPE-USD", std::to_string(ms),
                                             AggressorSide::Buy, price, 1.0}});
    std::stable_sort(journal.begin(), journal.end(),
                     [](const Rec &a, const Rec &b) { return a.receiveMs < b.receiveMs; });
  }
  static void deliver(ServerDataModel &m, const Rec &r, int64_t &sentSecond) {
    if (r.trade)
      m.onTrade(*r.trade);
    if (r.receiveMs / 1000 > sentSecond) {
      sentSecond = r.receiveMs / 1000;
      m.onFeedWatermark("PEPE-USD", r.receiveMs);
    }
  }
  // Outage: records received in (stallFrom, recoverAt) reach `outage` only at
  // recoverAt (detection plus journal catch-up), in order.
  void run(int64_t stallFrom, int64_t recoverAt, int64_t end) {
    size_t a = 0, b = 0;
    int64_t sentA = INT64_MIN, sentB = INT64_MIN;
    for (int64_t now = T0; now <= T0 + end; now += 250) {
      for (; a < journal.size() && journal[a].receiveMs <= now; ++a)
        deliver(*steady, journal[a], sentA);
      const bool stalled = now > T0 + stallFrom && now < T0 + recoverAt;
      for (; !stalled && b < journal.size() && journal[b].receiveMs <= now; ++b)
        deliver(*outage, journal[b], sentB);
    }
  }
  void expectIdentical() {
    for (const int64_t tf : {1000, 60000, 300000}) {
      const auto x = steady->getHistory("PEPE-USD", tf, 100000);
      const auto y = outage->getHistory("PEPE-USD", tf, 100000);
      ASSERT_FALSE(x.empty()) << tf;
      // Contiguous from the first trade on: quiet buckets are carried, a
      // trade ahead of the watermark leaves no hole.
      for (size_t i = 1; i < y.size(); ++i)
        EXPECT_EQ(y[i - 1].timestamp_ms + tf, y[i].timestamp_ms) << tf << " at " << i;
      ASSERT_EQ(x.size(), y.size()) << tf;
      for (size_t i = 0; i < x.size(); ++i)
        EXPECT_EQ(std::tie(x[i].timestamp_ms, x[i].open, x[i].high, x[i].low, x[i].close,
                           x[i].volume, x[i].count),
                  std::tie(y[i].timestamp_ms, y[i].open, y[i].high, y[i].low, y[i].close,
                           y[i].volume, y[i].count))
            << tf << " at " << i;
    }
  }
};
TEST(JournalLiveFeedModel, DelayedOutageDetectionKeepsCandlesIdentical) {
  JournalCandles c;
  c.record({{10'000, 1.0}, {40'000, 2.0}, {55'000, 3.0}, {65'000, 2.5},
            {150'000, 4.0}, {200'000, 5.0}, {301'000, 6.0}},
           420'000);
  c.run(50'000, 80'000, 420'000);
  c.expectIdentical();
  // The minute the stall straddled holds both of its trades, once.
  const auto minutes = c.outage->getHistory("PEPE-USD", 60000, 100);
  ASSERT_GE(minutes.size(), 2u);
  EXPECT_EQ(minutes[0].timestamp_ms, JournalCandles::T0);
  EXPECT_EQ(minutes[0].count, 3u); // 10 s, 40 s, 55 s
  EXPECT_EQ(minutes[1].count, 1u); // 65 s
}
// Heartbeats alone advance journal time: a product with no trades still
// closes its bars on time (one watermark lag), not on this process's clock.
TEST(JournalLiveFeedModel, HeartbeatsCloseBarsWithoutTrades) {
  JournalCandles c;
  c.record({{10'000, 1.0}}, 130'000);
  int64_t sent = INT64_MIN;
  for (const auto &r : c.journal)
    JournalCandles::deliver(*c.steady, r, sent);
  const auto minutes = c.steady->getHistory("PEPE-USD", 60000, 100);
  ASSERT_EQ(minutes.size(), 2u); // 0..1 m closed at 129.12 s; 2 m is open
  EXPECT_EQ(minutes[0].count, 1u);
  EXPECT_EQ(minutes[1].count, 0u); // carried quiet minute
  EXPECT_EQ(minutes[1].close, 1.0);
  const auto seconds = c.steady->getHistory("PEPE-USD", 1000, 1000);
  ASSERT_FALSE(seconds.empty());
  EXPECT_EQ(seconds.front().timestamp_ms, JournalCandles::T0 + 10'000);
  // Last journal record 130.12 s, lag 1 s: seconds through 128 are closed.
  EXPECT_EQ(seconds.back().timestamp_ms, JournalCandles::T0 + 128'000);
  // A late trade for a bucket journal time already closed never reopens it.
  c.steady->onTrade(Trade{std::chrono::system_clock::time_point(
                              std::chrono::milliseconds(JournalCandles::T0 + 50'000)),
                          "PEPE-USD", "late", AggressorSide::Buy, 9.0, 1.0});
  c.steady->onFeedWatermark("PEPE-USD", JournalCandles::T0 + 250'000);
  const auto after = c.steady->getHistory("PEPE-USD", 60000, 100);
  ASSERT_EQ(after.size(), 4u);
  for (size_t i = 0; i < after.size(); ++i) {
    EXPECT_EQ(after[i].timestamp_ms, JournalCandles::T0 + int64_t(i) * 60'000) << i;
    EXPECT_NE(after[i].high, 9.0) << i;
  }
}
// A trade closes the quiet buckets before it at once, without waiting for
// the next watermark (which lags receive time by kJournalCandleLagMs).
TEST(JournalLiveFeedModel, TradeClosesQuietBucketsBeforeTheNextWatermark) {
  JournalCandles c;
  c.record({{10'000, 1.0}}, 130'000);
  int64_t sent = INT64_MIN;
  for (const auto &r : c.journal)
    JournalCandles::deliver(*c.steady, r, sent);
  ASSERT_EQ(c.steady->getHistory("PEPE-USD", 60000, 100).size(), 2u); // 2 m is open
  c.steady->onTrade(Trade{std::chrono::system_clock::time_point(
                              std::chrono::milliseconds(JournalCandles::T0 + 185'000)),
                          "PEPE-USD", "next", AggressorSide::Buy, 2.0, 1.0});
  const auto minutes = c.steady->getHistory("PEPE-USD", 60000, 100);
  ASSERT_EQ(minutes.size(), 3u);
  EXPECT_EQ(minutes[2].timestamp_ms, JournalCandles::T0 + 120'000);
  EXPECT_EQ(minutes[2].count, 0u); // carried quiet minute
  EXPECT_EQ(c.steady->getHistory("PEPE-USD", 1000, 1000).back().timestamp_ms,
            JournalCandles::T0 + 184'000);
}
} // namespace

TEST_F(ShadowTest, JournalTapAnchorAtDurableTipRestoresWholeBookWithoutReplay) {
  serve(); tapModel();
  writer->append(record(0,snapshot()));
  for(int t=1;t<=900;++t)
    writer->append(record(t*1000,t==800 ? offer("100007","11") : heartbeat()));
  writer->flush(); start();
  ASSERT_TRUE(eventually([&]{return modelCount("snapshot")==1;}));
  const auto expected=batchBook();
  shadow.reset();
  {
    std::lock_guard lock(modelMutex); modelEvents.clear();
  }
  {
    std::lock_guard lock(mutex); applied.clear();
  }
  start();
  ASSERT_TRUE(eventually([&]{return modelCount("snapshot")==1;}));
  EXPECT_TRUE(shadow->running(Product));
  EXPECT_EQ(count(),0u); // exclusive restore at the handshake ceiling
  EXPECT_EQ(eventBook(modelLog("snapshot").front()),expected);
  EXPECT_TRUE(expected.second.contains(100007));
  EXPECT_EQ(modelCount("invalidate"),0u);
  EXPECT_EQ(modelCount("trade"),0u);
  writer->append(record(901000,offer("100008","13")));
  ASSERT_TRUE(eventually([&]{return updateAt(100008,13)!=std::string::npos;}));
  writer->flush();
  ASSERT_TRUE(eventually([&]{return count()==1;}));
  // The restored recorder is built through the same configure() as a cold
  // start: it must keep feeding the throughput counter.
  const std::string columns = "\nsentinel_recorder_columns_written_total";
  const double before = counter(columns);
  ASSERT_GE(before,0) << "columns counter is not registered after restore";
  for(int t=902;t<=1100;++t) writer->append(record(t*1000,heartbeat()));
  writer->flush();
  EXPECT_TRUE(eventually([&]{return counter(columns)>before;}));
  shadow.reset(); writer->close();
}
TEST_F(ShadowTest, JournalTapRestoresBatchRebuiltAnchor) {
  serve(); tapModel();
  writer->append(record(0,snapshot()));
  for(int t=1;t<=901;++t)
    writer->append(record(t*1000,t==800 ? offer("100009","17") : heartbeat()));
  writer->flush();
  // Batch/rebuild has no publisher; its state must still import into live Finals.
  roll({cfg.journalRoot,cfg.outputRoot,Product,Epoch,Epoch+86400000});
  start();
  ASSERT_TRUE(eventually([&]{return modelCount("snapshot")==1;}));
  EXPECT_EQ(count(),1u); // only the record after the 00:15 anchor
  EXPECT_EQ(eventBook(modelLog("snapshot").front()),batchBook());
  EXPECT_EQ(modelCount("invalidate"),0u);
  shadow.reset(); writer->close();
}

TEST_F(ShadowTest, AnchorFailureMetricRegisteredAtStartup) {
  start();
  EXPECT_TRUE(metrics->hasSeries("sentinel_roller_anchor_failures_total", {{"product", Product}}));
}

// ---------------------------------------------------------------------------
// Restart reconstruction of 100 ms and 1 s candles: the production graph
// rebuilds the newest 30 minutes from the journal at the first handshake,
// installs them before any trade and hands the journal position over exactly.
// ---------------------------------------------------------------------------
namespace {
std::string isoAt(int64_t ms) {
  const int64_t t = Epoch + ms;
  const time_t s = static_cast<time_t>(t / 1000);
  tm g{};
  gmtime_r(&s, &g);
  char buf[40];
  std::snprintf(buf, sizeof buf, "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
                g.tm_year + 1900, g.tm_mon + 1, g.tm_mday, g.tm_hour, g.tm_min,
                g.tm_sec, int(t % 1000));
  return buf;
}
json pepeTrade(int64_t exchangeMs, const std::string &id,
               const std::string &price = "0.00001000") {
  return {{"trade_id", id},          {"product_id", "PEPE-USD"},
          {"price", price},          {"size", "1000"},
          {"side", "BUY"},           {"time", isoAt(exchangeMs)}};
}
std::string pepeTrades(const std::vector<json> &list,
                       const char *type = "update") {
  return json({{"channel", "market_trades"},
               {"events", json::array({{{"type", type}, {"trades", list}}})}})
      .dump();
}
// One trade received 250 ms after its exchange time.
capture::Record tradeAt(int64_t ms, const std::string &id,
                        const std::string &price = "0.00001000") {
  return record(ms, pepeTrades({pepeTrade(ms - 250, id, price)}));
}
std::string priceOf(int i) {
  char buf[16];
  std::snprintf(buf, sizeof buf, "0.0000%04d", 1000 + i % 17);
  return buf;
}
// A capture reconnect: transport down/up, a book snapshot and a market_trades
// snapshot repeating the given trades.
void resend(testsupport::SequencedWriter &w, int64_t ms, const std::vector<json> &list) {
  w.append(lifecycle(ms, capture::Kind::TransportDown));
  w.append(lifecycle(ms, capture::Kind::TransportUp));
  w.append(record(ms, pepeSnapshot()));
  w.append(record(ms, pepeTrades(list, "snapshot")));
}
// Uninterrupted path over the whole journal: reader -> feed -> aggregator,
// one lagged watermark per journal second (the model's own rule).
struct CandleReference {
  TimeframeAggregator aggregator;
  explicit CandleReference(const std::string &root,
                           const std::vector<int64_t> &tfs = {100, 1000, 60000})
      : aggregator(tfs, {{100, 60000}, {1000, 10000}}) {
    JournalReader reader(root, "PEPE-USD");
    JournalFeed feed("PEPE-USD");
    feed.onTrade = [this](const Trade &t) { aggregator.onTrade(t); };
    int64_t sent = INT64_MIN;
    JournalRecord r;
    while (reader.next(r)) {
      feed.apply(r);
      const int64_t ms = r.record.time.systemNs / 1000000;
      if (ms / 1000 > sent) {
        sent = ms / 1000;
        aggregator.advance("PEPE-USD", ms - ServerDataModel::kJournalCandleLagMs);
      }
    }
  }
};
// Closed bars of the model at or after fromMs equal the reference's, bar for
// bar, up to the model's newest closed bar. Returns the bars compared.
size_t expectSameBars(const ServerDataModel &m, const CandleReference &ref,
                      int64_t fromMs) {
  size_t compared = 0;
  for (const int64_t tf : {int64_t{100}, int64_t{1000}}) {
    const auto got = m.getHistory("PEPE-USD", tf, 100000);
    const auto all = ref.aggregator.getHistory("PEPE-USD", tf, 100000);
    EXPECT_FALSE(got.empty()) << tf;
    if (got.empty())
      continue;
    const int64_t from = std::max(fromMs, got.front().timestamp_ms);
    std::vector<OHLCVBar> mine, want;
    for (const auto &b : got)
      if (b.timestamp_ms >= from)
        mine.push_back(b);
    for (const auto &b : all)
      if (b.timestamp_ms >= from && b.timestamp_ms <= got.back().timestamp_ms)
        want.push_back(b);
    EXPECT_EQ(mine.size(), want.size()) << tf;
    for (size_t i = 0; i < std::min(mine.size(), want.size()); ++i) {
      EXPECT_EQ(std::tie(mine[i].timestamp_ms, mine[i].open, mine[i].high,
                         mine[i].low, mine[i].close, mine[i].volume,
                         mine[i].count),
                std::tie(want[i].timestamp_ms, want[i].open, want[i].high,
                         want[i].low, want[i].close, want[i].volume,
                         want[i].count))
          << tf << " at " << i;
      if (::testing::Test::HasFailure())
        return compared;
    }
    compared += mine.size();
  }
  return compared;
}
// Captures the log for one test; restores the previous handler at scope end.
struct LogCapture {
  LogCapture() {
    clear();
    logcapture::previous = qInstallMessageHandler(logcapture::handler);
  }
  ~LogCapture() { qInstallMessageHandler(logcapture::previous); }
  static void clear() {
    std::lock_guard lock(logcapture::mutex);
    logcapture::lines.clear();
  }
  static size_t count(const std::string &text) {
    std::lock_guard lock(logcapture::mutex);
    return std::count_if(logcapture::lines.begin(), logcapture::lines.end(),
                         [&](const auto &l) { return l.find(text) != std::string::npos; });
  }
  static std::string line(const std::string &text) {
    std::lock_guard lock(logcapture::mutex);
    for (const auto &l : logcapture::lines)
      if (l.find(text) != std::string::npos)
        return l;
    return {};
  }
};
// Corrupt an already-applied cursor while capture keeps journaling during EOF.
// The eight-second eventual bound exposes repeated reconnects without hanging.
TEST_F(ShadowTest, CorruptReconnectCursorInvalidatesOnceAndContinues) {
  LogCapture logs;
  initial();
  start();
  ASSERT_TRUE(eventually([&] { return count() == 64; }));
  writer->append(record(64000));
  writer->flush();
  ASSERT_TRUE(eventually([&] { return count() == 65; }));
  JournalPos cursor;
  { std::lock_guard lock(mutex); cursor = applied.back(); }
  fanout.reset();
  const fs::path sealed = writer->currentPath().toStdString();
  writer->sealSegment();
  corruptOrdinal(sealed, cursor.block);
  for (int t = 65; t <= 185; ++t)
    writer->append(record(t * 1000, t == 180 ? snapshot() : offer("100002", "4")));
  writer->flush();
  startFanout();
  writer->append(record(186000));
  writer->flush();
  const bool progressed = eventually([&] { return count() == 187; });
  shadow.reset();
  EXPECT_TRUE(progressed) << "cursor-unavailable retries="
      << LogCapture::count("error=resume cursor unavailable in journal");
  EXPECT_EQ(LogCapture::count("Shadow journal invalidated product=BTC-USD reason=journal boundary"), 2u);
  EXPECT_TRUE(has("sentinel_roller_invalidations_total{product=\"BTC-USD\"} 2"));
  std::lock_guard lock(mutex);
  const auto less = [](const JournalPos &a, const JournalPos &b) {
    return std::tie(a.run, a.block, a.record) < std::tie(b.run, b.block, b.record);
  };
  const std::set<JournalPos, decltype(less)> unique(applied.begin(), applied.end());
  EXPECT_EQ(unique.size(), applied.size());
}
TEST_F(ShadowTest, CorruptCursorDuringDetachedReplayRetainsTheFirstSuccessor) {
  LogCapture logs;
  initial();
  std::atomic<bool> atCursor{false}, release{false};
  JournalPos cursor;
  const auto observe = cfg.observeForTest;
  cfg.observeForTest = [&](const JournalRecord& r, bool didApply) {
    observe(r, didApply);
    if (didApply && r.record.time.systemNs / 1'000'000 == Epoch+63000) {
      cursor = r.pos;
      atCursor = true;
      while (!release) std::this_thread::sleep_for(1ms);
    }
  };
  start();
  const auto stopWorker = qScopeGuard([&] { release = true; shadow.reset(); });
  ASSERT_TRUE(eventually([&] { return atCursor.load(); }));
  const fs::path sealed = writer->currentPath().toStdString();
  writer->sealSegment();
  corruptOrdinal(sealed, cursor.block);
  for (int t = 64; t <= 125; ++t)
    writer->append(record(t*1000, t == 120 ? snapshot() : offer("100002", "4")));
  writer->flush();
  release = true;
  ASSERT_TRUE(eventually([&] { return count() == 126; }));
  shadow.reset();
  EXPECT_EQ(LogCapture::count("Roller resume cursor gap product=BTC-USD"), 1u);
  EXPECT_TRUE(has("sentinel_roller_invalidations_total{product=\"BTC-USD\"} 2"));
  EXPECT_TRUE(has("sentinel_roller_shadow_setup_failures_total{product=\"BTC-USD\"} 0"));
}

// Call after joining the worker: every journal position must appear once, in order.
void expectAppliedJournal(ShadowTest& t) {
  JournalReader reader(t.cfg.journalRoot, Product);
  JournalRecord r;
  std::vector<JournalPos> expected;
  while (reader.next(r)) expected.push_back(r.pos);
  EXPECT_EQ(t.applied, expected);
}

TEST_F(ShadowTest, ReconnectRetryLimitKeepsProbingAndRecoversWithoutReplay) {
  LogCapture logs;
  cfg.maxFailuresWithoutProgress = 4;
  cfg.failureCooldown = 120ms;
  initial();
  start();
  const auto stopWorker = qScopeGuard([&] { shadow.reset(); });
  ASSERT_TRUE(eventually([&] { return count() == 64; }));
  writer->append(record(64000)); writer->flush();
  ASSERT_TRUE(eventually([&] { return count() == 65; }));
  fanout.reset();
  ASSERT_TRUE(eventually([&] {
    return LogCapture::count("Shadow roller retry product=BTC-USD") >= 6;
  }));
  EXPECT_EQ(LogCapture::count("Shadow roller retry limit reached product=BTC-USD"), 1u);
  EXPECT_TRUE(has("sentinel_roller_shadow_retry_exhausted{product=\"BTC-USD\"} 1"));
  EXPECT_FALSE(shadow->running(Product));
  // A successful handshake without newer committed history cannot clear exhaustion.
  startFanout();
  writer->append(record(65000)); writer->flush();
  ASSERT_TRUE(eventually([&] { return count() == 66; }));
  EXPECT_TRUE(has("sentinel_roller_shadow_retry_exhausted{product=\"BTC-USD\"} 1"));
  EXPECT_EQ(LogCapture::count("Shadow roller retry budget recovered product=BTC-USD"), 0u);
  for (int t = 66; t <= 125; ++t) writer->append(record(t*1000));
  writer->flush();
  ASSERT_TRUE(eventually([&] { return count() == 126; }));
  ASSERT_TRUE(eventually([&] {
    return has("sentinel_roller_shadow_retry_exhausted{product=\"BTC-USD\"} 0");
  }));
  shadow.reset();
  expectAppliedJournal(*this);
  EXPECT_EQ(LogCapture::count("Shadow roller retry budget recovered product=BTC-USD"), 1u);
  EXPECT_EQ(LogCapture::count("Shadow roller retry limit reached product=BTC-USD"), 1u);
}

TEST_F(ShadowTest, RetryLimitCountsChangingFailuresAndKeepsSlowProbes) {
  LogCapture logs;
  initial();
  cfg.maxFailuresWithoutProgress = 4;
  cfg.retryMin = cfg.retryMax = 10ms;
  cfg.failureCooldown = 120ms;
  const auto checkpoint = root / "shadow" / Product / "roller.json";
  fs::create_directories(checkpoint.parent_path());
  std::ofstream(checkpoint) << "{";
  unsigned attempts = 0;
  cfg.nowForTest = [&] {
    // Alternate parse and type errors: neither budget nor probe cadence resets.
    std::ofstream(checkpoint) << (++attempts % 2 ? "{\"committedThroughMs\":\"bad\"}" : "{");
    return std::chrono::steady_clock::now();
  };
  start();
  const auto stopWorker = qScopeGuard([&] { shadow.reset(); });
  ASSERT_TRUE(eventually([&] {
    return LogCapture::count("Shadow roller retry product=BTC-USD") >= 6;
  }));
  shadow.reset();
  const auto error = LogCapture::line("Shadow roller retry limit reached");
  EXPECT_NE(error.find("failures=4"), std::string::npos);
  EXPECT_NE(error.find("action=continue_cooldown_probes retryMs=120"), std::string::npos);
  EXPECT_EQ(LogCapture::count("consecutive=1 retryMs=10"), 3u);
  EXPECT_GE(LogCapture::count("consecutive=1 retryMs=120"), 3u);
  EXPECT_EQ(LogCapture::count("Shadow roller retry limit reached"), 1u);
  EXPECT_TRUE(has("sentinel_roller_shadow_retry_exhausted{product=\"BTC-USD\"} 1"));
  EXPECT_EQ(count(), 0u);
}

TEST_F(ShadowTest, PreHandshakeCaptureOutageBeyondRetryBudgetSelfHeals) {
  LogCapture logs;
  initial();
  fanout.reset();
  cfg.maxFailuresWithoutProgress = 4;
  cfg.failureCooldown = 120ms;
  start();
  const auto stopWorker = qScopeGuard([&] { shadow.reset(); });
  ASSERT_TRUE(eventually([&] {
    return LogCapture::count("Shadow roller retry product=BTC-USD") >= 6;
  }));
  EXPECT_EQ(count(), 0u); // no handshake or applied cursor before exhaustion
  EXPECT_TRUE(has("sentinel_roller_shadow_retry_exhausted{product=\"BTC-USD\"} 1"));
  EXPECT_EQ(LogCapture::count("Shadow roller retry limit reached product=BTC-USD"), 1u);
  startFanout();
  // Cross the next minute fence so recovery includes a durable checkpoint.
  for (int t = 64; t <= 125; ++t) writer->append(record(t*1000));
  writer->flush();
  ASSERT_TRUE(eventually([&] { return count() == 126; }));
  ASSERT_TRUE(eventually([&] {
    return has("sentinel_roller_shadow_retry_exhausted{product=\"BTC-USD\"} 0");
  }));
  shadow.reset();
  expectAppliedJournal(*this);
  EXPECT_EQ(LogCapture::count("Shadow roller retry budget recovered product=BTC-USD"), 1u);
  EXPECT_EQ(LogCapture::count("Shadow roller retry limit reached product=BTC-USD"), 1u);
}

TEST_F(ShadowTest, MissingJournalBeyondRetryBudgetSelfHealsWithoutReplay) {
  LogCapture logs;
  initial();
  cfg.maxFailuresWithoutProgress = 4;
  cfg.failureCooldown = 120ms;
  start();
  const auto stopWorker = qScopeGuard([&] { shadow.reset(); });
  ASSERT_TRUE(eventually([&] { return count() == 64; }));
  publish = false;
  for (int t = 64; t <= 125; ++t) writer->append(record(t*1000));
  writer->flush();
  fs::rename(root / "raw", root / "unmounted");
  fanout->publish(0, {capture::JournalEventKind::Durable, durable.runId,
                      durable.block, durable.record, true, {}});
  fanout->publish(0, {capture::JournalEventKind::Retract, durable.runId,
                      durable.block, durable.record, true, {}});
  ASSERT_TRUE(eventually([&] {
    return LogCapture::count("Shadow roller retry product=BTC-USD") >= 6;
  }));
  EXPECT_EQ(count(), 64u);
  EXPECT_TRUE(has("sentinel_roller_shadow_retry_exhausted{product=\"BTC-USD\"} 1"));
  fs::rename(root / "unmounted", root / "raw");
  publish = true;
  ASSERT_TRUE(eventually([&] { return count() == 126; }));
  ASSERT_TRUE(eventually([&] {
    return has("sentinel_roller_shadow_retry_exhausted{product=\"BTC-USD\"} 0");
  }));
  shadow.reset();
  expectAppliedJournal(*this);
  EXPECT_EQ(LogCapture::count("Shadow roller retry limit reached product=BTC-USD"), 1u);
  EXPECT_EQ(LogCapture::count("Shadow roller retry budget recovered product=BTC-USD"), 1u);
}

TEST_F(ShadowTest, RetryLimitLeavesOtherProductConsuming) {
  LogCapture logs;
  fanout.reset();
  fanoutMetrics = std::make_unique<metrics::MetricsRegistry>();
  capture::FanoutConfig fc;
  fc.socketPath = QString::fromStdString(cfg.socketPath);
  fanout = std::make_unique<capture::CaptureFanout>(
      fc, std::vector<std::string>{Product, "ETH-USD"}, *fanoutMetrics, [](const auto&) {});
  capture::WriterConfig wc;
  wc.root = QString::fromStdString(cfg.journalRoot); wc.symbol = "ETH-USD";
  wc.onJournal = [&](const auto& e) { fanout->publish(1, e); };
  testsupport::SequencedWriter eth(wc, meta("ETH-USD"));
  initial();
  eth.append(record(0, snapshot("ETH-USD")));
  for (int t = 1; t <= 63; ++t) eth.append(record(t*1000));
  eth.flush();
  cfg.maxFailuresWithoutProgress = 4;
  cfg.failureCooldown = 120ms;
  const auto checkpoint = root / "shadow" / Product / "roller.json";
  fs::create_directories(checkpoint.parent_path());
  std::ofstream(checkpoint) << "{";
  std::atomic<unsigned> ethApplied{0};
  cfg.observeForTest = [&](const auto& r, bool didApply) {
    if (didApply && r.pos.product == "ETH-USD") ++ethApplied;
  };
  shadow = std::make_unique<ShadowRoller>(cfg, std::vector<std::string>{Product, "ETH-USD"}, *metrics);
  const auto stopWorker = qScopeGuard([&] { shadow.reset(); });
  ASSERT_TRUE(eventually([&] {
    return LogCapture::count("Shadow roller retry product=BTC-USD") >= 6;
  }));
  ASSERT_TRUE(eventually([&] { return ethApplied.load() == 64; }));
  for (int t = 64; t <= 125; ++t) eth.append(record(t*1000));
  eth.flush();
  ASSERT_TRUE(eventually([&] { return ethApplied.load() == 126; }));
  EXPECT_EQ(LogCapture::count("Shadow roller retry limit reached product=BTC-USD"), 1u);
  EXPECT_TRUE(has("sentinel_roller_shadow_retry_exhausted{product=\"BTC-USD\"} 1"));
  EXPECT_TRUE(has("sentinel_roller_shadow_retry_exhausted{product=\"ETH-USD\"} 0"));
  EXPECT_FALSE(shadow->running(Product));
  EXPECT_TRUE(shadow->running("ETH-USD"));
  EXPECT_TRUE(has("sentinel_roller_shadow_setup_failures_total{product=\"ETH-USD\"} 0"));
  shadow.reset();
}
// Restores owner_all on a directory even when an assertion fails.
struct ReadOnly {
  fs::path dir;
  explicit ReadOnly(fs::path d) : dir(std::move(d)) {
    fs::permissions(dir, fs::perms::owner_read | fs::perms::owner_exec);
  }
  void restore() { fs::permissions(dir, fs::perms::owner_all); }
  ~ReadOnly() { restore(); }
};
int64_t committedThrough(const fs::path &dir) {
  try {
    return load(dir / "roller.json").value("committedThroughMs", int64_t{0});
  } catch (const std::exception &) {
    return 0;
  }
}
// A restore-enabled production server: 100 ms, 1 s and 1 m served from RAM
// with the checked-in 30 min retention at 100 ms.
struct RestoreServer : JournalServer {
  explicit RestoreServer(ShadowTest &t, std::vector<std::string> products = {"PEPE-USD"})
      : JournalServer(t, std::move(products)) {
    config.chart.timeframesMs = {100, 1000, 60000};
    config.chart.historyBars = {{100, 18000}};
  }
  size_t broadcasts(const std::string &id) const {
    return std::count_if(trades.begin(), trades.end(),
                         [&](const Trade &x) { return x.trade_id == id; });
  }
  size_t retainedTradesAt(int64_t exchangeMs, double price) {
    return ShadowServerTestAccess::retainedTradesAt(model(), Epoch + exchangeMs, price);
  }
  bool has(const std::string &line) {
    return metrics().find(line + "\n") != std::string::npos;
  }
  // Capture's fan-out comes (back) up on the same socket.
  void startFanout() {
    t.fanoutMetrics = std::make_unique<metrics::MetricsRegistry>();
    capture::FanoutConfig fc;
    fc.socketPath = QString::fromStdString(t.cfg.socketPath);
    t.fanout = std::make_unique<capture::CaptureFanout>(
        fc, std::vector<std::string>{"PEPE-USD"}, *t.fanoutMetrics,
        [this](const auto &) { ++t.resnapshots; });
  }
  std::vector<std::string> ids() const {
    std::vector<std::string> out;
    for (const auto &x : trades)
      out.push_back(x.trade_id);
    return out;
  }
};
std::map<std::string, std::string> anchors(const fs::path &root) {
  std::map<std::string, std::string> result;
  if (fs::exists(root))
    for (const auto &e : fs::recursive_directory_iterator(root))
      if (e.path().extension() == ".anchor") {
        std::ifstream in(e.path(), std::ios::binary);
        result[fs::relative(e.path(), root).string()] = {
            std::istreambuf_iterator<char>(in), {}};
      }
  return result;
}
// Boundary of an anchor from its path (<product>/anchors/<UTC day>/<HHmm>.anchor).
int64_t anchorBoundaryMs(const std::string &name) {
  const fs::path p(name);
  const auto day = p.parent_path().filename().string();
  const auto hhmm = p.stem().string();
  return parseTime(day + "T" + hhmm.substr(0, 2) + ":" + hhmm.substr(2, 2) + ":00Z");
}
using Anchors = std::map<std::string, std::string>;
// Problems comparing every anchor through boundaryMs: the same set on both
// sides, byte-equal, and the required boundary present on both. Empty = equal.
std::vector<std::string> anchorProblems(const Anchors &served, const Anchors &bypass, int64_t boundaryMs,
                                        int64_t requiredMs) {
  std::vector<std::string> out;
  const auto upTo = [&](const Anchors &a) {
    Anchors r;
    for (const auto &[name, bytes] : a)
      if (anchorBoundaryMs(name) <= boundaryMs)
        r.emplace(name, bytes);
    return r;
  };
  const auto x = upTo(served), y = upTo(bypass);
  for (const auto &[name, bytes] : x) {
    const auto it = y.find(name);
    if (it == y.end())
      out.push_back("missing in bypass: " + name);
    else if (it->second != bytes)
      out.push_back("bytes differ: " + name);
  }
  for (const auto &[name, bytes] : y)
    if (!x.contains(name))
      out.push_back("missing in served: " + name);
  for (const auto *side : {&x, &y})
    if (std::none_of(side->begin(), side->end(),
                     [&](const auto &e) { return anchorBoundaryMs(e.first) == requiredMs; }))
      out.push_back("required anchor missing at " + std::to_string(requiredMs));
  return out;
}
// The recorder's output equals a batch roll of the same journal through the
// served checkpoint. Its anchors through the served checkpoint's last
// quarter-hour fence (the required one included) equal those of a served
// replay of that journal with the rebuild switched off, which is run until it
// has written the anchor at that fence (atomically renamed) and committed
// through it (batch anchors carry no tap book, so they are not
// byte-comparable).
void expectRecorderMatchesBatch(ShadowTest &t, JournalServer &s, int64_t requiredMs) {
  const auto dir = t.root / "shadow" / "PEPE-USD";
  const auto committed = committedThrough(dir);
  ASSERT_GT(committed, requiredMs);
  roll({t.cfg.journalRoot, t.root / "batch", "PEPE-USD", Epoch, committed});
  EXPECT_TRUE(contents(t.cfg.outputRoot) == contents(t.root / "batch"));
  const auto served = anchors(t.cfg.outputRoot);
  int64_t boundary = INT64_MIN;
  for (const auto &[name, bytes] : served)
    if (anchorBoundaryMs(name) < committed)
      boundary = std::max(boundary, anchorBoundaryMs(name));
  ASSERT_GE(boundary, requiredMs);
  s.config.rollerShadow.outputRoot = (t.root / "bypass").string();
  s.config.rollerShadow.candleRestoreForTest = false;
  ASSERT_TRUE(s.initialize());
  const auto bypassDir = t.root / "bypass" / "PEPE-USD";
  ASSERT_TRUE(eventuallyQt([&] {
    const auto b = anchors(t.root / "bypass");
    return committedThrough(bypassDir) >= boundary &&
           std::any_of(b.begin(), b.end(), [&](const auto &e) { return anchorBoundaryMs(e.first) == boundary; });
  }, 60s)) << "bypassed replay never passed the fence at " << boundary;
  s.app.reset();
  const auto bypass = anchors(t.root / "bypass");
  const auto problems = anchorProblems(served, bypass, boundary, requiredMs);
  EXPECT_TRUE(problems.empty()) << ::testing::PrintToString(problems);
  // The comparison itself fails when the required anchor is gone or altered.
  for (const bool drop : {true, false}) {
    auto broken = bypass;
    for (auto it = broken.begin(); it != broken.end(); ++it)
      if (anchorBoundaryMs(it->first) == requiredMs) {
        if (drop)
          broken.erase(it);
        else
          it->second.back() ^= 1;
        break;
      }
    EXPECT_FALSE(anchorProblems(served, broken, boundary, requiredMs).empty()) << (drop ? "drop" : "alter");
  }
}
} // namespace

// The restart path end to end: 35 min of one trade per second crossing an
// hour (the rebuild reads both files), a checkpointed first process, a
// restart. The second process installs the window before its first trade and
// then extends it live exactly like an uninterrupted run.
TEST_F(ShadowTest, CandleRestoreAfterRestartAcrossAnHourMatchesUninterruptedBars) {
  LogCapture logs;
  RestoreServer s(*this);
  for (int t = 70; t < 1800; t += 10)
    s.pepe->append(record(t * 1000));
  int id = 0;
  for (int t = 1800; t <= 3605; ++t, ++id)
    s.pepe->append(tradeAt(t * 1000, "t" + std::to_string(id), priceOf(id)));
  s.pepe->flush();
  ASSERT_TRUE(s.initialize());
  const auto dir = root / "shadow" / "PEPE-USD";
  ASSERT_TRUE(eventuallyQt([&] { return committedThrough(dir) >= Epoch + 3540000; }));
  s.app.reset();
  logs.clear();
  s.trades.clear();
  s.books.clear();
  ASSERT_TRUE(s.initialize());
  std::optional<bool> readyAtFirstTrade;
  QObject::connect(&s.model(), &ServerDataModel::tradeBroadcast, [&](const Trade &) {
    if (!readyAtFirstTrade)
      readyAtFirstTrade = s.model().candleHistoryReady("PEPE-USD");
  });
  ASSERT_TRUE(eventuallyQt([&] {
    return LogCapture::count("Candle history ready symbol=PEPE-USD restored=complete") == 1;
  }));
  const auto restored = LogCapture::line("Candle history restored product=PEPE-USD");
  EXPECT_NE(restored.find("outcome=complete"), std::string::npos) << restored;
  EXPECT_NE(restored.find("files=2"), std::string::npos) << restored;
  EXPECT_TRUE(s.model().candleHistoryReady("PEPE-USD"));
  EXPECT_TRUE(s.trades.empty()); // nothing at or before the ceiling is replayed
  const int64_t windowStart = Epoch + 3605000 - kRestoreWindowMs;
  {
    CandleReference ref(cfg.journalRoot);
    EXPECT_GT(expectSameBars(s.model(), ref, windowStart), 18000u);
  }
  ASSERT_TRUE(eventuallyQt([&] {
    return LogCapture::count("Journal live seed product=PEPE-USD") >= 1;
  }));
  for (int t = 3606; t <= 3640; ++t, ++id)
    s.pepe->append(tradeAt(t * 1000, "t" + std::to_string(id), priceOf(id)));
  s.pepe->flush();
  ASSERT_TRUE(eventuallyQt([&] {
    const auto h = s.model().getHistory("PEPE-USD", 1000, 1);
    return !h.empty() && h.back().timestamp_ms >= Epoch + 3638000;
  }));
  ASSERT_TRUE(readyAtFirstTrade.has_value());
  EXPECT_TRUE(*readyAtFirstTrade);
  EXPECT_EQ(s.trades.size(), 35u);
  CandleReference ref(cfg.journalRoot);
  expectSameBars(s.model(), ref, windowStart);
  EXPECT_EQ(LogCapture::count("Candle history restored product=PEPE-USD"), 1u);
  EXPECT_EQ(LogCapture::count("Candle history ready symbol=PEPE-USD"), 1u);
  EXPECT_TRUE(s.has("sentinel_candle_history_warming{product=\"PEPE-USD\"} 0"));
  EXPECT_TRUE(s.has("sentinel_candle_history_restore_failures_total{product=\"PEPE-USD\"} 0"));
  EXPECT_TRUE(s.has("sentinel_candle_history_restore_partial_total{product=\"PEPE-USD\"} 0"));
}

// A journal younger than the window has no bar before it: the rebuild is
// partial, installed anyway (Q2') and the product is ready.
TEST_F(ShadowTest, CandleRestorePartialWindowIsInstalledAndReady) {
  LogCapture logs;
  RestoreServer s(*this);
  for (int t = 64; t <= 120; ++t)
    s.pepe->append(tradeAt(t * 1000, "p" + std::to_string(t), priceOf(t)));
  s.pepe->flush();
  ASSERT_TRUE(s.initialize());
  ASSERT_TRUE(eventuallyQt([&] {
    return LogCapture::count("Candle history ready symbol=PEPE-USD restored=partial") == 1;
  }));
  EXPECT_TRUE(s.trades.empty());
  const auto seconds = s.model().getHistory("PEPE-USD", 1000, 1000);
  ASSERT_FALSE(seconds.empty()); // installed, no live trade yet
  EXPECT_EQ(seconds.front().timestamp_ms, Epoch + 63000); // the first trade's second
  CandleReference ref(cfg.journalRoot);
  expectSameBars(s.model(), ref, 0);
  EXPECT_TRUE(s.has("sentinel_candle_history_restore_partial_total{product=\"PEPE-USD\"} 1"));
  EXPECT_TRUE(s.has("sentinel_candle_history_restore_failures_total{product=\"PEPE-USD\"} 0"));
  EXPECT_TRUE(s.has("sentinel_candle_history_warming{product=\"PEPE-USD\"} 0"));
}

// A capture file rotation while the rebuild reads: the file list is fixed at
// its start and `through` is the handshake ceiling. Trades journaled during the
// read reach the model exactly once, after the install; none at or before
// `through` does.
TEST_F(ShadowTest, CandleRestoreHandsOverExactlyAcrossARotationDuringTheRead) {
  LogCapture logs;
  RestoreServer s(*this);
  for (int t = 64; t <= 400; ++t)
    s.pepe->append(tradeAt(t * 1000, "h" + std::to_string(t), priceOf(t)));
  s.pepe->flush();
  std::promise<void> entered, release;
  auto releasing = release.get_future().share();
  std::atomic<int> calls{0};
  s.config.rollerShadow.candleRestoreAfterRecordForTest =
      [&](const JournalRecord &, const std::atomic<bool> &) {
        if (calls++ == 0) {
          entered.set_value();
          releasing.wait();
        }
      };
  struct Unblock {
    std::promise<void> &release;
    bool done = false;
    void operator()() { if (!std::exchange(done, true)) release.set_value(); }
    ~Unblock() { (*this)(); }
  } unblock{release};
  ASSERT_TRUE(s.initialize());
  ASSERT_EQ(entered.get_future().wait_for(8s), std::future_status::ready);
  s.pepe->sealSegment();
  for (int t = 401; t <= 410; ++t)
    s.pepe->append(tradeAt(t * 1000, "late" + std::to_string(t), priceOf(t)));
  s.pepe->flush();
  unblock();
  ASSERT_TRUE(eventuallyQt([&] {
    return LogCapture::count("Candle history ready symbol=PEPE-USD restored=") == 1;
  }));
  ASSERT_TRUE(eventuallyQt([&] { return s.trades.size() >= 10; }));
  std::this_thread::sleep_for(100ms);
  QCoreApplication::processEvents();
  std::vector<std::string> ids;
  for (const auto &t : s.trades)
    ids.push_back(t.trade_id);
  std::vector<std::string> expected;
  for (int t = 401; t <= 410; ++t)
    expected.push_back("late" + std::to_string(t));
  EXPECT_EQ(ids, expected);
  EXPECT_NE(LogCapture::line("Candle history restored product=PEPE-USD").find("files=1"),
            std::string::npos);
  CandleReference ref(cfg.journalRoot);
  ASSERT_TRUE(eventuallyQt([&] {
    const auto h = s.model().getHistory("PEPE-USD", 1000, 1);
    return !h.empty() && h.back().timestamp_ms >= Epoch + 408000;
  }));
  expectSameBars(s.model(), ref, 0);
}

// Reconnect resends against a full gate (16,384 restored ids in the window):
// duplicate occurrences age those IDs out of the feed window, while the
// candle gate still protects them. The gate drops resent restored ids,
// counts only nonempty ids, and expires after exactly 16,384 delivered ones;
// a resend after that passes as without a restore.
TEST_F(ShadowTest, CandleRestoreGateDropsReconnectResendsUntilItExpires) {
  LogCapture logs;
  RestoreServer s(*this);
  const std::string aPrice = "0.00001077";
  for (int k = 0; k < 128; ++k) {
    std::vector<json> list;
    const int64_t ms = 100000 + k * 6000;
    for (int j = 0; j < 128; ++j) {
      const int n = k * 128 + j;
      list.push_back(pepeTrade(ms - 250, "a" + std::to_string(n),
                               n == 16383 ? aPrice : "0.00001000"));
    }
    s.pepe->append(record(ms, pepeTrades(list)));
  }
  // Minute 14 commits at the 16:00 minute fence, after the 15:00 anchor.
  for (int t = 870; t <= 965; t += 5)
    s.pepe->append(record(t * 1000));
  s.pepe->flush();
  ASSERT_TRUE(s.initialize());
  ASSERT_TRUE(eventuallyQt([&] {
    return LogCapture::count("Roller anchor written product=PEPE-USD boundaryMs=" +
                             std::to_string(Epoch + 900000)) == 1 &&
           committedThrough(root / "shadow" / "PEPE-USD") >= Epoch + 900000;
  }));
  s.app.reset();
  logs.clear();
  s.trades.clear();
  ASSERT_TRUE(s.initialize());
  ASSERT_TRUE(eventuallyQt([&] {
    return LogCapture::count("Journal live seed product=PEPE-USD") == 1 &&
           LogCapture::count("Candle history ready symbol=PEPE-USD") == 1;
  }));
  EXPECT_EQ(LogCapture::count("Roller anchor restored product=PEPE-USD"), 1u);
  EXPECT_NE(LogCapture::line("Candle history restored product=PEPE-USD").find("tradeIds=16384"),
            std::string::npos);
  // A duplicate storm fills the occurrence window, but advances the candle
  // gate only once. This explicitly exercises the gate's distinct contract.
  for (int k = 0; k < 128; ++k)
    s.pepe->append(record(966000 + k, pepeTrades(std::vector<json>(128,
        pepeTrade(966000 + k - 250, "storm")))));
  const json a = pepeTrade(862000 - 250, "a16383", aPrice);
  const auto deliveredOnce = [&](const std::string &id) {
    return eventuallyQt([&] { return s.broadcasts(id) == 1; });
  };
  // Resend of a restored id: dropped at the tap; a new id passes.
  resend(*s.pepe, 970000, {a});
  s.pepe->append(tradeAt(971000, "x", "0.00001055"));
  ASSERT_TRUE(deliveredOnce("x"));
  EXPECT_EQ(s.broadcasts("a16383"), 0u);
  EXPECT_EQ(s.retainedTradesAt(862000 - 250, 0.00001077), 0u);
  EXPECT_EQ(s.retainedTradesAt(971000 - 250, 0.00001055), 1u);
  // 256 empty ids: delivered, never counted or stored.
  for (int k = 0; k < 2; ++k) {
    std::vector<json> list;
    for (int j = 0; j < 128; ++j)
      list.push_back(pepeTrade(972000 + k * 100 + j / 2 - 250, ""));
    s.pepe->append(record(972000 + k * 100, pepeTrades(list)));
  }
  // Storm + x + 16,381 nonempty ids: 16,383 delivered, still active.
  int n = 0;
  for (int k = 0; n < 16381; ++k) {
    std::vector<json> list;
    for (int j = 0; j < 128 && n < 16381; ++j, ++n)
      list.push_back(pepeTrade(974000 + k * 100 - 250, "n" + std::to_string(n)));
    s.pepe->append(record(974000 + k * 100, pepeTrades(list)));
  }
  resend(*s.pepe, 989000, {a});
  s.pepe->append(tradeAt(990000, "last")); // the 16,384th: the gate expires
  ASSERT_TRUE(deliveredOnce("last"));
  EXPECT_EQ(s.broadcasts("a16383"), 0u);
  EXPECT_EQ(s.broadcasts(""), 256u);
  EXPECT_EQ(s.broadcasts("n16380"), 1u);
  // Expired: a restored id aged out of the occurrence window passes again,
  // exactly as a process that never restored would deliver it.
  resend(*s.pepe, 991000, {pepeTrade(100000 - 250, "a100")});
  s.pepe->append(tradeAt(992000, "after"));
  ASSERT_TRUE(deliveredOnce("after"));
  EXPECT_EQ(s.broadcasts("a100"), 1u);
  EXPECT_EQ(s.broadcasts("x"), 1u);
  const auto seconds = s.model().getHistory("PEPE-USD", 1000, 100000);
  const auto bucket = std::find_if(seconds.begin(), seconds.end(), [](const OHLCVBar &b) {
    return b.timestamp_ms == Epoch + 970000;
  });
  ASSERT_NE(bucket, seconds.end());
  EXPECT_EQ(bucket->count, 1u); // x alone
  EXPECT_EQ(LogCapture::count("Journal trade gate expired product=PEPE-USD"), 1u);
}

// An outer retry after the install (a checkpoint write fails) rebuilds the
// roller's feeds from an anchor after X. The seeded trade window suppresses
// a reconnect resend of X both with and without candle restore.
void outerRetryAfterRestore(ShadowTest &t, bool restore, size_t expectedX) {
  LogCapture logs;
  RestoreServer s(t);
  s.config.rollerShadow.candleRestoreForTest = restore;
  ASSERT_TRUE(s.initialize());
  ASSERT_TRUE(eventuallyQt([&] {
    return LogCapture::count("Journal live seed product=PEPE-USD") == 1;
  }));
  s.pepe->append(tradeAt(64000, "X", "0.00001033"));
  ASSERT_TRUE(eventuallyQt([&] { return s.broadcasts("X") == 1; }));
  // Minute 14 commits at the 16:00 minute fence, after the 15:00 anchor.
  for (int sec = 65; sec <= 965; ++sec)
    s.pepe->append(record(sec * 1000));
  s.pepe->flush();
  const auto dir = t.root / "shadow" / "PEPE-USD";
  ASSERT_TRUE(eventuallyQt([&] {
    return LogCapture::count("Roller anchor written product=PEPE-USD boundaryMs=" +
                             std::to_string(Epoch + 900000)) == 1 &&
           committedThrough(dir) >= Epoch + 900000;
  }));
  size_t seeds = 0;
  {
    ReadOnly guard(dir);
    for (int sec = 966; sec <= 1025; ++sec)
      s.pepe->append(record(sec * 1000));
    s.pepe->flush();
    ASSERT_TRUE(eventuallyQt([&] {
      return LogCapture::count("Shadow roller retry product=PEPE-USD") >= 1;
    }));
    EXPECT_FALSE(s.has("sentinel_roller_shadow_setup_failures_total{product=\"PEPE-USD\"} 0"));
    seeds = LogCapture::count("Journal live seed product=PEPE-USD");
    guard.restore();
  }
  ASSERT_TRUE(eventuallyQt([&] {
    return LogCapture::count("Journal live seed product=PEPE-USD") > seeds;
  }));
  EXPECT_GE(LogCapture::count("Roller started product=PEPE-USD"), 2u);
  EXPECT_GE(LogCapture::count("Roller anchor restored product=PEPE-USD"), 1u);
  resend(*s.pepe, 1030000, {pepeTrade(64000 - 250, "X", "0.00001033")});
  s.pepe->append(tradeAt(1031000, "marker"));
  ASSERT_TRUE(eventuallyQt([&] { return s.broadcasts("marker") == 1; }));
  EXPECT_EQ(s.broadcasts("X"), expectedX);
  EXPECT_EQ(s.trades.size(), expectedX + 1);
  EXPECT_EQ(LogCapture::count("Candle history restored product=PEPE-USD"), restore ? 1u : 0u);
  EXPECT_EQ(LogCapture::count("Candle history ready symbol=PEPE-USD"), restore ? 1u : 0u);
  EXPECT_EQ(LogCapture::count("Candle history restore start product=PEPE-USD"), restore ? 1u : 0u);
  // The recorder's output is the batch roll of the same journal.
  ASSERT_TRUE(eventuallyQt([&] { return committedThrough(dir) >= Epoch + 960000; }));
  s.app.reset();
  roll({t.cfg.journalRoot, t.root / "batch", "PEPE-USD", Epoch, committedThrough(dir)});
  EXPECT_TRUE(contents(t.cfg.outputRoot) == contents(t.root / "batch"));
}
TEST_F(ShadowTest, CandleRestoreOuterRetryKeepsTheInstallAndDropsAResentId) {
  outerRetryAfterRestore(*this, true, 1);
}
TEST_F(ShadowTest, CandleRestoreBypassedOuterRetryDropsAResentId) {
  outerRetryAfterRestore(*this, false, 1);
}

// Q2': a rebuild that cannot read its window (here: more files than the cap)
// ends warming with an empty window; live trades build bars as before.
TEST_F(ShadowTest, CandleRestoreFailureMarksReadyWithAnEmptyWindow) {
  LogCapture logs;
  RestoreServer s(*this);
  for (int k = 0; k < 5; ++k) {
    s.pepe->sealSegment();
    s.pepe->append(tradeAt(64000 + k * 1000, "f" + std::to_string(k)));
  }
  s.pepe->flush();
  ASSERT_TRUE(s.initialize());
  ASSERT_TRUE(eventuallyQt([&] {
    return LogCapture::count("Candle history ready symbol=PEPE-USD restored=none") == 1;
  }));
  EXPECT_EQ(LogCapture::count("Candle history restore failed product=PEPE-USD reason=file span"), 1u);
  EXPECT_EQ(LogCapture::count("Candle history restored product=PEPE-USD"), 0u);
  EXPECT_TRUE(s.model().getHistory("PEPE-USD", 1000, 1000).empty());
  EXPECT_TRUE(s.model().candleHistoryReady("PEPE-USD"));
  EXPECT_TRUE(s.has("sentinel_candle_history_restore_failures_total{product=\"PEPE-USD\"} 1"));
  EXPECT_TRUE(s.has("sentinel_candle_history_restore_partial_total{product=\"PEPE-USD\"} 0"));
  EXPECT_TRUE(s.has("sentinel_candle_history_warming{product=\"PEPE-USD\"} 0"));
  ASSERT_TRUE(eventuallyQt([&] {
    return LogCapture::count("Journal live seed product=PEPE-USD") == 1;
  }));
  EXPECT_TRUE(s.trades.empty()); // the tip's trades are history, as without a restore
  s.pepe->append(tradeAt(70000, "live"));
  for (int sec = 71; sec <= 73; ++sec)
    s.pepe->append(record(sec * 1000));
  ASSERT_TRUE(eventuallyQt([&] {
    return s.broadcasts("live") == 1 && !s.model().getHistory("PEPE-USD", 1000, 10).empty();
  }));
}

// A listed product without a journal is refused before its worker starts: one
// terminal post, ready at once, no rebuild attempt.
TEST_F(ShadowTest, CandleRestoreRefusedProductIsReadyWithoutAnAttempt) {
  LogCapture logs;
  RestoreServer s(*this);
  s.config.rollerShadow.products = {"PEPE-USD", "XRP-USD"};
  ASSERT_TRUE(s.initialize());
  ASSERT_TRUE(eventuallyQt([&] {
    return LogCapture::count("Candle history ready symbol=XRP-USD restored=none") == 1 &&
           LogCapture::count("Candle history ready symbol=PEPE-USD") == 1;
  }));
  EXPECT_TRUE(s.model().candleHistoryReady("XRP-USD"));
  EXPECT_EQ(LogCapture::count("Candle history restore start product=XRP-USD"), 0u);
  EXPECT_EQ(LogCapture::count("Candle history restore failed product=XRP-USD"), 0u);
  EXPECT_TRUE(s.has("sentinel_candle_history_restore_failures_total{product=\"XRP-USD\"} 1"));
  EXPECT_TRUE(s.has("sentinel_candle_history_warming{product=\"XRP-USD\"} 0"));
  EXPECT_TRUE(s.has("sentinel_candle_history_restore_failures_total{product=\"PEPE-USD\"} 0"));
}

// Bypass: the switch off rebuilds nothing, posts nothing and never warms.
void bypassedRestore(ShadowTest &t, bool forTest, std::vector<int64_t> timeframes) {
  LogCapture logs;
  RestoreServer s(t);
  s.config.rollerShadow.candleRestoreForTest = forTest;
  s.config.chart.timeframesMs = std::move(timeframes);
  for (int sec = 64; sec <= 70; ++sec)
    s.pepe->append(tradeAt(sec * 1000, "b" + std::to_string(sec)));
  s.pepe->flush();
  ASSERT_TRUE(s.initialize());
  EXPECT_TRUE(s.model().candleHistoryReady("PEPE-USD"));
  ASSERT_TRUE(eventuallyQt([&] {
    return LogCapture::count("Journal live seed product=PEPE-USD") == 1;
  }));
  s.pepe->append(tradeAt(71000, "live"));
  ASSERT_TRUE(eventuallyQt([&] { return s.broadcasts("live") == 1; }));
  EXPECT_EQ(s.trades.size(), 1u);
  EXPECT_EQ(LogCapture::count("Candle history"), 0u);
  EXPECT_EQ(LogCapture::count("Candle restore"), 0u);
  EXPECT_EQ(s.metrics().find("sentinel_candle_history_warming{"), std::string::npos);
  EXPECT_TRUE(s.has("sentinel_candle_history_restore_failures_total{product=\"PEPE-USD\"} 0"));
  EXPECT_TRUE(s.has("sentinel_candle_history_restore_partial_total{product=\"PEPE-USD\"} 0"));
  if (std::find(s.config.chart.timeframesMs.begin(), s.config.chart.timeframesMs.end(), 1000) !=
      s.config.chart.timeframesMs.end())
    EXPECT_TRUE(s.model().getHistory("PEPE-USD", 1000, 1000).empty()); // nothing installed
}
TEST_F(ShadowTest, CandleRestoreSwitchedOffNeverWarms) {
  bypassedRestore(*this, false, {100, 1000, 60000});
}

// Without a RAM-served timeframe the rebuild still restores the open 1 m and
// 5 m bars; live trades then close the 5 m bucket that was open at the
// restart exactly as an uninterrupted run closes it.
TEST_F(ShadowTest, CandleRestoreRebuildsTheOpenFiveMinuteBar) {
  LogCapture logs;
  RestoreServer s(*this);
  s.config.chart.timeframesMs = {60000, 300000};
  s.config.chart.historyBars.clear();
  int id = 0;
  for (int t = 64; t <= 400; t += 2, ++id)
    s.pepe->append(tradeAt(t * 1000, "o" + std::to_string(id), priceOf(id)));
  s.pepe->flush();
  ASSERT_TRUE(s.initialize());
  ASSERT_TRUE(eventuallyQt([&] {
    return LogCapture::count("Candle history ready symbol=PEPE-USD restored=complete") == 1;
  }));
  const auto ready = LogCapture::line("Candle history ready symbol=PEPE-USD");
  EXPECT_NE(ready.find("openBars=2"), std::string::npos) << ready; // 1 m and 5 m
  EXPECT_TRUE(s.has("sentinel_candle_history_warming{product=\"PEPE-USD\"} 0"));
  EXPECT_TRUE(s.trades.empty());
  ASSERT_TRUE(eventuallyQt([&] {
    return LogCapture::count("Journal live seed product=PEPE-USD") >= 1;
  }));
  for (int t = 401; t <= 620; t += 3, ++id)
    s.pepe->append(tradeAt(t * 1000, "o" + std::to_string(id), priceOf(id)));
  for (int t = 621; t <= 625; ++t)
    s.pepe->append(record(t * 1000));
  s.pepe->flush();
  const auto closedFive = [&] {
    const auto h = s.model().getHistory("PEPE-USD", 300000, 10);
    return std::find_if(h.begin(), h.end(), [](const OHLCVBar &b) {
      return b.timestamp_ms == Epoch + 300000;
    }) != h.end();
  };
  ASSERT_TRUE(eventuallyQt(closedFive));
  CandleReference ref(cfg.journalRoot, {60000, 300000});
  const auto got = s.model().getHistory("PEPE-USD", 300000, 10);
  const auto want = ref.aggregator.getHistory("PEPE-USD", 300000, 10);
  ASSERT_EQ(got.size(), 1u); // the bucket open at the restart; earlier ones are REST-served
  ASSERT_EQ(want.size(), 2u);
  EXPECT_EQ(std::tie(got[0].timestamp_ms, got[0].open, got[0].high, got[0].low, got[0].close,
                     got[0].volume, got[0].count),
            std::tie(want[1].timestamp_ms, want[1].open, want[1].high, want[1].low, want[1].close,
                     want[1].volume, want[1].count));
  EXPECT_TRUE(s.has("sentinel_candle_history_restore_partial_total{product=\"PEPE-USD\"} 0"));
}

// Server stop during the rebuild: the read ends within one record, nothing is
// posted or counted, and the worker exits without a second attempt.
TEST_F(ShadowTest, CandleRestoreCancelledAtShutdownPostsNothing) {
  LogCapture logs;
  tapModel();
  cfg.candleTimeframesMs = {100, 1000};
  initial();
  std::promise<void> entered;
  std::atomic<int> records{0};
  cfg.candleRestoreAfterRecordForTest = [&](const JournalRecord &,
                                            const std::atomic<bool> &stopping) {
    if (records++ == 0)
      entered.set_value();
    while (!stopping.load())
      std::this_thread::sleep_for(1ms);
  };
  start();
  ASSERT_EQ(entered.get_future().wait_for(8s), std::future_status::ready);
  shadow->stop(); // sets stopping, then joins the worker
  EXPECT_EQ(records.load(), 1);
  EXPECT_EQ(LogCapture::count("Candle history restore cancelled product=BTC-USD"), 1u);
  EXPECT_EQ(LogCapture::count("Candle history restored"), 0u);
  EXPECT_EQ(LogCapture::count("Candle history restore failed"), 0u);
  EXPECT_EQ(modelCount("candleRestore"), 0u);
  EXPECT_EQ(modelCount("trade"), 0u);
  EXPECT_EQ(LogCapture::count("Roller started product=BTC-USD"), 1u);
  EXPECT_TRUE(has("sentinel_candle_history_restore_failures_total{product=\"BTC-USD\"} 0"));
  EXPECT_TRUE(has("sentinel_candle_history_restore_partial_total{product=\"BTC-USD\"} 0"));
}

// The restore applied the watermark of `through`'s journal second: a record
// later in that second sends none, as uninterrupted delivery would not.
TEST_F(ShadowTest, CandleRestoreHandoffKeepsTheWatermarkSecond) {
  tapModel();
  cfg.candleTimeframesMs = {100, 1000};
  initial();
  start();
  ASSERT_TRUE(eventually([&] { return modelCount("snapshot") == 1; }));
  EXPECT_EQ(modelCount("candleRestore"), 1u);
  writer->append(record(63500));
  writer->append(record(64000));
  ASSERT_TRUE(eventually([&] { return modelCount("watermark") >= 1; }));
  std::this_thread::sleep_for(100ms);
  const auto marks = modelLog("watermark");
  ASSERT_EQ(marks.size(), 1u);
  EXPECT_EQ(std::chrono::duration_cast<std::chrono::milliseconds>(
                marks.front().trade.timestamp.time_since_epoch()).count(),
            Epoch + 64000);
  shadow.reset();
  writer->close();
}

// Midnight, reconstruction enabled: the day-2 roller replays from the midnight
// anchor with fresh trade rings and re-seeds without an invalidation. The gate
// still drops a reconnect resend of a restored id and of an id delivered live
// before midnight; every new id reaches the model once; bars equal an
// uninterrupted run; recorder output and anchors equal a batch roll.
TEST_F(ShadowTest, CandleRestoreAcrossMidnightKeepsTheGateAndTheRecorder) {
  LogCapture logs;
  RestoreServer s(*this);
  const int64_t Day = 86400000;
  for (int64_t t = Day - 120000; t <= Day - 30000; t += 1000)
    s.pepe->append(t % 2000 == 0 ? tradeAt(t, "a" + std::to_string(t), priceOf(int(t / 1000)))
                                 : record(t));
  s.pepe->flush();
  ASSERT_TRUE(s.initialize());
  // The first start replays the quiet day from its 00:00 records.
  ASSERT_TRUE(eventuallyQt([&] {
    return LogCapture::count("Journal live seed product=PEPE-USD") == 1 &&
           LogCapture::count("Candle history ready symbol=PEPE-USD restored=") == 1;
  }, 60s));
  std::vector<std::string> expected;
  for (int64_t t = Day - 29000; t <= Day + 179000; t += 1000) {
    if (t % 2000 == 0) {
      s.pepe->append(tradeAt(t, "b" + std::to_string(t), priceOf(int(t / 1000))));
      expected.push_back("b" + std::to_string(t));
    } else {
      // A book snapshot shortly before midnight: day 2 warms up from it, so
      // its trade window must be seeded from records before it.
      s.pepe->append(t == Day - 9000 ? record(t, pepeSnapshot()) : record(t));
    }
    if (t == Day + 61000) // after the rotation: resend a restored and a pre-midnight id
      resend(*s.pepe, t, {pepeTrade(Day - 100000 - 250, "a" + std::to_string(Day - 100000)),
                          pepeTrade(Day - 20000 - 250, "b" + std::to_string(Day - 20000))});
    if (t % 10000 == 0)
      s.pepe->flush();
  }
  s.pepe->flush();
  ASSERT_TRUE(eventuallyQt([&] {
    return s.trades.size() >= expected.size() &&
           LogCapture::count("Journal live seed product=PEPE-USD") >= 2 &&
           committedThrough(root / "shadow" / "PEPE-USD") >= Epoch + Day + 60000;
  }, 30s)) << s.trades.size() << " of " << expected.size() << " committed="
           << committedThrough(root / "shadow" / "PEPE-USD") - Epoch;
  std::this_thread::sleep_for(100ms);
  QCoreApplication::processEvents();
  EXPECT_EQ(s.ids(), expected);
  EXPECT_EQ(LogCapture::count("Candle history restore start product=PEPE-USD"), 1u);
  EXPECT_EQ(LogCapture::count("Candle history ready symbol=PEPE-USD"), 1u);
  EXPECT_GE(LogCapture::count("Roller anchor written product=PEPE-USD boundaryMs=" +
                              std::to_string(Epoch + Day)), 1u);
  {
    CandleReference ref(cfg.journalRoot);
    expectSameBars(s.model(), ref, 0);
  }
  s.app.reset();
  expectRecorderMatchesBatch(*this, s, Epoch + Day); // the midnight anchor
}

// Transport recovery after a restart from an anchor: capture's fan-out goes away mid-stream,
// capture keeps journaling, the fan-out returns. drop()/unseed() discard the
// live copy; the gap is delivered from the journal exactly once; reconnect
// resends of a restored id and of a delivered one are dropped.
TEST_F(ShadowTest, CandleRestoreTransportRecoveryDeliversTheGapOnce) {
  LogCapture logs;
  RestoreServer s(*this);
  for (int t = 100; t <= 800; t += 10)
    s.pepe->append(tradeAt(t * 1000, "r" + std::to_string(t), priceOf(t)));
  for (int t = 805; t <= 965; t += 5)
    s.pepe->append(record(t * 1000));
  s.pepe->flush();
  ASSERT_TRUE(s.initialize());
  ASSERT_TRUE(eventuallyQt([&] {
    return committedThrough(root / "shadow" / "PEPE-USD") >= Epoch + 900000;
  }));
  s.app.reset();
  logs.clear();
  s.trades.clear();
  s.books.clear();
  ASSERT_TRUE(s.initialize());
  ASSERT_TRUE(eventuallyQt([&] {
    return LogCapture::count("Journal live seed product=PEPE-USD") == 1 &&
           LogCapture::count("Candle history ready symbol=PEPE-USD") == 1;
  }));
  EXPECT_EQ(LogCapture::count("Roller anchor restored product=PEPE-USD"), 1u);
  s.pepe->append(tradeAt(970000, "t1")); // provisional only
  ASSERT_TRUE(eventuallyQt([&] { return s.broadcasts("t1") == 1; }));
  fanout.reset(); // EOF: drop() and unseed()
  ASSERT_TRUE(eventuallyQt([&] { return s.status("invalidated") != std::string::npos; }));
  s.pepe->append(record(971000));
  s.pepe->flush();
  s.pepe->append(tradeAt(972000, "t2"));
  resend(*s.pepe, 973000, {pepeTrade(500000 - 250, "r500", priceOf(500)), pepeTrade(970000 - 250, "t1")});
  s.pepe->flush();
  s.startFanout();
  s.pepe->append(record(974000));
  s.pepe->flush();
  ASSERT_TRUE(eventuallyQt([&] { return s.broadcasts("t2") == 1; }));
  s.pepe->append(tradeAt(975000, "t3"));
  for (int t = 976; t <= 979; ++t)
    s.pepe->append(record(t * 1000));
  s.pepe->flush();
  ASSERT_TRUE(eventuallyQt([&] {
    const auto h = s.model().getHistory("PEPE-USD", 1000, 1);
    return s.broadcasts("t3") == 1 && !h.empty() && h.back().timestamp_ms >= Epoch + 977000;
  }));
  std::this_thread::sleep_for(100ms);
  QCoreApplication::processEvents();
  EXPECT_EQ(s.ids(), (std::vector<std::string>{"t1", "t2", "t3"}));
  EXPECT_EQ(LogCapture::count("Candle history restore start product=PEPE-USD"), 1u);
  EXPECT_GE(LogCapture::count("Journal live seed product=PEPE-USD"), 2u);
  {
    CandleReference ref(cfg.journalRoot);
    expectSameBars(s.model(), ref, 0);
  }
  s.app.reset();
  expectRecorderMatchesBatch(*this, s, Epoch + 900000); // the anchor the restart restored
}

// The handoff inside one journal second: `through` at x.100 s, a heartbeat at
// x.900 s (no watermark: the restore applied second x), then a trade from
// x-0.450 s. It lands in its 100 ms bucket, as in an uninterrupted run.
TEST_F(ShadowTest, CandleRestoreWithinSecondHandoffKeepsTheDelayedTradesBucket) {
  LogCapture logs;
  RestoreServer s(*this);
  for (int t = 64; t <= 399; ++t)
    s.pepe->append(tradeAt(t * 1000, "w" + std::to_string(t), priceOf(t)));
  s.pepe->append(record(400100));
  s.pepe->flush();
  ASSERT_TRUE(s.initialize());
  ASSERT_TRUE(eventuallyQt([&] {
    return LogCapture::count("Journal live seed product=PEPE-USD") == 1 &&
           LogCapture::count("Candle history ready symbol=PEPE-USD") == 1;
  }));
  EXPECT_NE(LogCapture::line("Candle history restored product=PEPE-USD").find("throughMs=" +
                                                                              std::to_string(Epoch + 400100)),
            std::string::npos);
  s.pepe->append(record(400900));
  s.pepe->append(record(401000, pepeTrades({pepeTrade(399550, "late", "0.00001099")})));
  for (int t = 402; t <= 404; ++t)
    s.pepe->append(record(t * 1000));
  s.pepe->flush();
  ASSERT_TRUE(eventuallyQt([&] {
    const auto h = s.model().getHistory("PEPE-USD", 100, 1);
    return s.broadcasts("late") == 1 && !h.empty() && h.back().timestamp_ms >= Epoch + 402000;
  }));
  const auto bars = s.model().getHistory("PEPE-USD", 100, 100000);
  const auto bucket = std::find_if(bars.begin(), bars.end(), [](const OHLCVBar &b) {
    return b.timestamp_ms == Epoch + 399500;
  });
  ASSERT_NE(bucket, bars.end());
  EXPECT_EQ(bucket->count, 1u);
  EXPECT_DOUBLE_EQ(bucket->volume, 1000);
  EXPECT_DOUBLE_EQ(bucket->close, 0.00001099);
  CandleReference ref(cfg.journalRoot);
  expectSameBars(s.model(), ref, 0);
}

// No capture socket at start: the handshake fails before the rebuild, so the
// product stays warming and the attempt is still ahead; once the socket is up
// there is exactly one attempt and one post, and the gauge goes 1 -> 0.
TEST_F(ShadowTest, CandleRestoreWaitsForTheSocketThenRebuildsOnce) {
  LogCapture logs;
  RestoreServer s(*this);
  for (int t = 64; t <= 120; ++t)
    s.pepe->append(tradeAt(t * 1000, "s" + std::to_string(t), priceOf(t)));
  s.pepe->flush();
  fanout.reset();
  ASSERT_TRUE(s.initialize());
  ASSERT_TRUE(eventuallyQt([&] {
    return LogCapture::count("Shadow roller retry product=PEPE-USD error=capture socket unavailable") >= 2;
  }));
  EXPECT_FALSE(s.model().candleHistoryReady("PEPE-USD"));
  EXPECT_TRUE(s.has("sentinel_candle_history_warming{product=\"PEPE-USD\"} 1"));
  EXPECT_EQ(LogCapture::count("Candle history restore start product=PEPE-USD"), 0u);
  s.startFanout();
  s.pepe->append(record(121000));
  s.pepe->flush();
  ASSERT_TRUE(eventuallyQt([&] {
    return LogCapture::count("Candle history ready symbol=PEPE-USD") == 1 &&
           LogCapture::count("Journal live seed product=PEPE-USD") == 1;
  }));
  EXPECT_TRUE(s.model().candleHistoryReady("PEPE-USD"));
  EXPECT_TRUE(s.has("sentinel_candle_history_warming{product=\"PEPE-USD\"} 0"));
  EXPECT_EQ(LogCapture::count("Candle history restore start product=PEPE-USD"), 1u);
  EXPECT_EQ(LogCapture::count("Candle history restored product=PEPE-USD"), 1u);
  EXPECT_FALSE(s.model().getHistory("PEPE-USD", 1000, 1000).empty());
  EXPECT_TRUE(s.trades.empty());
}

// Damage found after bars accumulated: a corrupt block in the window before
// a readable ceiling discards the rebuild. One null post, failures 1, ready,
// nothing installed, no trade before the seed; live trades then build bars.
TEST_F(ShadowTest, CandleRestoreCorruptBlockDiscardsTheRebuild) {
  LogCapture logs;
  RestoreServer s(*this);
  for (int t = 64; t <= 200; ++t) {
    s.pepe->append(tradeAt(t * 1000, "c" + std::to_string(t), priceOf(t)));
    s.pepe->flush();
  }
  const fs::path sealed = s.pepe->currentPath().toStdString();
  s.pepe->sealSegment();
  for (int t = 201; t <= 205; ++t)
    s.pepe->append(tradeAt(t * 1000, "c" + std::to_string(t), priceOf(t)));
  s.pepe->flush();
  const auto scan = capture::scan(QString::fromStdString(sealed.string()));
  ASSERT_GT(scan.index.size(), 130u);
  corruptBlock(sealed, scan.index[120]);
  ASSERT_TRUE(s.initialize());
  ASSERT_TRUE(eventuallyQt([&] {
    return LogCapture::count("Candle history ready symbol=PEPE-USD restored=none") == 1 &&
           LogCapture::count("Journal live seed product=PEPE-USD") == 1;
  }));
  EXPECT_EQ(LogCapture::count("Candle history restore failed product=PEPE-USD reason=damaged journal prefix"), 1u);
  EXPECT_EQ(LogCapture::count("Candle history restored product=PEPE-USD"), 0u);
  EXPECT_EQ(LogCapture::count("Candle history ready symbol=PEPE-USD"), 1u);
  EXPECT_TRUE(s.model().candleHistoryReady("PEPE-USD"));
  EXPECT_TRUE(s.model().getHistory("PEPE-USD", 100, 1000).empty());
  EXPECT_TRUE(s.model().getHistory("PEPE-USD", 1000, 1000).empty());
  EXPECT_TRUE(s.has("sentinel_candle_history_restore_failures_total{product=\"PEPE-USD\"} 1"));
  EXPECT_TRUE(s.has("sentinel_candle_history_warming{product=\"PEPE-USD\"} 0"));
  EXPECT_TRUE(s.trades.empty());
  s.pepe->append(tradeAt(207000, "live"));
  for (int t = 208; t <= 210; ++t)
    s.pepe->append(record(t * 1000));
  s.pepe->flush();
  ASSERT_TRUE(eventuallyQt([&] {
    return s.broadcasts("live") == 1 && !s.model().getHistory("PEPE-USD", 1000, 10).empty();
  }));
  EXPECT_EQ(s.trades.size(), 1u);
}
