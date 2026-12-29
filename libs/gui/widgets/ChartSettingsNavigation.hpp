#pragma once

#include <QWidget>
#include <QStringList>

class QComboBox;
class QLabel;
class QLineEdit;
class QListWidget;
class QTabWidget;

// One page stack for the wide rail, compact section picker and existing tab consumers.
// Filtering narrows navigation only. It never rebuilds the controls being edited.
class ChartSettingsNavigation final : public QWidget {
public:
    ChartSettingsNavigation(QTabWidget *pages, QWidget *resetActions, QWidget *parent);
    bool selectSection(const QString &name);
    bool clearSearch();

protected:
    void resizeEvent(QResizeEvent *event) override;
    bool eventFilter(QObject *object, QEvent *event) override;

private:
    struct Match {
        QWidget *control = nullptr;
        QLabel *label = nullptr;
    };
    struct Entry {
        QString words;
        Match target;
    };
    void indexPage(int index);
    void search();
    void showSection(int index);
    void step(int direction);
    void focusResult();
    void scrollTo(QWidget *target);
    void highlight(QLabel *label);

    QTabWidget *pages_;
    QWidget *resets_;
    QLineEdit *search_;
    QListWidget *sections_;
    QComboBox *compact_;
    QLabel *heading_, *note_, *empty_, *highlight_ = nullptr;
    QList<QList<Entry>> index_;
    QList<Match> matches_;
};
