#include "PortfolioModel.hpp"
#include <QLocale>
#include <algorithm>

namespace portfolio {
Sample demo() {
    return {324075, {
        {"EQ:VTI", "US total market", 34, 28750, 25240, QColor("#89aff8"), "Core holding. Review allocation before adding."},
        {"EQ:GOOG", "Alphabet", 21, 22675, 19510, QColor("#a89bf4"), "What would change my view on search margins?"},
        {"EQ:ASX", "ASE Technology", 180, 1892, 1642, QColor("#57c7bd"), "If I trim into earnings, what would make me buy back?"},
        {"EQ:SOFI", "SoFi Technologies", 125, 1748, 1926, QColor("#f1ba77"), "Check credit performance at the next report."},
        {"EQ:SLI", "Standard Lithium", 250, 410, 452, QColor("#df93bc"), "What evidence would confirm commercial demand?"}
    }};
}

Amount Position::value() const {
    if (!last || *last < 0) return {};
    return qint64(shares) * *last;
}

Amount Position::gain() const {
    if (!value() || !basis || *basis <= 0) return {};
    return *value() - qint64(shares) * *basis;
}

Model::Model(Sample sample, QObject* parent) : QAbstractTableModel(parent), source(std::move(sample)) {
    preview(Snapshot);
}

int Model::rowCount(const QModelIndex& parent) const {
    return parent.isValid() ? 0 : rows.size();
}

void Model::preview(State state) {
    beginResetModel();
    rows = source.rows;
    if (state == Offline || state == Empty) rows.clear();
    if (state == Partial && !rows.empty()) rows.last().basis.reset();
    equity = rows.empty() ? Amount{} : Amount{cash()};
    gain = rows.empty() ? Amount{} : Amount{0};
    for (const auto& p : std::as_const(rows)) {
        if (equity && p.value()) *equity += *p.value();
        else equity.reset();
        if (gain && p.gain()) *gain += *p.gain();
        else gain.reset();
    }
    orderRows();
    endResetModel();
}

bool Model::allocationAvailable() const {
    return equity && *equity > 0 && gain && cash() >= 0 &&
           std::all_of(rows.begin(), rows.end(), [](const Position& p) { return p.shares >= 0; });
}

void Model::format(bool compact, bool hide) {
    narrow = compact;
    masked = hide;
    if (!rows.empty()) emit dataChanged(index(0, 0), index(rowCount()-1, Columns-1));
}

QString Model::money(Amount cents, bool sign) const {
    if (!cents) return "—";
    if (masked) return "••••";
    static const QLocale us(QLocale::English, QLocale::UnitedStates);
    return QString(*cents < 0 ? "−" : sign ? "+" : "") + "$" +
           us.toString(std::abs(*cents) / 100.0, 'f', 2);
}

QString Model::weight(Amount value) const {
    if (!value || !equity || *equity <= 0) return "—";
    return QString::number(100.0 * *value / *equity, 'f', 1) + "%";
}

QVariant Model::headerData(int column, Qt::Orientation orientation, int role) const {
    static const QStringList names{"Holding", "Shares", "Last", "Value", "Open P&L", "Weight"};
    if (orientation == Qt::Horizontal && role == Qt::TextAlignmentRole)
        return int(Qt::AlignVCenter | (column == Holding ? Qt::AlignLeft : Qt::AlignRight));
    if (orientation == Qt::Horizontal && role == Qt::DisplayRole) return names.value(column);
    return {};
}

QVariant Model::data(const QModelIndex& idx, int role) const {
    if (!idx.isValid() || idx.row() >= rowCount()) return {};
    const auto& p = row(idx.row());
    if (role == Qt::DecorationRole && idx.column() == Holding) return p.color;
    if (role == Qt::ForegroundRole && idx.column() == Gain && p.gain())
        return QColor(*p.gain() < 0 ? "#ff9089" : "#63dfb6");
    if (role != Qt::DisplayRole) return {};
    const QString shares = masked ? "•••" : QString::number(p.shares);
    switch (idx.column()) {
    case Holding: return p.ticker() + "\n" + (narrow ? shares + " shares" : p.name);
    case Shares: return shares;
    case Last: return money(p.last);
    case Value: return money(p.value()) + (narrow ? "\n" + weight(p.value()) : QString());
    case Gain: {
        if (!p.gain()) return p.value() ? "—\nNo basis" : "—\nNo price";
        QString pct = "—";
        if (p.shares) {
            const double rate = 100.0 * *p.gain() / std::abs(qint64(p.shares) * *p.basis);
            pct = (rate > 0 ? "+" : "") + QString::number(rate, 'f', 1) + "%";
        }
        return money(p.gain(), true) + "\n" + pct;
    }
    case Weight: return weight(p.value());
    }
    return {};
}

void Model::orderRows() {
    if (sortColumn < 0) return;
    auto number = [this](const Position& p) -> Amount {
        switch (sortColumn) {
        case Shares: return p.shares;
        case Last: return p.last;
        case Gain: return p.gain();
        default: return p.value();
        }
    };
    std::stable_sort(rows.begin(), rows.end(), [&](const Position& a, const Position& b) {
        if (sortColumn != Holding && (!number(a) || !number(b)))
            return number(a).has_value();
        const auto& left = direction == Qt::AscendingOrder ? a : b;
        const auto& right = direction == Qt::AscendingOrder ? b : a;
        return sortColumn == Holding ? left.key < right.key : number(left) < number(right);
    });
}

void Model::sort(int column, Qt::SortOrder order) {
    if (column < 0 || column >= Columns) return;
    beginResetModel();
    sortColumn = column;
    direction = order;
    orderRows();
    endResetModel();
}
} // namespace portfolio
