#pragma once
#include "Board.hpp"
#include <QStackedWidget>
#include <QDir>

class QLabel;
class QPushButton;
class QComboBox;

namespace sketch {
class Lab final : public QWidget {
public:
    explicit Lab(QDir library);
    void initialize();
    void closeEvent(QCloseEvent*) override;
private:
    void libraryDialog(bool manage);
    QWidget* drawingPage();
    QPushButton *auto_, *tools_, *manage_, *hide_;
    void updateBoard();
    QPushButton* durationButton();
    void setDrawing(bool draw);
    QWidget* header();
    QWidget* options();
    QWidget* inspector();
    QWidget* footer();
    void updateResult();
    void updateHint();
    void saveCurrent();
    void refreshLibrary();
    void browse();
    void compareSaved(const QStringList& files);
    void openFile(QString file);
    void cycle();

    Canvas* canvas_;
    Board* board_;
    QStackedWidget* pages_;
    QPushButton *draw_, *inspect_, *undo_, *redo_, *erase_;
    QLabel* count_;
    QDir library_;
    QComboBox *expected_, *stage_, *examples_;
    QLabel *summary_, *metrics_, *reason_, *hint_, *tag_, *feedback_, *loss_;
    QPushButton *save_, *files_, *replay_, *clear_;
    std::array<QPushButton*,4> matches_{};
};
} // namespace sketch
