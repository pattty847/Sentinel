#pragma once
#include "DockablePanel.hpp"
#include "PortfolioModel.hpp"
#include <QHash>

class QLabel;
class QPlainTextEdit;
class QPushButton;
class QTableView;
class QHBoxLayout;

class PortfolioDock final : public DockablePanel {
    Q_OBJECT
public:
    explicit PortfolioDock(portfolio::Sample sample, QWidget* parent = nullptr);
    void buildUi() override;

signals:
    void symbolSelected(const QString& symbol, const QString& assetType);

protected:
    bool eventFilter(QObject*, QEvent*) override;

private:
    void preview(int state);
    void refresh();
    void resizeColumns();
    void select(int row);
    void detail();
    void edit(bool active);
    int selectedRow() const;

    portfolio::Model* model;
    // Each dock owns one immutable sample account. Instrument keys survive sort and preview changes.
    QHash<QString, QString> notes;
    QString selected;
    bool masked = true;
    bool narrow = false;
    QLabel *warning, *equity, *gain, *invested, *cash, *title, *meta, *note, *subtitle;
    QPushButton *privacy, *write;
    QPlainTextEdit* editor;
    QTableView* table;
    QWidget *body, *band;
    QHBoxLayout* segments;
};
