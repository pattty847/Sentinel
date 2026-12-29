#include "HeatmapGradientEditor.hpp"
#include "CompactDoubleSpinBox.hpp"
#include "TableChrome.hpp"
#include "chart/shell/ChartLookSettings.hpp"
#include "themes/ThemePalette.hpp"
#include <QCheckBox>
#include <QColorDialog>
#include <QDoubleSpinBox>
#include <QEvent>
#include <QHeaderView>
#include <QLineEdit>
#include <QPushButton>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QTableWidget>
#include <QVBoxLayout>
#include <algorithm>
#include <array>
#include <numeric>

namespace {
// QColor's eight-digit format puts alpha first. Chart gradients put it last.
QColor stopColour(const std::string &value) {
    const QString hex = QString::fromStdString(value);
    QColor colour(hex.left(7));
    if (hex.size() == 9) colour.setAlpha(hex.right(2).toInt(nullptr, 16));
    return colour;
}

QString stopHex(const QColor &colour) {
    auto hex = colour.name(QColor::HexRgb);
    if (colour.alpha() != 255) hex += QString::number(colour.alpha(), 16).rightJustified(2, '0');
    return hex.toUpper();
}

QColor midpoint(const QColor &left, const QColor &right) {
    const int a = left.alpha(), b = right.alpha();
    const auto channel = [a, b](int l, int r) { return a + b ? qRound((a*l + b*r) / double(a+b)) : 0; };
    return {channel(left.red(), right.red()), channel(left.green(), right.green()),
            channel(left.blue(), right.blue()), qRound((a + b) / 2.)};
}

QString swatchStyle(const QColor &colour) {
    // Show transparent stops over the same background as the chart.
    const QColor base = chart::ChartLookSettings::chartBackground();
    const auto mix = [a = colour.alphaF()](int fg, int bg) { return qRound(bg + a * (fg - bg)); };
    const QColor fill(mix(colour.red(), base.red()), mix(colour.green(), base.green()), mix(colour.blue(), base.blue()));
    return theme::themed(QStringLiteral(
        "QPushButton { background: %1; border: 1px solid @line; border-radius: 3px; padding: 0; }"
        "QPushButton:hover, QPushButton:focus { border: 2px solid @text; }").arg(fill.name()));
}

constexpr int maxStops = 16;
} // namespace

