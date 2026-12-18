#include "Lab.hpp"
#include <QDialog>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QSettings>
#include <QVBoxLayout>
#include <QDateTime>
#include <QTimeZone>
#include <QCloseEvent>

namespace sketch {
void Lab::closeEvent(QCloseEvent* e) {
    board_->acceptPreview();
    board_->flush();
    QWidget::closeEvent(e);
}

void Lab::libraryDialog(bool manage) {
    board_->acceptPreview();
    QDialog dialog(this);
    dialog.setObjectName("drawingLibrary");
    dialog.setWindowTitle(manage ? "Drawings   /   BTC · USD" : "Drawing tools");
    dialog.resize(386,534);
    dialog.setStyleSheet("QLineEdit, QListWidget {border:1px solid #2c3542; border-radius:6px; padding:7px;}"
        "QListWidget::item {padding:7px;} QListWidget::item:selected {background:#293747; border-radius:4px;}"
        "QLineEdit {color:#eef3fa; selection-background-color:#355776;}");
    auto* column=new QVBoxLayout(&dialog);
    auto* search=new QLineEdit;
    search->setPlaceholderText(manage ? "Find a drawing" : "Find a tool");
    auto* list=new QListWidget;
    column->addWidget(search);
    column->addWidget(list);
    auto* controls=new QHBoxLayout;
    column->addLayout(controls);
    auto* extra=new QPushButton(manage ? "Hide" : "☆  Favorite");
    auto* second=new QPushButton(manage ? "Duplicate" : "Gesture");
    auto* use=new QPushButton(manage ? "Edit" : "Choose");
    use->setObjectName("save");
    controls->addWidget(extra);
    controls->addWidget(second);
    controls->addStretch();
    controls->addWidget(use);
    for (auto b : {extra,second,use}) b->setAutoDefault(false);
    QSettings settings(library_.filePath("tools.ini"),QSettings::IniFormat);
    QStringList stars;
    for (auto f : {Form::Line,Form::Ray,Form::HorizontalRay,Form::Box,Form::Ink,Form::Retracement,
         Form::TrendFib,Form::Long,Form::Short,Form::Range,Form::Pattern,Form::Vwap,Form::Profile})
        stars << title(f);
    stars=settings.value("favorites",stars).toStringList();
    auto current=[&]{return list->currentItem() ? list->currentItem()->data(Qt::UserRole).toInt() : -1;};
    auto populate=[&]{
        const int row=std::max(0,list->currentRow());
        list->clear();
        auto add=[&](QString name,int id,bool starred){
            if (!name.contains(search->text(),Qt::CaseInsensitive)) return;
            auto* item=new QListWidgetItem(name,list);
            item->setData(Qt::UserRole,id);
            if (starred) item->setForeground(QColor("#ffcb79"));
        };
        if (manage) {
            const auto& marks=board_->sheet().marks();
            for (int i=int(marks.size())-1;i>=0;--i) {
                const auto& m=marks[i];
                const QString time=QDateTime::fromMSecsSinceEpoch(qRound64(m.a.x()),QTimeZone::UTC).toString("MMM d HH:mm");
                QString name=title(m.form)+"    "+time;
                if (!m.text.isEmpty()) name+="    "+m.text;
                if (m.hidden) name+="    Hidden";
                if (m.locked) name+="    Locked";
                add(name,i,false);
            }
        } else {
            for (bool star : {true,false}) for (int i=0;i<=int(Form::Note);++i) {
                auto name=title(Form(i));
                if (star==stars.contains(name)) add((star ? "★    " : "     ")+name,i,star);
            }
        }
        list->setCurrentRow(std::min(row,list->count()-1));
    };
    connect(list,&QListWidget::currentRowChanged,&dialog,[&]{
        const int id=current();
        use->setEnabled(id>=0);
        extra->setEnabled(id>=0);
        second->setEnabled(!manage || id>=0);
        if (id<0) return;
        if (manage) extra->setText(board_->sheet().marks()[id].hidden ? "Show" : "Hide");
        else extra->setText(stars.contains(title(Form(id))) ? "★  Unstar" : "☆  Favorite");
    });
    connect(extra,&QPushButton::clicked,&dialog,[&]{
        const int id=current();
        if (id<0) return;
        if (manage) board_->action(id,false);
        else {
            const auto name=title(Form(id));
            if (!stars.removeAll(name)) stars.append(name);
            settings.setValue("favorites",stars);
        }
        populate();
    });
    connect(second,&QPushButton::clicked,&dialog,[&]{
        if (manage) { board_->action(current(),true); populate(); }
        else { board_->arm({}); dialog.reject(); }
    });
    connect(search,&QLineEdit::textChanged,&dialog,populate);
    connect(search,&QLineEdit::returnPressed,use,&QPushButton::click);
    connect(list,&QListWidget::itemActivated,&dialog,&QDialog::accept);
    connect(use,&QPushButton::clicked,&dialog,&QDialog::accept);
    populate();
    search->setFocus();
    if (dialog.exec()==QDialog::Accepted && current()>=0) {
        if (manage) board_->select(current());
        else board_->arm(Form(current()));
    }
    board_->setFocus();
}
} // namespace sketch
