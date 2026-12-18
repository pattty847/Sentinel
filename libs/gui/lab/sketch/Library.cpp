#include "Lab.hpp"
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QHeaderView>
#include <QTableWidget>
#include <QVBoxLayout>
#include <QDateTime>
#include <QDesktopServices>
#include <QFileDialog>
#include <QLabel>
#include <QMenu>
#include <QPushButton>
#include <QUrl>
#include <QUuid>

namespace sketch {
void Lab::refreshLibrary() {
    const auto count = library_.entryList({"*.json"}, QDir::Files).size();
    files_->setText(QString("Library   %1").arg(count));
    files_->setToolTip(library_.absolutePath());
}

void Lab::saveCurrent() {
    if (!save_->isEnabled() || canvas_->busy()) return;
    auto rec = canvas_->item();
    rec.intended = Tool(expected_->currentIndex());
    const auto id = QUuid::createUuid().toString(QUuid::Id128).left(8);
    const auto filename = QDateTime::currentDateTime().toString("yyyy-MM-dd HH-mm-ss-zzz ") +
                          name(rec.intended) + " " + id + ".json";
    if (!library_.mkpath(".") || !save(library_.filePath(filename), rec)) {
        feedback_->setText("Could not save. Check folder permissions.");
        return;
    }
    canvas_->markSaved(rec.intended);
    refreshLibrary();
}

void Lab::openFile(QString file) {
    if (file.isEmpty()) return;
    Recording item;
    if (!load(file,item)) {
        feedback_->setText("Could not read this gesture file.");
        return;
    }
    setDrawing(false);
    canvas_->review(item);
}

void Lab::browse() {
    QMenu menu(this);
    const auto files = library_.entryList({"*.json"}, QDir::Files,QDir::Time);
    for (const auto& file : files.mid(0,10)) {
        auto* entry = menu.addAction(file.chopped(14));
        connect(entry,&QAction::triggered,this,[this,file]{ openFile(library_.filePath(file)); });
    }
    if (!files.empty()) {
        menu.addSeparator();
        menu.addAction("Check all saved gestures…",this,[this,files]{ compareSaved(files); });
    }
    menu.addAction("Open gesture…",this,[this]{
        openFile(QFileDialog::getOpenFileName(this,"Open a gesture",library_.absolutePath(),"Gesture (*.json)"));
    });
    menu.addAction("Show gesture folder",this,[this]{
        if (!library_.mkpath(".") || !QDesktopServices::openUrl(QUrl::fromLocalFile(library_.absolutePath())))
            feedback_->setText("Could not open the gesture folder.");
    });
    menu.exec(files_->mapToGlobal(QPoint(0,files_->height())));
}

// Re-evaluate the original samples. Neither the label nor the original guess
// is used to select a geometry or rewritten by this comparison.
void Lab::compareSaved(const QStringList& files) {
    QDialog dialog(this);
    dialog.setWindowTitle("Compare saved gestures");
    dialog.resize(780,480);
    auto* layout = new QVBoxLayout(&dialog);
    auto* header = new QLabel(&dialog);
    layout->addWidget(header);
    auto* table = new QTableWidget(0,5,&dialog);
    table->setHorizontalHeaderLabels({"Captured","Intended","Original","Now","Result"});
    table->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
    table->horizontalHeader()->setSectionResizeMode(0,QHeaderView::ResizeToContents);
    table->verticalHeader()->hide();
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setSelectionMode(QAbstractItemView::SingleSelection);
    table->setShowGrid(false);
    layout->addWidget(table);
    int hits = 0, skipped = 0;
    for (const auto& file : files) {
        const auto path = library_.filePath(file);
        Recording rec;
        if (!load(path,rec)) {
            ++skipped;
            continue;
        }
        const auto now = interpret(analyze(rec.stroke).choice(canvas_->threshold),rec.stroke);
        const bool correct = now == rec.intended;
        if (correct) ++hits;
        const int r = table->rowCount();
        table->insertRow(r);
        const QStringList values{file.left(23),name(rec.intended),name(rec.predicted),
                                 name(now),correct ? "Match" : "Miss"};
        for (int j=0; j<5; ++j) table->setItem(r,j,new QTableWidgetItem(values[j]));
        table->item(r,0)->setData(Qt::UserRole,path);
        table->item(r,4)->setForeground(QColor(correct ? "#79d8bc" : "#ffc46a"));
    }
    header->setText(QString("%1 / %2 match your labels at minimum fit %3.   %4 unreadable.")
                    .arg(hits).arg(table->rowCount()).arg(canvas_->threshold).arg(skipped));
    table->setSortingEnabled(true);
    table->sortItems(4,Qt::DescendingOrder);
    if (table->rowCount()) table->selectRow(0);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close,&dialog);
    auto* replay = buttons->addButton("Replay selected",QDialogButtonBox::AcceptRole);
    replay->setEnabled(table->rowCount() > 0);
    layout->addWidget(buttons);
    connect(buttons,&QDialogButtonBox::accepted,&dialog,&QDialog::accept);
    connect(buttons,&QDialogButtonBox::rejected,&dialog,&QDialog::reject);
    connect(table,&QTableWidget::cellDoubleClicked,&dialog,&QDialog::accept);
    if (dialog.exec() == QDialog::Accepted && table->currentRow() >= 0)
        openFile(table->item(table->currentRow(),0)->data(Qt::UserRole).toString());
}
} // namespace sketch
