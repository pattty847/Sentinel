#include "PortfolioDock.hpp"
#include "ResearchProcess.hpp"
#include "WebullReader.hpp"
#include "config/AgentHostMode.hpp"
#include <QDateTime>
#include <QLocale>
#include <QComboBox>
#include <QHeaderView>
#include <QKeyEvent>
#include <QLabel>
#include <QPainter>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QStyledItemDelegate>
#include <QTableView>
#include <QVBoxLayout>

using namespace portfolio;

namespace {
class Cells final : public QStyledItemDelegate {
public:
    using QStyledItemDelegate::QStyledItemDelegate;
    void paint(QPainter* painter, const QStyleOptionViewItem& opt, const QModelIndex& idx) const override {
        painter->save();
        const auto r = opt.rect;
        const bool holding = idx.column() == Holding;
        const bool selected = opt.state & QStyle::State_Selected;
        painter->fillRect(r, selected ? "#202d40" : opt.state & QStyle::State_MouseOver ? "#192231" : "#11151d");
        painter->fillRect(r.left(), r.top(), r.width(), 1, QColor("#202834"));
        if (selected && holding) painter->fillRect(r.left(), r.top(), 3, r.height(), QColor("#a8cbff"));
        auto content = r.adjusted(holding ? 12 : 3, 0, -10, 0);
        if (holding) {
            painter->fillRect(content.left(), r.center().y()-11, 8, 8, idx.data(Qt::DecorationRole).value<QColor>());
            content.setLeft(content.left()+15);
        }
        const auto lines = idx.data().toString().split('\n');
        const auto color = idx.data(Qt::ForegroundRole).value<QColor>();
        for (int i = 0; i < lines.size(); ++i) {
            QFont font = opt.font;
            font.setPixelSize(i ? 11 : 13);
            font.setBold(holding && !i);
            painter->setFont(font);
            painter->setPen(color.isValid() ? color : QColor(i ? "#a4b0c1" : "#ebeff6"));
            auto line = content.translated(0, lines.size() == 1 ? 0 : i ? 9 : -8);
            painter->drawText(line, Qt::AlignVCenter | (holding ? Qt::AlignLeft : Qt::AlignRight),
                              QFontMetrics(font).elidedText(lines[i], Qt::ElideRight, content.width()));
        }
        if (opt.state & QStyle::State_HasFocus) {
            painter->setPen(QColor("#a8cbff"));
            painter->drawRect(r.adjusted(1, 1, -2, -2));
        }
        painter->restore();
    }
};

QLabel* label(QBoxLayout* layout, QString text = {}, QString style = {}) {
    auto* result = new QLabel(text);
    result->setTextFormat(Qt::PlainText);
    result->setStyleSheet(style);
    layout->addWidget(result);
    return result;
}

QHBoxLayout* strip(QVBoxLayout* layout, const QString& background, int padding) {
    auto* frame = new QWidget;
    frame->setObjectName("strip");
    frame->setStyleSheet("QWidget#strip { background:" + background + "; }");
    auto* line = new QHBoxLayout(frame);
    line->setContentsMargins(12, padding, 12, padding);
    layout->addWidget(frame);
    return line;
}
} // namespace

PortfolioDock::PortfolioDock(Sample sample, QWidget* parent)
    : DockablePanel("PortfolioDock", "Portfolio", parent), model(new Model(std::move(sample), this)) {
    buildUi();
    preview(Snapshot);
}

PortfolioDock::PortfolioDock(QWidget* parent)
    : DockablePanel("PortfolioDock", "Portfolio", parent), model(new Model({}, this)),
      reader(new WebullReader(this)) {
    buildUi();
    body->hide();
    privacy->setEnabled(false);
    warning->setText(AgentHostMode::active() ? "Webull disabled in agent host." :
        "Disconnected · Load the selected CopeNet account to view USD equities.");
    load->setEnabled(!AgentHostMode::active());
    connect(load, &QPushButton::clicked, this, [this] {
        load->setEnabled(false);
        load->setText("Loading…");
        reader->request(identity);
    });
    connect(reader, &WebullReader::completed, this, &PortfolioDock::received);
}

