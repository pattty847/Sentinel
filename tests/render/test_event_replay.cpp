// The offline tick-candle replay: what the reader accepts, what a replay shows at each
// moment, and the feed's thread. The synthetic run crosses midnight and has executions
// that share a millisecond. SENTINEL_EVENT_REPLAY_DAY=<dir> adds the real corrected day
// (input.bin and bars-<N>T.bin, checked against the identity pinned below).
#include "../support/ExecutionTapeFile.hpp"
#include "chart/core/ExecutionAxis.hpp"
#include "datasources/EventReplayFeed.hpp"
#include "datasources/EventReplaySession.hpp"
#include "config/ConfigTypes.hpp"
#include "mainwindow/OfflineReplay.hpp"
#include "HostSettingsGuard.hpp"
#include <QDateTime>
#include <QSettings>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <gtest/gtest.h>
#include <map>

namespace {
using sentinel::marketdata::EventCandle;
using Bar = CandleSeriesBuffer::CandleBar;
using Trust = EventReplayStatus::Trust;

struct EventReplay : testing::Test {
    QTemporaryDir dir;
    int files = 0;
    QString path(const QByteArray& bytes) {
        const QString name = dir.filePath(QString("input%1.bin").arg(files++));
        EXPECT_TRUE(tapefile::write(name, bytes));
        return name;
    }
    ExecutionTape::Loaded load(const std::vector<tapefile::Row>& rows) {
        const auto bytes = tapefile::encode(rows);
        return ExecutionTape::load(path(bytes), tapefile::identity(bytes));
    }
    std::string refusal(const std::vector<tapefile::Row>& rows) {
        const auto loaded = load(rows);
        EXPECT_FALSE(loaded.tape);
        return loaded.error.toStdString();
    }
};

TEST_F(EventReplay, ReaderKeepsEveryFieldOfTheVerifiedRun) {
    const auto rows = tapefile::dense(1000);
    const auto loaded = load(rows);
    ASSERT_TRUE(loaded.tape) << loaded.error.toStdString();
    ASSERT_EQ(loaded.tape->size(), rows.size());
    EXPECT_FALSE(loaded.tape->gap());
    for (size_t i = 0; i < rows.size(); ++i) {
        const auto e = loaded.tape->at(i);
        const auto& r = rows[i];
        ASSERT_EQ(std::tuple(e.id, e.ordinal, quint64(e.exchangeMs), quint64(e.price), quint64(e.size), quint64(e.side)),
                  std::tuple(r.id, r.rank, r.ms, r.price, r.size, r.side)) << i;
        ASSERT_FALSE(e.idGapProvenEmpty);
    }
}

TEST_F(EventReplay, ReaderRefusesInputItCannotVerify) {
    const auto rows = tapefile::dense(300);
    const auto bytes = tapefile::encode(rows);
    const auto file = path(bytes);
    const auto refused = [](const ExecutionTape::Loaded& l) { return l.tape ? std::string("accepted") : l.error.toStdString(); };
    EXPECT_EQ(refused(ExecutionTape::load(file, {})), "no pinned SHA-256");
    EXPECT_EQ(refused(ExecutionTape::load(dir.filePath("absent"), tapefile::identity(bytes))), "cannot open the input");
    // One changed price, structurally valid.
    auto changed = rows;
    changed[200].price += 1;
    EXPECT_EQ(refused(ExecutionTape::load(path(tapefile::encode(changed)), tapefile::identity(bytes))),
              "SHA-256 differs from the pinned input");
    // The right file with a rank nobody verified, or an id outside it.
    EXPECT_EQ(refused(ExecutionTape::load(file, tapefile::identity(bytes, tapefile::kFirstId, tapefile::kFirstRank + 1))),
              "the pinned rank origin is not in the input's unbroken run");
    EXPECT_EQ(refused(ExecutionTape::load(file, tapefile::identity(bytes, tapefile::kFirstId + 300, tapefile::kFirstRank + 300))),
              "the pinned rank origin is not in the input's unbroken run");
    EXPECT_TRUE(ExecutionTape::load(file, tapefile::identity(bytes)).tape);
    int polls = 0;
    EXPECT_EQ(refused(ExecutionTape::load(file, tapefile::identity(bytes), [&] { return ++polls > 0; })), "cancelled");
}

TEST_F(EventReplay, ReaderRefusesMalformedRowsEvenWithAMatchingHash) {
    const auto with = [](auto&& change) { auto rows = tapefile::dense(300); change(rows); return rows; };
    EXPECT_EQ(refusal(with([](auto& r) { r[9].price = 0; })), "invalid execution");
    EXPECT_EQ(refusal(with([](auto& r) { r[9].size = 0; })), "invalid execution");
    EXPECT_EQ(refusal(with([](auto& r) { r[9].side = 3; })), "invalid execution");
    EXPECT_EQ(refusal(with([](auto& r) { r[9].ms = tapefile::kStart - 1; })), "execution outside the time window");
    EXPECT_EQ(refusal(with([](auto& r) { r[9].id = r[8].id; })), "executions are repeated or out of order");
    EXPECT_EQ(refusal(with([](auto& r) { r[9].rank += 1; })), "ranks are not consecutive");
    const auto file = [&](QByteArray bytes) {
        const auto loaded = ExecutionTape::load(path(bytes), tapefile::identity(bytes));
        return loaded.tape ? std::string("accepted") : loaded.error.toStdString();
    };
    const auto good = tapefile::encode(tapefile::dense(300));
    EXPECT_EQ(file(good.left(good.size() - 1)), "file length does not match its row count");
    EXPECT_EQ(file(good.left(20)), "not a replay input");
    auto magic = good;
    magic[0] = 'X';
    EXPECT_EQ(file(magic), "not a replay input");
    EXPECT_EQ(file(tapefile::encode({})), "row count outside the supported range");
}

TEST_F(EventReplay, CandlesMatchAnIndependentGroupingAcrossMidnightAndTies) {
    const auto rows = tapefile::dense(5000);
    const auto loaded = load(rows);
    ASSERT_TRUE(loaded.tape);
    for (const int64_t size : chart::ExecutionAxis::kCandleSizes) {
        std::map<quint64, std::vector<tapefile::Row>> groups;
        for (const auto& r : rows) groups[r.rank / quint64(size)].push_back(r);
        EventReplaySession session(loaded.tape);
        session.advanceTo(INT64_MAX);
        const auto bars = session.select(size);
        size_t shown = 0;
        bool crosses = false;
        for (const auto& [index, group] : groups) {
            if (group.front().rank % quint64(size) != 0) continue; // cut by the start of the input
            ASSERT_LT(shown, bars.size());
            const auto& bar = bars[shown++];
            EXPECT_EQ(bar.timeStartMs, qint64(index) * chart::ExecutionAxis::interval(size));
            EXPECT_EQ(bar.timeEndMs - bar.timeStartMs, chart::ExecutionAxis::interval(size));
            EXPECT_EQ(bar.isClosed, group.size() == size_t(size));
            EXPECT_EQ(quint64(bar.exchangeMs), group.front().ms);
            quint64 high = 0, low = UINT64_MAX, volume = 0;
            for (const auto& r : group) { high = std::max(high, r.price); low = std::min(low, r.price); volume += r.size; }
            EXPECT_EQ(bar.open, double(group.front().price) / 100);
            EXPECT_EQ(bar.high, double(high) / 100);
            EXPECT_EQ(bar.low, double(low) / 100);
            EXPECT_EQ(bar.close, double(group.back().price) / 100);
            EXPECT_EQ(bar.volume, double(volume) / 1e8);
            crosses |= group.front().ms < tapefile::kMidnight && group.back().ms >= tapefile::kMidnight;
        }
        EXPECT_EQ(shown, bars.size()) << size;
        EXPECT_TRUE(crosses || size == 100) << "a candle spans midnight";
    }
}

TEST_F(EventReplay, ArrivalsNeverLookAheadAndEndInTheSameCandles) {
    auto rows = tapefile::dense(3000);
    std::swap(rows[1200].ms, rows[1230].ms); // exchange time runs backwards for a while
    const auto loaded = load(rows);
    ASSERT_TRUE(loaded.tape);
    EventReplaySession session(loaded.tape);
    std::vector<Bar> shown = session.select(100);
    EXPECT_TRUE(shown.empty());
    EXPECT_EQ(session.status().trust, Trust::Provisional);
    for (qint64 clock = qint64(tapefile::kStart) - 5; !session.status().ended; clock += 37) {
        const auto bars = session.advanceTo(clock);
        // Arrived: the longest prefix whose times have all been reached.
        size_t expected = 0;
        while (expected < rows.size() && qint64(rows[expected].ms) <= clock) ++expected;
        ASSERT_EQ(session.arrived(), expected);
        for (const auto& bar : bars) {
            if (!shown.empty() && shown.back().timeStartMs == bar.timeStartMs) shown.back() = bar;
            else shown.push_back(bar);
            ASSERT_LE(bar.exchangeMs, clock);
        }
        for (size_t i = 0; i + 1 < shown.size(); ++i) ASSERT_TRUE(shown[i].isClosed);
        const auto status = session.status();
        ASSERT_LE(status.lastExchangeMs, clock);
        if (expected) ASSERT_EQ(status.formingCount, rows[expected - 1].rank % 100 + 1 == 100 ? 0 :
            std::min<quint64>(rows[expected - 1].rank % 100 + 1, expected));
        ASSERT_EQ(status.trust, status.completeCandles ? Trust::Verified : Trust::Provisional);
    }
    EventReplaySession whole(loaded.tape);
    whole.advanceTo(INT64_MAX);
    const auto expected = whole.select(100);
    ASSERT_EQ(shown.size(), expected.size());
    for (size_t i = 0; i < shown.size(); ++i) {
        EXPECT_EQ(shown[i].timeStartMs, expected[i].timeStartMs);
        EXPECT_EQ(shown[i].high, expected[i].high);
        EXPECT_EQ(shown[i].close, expected[i].close);
        EXPECT_EQ(shown[i].volume, expected[i].volume);
    }
}

TEST_F(EventReplay, ANewSizeRegroupsOnlyWhatHasArrived) {
    const auto loaded = load(tapefile::dense(5000));
    ASSERT_TRUE(loaded.tape);
    EventReplaySession session(loaded.tape);
    session.select(100);
    session.advanceTo(qint64(tapefile::kMidnight));
    const auto arrived = session.arrived();
    const auto last = session.status().lastExchangeMs;
    for (const int64_t size : {250, 1000, 100}) {
        const auto bars = session.select(size);
        EXPECT_EQ(session.arrived(), arrived);
        EXPECT_EQ(session.status().lastExchangeMs, last);
        ASSERT_FALSE(bars.empty()) << size;
        EXPECT_FALSE(bars.back().isClosed);
        EXPECT_EQ(bars.back().timeStartMs,
                  chart::ExecutionAxis::slotStart(tapefile::kFirstRank + arrived - 1, size));
    }
}

TEST_F(EventReplay, AMissingIdStopsTheReplayAndLeavesTheCandleOpen) {
    auto rows = tapefile::dense(2000);
    // Seven lost ids whose ranks still look consecutive: a gap is never papered over.
    for (size_t i = 1111; i < rows.size(); ++i) rows[i].id += 7;
    const auto loaded = load(rows);
    ASSERT_TRUE(loaded.tape) << loaded.error.toStdString();
    ASSERT_EQ(loaded.tape->size(), 1111u);
    EventReplaySession session(loaded.tape);
    session.select(100);
    session.advanceTo(qint64(rows[1000].ms));
    EXPECT_EQ(session.status().trust, Trust::Verified);
    EXPECT_FALSE(session.status().gap) << "the replay has not reached it";
    EXPECT_FALSE(session.status().text().contains("GAP"));
    session.advanceTo(INT64_MAX);
    const auto status = session.status();
    EXPECT_EQ(status.trust, Trust::Gap);
    EXPECT_TRUE(status.text().contains(QString("GAP: executions %1 to %2 are missing")
                                           .arg(tapefile::kFirstId + 1111).arg(tapefile::kFirstId + 1117)))
        << status.text().toStdString();
    const auto bars = session.select(100);
    EXPECT_FALSE(bars.back().isClosed);
    EXPECT_EQ(status.formingCount, (tapefile::kFirstRank + 1111) % 100);
    // A gap before the pin leaves the rank unproven: nothing is shown at all.
    auto early = tapefile::dense(300);
    for (size_t i = 3; i < early.size(); ++i) early[i].id += 1;
    const auto bytes = tapefile::encode(early);
    EXPECT_FALSE(ExecutionTape::load(path(bytes), tapefile::identity(bytes, early[10].id, early[10].rank)).tape);
}

TEST(EventReplayOptions, EverythingThatIdentifiesTheInputIsRequired) {
    const QStringList good{"--api-port", "17118", "--event-replay", "/x/input.bin", "--event-replay-sha256",
                           QString(64, 'a'), "--event-replay-origin", "12:34"};
    QString error;
    const auto parsed = parseEventReplay(good, &error);
    ASSERT_TRUE(parsed) << error.toStdString();
    EXPECT_EQ(parsed->identity.sha256, QByteArray(32, char(0xaa)));
    EXPECT_EQ(parsed->identity.originId, 12u);
    EXPECT_EQ(parsed->identity.originRank, 34u);
    EXPECT_FALSE(parseEventReplay({"--api-port", "17118"}, &error));
    EXPECT_TRUE(error.isEmpty()) << "an ordinary launch";
    for (const int from : {2, 4, 6}) {
        auto missing = good;
        missing.remove(from, 2);
        error.clear();
        EXPECT_FALSE(parseEventReplay(missing, &error));
        EXPECT_FALSE(error.isEmpty()) << from;
    }
    const auto refused = [&](const QStringList& extra) {
        error.clear();
        return !parseEventReplay(good + extra, &error) && !error.isEmpty();
    };
    EXPECT_TRUE(refused({"--event-replay-speed", "0"}));
    EXPECT_TRUE(refused({"--event-replay-speed", "nan"}));
    EXPECT_TRUE(refused({"--event-replay-from", "soon"}));
    EXPECT_TRUE(refused({"--event-replay-from"}));
    EXPECT_TRUE(refused({"--event-replay-origin", "12:35"})) << "a second origin";
    EXPECT_TRUE(refused({"--event-replay-skip-check", "1"}));
    EXPECT_FALSE(refused({"--event-replay-speed", "60", "--event-replay-from", "1797552000000"}));
}

TEST(EventReplayOptions, TheMenuFormOpensOnlyTheApprovedRecording) {
    QString error;
    const auto menu = parseEventReplay({"--offline-btc-replay", "/x/any name.bin"}, &error);
    ASSERT_TRUE(menu) << error.toStdString();
    EXPECT_TRUE(menu->approvedRecording);
    EXPECT_EQ(menu->path, "/x/any name.bin");
    EXPECT_EQ(menu->identity.sha256.toHex(), "dfa1a683f660caaaaadc56e1b77df4879b8e46b5bd256096d6461c588c571367");
    EXPECT_EQ(menu->identity.originId, 1191892826u);
    EXPECT_EQ(menu->identity.originRank, 10000037u);
    EXPECT_EQ(QDateTime::fromMSecsSinceEpoch(menu->fromMs, QTimeZone::UTC).toString(Qt::ISODate), "2026-12-18T14:00:00Z");
    EXPECT_EQ(menu->speed, 20);
    for (const QStringList& bad : {QStringList{"--offline-btc-replay"}, {"--offline-btc-replay", "--api-port"},
                                   {"--offline-btc-replay", "a", "--offline-btc-replay", "b"},
                                   {"--offline-btc-replay", "a", "--event-replay-sha256", QString(64, 'a')},
                                   {"--offline-btc-replay", "a", "--event-replay-speed", "60"}}) {
        error.clear();
        EXPECT_FALSE(parseEventReplay(bad, &error)) << bad.join(' ').toStdString();
        EXPECT_FALSE(error.isEmpty()) << bad.join(' ').toStdString();
    }
    const auto direct = parseEventReplay({"--event-replay", "a", "--event-replay-sha256", QString(64, 'a'),
                                          "--event-replay-origin", "1:2"}, &error);
    ASSERT_TRUE(direct);
    EXPECT_FALSE(direct->approvedRecording) << "the command-line form still needs --agent-host";
}

TEST(OfflineReplayProcess, KeepsItsSettingsInItsOwnDirectoryAndOpensNoPort) {
    QTemporaryDir owner, own;
    ASSERT_TRUE(owner.isValid());
    ASSERT_TRUE(own.isValid());
    HostSettingsGuard guard;
    const auto restorePort = qScopeGuard([port = qgetenv("SENTINEL_GUI_API_PORT")] {
        if (port.isNull()) qunsetenv("SENTINEL_GUI_API_PORT"); else qputenv("SENTINEL_GUI_API_PORT", port);
    });
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, owner.path());
    QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, owner.path());
    qputenv("SENTINEL_GUI_API_PORT", "17100");
    ClientConfig config;
    ASSERT_NE(config.gui.apiPort, 0);
    QString error;
    ASSERT_TRUE(isolateOfflineReplay(own.path(), config, &error)) << error.toStdString();
    EXPECT_EQ(config.gui.apiPort, 0);
    EXPECT_FALSE(qEnvironmentVariableIsSet("SENTINEL_GUI_API_PORT")) << "the environment would win over the config";
    EXPECT_TRUE(AgentHostMode::active());
    EXPECT_FALSE(AgentHostMode::tradingAllowed());
    const QSettings settings(QSettings::defaultFormat(), QSettings::UserScope, "Sentinel", "SentinelTerminal");
    EXPECT_TRUE(settings.fileName().startsWith(QFileInfo(own.path()).canonicalFilePath() + "/")) << settings.fileName().toStdString();
    const QSettings system(QSettings::defaultFormat(), QSettings::SystemScope, "Sentinel", "SentinelTerminal");
    EXPECT_TRUE(system.fileName().startsWith(QFileInfo(own.path()).canonicalFilePath() + "/")) << system.fileName().toStdString();
    EXPECT_EQ(settings.value("heatmap/main/timeZoneId"), "UTC");
    EXPECT_TRUE(QDir(owner.path()).isEmpty()) << "nothing reaches the owner's settings";
    AgentHostMode::resetForTests();
    EXPECT_FALSE(isolateOfflineReplay("/Volumes/Drive/replay", config, &error)) << "never on the recording drive";
    EXPECT_FALSE(error.isEmpty());
}

