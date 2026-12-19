#pragma once
#include "CandleSeriesBuffer.hpp"
#include <QThread>
#include <QPointer>
#include <memory>

// A subscription is one cancellable worker. Providers publish complete, sorted snapshots
// and/or revisions of the forming bar. Only the GUI receiver owns the candle buffer.
class EquitySubscription : public QThread {
    Q_OBJECT
signals:
    void snapshot(const std::vector<CandleSeriesBuffer::CandleBar>& bars);
    void revision(const CandleSeriesBuffer::CandleBar& bar);
    void status(const QString& text);
};

class EquityFeed {
public:
    virtual ~EquityFeed() = default;
    virtual std::vector<int64_t> intervals() const = 0;
    virtual EquitySubscription* create(const QString& ticker, int64_t interval) const = 0;
};

std::unique_ptr<EquityFeed> makeEquityFeed();

class EquitySelection : public QObject {
public:
    explicit EquitySelection(std::unique_ptr<EquityFeed> provider) : feed(std::move(provider)) {}
    ~EquitySelection() override;
    void select(const QString& key, int64_t ms, CandleSeriesBuffer* buffer);
    std::function<void(const QString&)> showStatus;
    std::unique_ptr<EquityFeed> feed;
    qint64 pairInterval = 0;
    QHash<QString, qint64> choices;
private:
    void stop();
    EquitySubscription* worker = nullptr;
    QString symbol;
    int64_t interval = 0;
    int64_t sequence = 0;
    quint64 generation = 0;
    QPointer<CandleSeriesBuffer> target;
};

#include <QFuture>
#include <QVariantList>
QFuture<QVariantList> lookupEquities(QString query);