void PortfolioDock::received(const Reply& reply) {
    load->setEnabled(true);
    load->setText("Refresh");
    const bool auth = reply.status == Reply::Reauthorize;
    if ((auth || reply.status == Reply::Failed) && !identity.isEmpty() &&
        identity == reply.identity && !body->isHidden()) {
        warning->setText(auth ? "Stale · Reauthorize Webull in CopeNet, then refresh." :
                               "Stale · Refresh failed. Showing the previous snapshot.");
        warning->show();
        return;
    }
    if (reply.status != Reply::Loaded) {
        masked = true;
        privacy->setText("Show $");
        privacy->setEnabled(false);
        model->replace({});
        preview(Offline);
        timestamp->setText("Disconnected");
        warning->setText(reply.status == Reply::Unsupported ? "Unsupported currency · USD accounts only." :
            auth ? "Reauthorize Webull in CopeNet, then refresh." :
            reply.status == Reply::Account ? "Account unavailable or changed. Check the selected account in CopeNet." :
            reply.status == Reply::Failed ? "Webull read failed. Check CopeNet sign-in and retry." :
            "Could not verify Webull access. Check the CopeNet installation and production configuration, then retry.");
        return;
    }
    identity = reply.identity;
    setProperty("privatePortfolio", true);
    privacy->setEnabled(true);
    model->replace(reply.snapshot);
    preview(Snapshot);
    body->show();
    QString message;
    if (model->incomplete()) message = "Partial · Missing or unsupported data, or totals differ. Allocation unavailable.";
    else if (!model->rowCount()) message = "No positions · Cash only";
    else if (!model->allocationAvailable())
        message = "Allocation unavailable · Requires positive equity, nonnegative cash and long positions.";
    warning->setText(message);
    warning->setVisible(!message.isEmpty());
    timestamp->setText("Fetched " + QDateTime::currentDateTime().toString("MMM d HH:mm:ss"));
}

