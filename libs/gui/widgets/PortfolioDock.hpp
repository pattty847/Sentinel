#pragma once
#include "DockablePanel.hpp"
#include "PortfolioModel.hpp"
#include <QHash>

namespace portfolio { class WebullReader; struct Reply; }
class QLabel;
class QPlainTextEdit;
class QPushButton;
class QTableView;
class QHBoxLayout;

class PortfolioDock final : public DockablePanel {
    Q_OBJECT
public:
    explicit PortfolioDock(QWidget* parent = nullptr);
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
    void received(const portfolio::Reply& reply);
    portfolio::WebullReader* reader = nullptr;
    QPushButton* load = nullptr;
    QLabel* timestamp = nullptr;
    QWidget* inspector = nullptr;
    // Pin the first verified account for this session, even after a failed refresh.
    QString identity;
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