struct Receiver {
    CandleSeriesBuffer buffer;
    EquitySelection selection;
    QString status;
    bool loading = false;
    explicit Receiver(EventReplayOptions options) : selection(makeEventReplayFeed(std::move(options))) {
        selection.showStatus = [this](const QString& text) { status = text; };
        selection.loading = [this](bool on) { loading = on; };
    }
    bool until(const std::function<bool()>& done) {
        QElapsedTimer hang;
        hang.start();
        while (!done() && hang.elapsed() < 30'000) QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        return done();
    }
    std::vector<Bar> bars(int64_t size) const {
        std::vector<Bar> out;
        buffer.getVisibleSlice(kEventReplaySymbol, chart::ExecutionAxis::interval(size), 0, INT64_MAX, out);
        return out;
    }
};

TEST_F(EventReplay, TheFeedStreamsIntoTheCandleBufferAndKeepsItsClockAcrossSizes) {
    const auto rows = tapefile::dense(5000);
    const auto bytes = tapefile::encode(rows);
    Receiver r({path(bytes), tapefile::identity(bytes), qint64(tapefile::kStart) + 5000, 200});
    r.selection.select(kEventReplaySymbol, 100'000, &r.buffer);
    ASSERT_TRUE(r.until([&] { return !r.bars(100).empty(); })) << r.status.toStdString();
    const auto first = r.bars(100).size();
    r.selection.select(kEventReplaySymbol, 250'000, &r.buffer);
    ASSERT_TRUE(r.until([&] { return !r.bars(250).empty(); }));
    EXPECT_TRUE(r.bars(100).empty());
    EXPECT_GE(r.bars(250).size() * 250, (first - 2) * 100) << "the clock did not restart";
    ASSERT_TRUE(r.until([&] { return r.status.contains("end of input"); })) << r.status.toStdString();
    EXPECT_FALSE(r.loading);
    EXPECT_TRUE(r.status.contains("Closed candles verified"));
    const auto loaded = ExecutionTape::load(path(bytes), tapefile::identity(bytes));
    EventReplaySession whole(loaded.tape);
    whole.advanceTo(INT64_MAX);
    const auto expected = whole.select(250);
    const auto shown = r.bars(250);
    ASSERT_EQ(shown.size(), expected.size());
    for (size_t i = 0; i < shown.size(); ++i) {
        EXPECT_EQ(shown[i].timeStartMs, expected[i].timeStartMs);
        EXPECT_EQ(shown[i].volume, expected[i].volume);
        EXPECT_EQ(shown[i].isClosed, expected[i].isClosed);
    }
}

TEST_F(EventReplay, ARefusedInputDrawsNothingAndSaysWhy) {
    const auto bytes = tapefile::encode(tapefile::dense(500));
    auto identity = tapefile::identity(bytes);
    identity.sha256[0] = char(identity.sha256[0] ^ 1);
    Receiver r({path(bytes), identity, 0, 1});
    r.selection.select(kEventReplaySymbol, 100'000, &r.buffer);
    ASSERT_TRUE(r.until([&] { return r.status.contains("refused"); }));
    EXPECT_EQ(r.status.toStdString(), "Offline replay refused: SHA-256 differs from the pinned input");
    EXPECT_FALSE(r.loading);
    EXPECT_TRUE(r.bars(100).empty());
}

// 2026-12-17 23:00 to 2026-12-18 23:00 UTC, BTC-USD. The rank origin is experimental.
TEST(EventReplayRealDay, EveryCandleEqualsTheIndependentReference) {
    const QString day = qEnvironmentVariable("SENTINEL_EVENT_REPLAY_DAY");
    if (day.isEmpty()) GTEST_SKIP() << "real-day case skipped: SENTINEL_EVENT_REPLAY_DAY is not set";
    const ExecutionTapeIdentity identity{
        QByteArray::fromHex("dfa1a683f660caaaaadc56e1b77df4879b8e46b5bd256096d6461c588c571367"), 1191892826, 10000037};
    const auto loaded = ExecutionTape::load(day + "/input.bin", identity);
    ASSERT_TRUE(loaded.tape) << loaded.error.toStdString();
    ASSERT_EQ(loaded.tape->size(), 1'935'078u);
    EXPECT_FALSE(loaded.tape->gap());
    constexpr int64_t midnight = 1'797'552'000'000;
    for (const int64_t size : chart::ExecutionAxis::kCandleSizes) {
        QFile file(QString("%1/bars-%2T.bin").arg(day).arg(size));
        ASSERT_TRUE(file.open(QIODevice::ReadOnly));
        const QByteArray reference = file.readAll();
        constexpr qsizetype kBar = 21 * 8;
        const auto word = [&](size_t bar, int field) {
            return qFromLittleEndian<quint64>(reference.constData() + qsizetype(bar) * kBar + field * 8);
        };
        const size_t count = size_t(reference.size() / kBar);
        size_t seen = 0, complete = 0, ties = 0;
        bool crosses = false;
        const auto compare = [&](const EventCandle& b) {
            ASSERT_LT(seen, count);
            const quint64 got[21] = {b.firstId, b.lastId, b.firstOrdinal, b.count, quint64(b.firstMs), quint64(b.lastMs),
                quint64(b.minMs), quint64(b.maxMs), quint64(b.open), quint64(b.high), quint64(b.low), quint64(b.close),
                quint64(b.volume), quint64(b.buy), quint64(b.sell), quint64(b.unknown), b.notional.high, b.notional.low,
                quint64(b.maxFill), b.maxFillId, quint64(b.closed) | quint64(b.leftClipped) << 1};
            for (int f = 0; f < 21; ++f) ASSERT_EQ(got[f], word(seen, f)) << size << "T bar " << seen << " field " << f;
            crosses |= b.minMs < midnight && b.maxMs >= midnight;
            ties += b.minMs == b.maxMs;
            complete += b.complete();
            ++seen;
        };
        // In uneven steps of the replay clock, as arrivals reach the chart.
        EventReplaySession session(loaded.tape);
        session.observe = compare;
        std::vector<Bar> shown = session.select(size);
        int64_t clock = loaded.tape->windowStart(), step = 1;
        while (!session.status().ended) {
            clock += step = step * 7 % 90'001 + 1;
            for (const auto& bar : session.advanceTo(clock)) {
                if (!shown.empty() && shown.back().timeStartMs == bar.timeStartMs) shown.back() = bar;
                else shown.push_back(bar);
            }
            if (HasFatalFailure()) return;
        }
        ASSERT_EQ(seen + 1, count) << "all but the forming candle";
        EXPECT_EQ(shown.size(), complete + 1);
        EXPECT_EQ(shown.back().exchangeMs, int64_t(word(count - 1, 4)));
        EXPECT_EQ(session.status().formingCount, word(count - 1, 3));
        EXPECT_FALSE(shown.back().isClosed);
        const size_t open = count - 1;
        EXPECT_EQ(shown.back().open, double(word(open, 8)) / 100);
        EXPECT_EQ(shown.back().high, double(word(open, 9)) / 100);
        EXPECT_EQ(shown.back().low, double(word(open, 10)) / 100);
        EXPECT_EQ(shown.back().close, double(word(open, 11)) / 100);
        EXPECT_EQ(shown.back().volume, double(word(open, 12)) / 1e8);
        EXPECT_TRUE(crosses);
        for (size_t i = 1; i < shown.size(); ++i)
            ASSERT_EQ(shown[i].timeStartMs, shown[i - 1].timeEndMs) << "equal slots without a hole";
        // The same candles from one regrouping, as a size change makes them.
        session.observe = {};
        const auto regrouped = session.select(size);
        ASSERT_EQ(regrouped.size(), shown.size());
        for (size_t i = 0; i < shown.size(); ++i)
            ASSERT_TRUE(regrouped[i].timeStartMs == shown[i].timeStartMs && regrouped[i].volume == shown[i].volume &&
                        regrouped[i].close == shown[i].close && regrouped[i].isClosed == shown[i].isClosed);
        RecordProperty("candles", int(count));
        std::cout << size << "T: " << seen << " closed candles equal the reference in 21 fields (" << complete
                  << " complete, " << seen - complete << " cut by the start of the input, " << ties
                  << " inside one millisecond); the forming one equals it in count, start, OHLC and volume\n";
    }
}
} // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