HeatmapGradientEditor::HeatmapGradientEditor(const QString &objectName, QWidget *parent) : QWidget(parent) {
    setObjectName(objectName);
    const QString side = objectName == "bidGradient" ? "bid" : "ask";
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(6);
    fadeLow_ = new QCheckBox("Fade low to background", this);
    fadeLow_->setObjectName(objectName + "FadeLow");
    fadeLow_->setAccessibleName("Fade low " + side + " liquidity to the chart background");
    fadeLow_->setToolTip("Set the Low stop to transparent. Its RGB stays intact. "
                         "Uncheck to restore its previous opacity during this edit.");
    layout->addWidget(fadeLow_, 0, Qt::AlignLeft);
    connect(fadeLow_, &QCheckBox::clicked, this, [this](bool fade) {
        if (stops_.empty()) return;
        const QString low = QString::fromStdString(stops_.front().color);
        if (fade) lowBeforeFade_ = low;
        const QString rgb = low.left(7);
        setStopColor(0, fade ? rgb + "00" : lowBeforeFade_.isEmpty() ? rgb : lowBeforeFade_);
    });
    table_ = new QTableWidget(0, 3, this);
    table_->setObjectName(objectName + "Table");
    table_->setAccessibleName("Custom " + side + " gradient stops");
    table_->setHorizontalHeaderLabels({"Position", "Colour", "Hex"});
    table_->setSelectionMode(QAbstractItemView::SingleSelection);
    table_->setSelectionBehavior(QAbstractItemView::SelectRows);
    table_->setShowGrid(false);
    table_->setCornerButtonEnabled(false);
    table_->setStyleSheet(theme::themed(
        "QTableWidget { background: @surface; border: 1px solid @divider; selection-background-color: @sel; }"
        "QTableWidget::item { padding: 2px; }"
        "QHeaderView::section { background: @raised; color: @text2; border: none; padding: 2px 4px; }"
        "QLineEdit#stopHex { background: @raised; color: @text; border: 1px solid @line; border-radius: 3px; padding: 0 4px; font-weight: normal; }"
        "QLineEdit#stopHex:focus { border-color: @accent; }"));
    // The position spin box, colour button and hex field need a full control row.
    tableChrome::apply(table_, std::max(34, fontMetrics().height() + 14));
    auto *header = table_->horizontalHeader();
    header->setDefaultAlignment(Qt::AlignCenter);
    header->setSectionResizeMode(QHeaderView::Fixed);
    header->setSectionResizeMode(1, QHeaderView::Stretch);
    header->setFixedHeight(fontMetrics().height() + 8);
    auto *rows = table_->verticalHeader();
    rows->setFixedWidth(fontMetrics().horizontalAdvance("High") + 12);
    table_->setColumnWidth(0, fontMetrics().horizontalAdvance("0.888888888") + 44);
    table_->setColumnWidth(2, fontMetrics().horizontalAdvance("#FFFFFFFF") + 28);
    table_->setMinimumWidth(rows->width() + table_->columnWidth(0) + 72 + table_->columnWidth(2) +
                            table_->verticalScrollBar()->sizeHint().width() + 2);
    table_->setToolTip("Choose a stop from Low (0) to High (1). Edit its colour or move an interior stop.");
    table_->horizontalHeaderItem(0)->setToolTip("Position in the gradient, from 0 to 1. Keep positions in increasing order.");
    table_->horizontalHeaderItem(1)->setToolTip("Choose this stop's colour.");
    table_->horizontalHeaderItem(2)->setToolTip("Enter #RRGGBB or #RRGGBBAA. The last two digits set opacity.");
    table_->verticalScrollBar()->setToolTip("Scroll through the gradient stops.");
    table_->horizontalScrollBar()->setToolTip("Scroll to see the position, colour and hex columns.");
    layout->addWidget(table_);
    auto *buttons = new QHBoxLayout;
    add_ = new QPushButton("Add stop", this);
    add_->setObjectName(objectName + "Add");
    add_->setToolTip("Insert a stop halfway to the next one. Each gradient holds up to 16 stops.");
    remove_ = new QPushButton("Remove", this);
    remove_->setObjectName(objectName + "Remove");
    remove_->setToolTip("Remove the selected interior stop. Low and High stay in place.");
    auto *reset = new QPushButton("Reset " + side, this);
    reset->setObjectName(objectName + "Defaults");
    reset->setProperty("settingsRole", "quiet");
    reset->setToolTip("Restore just the " + side + " gradient to its default colours and positions.");
    buttons->addWidget(add_);
    buttons->addWidget(remove_);
    buttons->addStretch();
    buttons->addWidget(reset);
    layout->addLayout(buttons);
    connect(table_, &QTableWidget::currentCellChanged, this, [this] { updateButtons(); });
    connect(add_, &QPushButton::clicked, this, &HeatmapGradientEditor::addStop);
    connect(remove_, &QPushButton::clicked, this, &HeatmapGradientEditor::removeStop);
    connect(reset, &QPushButton::clicked, this, &HeatmapGradientEditor::restoreRequested);
}

void HeatmapGradientEditor::updateButtons() {
    const int row = table_->currentRow();
    add_->setEnabled(stops_.size() >= 2 && stops_.size() < maxStops);
    remove_->setEnabled(row > 0 && row + 1 < int(stops_.size()));
}

void HeatmapGradientEditor::createRow(int row) {
    auto *position = new CompactDoubleSpinBox(table_);
    position->setRange(0, 1);
    position->setDecimals(9);
    position->setSingleStep(.01);
    position->setAlignment(Qt::AlignRight);
    position->setKeyboardTracking(false);
    auto *swatch = new QPushButton(table_);
    auto *hex = new QLineEdit(table_);
    hex->setObjectName("stopHex");
    hex->setAlignment(Qt::AlignCenter);
    const std::array<QWidget *, 3> fields{position, swatch, hex};
    for (int col = 0; col < int(fields.size()); ++col) {
        auto *field = fields[col];
        const auto *header = table_->horizontalHeaderItem(col);
        field->setAccessibleName(tr("%1, stop %2, %3").arg(table_->accessibleName()).arg(row + 1).arg(header->text()));
        field->setToolTip(header->toolTip());
        field->setProperty("stopRow", row);
        field->setProperty("stopColumn", col);
        field->installEventFilter(this);
        table_->setCellWidget(row, col, field);
    }
    connect(position, &QDoubleSpinBox::valueChanged, this, [this, row, position](double value) {
        if (table_->cellWidget(row, 0) != position) return;
        stops_[row].position = value;
        emit edited();
    });
    connect(swatch, &QPushButton::clicked, this, [this, row] { editColour(row); });
    connect(hex, &QLineEdit::editingFinished, this, [this, row, hex] {
        if (table_->cellWidget(row, 2) != hex || !hex->isModified()) return;
        auto text = hex->text().trimmed().toUpper();
        if (!text.startsWith('#')) text.prepend('#');
        hex->setText(text);
        setStopColor(row, text); // validation and rollback belong to the settings model
    });
}

