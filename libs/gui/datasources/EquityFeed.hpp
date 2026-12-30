#pragma once
#include "CandleSeriesBuffer.hpp"
#include <QThread>
#include <QMutex>
#include <QFuture>
#include <QVariantList>
#include <QPointer>
#include <memory>
#include <optional>

// A subscription is one cancellable worker. Providers publish complete, sorted snapshots
// and/or revisions of the forming bar. Only the GUI receiver owns the candle buffer.
class EquitySubscription : public QThread {
    Q_OBJECT
public:
    virtual bool retune(quint64, qint64) { return false; }
signals:
    void snapshot(const std::vector<CandleSeriesBuffer::CandleBar>& bars);
    // sessions: the extended hours announced with these bars, if the provider supplies any.
    void page(quint64 id, const std::vector<CandleSeriesBuffer::CandleBar>& bars,
              const std::vector<StockSession>& sessions = {});
    // The newest bar changed or new ones follow it (CandleSeriesBuffer::extendObserved).
    void extended(quint64 id, const std::vector<CandleSeriesBuffer::CandleBar>& bars);
    void note(quint64 id, const QString& text);
    void status(const QString& text);
};

class EquityFeed {
public:
    virtual ~EquityFeed() = default;
    virtual std::vector<int64_t> intervals() const = 0;
    virtual EquitySubscription* create(const QString& ticker, int64_t interval) const = 0;
};

std::unique_ptr<EquityFeed> makeEquityFeed(QString interpreter = {});

class EquitySelection : public QObject {
public:
    explicit EquitySelection(std::unique_ptr<EquityFeed> provider) : feed(std::move(provider)) {}
    ~EquitySelection() override;
    void select(const QString& key, int64_t ms, CandleSeriesBuffer* buffer);
    void retry();
    std::function<void(const QString&)> showStatus;
    std::function<void(bool)> loading;
    std::function<void()> received;
    std::unique_ptr<EquityFeed> feed;
    qint64 pairInterval = 0;
    QHash<QString, qint64> choices;
private:
    void stop();
    EquitySubscription* worker = nullptr;
    QString symbol;
    int64_t interval = 0;
    QList<EquitySubscription*> retiring;
    quint64 generation = 0;
    QPointer<CandleSeriesBuffer> target;
};

// No value indicates a failed lookup. An empty list is a successful search with no matches.
std::optional<QVariantList> decodeEquitySuggestions(const QByteArray& payload);
QFuture<QVariantList> lookupEquities(QString query);