void PortfolioDock::buildUi() {
    m_contentWidget->setMinimumSize(290, 200);
    m_contentWidget->setObjectName("portfolio");
    m_contentWidget->setStyleSheet(R"(
        QWidget#portfolio, QScrollArea, QWidget#body { background:#11151d; border:none; }
        QLabel, QPushButton, QComboBox, QPlainTextEdit { font-size:12px; color:#a4b0c1; background:transparent; }
        QPushButton, QComboBox { border:1px solid #354155; border-radius:4px; padding:5px 7px; color:#c3cede; }
        QPushButton:hover { background:#2a3546; }
        QPushButton:disabled { color:#657388; }
        QPlainTextEdit { background:#10151d; border:1px solid #3a465a; color:#ebeff6; padding:5px; }
        QPushButton:focus, QPlainTextEdit:focus, QComboBox:focus { border:1px solid #a8cbff; }
        QTableView { background:#11151d; border:none; outline:none; }
        QHeaderView::section { background:#171e28; border:none; color:#aebdd1; font-size:11px; padding:4px 10px; }
    )");
    auto* layout = new QVBoxLayout(m_contentWidget);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    auto* nav = strip(layout, "#181e28", 8);
    label(nav, "◔  Portfolio", "font:bold 14px; color:#ebeff6");
    subtitle = label(nav, "/  USD");
    nav->addStretch();
    label(nav, reader ? "WEBULL" : "DEMO", "font:bold 11px; color:#f1bc78; background:#382d20; padding:4px; border-radius:3px");
    privacy = new QPushButton("Show $");
    nav->addWidget(privacy);

    auto* scroll = new QScrollArea;
    scroll->setWidgetResizable(true);
    layout->addWidget(scroll, 1);
    auto* page = new QWidget;
    page->setObjectName("body");
    auto* stack = new QVBoxLayout(page);
    stack->setContentsMargins(0, 0, 0, 0);
    stack->setSpacing(0);
    warning = label(stack, {}, "color:#f1bc78; background:#302619; padding:10px");
    warning->setWordWrap(true);
    body = new QWidget;
    stack->addWidget(body);
    stack->addStretch();
    stack->setSizeConstraint(QLayout::SetMinAndMaxSize);
    scroll->setWidget(page);
    auto* rows = new QVBoxLayout(body);
    rows->setContentsMargins(0, 0, 0, 0);
    rows->setSpacing(0);
    auto* summary = strip(rows, "#11151d", 12);
    auto* left = new QVBoxLayout;
    auto* right = new QVBoxLayout;
    summary->addLayout(left);
    summary->addStretch();
    summary->addLayout(right);
    label(left, "Account equity · USD");
    equity = label(left);
    label(right, "Open P&L")->setAlignment(Qt::AlignRight);
    gain = label(right);
    gain->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    band = new QWidget;
    segments = new QHBoxLayout(band);
    segments->setContentsMargins(12, 0, 12, 0);
    segments->setSpacing(2);
    rows->addWidget(band);
    auto* legend = strip(rows, "#11151d", 11);
    invested = label(legend);
    legend->addStretch();
    cash = label(legend);

    table = new QTableView;
    table->setAccessibleName("Holdings");
    table->setModel(model);
    table->setItemDelegate(new Cells(table));
    table->setSelectionMode(QAbstractItemView::SingleSelection);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->setShowGrid(false);
    table->setMouseTracking(true);
    table->setTabKeyNavigation(false);
    table->verticalHeader()->hide();
    auto* header = table->horizontalHeader();
    header->setSectionResizeMode(QHeaderView::Fixed);
    header->setFixedHeight(26);
    header->setMinimumSectionSize(1);
    header->setSortIndicator(-1, Qt::AscendingOrder);
    table->setSortingEnabled(true);
    rows->addWidget(table);

    inspector = new QWidget;
    inspector->setObjectName("inspector");
    inspector->setStyleSheet("QWidget#inspector { background:#161d27; border-top:1px solid #354052; }");
    rows->addWidget(inspector);
    auto* details = new QVBoxLayout(inspector);
    details->setContentsMargins(12, 10, 12, 13);
    auto* actions = new QHBoxLayout;
    details->addLayout(actions);
    title = label(actions, {}, "color:#ebeff6; font:bold 13px");
    actions->addStretch();
    write = new QPushButton("Edit note");
    write->setStyleSheet("QPushButton:enabled {color:#a8cbff}");
    actions->addWidget(write);
    meta = label(details);
    meta->setWordWrap(true);
    meta->installEventFilter(this);
    note = label(details, {}, "font-size:13px; color:#d9e1ed");
    note->setWordWrap(true);
    note->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    note->installEventFilter(this);
    editor = new QPlainTextEdit;
    editor->setAccessibleName("Session decision note");
    editor->setFixedHeight(74);
    editor->setTabChangesFocus(true);
    details->addWidget(editor);
    auto* footer = strip(layout, "#11151d", 9);
    if (reader) {
        timestamp = label(footer, "Disconnected", "font-size:11px");
        footer->addStretch();
        load = new QPushButton("Load Webull");
        footer->addWidget(load);
        label(details, "Session only · Clears on exit", "font-size:11px");
    } else {
        label(footer, "Demo only · Clears on reload", "font-size:11px");
        footer->addStretch();
        auto* state = new QComboBox;
        state->setAccessibleName("Preview data state");
        state->addItems({"Snapshot", "Stale", "Partial", "Offline", "Empty"});
        footer->addWidget(state);
        connect(state, &QComboBox::currentIndexChanged, this, &PortfolioDock::preview);
    }
    connect(table->selectionModel(), &QItemSelectionModel::currentRowChanged, this, [this](QModelIndex idx) {
        if (idx.isValid() && selected != model->row(idx.row()).key) {
            selected = model->row(idx.row()).key;
            edit(false);
        }
    });
    connect(table, &QTableView::clicked, this, [this](QModelIndex idx) { select(idx.row()); });
    connect(model, &QAbstractItemModel::modelReset, this, [this] {
        table->setCurrentIndex(model->index(selectedRow(), Holding));
    });
    connect(privacy, &QPushButton::clicked, this, [this] {
        masked = !masked;
        privacy->setText(masked ? "Show $" : "Hide $");
        edit(false);
        refresh();
    });
    connect(write, &QPushButton::clicked, this, [this] { edit(editor->isHidden()); });
    connect(editor, &QPlainTextEdit::textChanged, this, [this] {
        if (editor->toPlainText().size() > 500) {
            const QSignalBlocker block(editor);
            auto cursor = editor->textCursor();
            cursor.setPosition(500);
            cursor.movePosition(QTextCursor::End, QTextCursor::KeepAnchor);
            cursor.removeSelectedText();
        }
        notes[identity + selected] = editor->toPlainText();
    });
    table->installEventFilter(this);
    editor->installEventFilter(this);
    table->viewport()->installEventFilter(this);
}

bool PortfolioDock::eventFilter(QObject* object, QEvent* event) {
    // Leave window shortcuts alone outside the editor.
    if (object == editor && event->type() == QEvent::ShortcutOverride) {
        const auto* shortcut = static_cast<QKeyEvent*>(event);
        const int k = shortcut->key();
        if (!(k >= Qt::Key_F1 && k <= Qt::Key_F3) &&
            !(shortcut->modifiers() == Qt::ControlModifier &&
              (k == Qt::Key_R || k == Qt::Key_S || k == Qt::Key_L || k == Qt::Key_Backslash)))
            return false;
        event->accept();
        return true;
    }
    if (object == table->viewport() && event->type() == QEvent::MouseButtonRelease &&
        table->currentIndex().isValid() && !table->selectionModel()->hasSelection())
        table->selectRow(table->currentIndex().row());
    if ((object == note || object == meta) && event->type() == QEvent::Resize) {
        auto* text = static_cast<QLabel*>(object);
        text->setMinimumHeight(text->heightForWidth(text->width()));
    }
    if (object == table->viewport() && event->type() == QEvent::Resize) resizeColumns();
    if (event->type() != QEvent::KeyPress) return false;
    auto* key = static_cast<QKeyEvent*>(event);
    const bool enter = key->key() == Qt::Key_Return || key->key() == Qt::Key_Enter;
    if (object == editor && (key->key() == Qt::Key_Escape || (enter && key->modifiers() & Qt::ControlModifier))) {
        edit(false);
        write->setFocus();
        return true;
    }
    if (object != table) return false;
    if (key->isAutoRepeat()) return true;
    if (key->key() == Qt::Key_Home || key->key() == Qt::Key_PageUp ||
        key->key() == Qt::Key_End || key->key() == Qt::Key_PageDown) {
        const bool first = key->key() == Qt::Key_Home || key->key() == Qt::Key_PageUp;
        table->setCurrentIndex(model->index(first ? 0 : model->rowCount()-1, Holding));
        return true;
    }
    if (enter || key->key() == Qt::Key_Space) {
        select(table->currentIndex().row());
        return true;
    }
    if (key->key() == Qt::Key_Up || key->key() == Qt::Key_Down) {
        const int row = table->currentIndex().row() + (key->key() == Qt::Key_Up ? -1 : 1);
        if (row >= 0 && row < model->rowCount()) table->setCurrentIndex(model->index(row, Holding));
        return true;
    }
    // QTableView type-ahead would change the highlight without updating the inspector.
    return !key->text().isEmpty() && key->text().front().isPrint();
}

void PortfolioDock::resizeColumns() {
    const int width = table->viewport()->width();
    const bool compact = m_contentWidget->width() <= 550;
    if (compact != narrow) {
        narrow = compact;
        refresh();
    }
    const int weights[] = {24, 13, 14, 18, 18, 13};
    int remaining = width;
    for (int i = 0; i < Columns; ++i) {
        const bool hide = narrow && (i == Shares || i == Last || i == Weight);
        table->setColumnHidden(i, hide);
        if (hide) continue;
        const int size = i == (narrow ? Gain : Weight) ? remaining :
                         width * (narrow ? (i == Holding ? 31 : 36) : weights[i]) / 100;
        table->setColumnWidth(i, size);
        remaining -= size;
    }
}

int PortfolioDock::selectedRow() const {
    for (int i = 0; i < model->rowCount(); ++i)
        if (model->row(i).key == selected) return i;
    return -1;
}

void PortfolioDock::select(int row) {
    if (row < 0 || row >= model->rowCount()) return;
    const auto& p = model->row(row);
    selected = p.key;
    table->setCurrentIndex(model->index(row, Holding));
    edit(false);
    if (p.key.startsWith("EQ:") && ResearchProcess::isEquityTicker(p.ticker()))
        emit symbolSelected(p.ticker(), "stock");
}

void PortfolioDock::preview(int state) {
    static const QStringList messages{"", "Stale sample · Prices and balances are two days old.",
        "Missing cost basis · Total open P&L unavailable.",
        "Offline · No sample snapshot available.", "No holdings in this sample account."};
    if (!reader) model->preview(State(state));
    inspector->setVisible(model->rowCount() > 0);
    table->setVisible(model->rowCount() > 0);
    body->setVisible(model->rowCount() > 0);
    warning->setText(model->rowCount() || state == Offline ? messages.value(state) : messages[Empty]);
    warning->setVisible(!warning->text().isEmpty());
    if (model->rowCount() && selectedRow() < 0) selected = model->row(reader ? 0 : qMin(2, model->rowCount()-1)).key;
    table->setCurrentIndex(model->index(selectedRow(), Holding));
    edit(false);
    while (auto* item = segments->takeAt(0)) {
        delete item->widget();
        delete item;
    }
    band->setVisible(model->allocationAvailable());
    if (model->allocationAvailable()) {
        auto segment = [this](QColor color, double value, QString key) {
            if (value <= 0) return;
            auto* button = new QPushButton;
            button->setFixedHeight(10);
            button->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
            button->setStyleSheet("QPushButton {padding:0;border:none;border-radius:1px;background:" + color.name() +
                                  "} QPushButton:focus {border:1px solid white}");
            button->setEnabled(!key.isEmpty());
            button->setAccessibleName(key.isEmpty() ? "Cash" : "Select " + key);
            segments->addWidget(button, qMax(1, qRound(10000.0*value / *model->equity)));
            connect(button, &QPushButton::clicked, this, [this, key] {
                selected = key;
                select(selectedRow());
                table->setFocus();
            });
        };
        for (int i=0; i<model->rowCount(); ++i) {
            const auto& p = model->row(i);
            segment(p.color, *p.value(), p.key);
        }
        segment(QColor("#566277"), *model->cash(), {});
    }
    refresh();
}

void PortfolioDock::refresh() {
    model->format(narrow, masked);
    subtitle->setVisible(!narrow);
    equity->setText(model->money(model->equity));
    equity->setStyleSheet(narrow ? "font:bold 23px; color:#ebeff6" : "font:bold 28px; color:#ebeff6");
    gain->setText(model->money(model->gain, true));
    gain->setStyleSheet(QString("font:bold %1px; color:%2").arg(narrow ? 14 : 16)
        .arg(!model->gain ? "#a4b0c1" : *model->gain < 0 ? "#ff9089" : "#63dfb6"));
    invested->setText(model->allocationAvailable() ? model->weight(*model->equity - *model->cash())+" invested" : "");
    cash->setText((reader || model->rowCount()) ? "Cash  " + model->money(model->cash()) + " · " + model->weight(model->cash()) : "");
    table->verticalHeader()->setDefaultSectionSize(narrow ? 48 : 54);
    table->setFixedHeight(26 + table->verticalHeader()->defaultSectionSize()*model->rowCount());
    detail();
}

void PortfolioDock::detail() {
    const int i = selectedRow();
    if (i < 0) {
        title->clear();
        meta->clear();
        note->clear();
        return;
    }
    const auto& p = model->row(i);
    title->setText(p.ticker() + " · Decision note");
    QString basis = model->money(p.basis);
    QString quantity;
    if (reader && !masked) {
        quantity = QString::number(p.shares, 'g', 15) + " shares   /   ";
        if (p.basis) {
            const QLocale us(QLocale::English, QLocale::UnitedStates);
            basis = "$" + us.toString(*p.basis / 100, 'f', 10);
            while (basis.endsWith('0') && basis.size() - basis.indexOf('.') > 3) basis.chop(1);
        }
    }
    meta->setText(quantity + "Avg cost " + basis + "   /   Last " + model->money(p.last) +
                  "   /   Weight " + model->weight(p.value()));
    meta->setMinimumHeight(meta->heightForWidth(meta->width()));
    note->setText(masked ? "Note hidden" : notes.value(identity + selected, p.note));
    note->setMinimumHeight(note->heightForWidth(note->width()));
    write->setEnabled(!masked);
}

void PortfolioDock::edit(bool active) {
    const QSignalBlocker block(editor);
    detail();
    editor->setPlainText(active ? note->text() : QString());
    editor->setVisible(active);
    note->setVisible(!active && !note->text().isEmpty());
    write->setText(active ? "Done" : "Edit note");
    if (active) editor->setFocus();
}
