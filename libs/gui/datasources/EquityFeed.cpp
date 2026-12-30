#include "EquityFeed.hpp"
#include "models/ChartInstrument.hpp"
#include "widgets/ResearchProcess.hpp"
#include "SentinelLogging.hpp"
#include "LogString.hpp"
#include <QDir>
#include <QDateTime>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStandardPaths>
#include <cmath>
#include <type_traits>

namespace {
using Bar = CandleSeriesBuffer::CandleBar;
constexpr qint64 kEndMs = 4102444800000LL; // 2100-01-01
// Hours only decorate the bars. One malformed, unordered or overlapping row drops them all, never a bar.
std::vector<StockSession> decodeSessions(const QJsonArray& rows) {
    static const QStringList kinds{"pre", "post", "overnight"}; // StockSession::Kind
    constexpr qsizetype most = 4096;
    if (rows.size() > most) return {};
    std::vector<StockSession> out;
    out.reserve(size_t(rows.size()));
    for (const auto& value : rows) {
        const auto row = value.toArray();
        const auto kind = kinds.indexOf(row[2].toString());
        const auto start = row[0].toInteger(), end = row[1].toInteger();
        if (row.size() != 3 || kind < 0 || start <= 0 || end <= start || end > kEndMs ||
            (!out.empty() && start < out.back().endMs)) return {};
        out.push_back({start, end, StockSession::Kind(kind)});
    }
    return out;
}
class YahooSubscription final : public EquitySubscription {
public:
    YahooSubscription(QString ticker, QString interpreter)
        : ticker_(std::move(ticker)), interpreter_(std::move(interpreter)) {}
    bool retune(quint64 id, qint64 ms) override {
        QMutexLocker lock(&mutex_);
        pending_ = QByteArray::number(id) + " " + QByteArray::number(ms) + "\n";
        return true;
    }
private:
    QString ticker_, interpreter_;
    QMutex mutex_;
    QByteArray pending_;

    bool decode(const QJsonArray& row, Bar& bar) const {
        if (row.size() != 7) return false;
        for (const auto& value : row)
            if (!value.isDouble() || !std::isfinite(value.toDouble())) return false;
        const auto start = row[0].toInteger(), end = row[1].toInteger();
        if (start <= 0 || end <= start || end > kEndMs) return false;
        bar = {start, end, row[2].toDouble(), row[3].toDouble(), row[4].toDouble(),
               row[5].toDouble(), row[6].toDouble()};
        return bar.low > 0 && bar.low <= std::min(bar.open, bar.close)
            && bar.high >= std::max(bar.open, bar.close) && bar.volume >= 0;
    }

    void receive(const QByteArray& line) {
        const auto message = QJsonDocument::fromJson(line).object();
        const auto id = message["generation"].toInteger();
        if (message.contains("status")) {
            emit note(id, message["status"].toString().left(320));
        } else if (message["bars"].isArray()) {
            std::vector<Bar> bars;
            const auto rows = message["bars"].toArray();
            if (rows.size() > qsizetype(CandleSeriesBuffer::maxObservedBars)) {
                emit note(id, "Equity snapshot exceeds supported date range");
                return;
            }
            bars.reserve(rows.size());
            const auto now = QDateTime::currentMSecsSinceEpoch();
            for (const auto& row : rows) {
                Bar bar;
                if (!decode(row.toArray(), bar) || (!bars.empty() && bar.timeStartMs < bars.back().timeEndMs))
                    continue;
                bar.isClosed = bar.timeEndMs <= now;
                bars.push_back(bar);
            }
            emit page(id, bars, decodeSessions(message["sessions"].toArray()));
        }
    }

