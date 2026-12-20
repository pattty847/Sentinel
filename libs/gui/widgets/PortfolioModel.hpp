#pragma once

#include <QAbstractTableModel>
#include <QColor>
#include <optional>

namespace portfolio {
// USD cents, including fractional cents. Round only for display.
using Amount = std::optional<double>;
struct Position {
    QString key, name;
    double shares;
    Amount last, basis;
    QColor color;
    QString note;
    bool broker = false;
    Amount marketValue{}, unrealized{};

    QString ticker() const { return key.startsWith("EQ:") ? key.mid(3) : key; }
    Amount value() const;
    Amount gain() const;
};

struct Sample {
    Amount cash;
    QList<Position> rows;
    Amount netLiquidation{};
    bool broker = false;
    bool partial = false;
};
Sample demo();

enum Column { Holding, Shares, Last, Value, Gain, Weight, Columns };
enum State { Snapshot, Stale, Partial, Offline, Empty };

class Model final : public QAbstractTableModel {
public:
    explicit Model(Sample sample, QObject* parent);
    int rowCount(const QModelIndex& = {}) const override;
    int columnCount(const QModelIndex& = {}) const override { return Columns; }
    QVariant data(const QModelIndex&, int role) const override;
    QVariant headerData(int, Qt::Orientation, int) const override;
    void sort(int column, Qt::SortOrder order) override;
    void preview(State state);
    void format(bool narrow, bool masked);
    const Position& row(int i) const { return rows.at(i); }
    bool allocationAvailable() const;
    void replace(Sample snapshot) { source = std::move(snapshot); preview(Snapshot); }
    bool reconciled() const;
    bool incomplete() const;
    Amount cash() const { return source.cash; }
    Amount equity, gain;
    QString money(Amount cents, bool sign = false) const;
    QString weight(Amount value) const;

private:
    void orderRows();
    Sample source;
    QList<Position> rows;
    bool masked = true;
    bool narrow = false;
    int sortColumn = -1;
    Qt::SortOrder direction = Qt::AscendingOrder;
};
} // namespace portfolio