// Embedded editors receive clicks and Tab focus ahead of the table. The selected
// row must still be the one the Add and Remove actions use.
bool HeatmapGradientEditor::eventFilter(QObject *object, QEvent *event) {
    if (event->type() == QEvent::FocusIn || event->type() == QEvent::MouseButtonPress) {
        const int row = object->property("stopRow").toInt(), col = object->property("stopColumn").toInt();
        if (table_->cellWidget(row, col) == object) table_->setCurrentCell(row, col);
    }
    return QWidget::eventFilter(object, event);
}

void HeatmapGradientEditor::editColour(int row) {
    if (row < 0 || row >= int(stops_.size())) return;
    const auto original = stops_[row];
    auto *picker = new QColorDialog(stopColour(original.color), this);
    picker->setOptions(QColorDialog::DontUseNativeDialog | QColorDialog::ShowAlphaChannel);
    picker->setWindowTitle(tr("Stop %1 colour").arg(row + 1));
    picker->setAttribute(Qt::WA_DeleteOnClose);
    picker->setWindowModality(Qt::WindowModal);
    connect(picker, &QColorDialog::colorSelected, this, [this, row, original](const QColor &picked) {
        // A preset or external edit while the picker was open can replace this stop.
        if (isVisible() && row < int(stops_.size()) && stops_[row] == original && picked != stopColour(original.color))
            setStopColor(row, stopHex(picked));
    });
    picker->show();
}

void HeatmapGradientEditor::setStopColor(int row, const QString &color) {
    if (row < 0 || row >= int(stops_.size())) return;
    auto changed = stops_;
    changed[row].color = color.toStdString();
    setStops(changed);
    emit edited();
}

void HeatmapGradientEditor::setStops(const std::vector<heatmap::GradientStop> &stops) {
    if (stops == stops_) return;
    const int count = int(stops.size());
    const int previous = int(stops_.size());
    stops_ = stops;
    const QString low = count ? QString::fromStdString(stops_.front().color) : QString{};
    const bool transparent = low.size() == 9 && low.endsWith("00");
    // An externally replaced low must never resurrect the old colour.
    if (!transparent || low.left(7) != lowBeforeFade_.left(7)) lowBeforeFade_.clear();
    fadeLow_->setChecked(transparent);
    fadeLow_->setEnabled(count > 0);
    table_->setRowCount(count);
    for (int row = 0; row < count; ++row) {
        if (row >= previous) createRow(row);
        auto *spin = qobject_cast<QDoubleSpinBox *>(table_->cellWidget(row, 0));
        const QSignalBlocker block(spin);
        const bool endpoint = row == 0 || row + 1 == count;
        spin->setReadOnly(endpoint);
        spin->setButtonSymbols(endpoint ? QAbstractSpinBox::NoButtons : QAbstractSpinBox::UpDownArrows);
        spin->setValue(stops_[row].position);
        const auto &colour = stops_[row].color;
        const auto hex = QString::fromStdString(colour).toUpper();
        auto *swatch = qobject_cast<QPushButton *>(table_->cellWidget(row, 1));
        swatch->setAccessibleDescription(hex);
        swatch->setStyleSheet(swatchStyle(stopColour(colour)));
        qobject_cast<QLineEdit *>(table_->cellWidget(row, 2))->setText(hex);
        const auto label = row == 0 ? "Low" : row + 1 == count ? "High" : QString::number(row + 1);
        table_->setVerticalHeaderItem(row, new QTableWidgetItem(label));
    }
    table_->setFixedHeight(table_->horizontalHeader()->height() + 2 * table_->frameWidth()
                           + std::min(count, 5) * table_->verticalHeader()->defaultSectionSize());
    if (count && table_->currentRow() < 0) table_->setCurrentCell(0, 0);
    updateButtons();
}

void HeatmapGradientEditor::addStop() {
    if (stops_.size() < 2 || stops_.size() >= maxStops) return;
    const int at = std::clamp(table_->currentRow(), 0, int(stops_.size()) - 2);
    const auto &left = stops_[at], &right = stops_[at + 1];
    auto changed = stops_;
    const auto colour = midpoint(stopColour(left.color), stopColour(right.color));
    changed.insert(changed.begin() + at + 1,
                   {std::midpoint(left.position, right.position), stopHex(colour).toStdString()});
    setStops(changed);
    table_->setCurrentCell(at + 1, 0);
    emit edited();
}

void HeatmapGradientEditor::removeStop() {
    const int row = table_->currentRow();
    if (row <= 0 || row + 1 >= int(stops_.size())) return;
    auto changed = stops_;
    changed.erase(changed.begin() + row);
    setStops(changed);
    table_->setCurrentCell(row, 0);
    emit edited();
}