    void run() override {
        const QDir scripts(ResearchProcess::scriptsPath());
#ifdef Q_OS_WIN
        const QString python = scripts.filePath(".venv/Scripts/python.exe");
#else
        const QString python = scripts.filePath(".venv/bin/python");
#endif
        const QString cache = QStandardPaths::writableLocation(QStandardPaths::CacheLocation) + "/equities/yahoo";
        QProcess process;
        process.setWorkingDirectory(scripts.absolutePath());
        process.start(interpreter_.isEmpty() ? python : interpreter_, {"stocks/equity_feed.py", ticker_, cache});
        if (!process.waitForStarted(5000)) {
            emit status("Equity feed needs Python. Run uv sync in scripts");
            return;
        }
        while (!isInterruptionRequested() && process.state() != QProcess::NotRunning) {
            {
                QMutexLocker lock(&mutex_);
                if (!pending_.isEmpty() && !process.bytesToWrite()) {
                    process.write(pending_);
                    pending_.clear();
                }
            }
            process.waitForReadyRead(80);
            const auto error = process.readAllStandardError();
            if (!error.isEmpty()) sLog_Warning("equity feed " << sentinel::logging::logString(error.left(512).toStdString()));
            if (process.bytesAvailable() > 8 * 1024 * 1024) break;
            while (process.canReadLine()) receive(process.readLine());
        }
        if (!isInterruptionRequested()) emit status("Equity feed stopped. Check the GUI log");
        process.kill();
        process.waitForFinished(2000);
    }
};

class YahooFeed final : public EquityFeed {
    QString interpreter_;
public:
    explicit YahooFeed(QString interpreter) : interpreter_(std::move(interpreter)) {}
    std::vector<int64_t> intervals() const override {
        return instrument::equityIntervals;
    }
    EquitySubscription* create(const QString& ticker, int64_t) const override {
        return new YahooSubscription(ticker, interpreter_);
    }
};
}

std::unique_ptr<EquityFeed> makeEquityFeed(QString interpreter) {
    return std::make_unique<YahooFeed>(std::move(interpreter));
}

EquitySelection::~EquitySelection() {
    stop();
    for (auto* thread : retiring) {
        thread->wait();
        delete thread;
    }
}

void EquitySelection::stop() {
    ++generation;
    if (!worker) return;
    worker->requestInterruption();
    retiring.append(worker);
    connect(worker, &QThread::finished, this, [this, thread = worker] {
        if (retiring.removeOne(thread)) thread->deleteLater();
    }, Qt::QueuedConnection);
    if (worker->isFinished()) {
        retiring.removeOne(worker);
        worker->deleteLater();
    }
    worker = nullptr;
    if (target) target->discardSeries(symbol, interval);
}

void EquitySelection::retry() {
    if (!worker) return;
    if (worker->isRunning() && worker->retune(++generation, interval)) return;
    const auto key = symbol;
    stop();
    symbol.clear();
    select(key, interval, target);
}

void EquitySelection::select(const QString& key, int64_t ms, CandleSeriesBuffer* buffer) {
    if (symbol == key && interval == ms && target == buffer) return;
    const auto supported = feed->intervals();
    if (!key.isEmpty() && std::find(supported.begin(), supported.end(), ms) == supported.end()) return;
    if (worker && key == symbol && target == buffer && worker->isRunning() && worker->retune(++generation, ms)) {
        target->discardSeries(symbol, interval);
        interval = ms;
        if (loading) loading(true);
        showStatus(instrument::executionAxis(key) ? "Verifying replay input…" : "Loading equity candles…");
        return;
    }
    stop();
    symbol = key;
    interval = ms;
    target = buffer;
    if (loading) loading(!key.isEmpty());
    if (key.isEmpty() || !buffer) return;
    showStatus(instrument::executionAxis(key) ? "Verifying replay input…" : "Loading equity candles…");
    worker = feed->create(instrument::providerSymbol(key), ms);
    const auto id = generation;
    worker->retune(id, ms);
    auto apply = [this](quint64 token, const std::vector<Bar>& bars, const std::vector<StockSession>& sessions) {
        if (generation != token || !target) return;
        target->replaceObserved(symbol, interval, bars, sessions);
        if (!bars.empty() && received) received();
        if (loading) loading(false);
    };
    connect(worker, &EquitySubscription::page, this, apply, Qt::QueuedConnection);
    connect(worker, &EquitySubscription::extended, this, [this](quint64 token, const std::vector<Bar>& bars) {
        if (generation != token || !target || target->extendObserved(symbol, interval, bars)) return;
        sLog_Error("candle update refused symbol=" << symbol << " interval=" << interval << " bars=" << bars.size());
        stop(); // a series with a hole or a reordered bar is never drawn
        showStatus("Candles stopped: an update did not follow the newest candle");
    }, Qt::QueuedConnection);
    connect(worker, &EquitySubscription::snapshot, this, [apply, id](const std::vector<Bar>& bars) {
        apply(id, bars, {});
    }, Qt::QueuedConnection);
    connect(worker, &EquitySubscription::note, this, [this](quint64 token, const QString& text) {
        if (generation == token) showStatus(text);
    }, Qt::QueuedConnection);
    connect(worker, &EquitySubscription::status, this, [this, source = worker](const QString& text) {
        if (source != worker) return;
        if (loading) loading(false);
        showStatus(text);
    }, Qt::QueuedConnection);
    worker->start();
}

