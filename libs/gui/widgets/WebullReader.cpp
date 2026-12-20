#include "WebullReader.hpp"
#include "config/AgentHostMode.hpp"
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QTimer>
#include <cmath>

static QByteArray adapter() {
    static const bool initialized = [] { Q_INIT_RESOURCE(portfolio_adapter); return true; }();
    Q_UNUSED(initialized);
    QFile file(":/widgets/webull_snapshot.py");
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray{};
}

namespace portfolio {
namespace {
constexpr int limit = 131072;
bool identityValid(const QString& id) {
    static const QRegularExpression pattern("\\A[0-9a-f]{64}\\z");
    return pattern.match(id).hasMatch();
}
}

Reply WebullReader::decode(const QByteArray& bytes, const QString& expected) {
    if (bytes.size() > limit) return {};
    const auto root = QJsonDocument::fromJson(bytes).object();
    Reply result;
    result.identity = root["identity"].toString();
    const auto status = root["status"].toString();
    if (status == "account" || (identityValid(result.identity) && !expected.isEmpty() && result.identity != expected)) {
        result.status = Reply::Account;
        return result;
    }
    if (!identityValid(result.identity)) return {};
    if (status == "reauthorize") {
        result.status = Reply::Reauthorize;
        return result;
    }
    if (status == "failed" || status == "currency") {
        result.status = status == "failed" ? Reply::Failed : Reply::Unsupported;
        return result;
    }
    if (status != "ok" || !root["partial"].isBool() || !root["rows"].isArray()) return {};
    const auto rows = root["rows"].toArray();
    if (rows.size() > 250) return {};
    bool valid = true;
    auto amount = [&](QJsonValue v) -> Amount {
        if (v.isNull()) return {};
        if (!v.isDouble() || !std::isfinite(v.toDouble()) || std::abs(v.toDouble()) > 1e13)
            valid = false;
        return v.toDouble() * 100;
    };
    auto& s = result.snapshot;
    s.broker = true;
    s.netLiquidation = amount(root["equity"]);
    s.cash = amount(root["cash"]);
    s.partial = root["partial"].toBool();
    QSet<QString> seen;
    static const QRegularExpression symbol("\\A[A-Z][A-Z0-9]{0,9}(?:[.-][A-Z])?\\z");
    for (const auto& item : rows) {
        const auto row = item.toObject();
        const auto ticker = row["symbol"].toString();
        if (!symbol.match(ticker).hasMatch() || seen.contains(ticker)) return {};
        seen.insert(ticker);
        const double shares = row["shares"].toDouble();
        if (!row["shares"].isDouble() || !std::isfinite(shares) || std::abs(shares) > 1e13) return {};
        const auto last = amount(row["last"]);
        if (last && *last < 0) return {};
        auto basis = amount(row["basis"]);
        if (basis && *basis <= 0) basis.reset();
        s.rows.append(Position{"EQ:" + ticker, "US equity", shares, last, basis,
            QColor::fromHsv((210 + seen.size()*67) % 360, 102, 235), {}, true,
            amount(row["value"]), amount(row["gain"])});
    }
    if (!valid) return {};
    result.status = Reply::Loaded;
    return result;
}

WebullReader::~WebullReader() { cancel(); }

void WebullReader::cancel() {
    if (!active) return;
    auto* process = active;
    active = nullptr;
    disconnect(process, nullptr, this, nullptr);
    if (process->state() != QProcess::NotRunning) {
        connect(process, &QProcess::started, process, &QProcess::kill);
        process->kill();
    } else process->deleteLater();
    buffer.clear();
}

void WebullReader::request(const QString& expected, int timeoutMs) {
    cancel();
    const QString root = qEnvironmentVariable("SENTINEL_COPENET_ROOT", QDir::homePath() + "/Programming/CopeNet");
    if (AgentHostMode::active() || !QDir::isAbsolutePath(root) || (!expected.isEmpty() && !identityValid(expected))) {
        emit completed({});
        return;
    }
    auto* process = new QProcess(QCoreApplication::instance());
    active = process;
    process->setStandardErrorFile(QProcess::nullDevice());
    QProcessEnvironment env;
    env.insert("HOME", QDir::homePath());
    env.insert("PATH", "/usr/bin:/bin");
    process->setProcessEnvironment(env);
    process->setWorkingDirectory(root);
    connect(process, &QProcess::finished, process, &QObject::deleteLater);
    connect(process, &QProcess::errorOccurred, process, [process](auto error) {
        if (error == QProcess::FailedToStart) process->deleteLater();
    });
    auto fail = [this, process] {
        if (active != process) return;
        cancel();
        emit completed({});
    };
    connect(process, &QProcess::errorOccurred, this, fail);
    connect(process, &QProcess::readyReadStandardOutput, this, [this, process, fail] {
        buffer += process->readAllStandardOutput();
        if (buffer.size() > limit) fail();
    });
    connect(process, &QProcess::finished, this, [this, process, expected](int code, auto status) {
        if (active != process) return;
        buffer += process->readAllStandardOutput();
        const auto result = !code && status == QProcess::NormalExit ? decode(buffer, expected) : Reply{};
        cancel();
        emit completed(result);
    });
    auto* timer = new QTimer(process);
    timer->setSingleShot(true);
    connect(timer, &QTimer::timeout, this, fail);
    timer->start(timeoutMs);
    process->start(QDir(root).filePath(".venv/bin/python"), {"-I", "-B", "-"});
    if (active == process) {
        process->write(adapter() + "\nrun('" + expected.toLatin1() + "')\n");
        process->closeWriteChannel();
    }
}
} // namespace portfolio
