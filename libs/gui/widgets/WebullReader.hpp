#pragma once

#include "PortfolioModel.hpp"
#include <QProcess>

namespace portfolio {
struct Reply {
    enum Status { Unknown, Account, Reauthorize, Failed, Unsupported, Loaded } status = Unknown;
    QString identity;
    Sample snapshot{};
};

class WebullReader final : public QObject {
    Q_OBJECT
public:
    using QObject::QObject;
    ~WebullReader() override;
    void request(const QString& expected, int timeoutMs = 30000);
    static Reply decode(const QByteArray& bytes, const QString& expected);

signals:
    void completed(const portfolio::Reply& reply);

private:
    void cancel();
    QProcess* active = nullptr;
    QByteArray buffer;
};
} // namespace portfolio