#include <QEventLoop>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QPromise>
#include <QThreadPool>
#include <QUrlQuery>
#include <QRegularExpression>

std::optional<QVariantList> decodeEquitySuggestions(const QByteArray& payload) {
    const auto object = QJsonDocument::fromJson(payload).object();
    const auto quotes = object.value("quotes");
    static_assert(std::is_same_v<decltype(quotes), const QJsonValue>, "quotes must own its JSON value");
    if (!quotes.isArray() || (object.contains("error") && !object.value("error").isNull()))
        return std::nullopt;
    QVariantList rows;
    QSet<QString> seen;
    static const QRegularExpression ticker("^[A-Z][A-Z0-9]{0,9}(?:-[A-Z])?$");
    const QStringList venues{"NYQ", "NMS", "NGM", "NCM", "ASE", "PCX", "BTS"};
    for (const auto& quote : quotes.toArray()) {
        const auto q = quote.toObject();
        const auto type = q["quoteType"].toString();
        const auto venue = q["exchange"].toString();
        const auto symbol = q["symbol"].toString();
        if ((type != "EQUITY" && type != "ETF") || !venues.contains(venue)
            || !ticker.match(symbol).hasMatch() || seen.contains(symbol)) continue;
        seen.insert(symbol);
        rows << QVariantMap{{"symbol", "EQ:" + symbol}, {"name", q["shortname"].toString().left(80)},
                            {"venue", type + " · " + venue}};
        if (rows.size() == 8) break;
    }
    return rows;
}

QFuture<QVariantList> lookupEquities(QString query) {
    QPromise<QVariantList> promise;
    auto future = promise.future();
    QThreadPool::globalInstance()->start([query, result = std::move(promise)]() mutable {
        result.start();
        QUrl url("https://query1.finance.yahoo.com/v1/finance/search");
        QUrlQuery params;
        params.addQueryItem("q", query);
        params.addQueryItem("newsCount", "0");
        params.addQueryItem("quotesCount", "10");
        url.setQuery(params);
        QNetworkAccessManager client;
        QNetworkRequest request(url);
        request.setTransferTimeout(5000);
        request.setRawHeader("User-Agent", "Mozilla/5.0 Sentinel");
        auto* reply = client.get(request);
        QEventLoop loop;
        QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
        QObject::connect(reply, &QNetworkReply::readyRead, reply, [reply] {
            if (reply->bytesAvailable() > 262144) reply->abort();
        });
        loop.exec();
        if (reply->error() == QNetworkReply::NoError) {
            if (auto rows = decodeEquitySuggestions(reply->readAll()))
                result.addResult(std::move(*rows));
        }
        result.finish();
    });
    return future;
}
