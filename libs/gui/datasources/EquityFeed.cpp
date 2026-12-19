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

namespace {
using Bar = CandleSeriesBuffer::CandleBar;
class YahooSubscription final : public EquitySubscription {
public:
    YahooSubscription(QString ticker, int64_t ms) : ticker_(std::move(ticker)), ms_(ms) {}
private:
    QString ticker_;
    int64_t ms_;

    bool decode(const QJsonArray& row, Bar& bar) const {
        if (row.size() != 6) return false;
        for (const auto& value : row)
            if (!value.isDouble() || !std::isfinite(value.toDouble())) return false;
        const auto start = row[0].toInteger();
        if (start <= 0 || start > 4102444800000LL) return false;
        bar = {start, start + ms_, row[1].toDouble(), row[2].toDouble(), row[3].toDouble(),
               row[4].toDouble(), row[5].toDouble()};
        // The chart zoom uses a nominal 30 days. Actual boundaries are calendar months.
        if (ms_ == 2592000000LL)
            bar.timeEndMs = QDateTime::fromMSecsSinceEpoch(start, Qt::UTC).addMonths(1).toMSecsSinceEpoch();
        return bar.low > 0 && bar.low <= std::min(bar.open, bar.close)
            && bar.high >= std::max(bar.open, bar.close) && bar.volume >= 0;
    }

    void receive(const QByteArray& line) {
        const auto message = QJsonDocument::fromJson(line).object();
        if (message.contains("status")) {
            emit status(message["status"].toString().left(240));
        } else if (message.contains("quote")) {
            Bar bar;
            if (decode(message["quote"].toArray(), bar)) emit revision(bar);
        } else {
            std::vector<Bar> bars;
            const auto rows = message["bars"].toArray();
            bars.reserve(rows.size());
            const auto now = QDateTime::currentMSecsSinceEpoch();
            for (const auto& row : rows) {
                Bar bar;
                if (!decode(row.toArray(), bar) || (!bars.empty() && bar.timeStartMs <= bars.back().timeStartMs))
                    continue;
                bar.isClosed = bar.timeEndMs <= now;
                bars.push_back(bar);
            }
            if (!bars.empty()) emit snapshot(bars);
            else emit status("Invalid equity data");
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
        process.start(python, {"stocks/equity_feed.py", ticker_, QString::number(ms_), cache, "--parent-pipe"});
        if (!process.waitForStarted(5000)) {
            emit status("Equity feed needs Python. Run uv sync in scripts");
            return;
        }
        while (!isInterruptionRequested() && process.state() != QProcess::NotRunning) {
            process.waitForReadyRead(250);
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
public:
    std::vector<int64_t> intervals() const override {
        return instrument::equityIntervals;
    }
    EquitySubscription* create(const QString& ticker, int64_t ms) const override {
        return new YahooSubscription(ticker, ms);
    }
};
}

std::unique_ptr<EquityFeed> makeEquityFeed() { return std::make_unique<YahooFeed>(); }

EquitySelection::~EquitySelection() { stop(); }

void EquitySelection::stop() {
    ++generation;
    if (!worker) return;
    worker->requestInterruption();
    connect(worker, &QThread::finished, worker, &QObject::deleteLater);
    if (worker->isFinished()) worker->deleteLater();
    worker = nullptr;
    if (target) target->discardSeries(symbol, interval);
}

void EquitySelection::select(const QString& key, int64_t ms, CandleSeriesBuffer* buffer) {
    if (symbol == key && interval == ms && target == buffer) return;
    stop();
    symbol = key;
    interval = ms;
    target = buffer;
    if (key.isEmpty() || !buffer) return;
    const auto supported = feed->intervals();
    if (std::find(supported.begin(), supported.end(), ms) == supported.end()) return;
    showStatus("Loading equity candles…");
    worker = feed->create(key.mid(3), ms);
    const auto id = generation;
    connect(worker, &EquitySubscription::status, this, [this, id](const QString& message) {
        if (generation == id) showStatus(message);
    }, Qt::QueuedConnection);
    connect(worker, &EquitySubscription::snapshot, this, [this, id](const std::vector<Bar>& bars) {
        if (generation != id || !target) return;
        target->discardSeries(symbol, interval);
        target->applyHistory(symbol, interval, bars);
    }, Qt::QueuedConnection);
    connect(worker, &EquitySubscription::revision, this, [this, id](const Bar& bar) {
        if (generation == id && target) target->applyUpdate(symbol, interval, bar, ++sequence, false);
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
        const auto quotes = QJsonDocument::fromJson(reply->readAll()).object()["quotes"];
        if (reply->error() == QNetworkReply::NoError && quotes.isArray()) {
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
            result.addResult(rows);
        }
        result.finish();
    });
    return future;
}
