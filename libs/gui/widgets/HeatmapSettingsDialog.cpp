#include "HeatmapSettingsDialog.hpp"
#include "../config/TooltipHelp.hpp"
#include "TableChrome.hpp"
#include "../UnifiedGridRenderer.h"
#include "../render/heatmap/HeatmapSettingsModel.hpp"
#include "SentinelLogging.hpp"
#include "TpoStyleEditor.hpp"
#include "TradeBubbleStyleEditor.hpp"
#include "../themes/ThemePalette.hpp"
#include <QCheckBox>
#include <QColorDialog>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QLinearGradient>
#include <QPainter>
#include <QPointer>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QScreen>
#include <QSettings>
#include <QSignalBlocker>
#include <QStandardItemModel>
#include <QSlider>
#include <QSpinBox>
#include <QTabWidget>
#include <QTabBar>
#include <QTableWidget>
#include <QToolButton>
#include <QToolTip>
#include <QVBoxLayout>
#include <algorithm>
#include <cmath>

namespace {
constexpr uint64_t MiB = 1ull << 20, KiB = 1ull << 10;
const QStringList kPalettes{"Electric", "Fire", "Ocean", "Monochrome", "Matrix", "Custom"};

// The dialog remembers its size (window geometry, not a chart setting).
constexpr auto kSizeKey = "chartSettingsDialog/size";
QSettings sizeSettings() { return QSettings(QSettings::defaultFormat(), QSettings::UserScope, "Sentinel", "SentinelTerminal"); }

// The dialog's own stylesheet, written with @token names from ThemePalette.
QString themed(QString qss) {
    // Longer names first: @text3 before @text, @selLine before @sel.
    const std::pair<const char *, QColor> tokens[] = {
        {"@textOff", theme::textOff()}, {"@text3", theme::text3()}, {"@text", theme::text()},
        {"@selLine", theme::selLine()}, {"@sel", theme::sel()},     {"@accent", theme::accent()},
        {"@bg1", theme::bg1()},         {"@bg2", theme::bg2()},     {"@line", theme::line()},
        {"@primary", theme::primary()}};
    for (const auto &[name, color] : tokens) qss.replace(QLatin1String(name), color.name(QColor::HexRgb).toUpper());
    return qss;
}
QString dialogStyle() {
    return themed(QStringLiteral(
        "QDialog { background-color: @bg1; } QLabel, QCheckBox { color: #C9D4DD; }"
        // Checkboxes: an empty box when off, a white tick on the selection fill when on.
        "QCheckBox::indicator { width: 14px; height: 14px; background: @bg2; border: 1px solid @line; border-radius: 3px; }"
        "QCheckBox::indicator:checked { background: @sel; border-color: @accent; image: url(:/svg/checkbox_tick.svg); }"
        "QCheckBox::indicator:disabled { border-color: @textOff; }"
        // Buttons: action by default; quiet (Reset, Log settings) is text only; Close is the one primary.
        "QPushButton { background: @bg2; color: @text; border: 1px solid @line; border-radius: 3px; padding: 4px 10px; }"
        "QPushButton:hover { border-color: @selLine; }"
        "QPushButton:disabled { color: @textOff; }"
        "QPushButton[settingsRole=\"quiet\"] { background: transparent; border-color: transparent; color: @text3; padding: 2px 6px; }"
        "QPushButton[settingsRole=\"quiet\"]:hover { color: @text; border-color: @line; }"
        "QPushButton#settingsClose { background: @primary; border-color: @primary; color: #FFFFFF; padding: 6px 16px; }"
        "QPushButton#settingsClose:hover { background: #3472A0; border-color: #3472A0; }"
        // Sections: a dim title over a hairline, no box, so their rows share the page's grid.
        "QGroupBox { color: @text3; border: none; border-top: 1px solid @line; margin-top: 22px; padding: 0; }"
        "QGroupBox::title { subcontrol-origin: margin; subcontrol-position: top left; left: 0; top: 4px; padding: 0; }"
        "QToolButton#settingsHelp { color: @text3; background: transparent; border: 1px solid @line; border-radius: 8px;"
        " min-width: 14px; max-width: 14px; min-height: 14px; max-height: 14px; padding: 0; }"
        "QToolButton#settingsHelp:hover { color: @text; border-color: @selLine; }"
        "QLabel#settingsNote { color: @text3; }"
        // Fields: one look for combos and spin boxes, chevrons inside the border.
        "QComboBox, QAbstractSpinBox { background: @bg2; color: @text; border: 1px solid @line; border-radius: 3px;"
        " padding: 0 22px 0 6px; }"
        "QComboBox:focus, QAbstractSpinBox:focus { border-color: @accent; }"
        "QComboBox:disabled, QAbstractSpinBox:disabled { color: @textOff; }"
        "QComboBox::drop-down { subcontrol-origin: border; subcontrol-position: center right; width: 20px; border: none; background: transparent; }"
        "QComboBox::down-arrow { image: url(:/svg/chevron_down.svg); width: 8px; height: 8px; }"
        "QComboBox QAbstractItemView { background: @bg2; color: @text; border: 1px solid @line; selection-background-color: @sel; }"
        "QAbstractSpinBox::up-button { subcontrol-origin: border; subcontrol-position: top right; width: 20px; border: none; background: transparent; }"
        "QAbstractSpinBox::down-button { subcontrol-origin: border; subcontrol-position: bottom right; width: 20px; border: none; background: transparent; }"
        "QAbstractSpinBox::up-arrow { image: url(:/svg/chevron_up.svg); width: 8px; height: 8px; }"
        "QAbstractSpinBox::down-arrow { image: url(:/svg/chevron_down.svg); width: 8px; height: 8px; }"
        // Tabs: one fixed width, so selecting a tab never moves the others.
        "QTabBar::tab { width: 64px; padding: 6px 6px; background: @bg2; color: @text3; border: 1px solid @line; border-bottom: none; }"
        "QTabBar::tab:selected { background: @bg1; color: @text; }"
        "QTabBar::tab:hover { color: @text; }"));
}

// Fields: one height and three widths (the smallest that fits the longest
// choice or value), except inside tables, which size their own cells.
constexpr int kFieldHeight = 24, kFieldChrome = 30; // 6 px inset, 22 px chevrons, 2 px border
constexpr int kFieldWidths[] = {64, 96, 128};
int fieldTextWidth(const QWidget *field) {
    const QFontMetrics metrics(field->font());
    int widest = 0;
    const auto take = [&](const QString &text) { widest = std::max(widest, metrics.horizontalAdvance(text)); };
    if (auto *combo = qobject_cast<const QComboBox *>(field)) {
        for (int i = 0; i < combo->count(); ++i) take(combo->itemText(i));
    } else if (auto *spin = qobject_cast<const QSpinBox *>(field)) {
        for (int v : {spin->minimum(), spin->maximum()}) take(spin->prefix() + QString::number(v) + spin->suffix());
        take(spin->specialValueText());
    } else if (auto *spin = qobject_cast<const QDoubleSpinBox *>(field)) {
        for (double v : {spin->minimum(), spin->maximum()})
            take(spin->prefix() + QString::number(v, 'f', spin->decimals()) + spin->suffix());
    }
    return widest;
}
void sizeField(QWidget *field) {
    const int need = fieldTextWidth(field) + kFieldChrome;
    int width = kFieldWidths[std::size(kFieldWidths) - 1];
    for (int w : kFieldWidths)
        if (need <= w) { width = w; break; }
    field->setFixedSize(width, kFieldHeight);
}
void applyFieldStyle(QWidget *page) {
    for (auto *field : page->findChildren<QWidget *>()) {
        if (!qobject_cast<QComboBox *>(field) && !qobject_cast<QAbstractSpinBox *>(field)) continue;
        bool inTable = false;
        for (auto *p = field->parentWidget(); p && p != page; p = p->parentWidget())
            inTable = inTable || qobject_cast<QAbstractItemView *>(p);
        if (!inTable) sizeField(field);
    }
}

// One form grid on every tab: a right-aligned label column, then the fields.
constexpr int kLabelColumn = 180, kGridGap = 8, kPageMargin = 12;
void applyFormGrid(QWidget *page) {
    if (auto *layout = page->layout()) layout->setContentsMargins(kPageMargin, kPageMargin, kPageMargin, kPageMargin);
    for (auto *group : page->findChildren<QGroupBox *>())
        if (auto *layout = group->layout()) layout->setContentsMargins(0, kGridGap, 0, 0);
    for (auto *form : page->findChildren<QFormLayout *>()) {
        form->setLabelAlignment(Qt::AlignRight | Qt::AlignVCenter);
        form->setFormAlignment(Qt::AlignLeft | Qt::AlignTop);
        form->setFieldGrowthPolicy(QFormLayout::FieldsStayAtSizeHint);
        form->setRowWrapPolicy(QFormLayout::DontWrapRows);
        form->setHorizontalSpacing(kGridGap);
        form->setVerticalSpacing(kGridGap);
        for (int row = 0; row < form->rowCount(); ++row) {
            // itemAt(FieldRole) also returns a spanning row's item: check that first.
            if (form->itemAt(row, QFormLayout::SpanningRole)) continue; // a section spanning both columns
            QLayoutItem *field = form->itemAt(row, QFormLayout::FieldRole);
            if (!field) continue;
            QLayoutItem *labelItem = form->itemAt(row, QFormLayout::LabelRole);
            auto *label = labelItem ? qobject_cast<QLabel *>(labelItem->widget()) : nullptr;
            if (!labelItem) { // a field without a name keeps the label column
                label = new QLabel;
                if (QWidget *source = field->widget()) {
                    label->setToolTip(source->toolTip());
                    // Follows the field across learning-mode changes: the field's own refresh was
                    // connected first (describe), so it has its new text when this one runs.
                    QObject::connect(&TooltipHelp::instance(), &TooltipHelp::changed, label,
                                     [label, field = QPointer<QWidget>(source)] {
                                         if (field) label->setToolTip(field->toolTip());
                                     });
                }
                form->setWidget(row, QFormLayout::LabelRole, label);
            }
            if (!label) continue;
            label->setFixedWidth(kLabelColumn);
            label->setWordWrap(true);
            label->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        }
    }
}

struct SliderWithLabel {
    QSlider *slider;
    QLabel *label;
};
SliderWithLabel makeSlider(QWidget *parent, int minVal, int maxVal, int defaultVal) {
    auto *slider = new QSlider(Qt::Horizontal, parent);
    slider->setRange(minVal, maxVal);
    slider->setValue(defaultVal);
    slider->setMinimumWidth(200);
    slider->setStyleSheet(
        "QSlider::groove:horizontal { background: #252A31; height: 6px; border-radius: 3px; }"
        "QSlider::handle:horizontal { background: #2B5A7A; width: 16px; height: 16px; margin: -5px 0; border-radius: 8px; }"
        "QSlider::handle:horizontal:hover { background: #3472A0; }");
    auto *label = new QLabel(parent);
    label->setMinimumWidth(50);
    label->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    label->setStyleSheet("QLabel { color: #E6EDF3; font-weight: 600; }");
    return {slider, label};
}
QDoubleSpinBox *doubleSpin(QWidget *parent, const char *name, double lo, double hi, double step, int decimals) {
    auto *spin = new QDoubleSpinBox(parent);
    spin->setObjectName(name);
    spin->setRange(lo, hi);
    spin->setSingleStep(step);
    spin->setDecimals(decimals);
    spin->setKeyboardTracking(false); // apply on Enter, focus-out or a step, not per keystroke
    return spin;
}
QSpinBox *intSpin(QWidget *parent, const char *name, int lo, int hi, int step, const QString &suffix) {
    auto *spin = new QSpinBox(parent);
    spin->setObjectName(name);
    spin->setRange(lo, hi);
    spin->setSingleStep(step);
    spin->setSuffix(suffix);
    spin->setKeyboardTracking(false);
    return spin;
}
// A group's longer explanation sits behind a "?" (hover or click) instead of a
// permanent paragraph.
void addHelp(QFormLayout *form, const QString &text, QWidget *parent) {
    auto *button = new QToolButton(parent);
    button->setObjectName("settingsHelp");
    button->setText("?");
    button->setAccessibleName("Help");
    button->setToolTip("<p>" + text.toHtmlEscaped() + "</p>"); // rich text wraps
    QObject::connect(button, &QToolButton::clicked, button, [button] {
        QToolTip::showText(button->mapToGlobal(QPoint(0, button->height())), button->toolTip(), button);
    });
    form->addRow(QString(), button);
}
// A setting's name and control explain the same thing on hover. The description is
// learning-mode help (TooltipHelp): quiet, the label already names the setting, so the
// tooltip is empty unless `quiet` carries live state (why a control is disabled).
void describe(QFormLayout *form, QWidget *field, const QString &text, const QString &quiet = {}) {
    auto &help = TooltipHelp::instance();
    help.setToolTip(field, quiet, text);
    if (auto *label = form->labelForField(field)) help.setToolTip(label, quiet, text);
}
void describe(QFormLayout *form, QLayout *field, const QString &text) {
    auto &help = TooltipHelp::instance();
    if (auto *label = form->labelForField(field)) help.setToolTip(label, {}, text);
    for (int i = 0; i < field->count(); ++i)
        if (auto *widget = field->itemAt(i)->widget()) help.setToolTip(widget, {}, text);
}
QScrollArea *scrollTab(QWidget *content, const char *name) {
    auto *scroll = new QScrollArea;
    scroll->setObjectName(name);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll->setSizeAdjustPolicy(QAbstractScrollArea::AdjustIgnored);
    scroll->setWidgetResizable(true);
    scroll->setWidget(content);
    scroll->verticalScrollBar()->setToolTip("Scroll to settings below or above the visible rows.");
    scroll->horizontalScrollBar()->setToolTip("Scroll sideways to see the rest of the settings row.");
    return scroll;
}
QJsonArray gradientJson(const std::vector<heatmap::GradientStop> &stops) {
    QJsonArray out;
    for (const auto &s : stops) out.append(QJsonObject{{"position", s.position}, {"color", QString::fromStdString(s.color)}});
    return out;
}
// Black text on light swatches, white on dark (perceived luminance); the hex
// is regular weight and upper case so it reads at 1x (no bold "f").
QString swatchStyle(const QString &color) {
    const QColor c(color.left(7));
    const double luma = 0.299 * c.red() + 0.587 * c.green() + 0.114 * c.blue();
    return QStringLiteral("QPushButton { background: %1; color: %2; font-weight: normal; }")
        .arg(color.left(7), luma > 140 ? "#000000" : "#FFFFFF");
}

class CandlePreview final : public QWidget {
public:
    CandlePreview(heatmap::HeatmapSettingsModel *model, QWidget *parent) : QWidget(parent), model_(model) {
        setObjectName("candlePreview");
        setFixedHeight(54);
    }
protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.fillRect(rect(), QColor("#151B21"));
        if (!model_) return;
        const auto &s = model_->settings();
        const QColor up(QString::fromStdString(s.candleUpColor));
        const QColor down(QString::fromStdString(s.candleDownColor));
        const QColor wick(s.candleWickColor == "auto" ? QString{} : QString::fromStdString(s.candleWickColor));
        const int mid = width() / 2;
        const int wickWidth = s.candleWickWidth;
        auto draw = [&](int x, QColor body, int top, int bottom) {
            p.fillRect(QRect(x - wickWidth / 2, 5, wickWidth, 44), wick.isValid() ? wick : body);
            body.setAlphaF(s.candleBodyOpacity);
            p.fillRect(QRect(x - 9, top, 18, bottom - top), body);
        };
        draw(mid - 27, up, 14, 31);
        draw(mid + 27, down, 24, 42);
    }
private:
    heatmap::HeatmapSettingsModel *model_ = nullptr;
};
} // namespace

// ------------------------------------------------------------ gradient editor
HeatmapGradientEditor::HeatmapGradientEditor(const QString &objectName, QWidget *parent) : QWidget(parent) {
    setObjectName(objectName);
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 22, 0, 0); // the preview strip is painted above the table
    table_ = new QTableWidget(0, 2, this);
    table_->setHorizontalHeaderLabels({"Position (0–1)", "Colour"});
    tableChrome::apply(table_);
    tableChrome::align(table_->model(), 0, true);
    table_->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
    table_->verticalHeader()->setVisible(false);
    table_->setSelectionBehavior(QAbstractItemView::SelectRows);
    table_->setMinimumHeight(110);
    table_->setToolTip("Set colours along the liquidity range, from 0 (low) to 1 (high). Editing a stop selects Custom.");
    table_->horizontalHeaderItem(0)->setToolTip("Where this colour sits between range low (0) and range high (1). The first stop stays at 0 and the last at 1. Keep the others in strictly increasing order.");
    table_->horizontalHeaderItem(1)->setToolTip("Choose the heatmap colour at this stop. Editing a colour selects Custom.");
    table_->verticalScrollBar()->setToolTip("Scroll to gradient stops below or above the visible rows.");
    table_->horizontalScrollBar()->setToolTip("Scroll sideways to see the stop position and colour.");
    layout->addWidget(table_);
    auto *buttons = new QHBoxLayout;
    add_ = new QPushButton("Add stop", this);
    remove_ = new QPushButton("Remove stop", this);
    add_->setToolTip("Add a colour stop between the selected stop and the next, up to 16 stops. Use it to shape the Custom palette.");
    remove_->setToolTip("Remove the selected interior colour stop to simplify the Custom palette. The two endpoints stay.");
    buttons->addWidget(add_);
    buttons->addWidget(remove_);
    buttons->addStretch();
    layout->addLayout(buttons);
    connect(add_, &QPushButton::clicked, this, &HeatmapGradientEditor::addStop);
    connect(remove_, &QPushButton::clicked, this, &HeatmapGradientEditor::removeStop);
}

void HeatmapGradientEditor::addRow(double position, const QString &color) {
    const int row = table_->rowCount();
    table_->insertRow(row);
    auto *spin = new QDoubleSpinBox(table_);
    spin->setRange(0, 1);
    spin->setAlignment(Qt::AlignRight);
    spin->setStyleSheet("QDoubleSpinBox { padding: 0 22px 0 2px; }");
    spin->setDecimals(3);
    spin->setSingleStep(0.05);
    spin->setKeyboardTracking(false);
    spin->setValue(position);
    spin->setToolTip(table_->horizontalHeaderItem(0)->toolTip());
    table_->setCellWidget(row, 0, spin);
    auto *button = new QPushButton(color.toUpper(), table_);
    button->setProperty("color", color);
    button->setToolTip(table_->horizontalHeaderItem(1)->toolTip());
    button->setStyleSheet(swatchStyle(color));
    table_->setCellWidget(row, 1, button);
    connect(spin, &QDoubleSpinBox::valueChanged, this, [this] {
        if (loading_) return;
        update();
        emit edited();
    });
    connect(button, &QPushButton::clicked, this, [this, button] {
        for (int r = 0; r < table_->rowCount(); ++r)
            if (table_->cellWidget(r, 1) == button) {
                const QColor picked = QColorDialog::getColor(QColor(button->property("color").toString().left(7)), this,
                                                             "Stop colour");
                if (picked.isValid()) setStopColor(r, picked.name());
                return;
            }
    });
}

void HeatmapGradientEditor::setStopColor(int row, const QString &color) {
    auto *button = qobject_cast<QPushButton *>(table_->cellWidget(row, 1));
    if (!button) return;
    button->setText(color.toUpper());
    button->setProperty("color", color);
    button->setStyleSheet(swatchStyle(color));
    update();
    if (!loading_) emit edited();
}

void HeatmapGradientEditor::setStops(const std::vector<heatmap::GradientStop> &stops) {
    if (stops == this->stops()) return;
    loading_ = true;
    table_->setRowCount(0);
    for (const auto &s : stops) addRow(s.position, QString::fromStdString(s.color));
    loading_ = false;
    update();
}

std::vector<heatmap::GradientStop> HeatmapGradientEditor::stops() const {
    std::vector<heatmap::GradientStop> out;
    for (int r = 0; r < table_->rowCount(); ++r) {
        const auto *spin = qobject_cast<QDoubleSpinBox *>(table_->cellWidget(r, 0));
        const auto *button = qobject_cast<QPushButton *>(table_->cellWidget(r, 1));
        if (spin && button) out.push_back({spin->value(), button->property("color").toString().toStdString()});
    }
    return out;
}

// A new stop halfway between the selected stop and the next (or the last two).
void HeatmapGradientEditor::addStop() {
    auto current = stops();
    if (current.size() >= 16) return;
    const int at = std::clamp(table_->currentRow(), 0, std::max(0, int(current.size()) - 2));
    const double lo = current.empty() ? 0 : current[at].position;
    const double hi = current.size() > size_t(at + 1) ? current[at + 1].position : 1;
    const QString color = current.empty() ? "#808080" : QString::fromStdString(current[at].color);
    current.insert(current.begin() + std::min<int>(at + 1, int(current.size())), {(lo + hi) / 2, color.toStdString()});
    setStops(current);
    emit edited();
}

void HeatmapGradientEditor::removeStop() {
    auto current = stops();
    const int row = table_->currentRow();
    if (current.size() <= 2 || row <= 0 || row >= int(current.size()) - 1) return; // endpoints stay
    current.erase(current.begin() + row);
    setStops(current);
    emit edited();
}

void HeatmapGradientEditor::paintEvent(QPaintEvent *event) {
    QWidget::paintEvent(event);
    QPainter painter(this);
    const QRect strip(0, 2, width(), 16);
    QLinearGradient gradient(strip.topLeft(), strip.topRight());
    for (const auto &s : stops())
        gradient.setColorAt(std::clamp(s.position, 0.0, 1.0), QColor(QString::fromStdString(s.color).left(7)));
    painter.fillRect(strip, gradient);
    painter.setPen(QColor("#3A4550"));
    painter.drawRect(strip.adjusted(0, 0, -1, -1));
}

// ------------------------------------------------------------------- dialog
HeatmapSettingsDialog::HeatmapSettingsDialog(heatmap::HeatmapSettingsModel *model, UnifiedGridRenderer *renderer,
                                             QWidget *parent)
    : QDialog(parent), m_model(model) {
    setObjectName("heatmapSettingsDialog");
    setWindowTitle("Chart Settings");
    setModal(false);
    setSizeGripEnabled(true);
    buildUi();
    // After buildUi: rules select on object names and roles, which a widget
    // polished before it was named would miss.
    setStyleSheet(dialogStyle());
    // Resizable; the size the user left it at comes back next time.
    resize(restoredSize(sizeSettings().value(kSizeKey), screen() ? screen()->availableGeometry() : QRect()));
    connect(&chart::TradeBubbleStyleChanges::instance(), &chart::TradeBubbleStyleChanges::changed,
            this, [this] { refreshBubbleStyle(); });
    if (m_model) connect(m_model, &heatmap::HeatmapSettingsModel::changed, this, [this] { refreshFromModel(); });
    if (m_model) connect(m_model, &heatmap::HeatmapSettingsModel::budgetsChanged, this, [this] { refreshFromModel(); });
    refreshFromModel();
    setRenderer(renderer); // binds its signals and refreshes the renderer-backed controls
}

void HeatmapSettingsDialog::setRenderer(UnifiedGridRenderer *renderer) {
    if (m_renderer) disconnect(m_renderer, nullptr, this, nullptr); // reopening rebinds: no duplicates
    m_renderer = renderer;
    if (renderer) {
        // Renderer-backed controls follow changes made elsewhere (header, chart
        // menu, Agent API) without echoing them back.
        connect(renderer->candles(), &chart::ChartLookSettings::candleStyleChanged, this, [this] {
            if (!m_renderer) return;
            const QSignalBlocker block(m_candleStyle);
            m_candleStyle->setCurrentIndex(std::clamp(m_renderer->candles()->candleStyle(), 0, 2));
        });
        connect(renderer->tpo(), &chart::ChartTpoQml::tpoStyleChanged, this, [this] {
            if (!m_renderer) return;
            const QSignalBlocker a(m_tpoLayoutCombo), b(m_tpoThemeCombo);
            m_tpoLayoutCombo->setCurrentIndex(std::max(0, m_tpoLayoutCombo->findData(m_renderer->tpo()->tpoLayout())));
            m_tpoThemeCombo->setCurrentIndex(std::max(0, m_tpoThemeCombo->findData(m_renderer->tpo()->tpoTheme())));
            m_tpoStyleEditor->setStyleModel(m_renderer->tpo()->tpoLook());
        });
    }
    refreshFromRenderer();
}

QStringList HeatmapSettingsDialog::tabKeys(const QString &tab) {
    if (tab == "Chart") return {"bubblePlacement", "tradeMinNotional", "tradesAboveCandles", "showPriceLine", "showLabels", "labelCurrency", "labelCurrencySymbol", "textMinPx", "textMaxPx", "textPadPx",
                                "timeZone",
                                "candleUpColor", "candleDownColor", "candleWickColor", "candleBodyOpacity", "candleBodyFraction", "candleMaxBodyPx", "candleWickWidth", "showVolumeBars", "volumeBandPercent", "volumeOpacity", "footprintIntensity", "footprintCandle", "footprintNumbers",
                                "footprintDustNotional", "flowFooter", "cvdStripPx", "cvdReset", "cvdStyle", "cvdFillAnchor"};
    if (tab == "Tick") return {"tickMode", "manualTick", "minRowPx", "hysteresis"};
    if (tab == "Look")
        return {"palettePreset", "bidGradient", "askGradient", "opacity",
                "crossfadeMs", "showBandEdges", "smoothZoomOut", "paperPositionStyle", "bubblesOverFootprint"};
    if (tab == "Budgets") return {"gpuCapBytes", "uploadBudgetBytes", "prefetchTiles"};
    if (tab == "Live") return {"liveMinIntervalMs"};
    if (tab == "Debug") return {"showTelemetry"};
    return {};
}

void HeatmapSettingsDialog::buildUi() {
    auto *layout = new QVBoxLayout(this);
    m_tabs = new QTabWidget(this);
    m_tabs->setObjectName("heatmapSettingsTabs");
    m_tabs->setUsesScrollButtons(true); // a narrow dialog scrolls the fixed-width tabs
    m_tabs->addTab(scrollTab(buildChartTab(), "chartSettingsScroll"), "Chart");
    m_tabs->addTab(scrollTab(buildTickTab(), "tickSettingsScroll"), "Tick");
    m_tabs->addTab(scrollTab(buildLookTab(), "lookSettingsScroll"), "Look");
    m_tabs->addTab(scrollTab(buildBudgetsTab(), "budgetsSettingsScroll"), "Budgets");
    m_tabs->addTab(scrollTab(buildLiveTab(), "liveSettingsScroll"), "Live");
    m_tabs->addTab(scrollTab(buildDebugTab(), "debugSettingsScroll"), "Debug");
    m_tabs->addTab(scrollTab(buildTpoTab(), "tpoSettingsScroll"), "TPO");
    for (int i = 0; i < m_tabs->count(); ++i)
        for (auto *pass : {applyFormGrid, applyFieldStyle}) pass(static_cast<QScrollArea *>(m_tabs->widget(i))->widget());
    for (int i = 0; i < m_tabs->count(); ++i)
        m_tabs->setTabToolTip(i, m_tabs->tabText(i) == "Budgets"
            ? QStringLiteral("Open memory settings. The GPU group is for this chart; the RAM group applies to all charts.")
            : "Open " + m_tabs->tabText(i) + " settings for this chart.");
    for (auto *button : m_tabs->tabBar()->findChildren<QAbstractButton *>())
        button->setToolTip("Scroll the tab strip to reach more settings tabs.");
    auto *note = new QLabel("Changes take effect immediately.", this);
    note->setObjectName("settingsNote");
    layout->addWidget(note);
    layout->addWidget(m_tabs);

    m_status = new QLabel(this);
    m_status->setObjectName("settingsStatus");
    m_status->setWordWrap(true);
    layout->addWidget(m_status);

    // Footer: the current tab's Reset as a quiet action on the left, Close (the
    // only primary) on the right.
    auto *footer = new QHBoxLayout;
    QList<QPushButton *> resets;
    for (int i = 0; i < m_tabs->count(); ++i) {
        resets << resetButton(m_tabs->tabText(i), this);
        resets.back()->setVisible(i == m_tabs->currentIndex());
        footer->addWidget(resets.back());
    }
    connect(m_tabs, &QTabWidget::currentChanged, this, [resets](int index) {
        for (int i = 0; i < resets.size(); ++i) resets[i]->setVisible(i == index);
    });
    footer->addStretch();
    auto *buttons = new QDialogButtonBox(this);
    auto *closeButton = buttons->addButton(QDialogButtonBox::Close);
    closeButton->setObjectName("settingsClose");
    closeButton->setToolTip("Close settings; changes already applied stay in effect. Session-only changes last until the app closes.");
    footer->addWidget(buttons);
    layout->addLayout(footer);
    connect(closeButton, &QPushButton::clicked, this, &QDialog::close);
}

QPushButton *HeatmapSettingsDialog::resetButton(const QString &tab, QWidget *parent) {
    auto *button = new QPushButton("Reset " + tab + " to defaults", parent);
    button->setObjectName("reset" + tab);
    button->setProperty("settingsRole", "quiet");
    button->setToolTip("Restore the configured defaults for " + tab + ". Use it to undo changes on this tab."
                      + (tab == "Chart" ? " Candle style is not reset." : ""));
    connect(button, &QPushButton::clicked, this, [this, tab] {
        if (!m_model) return;
        const auto error = m_model->resetKeys(tabKeys(tab));
        QString budgetError;
        if (tab == "Budgets") budgetError = m_model->setBudgets(m_model->defaultBudgets());
        // Renderer-backed controls return to their configured values too.
        if (tab == "Look" && m_renderer) {
            const auto &d = m_model->configDefaults();
            m_renderer->candles()->setHeatmapGamma(d.gamma);
            m_renderer->candles()->setHeatmapContrast(d.contrast);
            m_renderer->candles()->setHeatmapShaderFloor(d.shaderFloor);
        }
        if (tab == "Chart") m_bubbleStyleStore->clear(bubbleProduct());
        if (tab == "TPO" && m_renderer) {
            m_renderer->tpo()->applyTpoConfig(m_tpoDefaults);
            m_renderer->tpo()->resetTpoLook();
        }
        refreshFromRenderer();
        if (!error.isEmpty() || !budgetError.isEmpty()) showStatus(error.isEmpty() ? budgetError : error, true);
        else showStatus(tab + " reset to defaults", false);
        refreshFromModel();
    });
    return button;
}

QWidget *HeatmapSettingsDialog::buildChartTab() {
    auto *page = new QWidget(this);
    auto *form = new QFormLayout(page);
    addTimeZoneRow(form, page);
    m_showLabels = new QCheckBox("Show liquidity labels on heatmap cells", page);
    m_showLabels->setObjectName("showLabels");
    form->addRow("Labels", m_showLabels);
    auto *currencyRow = new QHBoxLayout;
    m_labelCurrency = new QComboBox(page);
    m_labelCurrency->setObjectName("labelCurrency");
    m_labelCurrency->addItem("USD (1.24M)", "usd");
    m_labelCurrency->addItem("Asset (12.5)", "asset");
    currencyRow->addWidget(m_labelCurrency);
    m_labelCurrencySymbol = new QCheckBox("Show $ on cells", page);
    m_labelCurrencySymbol->setObjectName("labelCurrencySymbol");
    currencyRow->addWidget(m_labelCurrencySymbol);
    form->addRow("Label currency", currencyRow);
    addHelp(form, "GPU labels appear on coloured cells above the range low when every label fits. "
                  "Their size grows with the cell (Advanced: text size).", page);
    addFlowControls(form, page);
    auto* bubbleGroup = new QGroupBox("Trade bubbles", page);
    auto* bubbleLayout = new QVBoxLayout(bubbleGroup);
    m_bubbleStyleEditor = new TradeBubbleStyleEditor(bubbleGroup);
    bubbleLayout->addWidget(m_bubbleStyleEditor);
    form->addRow(bubbleGroup);
    connect(m_bubbleStyleEditor, &TradeBubbleStyleEditor::styleEdited, this,
            [this](const trade_bubbles::StyleModel& style, bool minimumEdited) {
                m_bubbleStyleStore->save(bubbleProduct(), style, minimumEdited);
            });
    m_tradesAboveCandles = new QCheckBox("Trades above candles", page);
    m_tradesAboveCandles->setObjectName("tradesAboveCandles");
    m_tradesAboveCandles->setToolTip("Keep translucent executions visible over opaque candle bodies.");
    form->addRow("Trades", m_tradesAboveCandles);
    connect(m_tradesAboveCandles, &QCheckBox::toggled, this, [this](bool on) { apply({{"tradesAboveCandles", on}}); });
    m_showPriceLine = new QCheckBox("Live price line", page);
    m_showPriceLine->setObjectName("showPriceLine");
    m_showPriceLine->setToolTip("Draw a dotted line across the chart at the last traded price.");
    form->addRow("Price line", m_showPriceLine);
    connect(m_showPriceLine, &QCheckBox::toggled, this, [this](bool on) { apply({{"showPriceLine", on}}); });
    m_bubblePlacement = new QComboBox(page);
    m_bubblePlacement->setObjectName("bubblePlacement");
    m_bubblePlacement->addItem("Individual", "individual");
    m_bubblePlacement->addItem("Auto", "auto");
    m_bubblePlacement->addItem("Slot", "slot");
    form->addRow("Bubble placement", m_bubblePlacement);
    connect(m_bubblePlacement, &QComboBox::currentIndexChanged, this, [this] {
        apply({{"bubblePlacement", m_bubblePlacement->currentData().toString()}});
    });
    m_tradeMinMode = new QComboBox(page);
    m_tradeMinMode->setObjectName("tradeMinNotionalMode");
    m_tradeMinMode->addItem("All trades", 0);
    m_tradeMinMode->addItem("Auto (median)", -1);
    m_tradeMinMode->addItem("Custom minimum", 1);
    form->addRow("Minimum notional (quote)", m_tradeMinMode);
    m_tradeMinNotional = doubleSpin(page, "tradeMinNotional", 0.01, 1e12, 100, 2);
    m_tradeMinNotional->setValue(100);
    form->addRow("Custom minimum (quote)", m_tradeMinNotional);
    connect(m_tradeMinMode, &QComboBox::currentIndexChanged, this, [this] {
        const double mode = m_tradeMinMode->currentData().toDouble();
        m_tradeMinNotional->setEnabled(mode > 0);
        apply({{"tradeMinNotional", mode > 0 ? m_tradeMinNotional->value() : mode}});
    });
    connect(m_tradeMinNotional, &QDoubleSpinBox::valueChanged, this, [this](double value) {
        if (m_tradeMinMode->currentData().toDouble() > 0) apply({{"tradeMinNotional", value}});
    });
    describe(form, m_tradeMinMode, "All trades adds no quote filter. The base-size minimum above still applies. Auto hides marks below "
             "the visible median; Custom uses a fixed quote notional.");
    describe(form, m_bubblePlacement, "Individual uses exchange time. Slot groups each candle side at its VWAP, "
             "with the three largest executions at the candle centre. Auto switches near 40 pixels per candle; "
             "timeframes of one second or less stay individual.");
    describe(form, m_tradeMinNotional, "Fixed minimum in quote currency. Sweep executions are combined before filtering.");
    auto *candles = new QGroupBox("Candles", page);
    auto *candleForm = new QFormLayout(candles);
    m_candleStyle = new QComboBox(candles);
    m_candleStyle->setObjectName("candleStyle");
    m_candleStyle->addItems({"Candle", "Hollow", "Line"});
    candleForm->addRow("Style (this session)", m_candleStyle);
    m_candleUpColor = new QPushButton(candles);
    m_candleUpColor->setObjectName("candleUpColor");
    m_candleDownColor = new QPushButton(candles);
    m_candleDownColor->setObjectName("candleDownColor");
    m_candleWickColor = new QPushButton(candles);
    m_candleWickColor->setObjectName("candleWickColor");
    m_candleWickAuto = new QPushButton("Use body colour", candles);
    m_candleWickAuto->setObjectName("candleWickAuto");
    auto *wickRow = new QWidget(candles);
    auto *wickLayout = new QHBoxLayout(wickRow);
    wickLayout->setContentsMargins(0, 0, 0, 0);
    wickLayout->addWidget(m_candleWickColor);
    wickLayout->addWidget(m_candleWickAuto);
    candleForm->addRow("Up colour", m_candleUpColor);
    candleForm->addRow("Down colour", m_candleDownColor);
    candleForm->addRow("Wick colour", wickRow);
    m_candleBodyOpacity = intSpin(candles, "candleBodyOpacity", 0, 100, 5, "%");
    m_candleBodyFraction = intSpin(candles, "candleBodyFraction", 30, 100, 5, "%");
    m_candleMaxBodyPx = intSpin(candles, "candleMaxBodyPx", 5, 120, 1, " px");
    m_candleWickWidth = intSpin(candles, "candleWickWidth", 1, 3, 1, " px");
    candleForm->addRow("Body opacity", m_candleBodyOpacity);
    candleForm->addRow("Body width (column)", m_candleBodyFraction);
    candleForm->addRow("Maximum body width", m_candleMaxBodyPx);
    candleForm->addRow("Wick width", m_candleWickWidth);
    m_showVolumeBars = new QCheckBox("Show volume bars", candles);
    m_showVolumeBars->setObjectName("showVolumeBars");
    m_volumeBandPercent = intSpin(candles, "volumeBandPercent", 10, 40, 1, "%");
    m_volumeOpacity = intSpin(candles, "volumeOpacity", 10, 100, 5, "%");
    candleForm->addRow("Volume", m_showVolumeBars);
    candleForm->addRow("Volume band height", m_volumeBandPercent);
    candleForm->addRow("Volume opacity", m_volumeOpacity);
    describe(candleForm, m_showVolumeBars, "Show candle volume at the bottom of the price pane. Hidden when candles are hidden.");
    describe(candleForm, m_volumeBandPercent, "Share of the price pane for volume (10-40%). The largest visible volume fills the band.");
    describe(candleForm, m_volumeOpacity, "Volume bar opacity (10-100%). Lower values keep price easier to read.");
    connect(m_showVolumeBars, &QCheckBox::toggled, this, [this](bool on) { apply({{"showVolumeBars", on}}); });
    connect(m_volumeBandPercent, &QSpinBox::valueChanged, this, [this](int v) { apply({{"volumeBandPercent", v}}); });
    connect(m_volumeOpacity, &QSpinBox::valueChanged, this, [this](int v) { apply({{"volumeOpacity", v / 100.0}}); });
    m_candlePreview = new CandlePreview(m_model, candles);
    candleForm->addRow("Preview", m_candlePreview);
    form->addRow(candles);
    describe(form, m_showLabels, "Show liquidity sizes on GPU heatmap cells above the range low when text fits. Turn off to reduce clutter.");
    describe(form, currencyRow, "Show liquidity as USD notional or base-asset size. Use USD to compare value, or Asset to compare quantity.");
    // After describe(currencyRow): the $ toggle has its own description, also learning-mode help.
    TooltipHelp::instance().setToolTip(m_labelCurrencySymbol, {}, "Show a dollar sign before USD liquidity numbers in heatmap cells.");
    describe(form, m_tradesAboveCandles, m_tradesAboveCandles->toolTip());
    describe(form, m_showPriceLine, m_showPriceLine->toolTip());
    describe(candleForm, m_candleStyle, "Choose filled candles, hollow up candles, or a line through closes. Use the line for a simpler price view; this session only.");
    describe(candleForm, m_candleUpColor, "Choose the colour for candles that close at or above their open. Change it to make up bars easier to spot.");
    describe(candleForm, m_candleDownColor, "Choose the colour for candles that close below their open. Change it to make down bars easier to spot.");
    const QString wickHelp = "Use a fixed wick colour to separate highs and lows from candle bodies, or Use body colour to match each bar.";
    describe(candleForm, wickRow, wickHelp);
    TooltipHelp::instance().setToolTip(m_candleWickColor, {}, wickHelp);
    TooltipHelp::instance().setToolTip(m_candleWickAuto, {}, wickHelp);
    describe(candleForm, m_candleBodyOpacity, "Candle body opacity: 0% = transparent, 100% = solid; also applies to the close-price line. Lower it to see the heatmap underneath.");
    describe(candleForm, m_candleBodyFraction, "Body width as a percentage of its time column (30-100%). Narrow columns keep their existing pixel widths.");
    describe(candleForm, m_candleMaxBodyPx, "Maximum candle body width in logical pixels (5-120), independent of display scale.");
    describe(candleForm, m_candleWickWidth, "Wick thickness in device pixels (1-3). Raise it when highs and lows are hard to see.");
    connect(m_showLabels, &QCheckBox::toggled, this, [this](bool on) { apply({{"showLabels", on}}); });
    connect(m_labelCurrency, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int index) {
        if (index >= 0) apply({{"labelCurrency", m_labelCurrency->itemData(index).toString()}});
    });
    connect(m_labelCurrencySymbol, &QCheckBox::toggled, this, [this](bool on) { apply({{"labelCurrencySymbol", on}}); });
    connect(m_candleStyle, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int index) {
        if (m_renderer && index >= 0 && !m_loading) m_renderer->candles()->setCandleStyle(index);
    });
    auto pick = [this](QPushButton *button, const char *key) {
        connect(button, &QPushButton::clicked, this, [this, key] {
            const auto current = m_model ? heatmap::settingsJson(m_model->settings())[key].toString() : QString{};
            const QColor picked = QColorDialog::getColor(QColor(current == "auto" ? "#E6EDF3" : current), this,
                "Candle colour", QColorDialog::DontUseNativeDialog);
            if (picked.isValid()) apply({{key, picked.name(QColor::HexRgb).toUpper()}});
        });
    };
    pick(m_candleUpColor, "candleUpColor");
    pick(m_candleDownColor, "candleDownColor");
    pick(m_candleWickColor, "candleWickColor");
    connect(m_candleWickAuto, &QPushButton::clicked, this, [this] { apply({{"candleWickColor", "auto"}}); });
    connect(m_candleBodyOpacity, &QSpinBox::valueChanged, this, [this](int value) {
        apply({{"candleBodyOpacity", value / 100.0}});
    });
    connect(m_candleBodyFraction, &QSpinBox::valueChanged, this, [this](int value) {
        apply({{"candleBodyFraction", value / 100.0}});
    });
    connect(m_candleMaxBodyPx, &QSpinBox::valueChanged, this, [this](int value) {
        apply({{"candleMaxBodyPx", value}});
    });
    connect(m_candleWickWidth, &QSpinBox::valueChanged, this, [this](int value) {
        apply({{"candleWickWidth", value}});
    });
    addTextRuleControls(form, page);
    return page;
}

// Advanced: the chart text rule (chart/core/ChartTextRule.hpp) shared by heatmap labels,
// footprint numbers and TPO letters.
void HeatmapSettingsDialog::addTextRuleControls(QFormLayout *form, QWidget *page) {
    auto *group = new QGroupBox("Advanced", page);
    group->setObjectName("textRuleGroup");
    auto *rows = new QFormLayout(group);
    m_textMinPx = intSpin(group, "textMinPx", 10, 24, 1, " px");
    m_textMaxPx = intSpin(group, "textMaxPx", 10, 32, 1, " px");
    m_textPadPx = intSpin(group, "textPadPx", 0, 8, 1, " px");
    rows->addRow("Text size, smallest", m_textMinPx);
    rows->addRow("Text size, largest", m_textMaxPx);
    rows->addRow("Text padding", m_textPadPx);
    describe(rows, m_textMinPx, "Smallest text in chart cells (heatmap, footprint, TPO letters). A layer whose text does not all fit at this size shows none.");
    describe(rows, m_textMaxPx, "Largest text in chart cells; text grows with its cells up to this size.");
    describe(rows, m_textPadPx, "Space kept free around cell text on each side.");
    form->addRow(group);
    connect(m_textMinPx, &QSpinBox::valueChanged, this, [this](int v) {
        apply({{"textMinPx", v}, {"textMaxPx", std::max(v, m_textMaxPx->value())}});
    });
    connect(m_textMaxPx, &QSpinBox::valueChanged, this, [this](int v) {
        apply({{"textMinPx", std::min(v, m_textMinPx->value())}, {"textMaxPx", v}});
    });
    connect(m_textPadPx, &QSpinBox::valueChanged, this, [this](int v) { apply({{"textPadPx", v}}); });
}

QWidget *HeatmapSettingsDialog::buildTickTab() {
    auto *page = new QWidget(this);
    auto *form = new QFormLayout(page);
    m_tickMode = new QComboBox(page);
    m_tickMode->setObjectName("tickMode");
    m_tickMode->addItem("Auto", "auto");
    m_tickMode->addItem("Manual", "manual");
    form->addRow("Tick mode", m_tickMode);
    m_manualTick = new QComboBox(page);
    m_manualTick->setObjectName("manualTick");
    form->addRow("Tick preset", m_manualTick);
    addHelp(form, "GPU heatmap: Auto chooses a tick that keeps rows at least the minimum height; "
                  "the switch margin (hysteresis) limits switching near that height. Picking a preset locks Manual. "
                  "The choice is remembered per symbol and timeframe; entering Manual restores it or locks the drawn tick. "
                  "Loaded data offers the presets. Columns that cannot build a locked tick are veiled.", page);
    // Auto's tuning: internal, so it sits in an Advanced group.
    auto *advanced = new QGroupBox("Advanced", page);
    advanced->setObjectName("tickAdvanced");
    auto *advancedForm = new QFormLayout(advanced);
    m_minRowPx = doubleSpin(advanced, "minRowPx", 0.5, 32, 0.25, 2);
    m_minRowPx->setSuffix(" px");
    advancedForm->addRow("Min row height (Auto)", m_minRowPx);
    m_hysteresis = doubleSpin(advanced, "hysteresis", 0, 0.9, 0.05, 2);
    advancedForm->addRow("Switch margin (Auto)", m_hysteresis);
    form->addRow(advanced);
    describe(form, m_tickMode, "Auto adjusts GPU heatmap price rows as you zoom. Manual restores the tick remembered for this symbol and timeframe, or locks the drawn tick.");
    describe(form, m_manualTick, "Presets some loaded data can build. Picking one locks Manual.");
    describe(advancedForm, m_minRowPx, "Target minimum GPU heatmap row height in physical pixels (0.5-32) in Auto. Raise it for coarser, taller rows.");
    describe(advancedForm, m_hysteresis, "Margin around Auto's row-height threshold (0-0.9; 0 = no margin). Raise it to reduce tick switching during small zoom changes.");

    connect(m_tickMode, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int index) {
        if (m_loading) return;
        emit tickModeRequested(index == 1);
        refreshFromModel();
    });
    // activated: a user's pick, also of the tick shown now (locks it in Auto).
    connect(m_manualTick, QOverload<int>::of(&QComboBox::activated), this, [this](int index) {
        if (m_loading || index < 0) return;
        emit tickPresetRequested(m_manualTick->itemData(index).toLongLong());
        refreshFromModel();
    });
    connect(m_minRowPx, &QDoubleSpinBox::valueChanged, this, [this](double v) { apply({{"minRowPx", v}}); });
    connect(m_hysteresis, &QDoubleSpinBox::valueChanged, this, [this](double v) { apply({{"hysteresis", v}}); });
    return page;
}

QWidget *HeatmapSettingsDialog::buildLookTab() {
    auto *page = new QWidget(this);
    auto *form = new QFormLayout(page);
    m_palette = new QComboBox(page);
    m_palette->setObjectName("palettePreset");
    m_palette->addItems(kPalettes);
    form->addRow("Palette", m_palette);
    m_paperPositionStyle = new QComboBox(page);
    m_paperPositionStyle->setObjectName("paperPositionStyle");
    m_paperPositionStyle->addItem("Compact tag", "tag");
    m_paperPositionStyle->addItem("PnL band", "band");
    form->addRow("Paper position", m_paperPositionStyle);
    m_bubblesOverFootprint = new QComboBox(page);
    m_bubblesOverFootprint->setObjectName("bubblesOverFootprint");
    m_bubblesOverFootprint->addItem("Over footprint", "over");
    m_bubblesOverFootprint->addItem("Dim over numbers", "dim");
    form->addRow("Trade bubbles", m_bubblesOverFootprint);
    m_bidGradient = new HeatmapGradientEditor("bidGradient", page);
    m_askGradient = new HeatmapGradientEditor("askGradient", page);
    form->addRow("Bid gradient (Custom)", m_bidGradient);
    form->addRow("Ask gradient (Custom)", m_askGradient);
    m_sensitivityMin = doubleSpin(page, "sensitivityMin", 0.0001, 1e12, 0.01, 4);
    m_sensitivityMax = doubleSpin(page, "sensitivityMax", 0.0001, 1e15, 1, 4);
    m_sensitivityMin->setToolTip("Base-asset size for this symbol. Cells below this size have no colour or label.");
    m_sensitivityMax->setToolTip("Base-asset size for this symbol where colour saturates.");
    form->addRow("Range low (base asset)", m_sensitivityMin);
    form->addRow("Range high (base asset)", m_sensitivityMax);
    auto *resetSensitivity = new QPushButton("Reset range to auto", page);
    resetSensitivity->setObjectName("sensitivityResetAuto");
    resetSensitivity->setToolTip("Fit this symbol's visible liquidity again when it is available.");
    form->addRow(QString(), resetSensitivity);
    connect(resetSensitivity, &QPushButton::clicked, this, [this] {
        if (const auto error = m_model->resetSensitivityToAuto(); !error.isEmpty()) showStatus(error, true);
    });
    m_opacity = doubleSpin(page, "opacity", 0, 1, 0.05, 2);
    form->addRow("Opacity", m_opacity);
    m_smoothZoomOut = new QCheckBox("Blend cells when zoomed out", page);
    m_smoothZoomOut->setObjectName("smoothZoomOut");
    form->addRow("Zoom-out smoothing", m_smoothZoomOut);
    auto *fadeRow = new QHBoxLayout;
    m_crossfadeOn = new QCheckBox("Crossfade tick changes", page);
    m_crossfadeOn->setObjectName("crossfadeOn");
    m_crossfadeMs = intSpin(page, "crossfadeMs", 1, 2000, 25, " ms");
    // The value "on" restores while crossfade is off (0): the configured default.
    m_crossfadeMs->setValue(m_model && m_model->defaultSettings().crossfadeMs > 0 ? m_model->defaultSettings().crossfadeMs : 150);
    fadeRow->addWidget(m_crossfadeOn);
    fadeRow->addWidget(m_crossfadeMs);
    form->addRow("Transition", fadeRow);
    auto *tone = new QGroupBox("Advanced: tone mapping (this session)", page);
    tone->setObjectName("lookAdvanced");
    auto *toneForm = new QFormLayout(tone);
    auto [gammaSlider, gammaLabel] = makeSlider(tone, 10, 500, 85);
    m_gammaSlider = gammaSlider;
    m_gammaLabel = gammaLabel;
    auto *gammaRow = new QHBoxLayout;
    gammaRow->addWidget(m_gammaSlider);
    gammaRow->addWidget(m_gammaLabel);
    toneForm->addRow("Gamma", gammaRow);
    auto [contrastSlider, contrastLabel] = makeSlider(tone, 10, 500, 160);
    m_contrastSlider = contrastSlider;
    m_contrastLabel = contrastLabel;
    auto *contrastRow = new QHBoxLayout;
    contrastRow->addWidget(m_contrastSlider);
    contrastRow->addWidget(m_contrastLabel);
    toneForm->addRow("Contrast", contrastRow);
    auto [floorSlider, floorLabel] = makeSlider(tone, 0, 50, 0);
    m_floorSlider = floorSlider;
    m_floorLabel = floorLabel;
    auto *floorRow = new QHBoxLayout;
    floorRow->addWidget(m_floorSlider);
    floorRow->addWidget(m_floorLabel);
    toneForm->addRow("Intensity floor", floorRow);
    form->addRow(tone);
    describe(form, m_palette, "Choose the heatmap's bid and ask colour scale. Pick Custom to use the gradient stops below.");
    describe(form, m_paperPositionStyle, "Show a compact position and live PnL tag at the entry line, or shade the full interval between entry and mark.");
    describe(form, m_bubblesOverFootprint, "Keep trade bubbles at full opacity, or dim their fill and ring to 35% while footprint numbers are drawn.");
    describe(form, m_bidGradient, "Set the bid-side colours from low to high liquidity. Edit stops to select the Custom palette.");
    describe(form, m_askGradient, "Set the ask-side colours from low to high liquidity. Edit stops to select the Custom palette.");
    describe(form, m_sensitivityMin, m_sensitivityMin->toolTip());
    describe(form, m_sensitivityMax, m_sensitivityMax->toolTip());
    describe(form, m_opacity, "GPU heatmap opacity: 0 = transparent, 1 = solid. Lower it to see other chart layers through the heatmap.");
    describe(form, m_smoothZoomOut, "Average covered heatmap cells when a cell is smaller than a screen pixel.");
    describe(form, fadeRow, "Blend old and new GPU heatmap rows over 1-2000 milliseconds when the tick changes. Turn off for an immediate switch, or lower the duration for a quicker blend.");
    describe(toneForm, gammaRow, "Curve of heatmap colour intensity (0.1-5). Lower it to bring out weaker liquidity; higher values favour stronger liquidity, this session only.");
    describe(toneForm, contrastRow, "Spread heatmap colour intensity around its midpoint (0.1-5). Raise it for stronger separation, or lower it for a flatter scale; this session only.");
    describe(toneForm, floorRow, "Minimum intensity before the colour curve (0-0.5; 0 = off). Raise it to boost faint visible cells; cells below range low stay hidden, this session only.");

    connect(m_palette, &QComboBox::currentTextChanged, this, [this](const QString &p) { apply({{"palettePreset", p}}); });
    connect(m_paperPositionStyle, &QComboBox::currentIndexChanged, this, [this] {
        apply({{"paperPositionStyle", m_paperPositionStyle->currentData().toString()}});
    });
    connect(m_bubblesOverFootprint, &QComboBox::currentIndexChanged, this, [this] {
        apply({{"bubblesOverFootprint", m_bubblesOverFootprint->currentData().toString()}});
    });
    // Editing a gradient selects the Custom palette (the presets ignore them).
    connect(m_bidGradient, &HeatmapGradientEditor::edited, this, [this] {
        apply({{"bidGradient", gradientJson(m_bidGradient->stops())}, {"palettePreset", "Custom"}});
    });
    connect(m_askGradient, &HeatmapGradientEditor::edited, this, [this] {
        apply({{"askGradient", gradientJson(m_askGradient->stops())}, {"palettePreset", "Custom"}});
    });
    connect(m_sensitivityMin, &QDoubleSpinBox::valueChanged, this, [this](double v) { apply({{"sensitivityMin", v}}); });
    connect(m_sensitivityMax, &QDoubleSpinBox::valueChanged, this, [this](double v) { apply({{"sensitivityMax", v}}); });
    connect(m_opacity, &QDoubleSpinBox::valueChanged, this, [this](double v) { apply({{"opacity", v}}); });
    connect(m_smoothZoomOut, &QCheckBox::toggled, this, [this](bool on) { apply({{"smoothZoomOut", on}}); });
    connect(m_crossfadeOn, &QCheckBox::toggled, this, [this](bool on) {
        apply({{"crossfadeMs", on ? m_crossfadeMs->value() : 0}});
    });
    connect(m_crossfadeMs, &QSpinBox::valueChanged, this, [this](int ms) {
        if (m_crossfadeOn->isChecked()) apply({{"crossfadeMs", ms}});
    });
    connect(m_gammaSlider, &QSlider::valueChanged, this, [this](int v) {
        m_gammaLabel->setText(QString::number(v / 100.0, 'f', 2));
        if (m_renderer && !m_loading) m_renderer->candles()->setHeatmapGamma(v / 100.0);
    });
    connect(m_contrastSlider, &QSlider::valueChanged, this, [this](int v) {
        m_contrastLabel->setText(QString::number(v / 100.0, 'f', 2));
        if (m_renderer && !m_loading) m_renderer->candles()->setHeatmapContrast(v / 100.0);
    });
    connect(m_floorSlider, &QSlider::valueChanged, this, [this](int v) {
        m_floorLabel->setText(QString::number(v / 100.0, 'f', 3));
        if (m_renderer && !m_loading) m_renderer->candles()->setHeatmapShaderFloor(v / 100.0);
    });
    return page;
}

QWidget *HeatmapSettingsDialog::buildBudgetsTab() {
    auto *page = new QWidget(this);
    auto *layout = new QVBoxLayout(page);
    auto *chart = new QGroupBox("This chart", page);
    auto *chartForm = new QFormLayout(chart);
    m_gpuCapMiB = intSpin(chart, "gpuCapBytes", 1, 4096, 32, " MiB");
    chartForm->addRow("GPU memory cap", m_gpuCapMiB);
    m_uploadKiB = intSpin(chart, "uploadBudgetBytes", 1, 128 * 1024, 512, " KiB");
    chartForm->addRow("Upload budget per frame", m_uploadKiB);
    addHelp(chartForm, "The upload budget is at most 128 MiB and at most the GPU cap.", chart);
    layout->addWidget(chart);

    auto *process = new QGroupBox("Process RAM tiers (all charts)", page);
    auto *processForm = new QFormLayout(process);
    m_decodedMiB = intSpin(process, "decodedChunks", 1, 4096, 64, " MiB");
    m_spanMiB = intSpin(process, "spanSources", 1, 4096, 64, " MiB");
    m_ceilingMiB = intSpin(process, "cpuCeiling", 1, 4096, 64, " MiB");
    processForm->addRow("Decoded chunks", m_decodedMiB);
    processForm->addRow("Span sources", m_spanMiB);
    processForm->addRow("CPU ceiling", m_ceilingMiB);
    addHelp(processForm, "These apply process-wide, to every chart, at once. The CPU ceiling must be at least "
                         "decoded chunks + span sources; each tier is 1..4096 MiB.", process);
    layout->addWidget(process);
    layout->addStretch();
    describe(chartForm, m_gpuCapMiB, "GPU heatmap cache budget for this chart, in MiB. Raise it if panning reloads tiles; tiles on screen or kept as a stand-in while detail loads can keep usage above the cap.");
    describe(chartForm, m_uploadKiB, "GPU heatmap upload budget per frame, in KiB; capped at 128 MiB and the GPU memory cap. Lower it to spread uploads across frames, or raise it to load tiles sooner.");
    describe(processForm, m_decodedMiB, "Budget for recorded data unpacked in RAM across all charts, in MiB (1-4096). Raise it to keep more history cached when revisiting it.");
    describe(processForm, m_spanMiB, "RAM budget for ready-to-draw heatmap data built from recordings across all charts, in MiB (1-4096). Raise it to keep more chart data ready for reuse when panning.");
    describe(processForm, m_ceilingMiB, "Total RAM allowed for both of the above across all charts, in MiB (1-4096); must be at least their combined budgets. Raise it when the memory limit prevents loading more heatmap data.");

    connect(m_gpuCapMiB, &QSpinBox::valueChanged, this, [this](int mib) { apply({{"gpuCapBytes", qint64(mib) * qint64(MiB)}}); });
    connect(m_uploadKiB, &QSpinBox::valueChanged, this, [this](int kib) {
        apply({{"uploadBudgetBytes", qint64(kib) * qint64(KiB)}});
    });
    for (auto *spin : {m_decodedMiB, m_spanMiB, m_ceilingMiB})
        connect(spin, &QSpinBox::valueChanged, this, [this] { applyBudgets(); });
    return page;
}

QWidget *HeatmapSettingsDialog::buildLiveTab() {
    auto *page = new QWidget(this);
    auto *form = new QFormLayout(page);
    m_liveMinInterval = intSpin(page, "liveMinIntervalMs", 100, 5000, 50, " ms");
    form->addRow("Minimum refresh interval", m_liveMinInterval);
    addHelp(form, "The shortest spacing of live-edge compositions (the server publishes at 1 Hz). Slow "
                  "compositions back off to at least 5 s.", page);
    describe(form, m_liveMinInterval, "Minimum spacing of GPU refreshes of the newest heatmap columns in milliseconds (100-5000); the server publishes at 1 Hz. Raise it to reduce refresh work; slow refreshes back off to at least 5 seconds.");
    connect(m_liveMinInterval, &QSpinBox::valueChanged, this, [this](int ms) { apply({{"liveMinIntervalMs", ms}}); });
    return page;
}

QWidget *HeatmapSettingsDialog::buildDebugTab() {
    auto *page = new QWidget(this);
    auto *form = new QFormLayout(page);
    m_showTelemetry = new QCheckBox("Show the heatmap telemetry dock", page);
    m_showTelemetry->setObjectName("showTelemetry");
    form->addRow("Telemetry", m_showTelemetry);
    describe(form, m_showTelemetry, "Show the heatmap telemetry dock with tick, cache, upload and timing values. Use it to diagnose missing data or slow rendering.");
    connect(m_showTelemetry, &QCheckBox::toggled, this, [this](bool on) { apply({{"showTelemetry", on}}); });
    auto *logButton = new QPushButton("Log settings", page);
    logButton->setObjectName("logSettings");
    logButton->setProperty("settingsRole", "quiet");
    form->addRow("Run log", logButton);
    describe(form, logButton, "Write this chart's settings and gamma, contrast and floor values to the Sentinel run log. Use it when diagnosing the chart.");
    connect(logButton, &QPushButton::clicked, this, &HeatmapSettingsDialog::logSettings);
    return page;
}

QWidget *HeatmapSettingsDialog::buildTpoTab() {
    auto *page = new QWidget(this);
    auto *form = new QFormLayout(page);
    m_tpoTimeframeCombo = new QComboBox(page);
    m_tpoTimeframeCombo->addItem("15m", 900000);
    m_tpoTimeframeCombo->addItem("30m", 1800000);
    m_tpoTimeframeCombo->addItem("1h", 3600000);
    m_tpoTimeframeCombo->addItem("4h", 14400000);
    m_tpoTimeframeCombo->addItem("1D", 86400000);
    form->addRow("Bracket (this session)", m_tpoTimeframeCombo);
    m_tpoSessionCombo = new QComboBox(page);
    for (const auto &[name, id] : std::initializer_list<std::pair<const char *, int>>{
             {"New York", 0}, {"London", 1}, {"Asia", 2}, {"Australia", 3}, {"24H", 4}, {"1W", 5}, {"1M", 6}})
        m_tpoSessionCombo->addItem(name, id);
    form->addRow("Session (this session)", m_tpoSessionCombo);
    m_tpoLayoutCombo = new QComboBox(page);
    m_tpoLayoutCombo->setObjectName("tpoLayout");
    m_tpoLayoutCombo->addItem("Collapsed", "collapsed");
    m_tpoLayoutCombo->addItem("Split", "split");
    form->addRow("Layout (this session)", m_tpoLayoutCombo);
    m_tpoThemeCombo = new QComboBox(page);
    m_tpoThemeCombo->setObjectName("tpoTheme");
    m_tpoThemeCombo->addItem("Rainbow", "rainbow");
    m_tpoThemeCombo->addItem("Calm", "calm");
    m_tpoThemeCombo->addItem("Sage", "sage");
    m_tpoThemeCombo->addItem("Indigo -> Sky", "indigo");
    form->addRow("Theme", m_tpoThemeCombo);
    m_tpoStyleEditor = new TpoStyleEditor(page);
    m_tpoStyleEditor->setObjectName("tpoStyleEditor");
    form->addRow(m_tpoStyleEditor);
    addHelp(form, "Bracket, session and layout apply to this session. Theme and style are saved for every chart.", page);
    describe(form, m_tpoTimeframeCombo, "Time covered by each TPO letter (15 minutes to 1 day). Use shorter brackets for more detail. A bracket that does not divide the session evenly, or gives too many columns, is changed to the nearest one that does. This session only.");
    describe(form, m_tpoSessionCombo, "Group TPO letters into a regional session, UTC day, week or month. Change it to compare profiles over that trading window; this session only.");
    describe(form, m_tpoLayoutCombo, "Collapsed packs each price row into a profile; Split keeps brackets in separate time columns. Use Split to follow the session's sequence, this session only.");
    describe(form, m_tpoThemeCombo, "Choose the TPO cell colours across the session. The value area, POC and level lines are set below.");
    connect(m_tpoTimeframeCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int idx) {
        if (m_renderer && idx >= 0 && !m_loading) m_renderer->tpo()->setTpoTimeframeMs(m_tpoTimeframeCombo->itemData(idx).toInt());
    });
    connect(m_tpoSessionCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int idx) {
        if (m_renderer && idx >= 0 && !m_loading) m_renderer->tpo()->setTpoSessionType(m_tpoSessionCombo->itemData(idx).toInt());
    });
    connect(m_tpoLayoutCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int idx) {
        if (m_renderer && idx >= 0 && !m_loading) m_renderer->tpo()->setTpoLayout(m_tpoLayoutCombo->itemData(idx).toString());
    });
    connect(m_tpoThemeCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int idx) {
        if (m_renderer && idx >= 0 && !m_loading) m_renderer->tpo()->setTpoTheme(m_tpoThemeCombo->itemData(idx).toString());
    });
    connect(m_tpoStyleEditor, &TpoStyleEditor::styleEdited, this, [this](const tpo::StyleModel &style) {
        if (m_renderer && !m_loading) m_renderer->tpo()->setTpoLook(style);
    });
    connect(m_tpoStyleEditor, &TpoStyleEditor::presetChosen, this, [this](const QString &preset) {
        if (m_renderer && !m_loading) m_renderer->tpo()->setTpoPreset(preset);
    });
    return page;
}

void HeatmapSettingsDialog::addFlowControls(QFormLayout* form, QWidget* page) {
    // Choices: {shown name, setting value}.
    using Choices = std::initializer_list<std::pair<const char*, const char*>>;
    const auto combo = [this](QFormLayout* rows, QWidget* group, const char* key, const char* label, Choices choices, const char* help) {
        auto* control = new QComboBox(group); control->setObjectName(key);
        for (const auto& [name, value] : choices) control->addItem(name, value);
        rows->addRow(label, control);
        describe(rows, control, help);
        connect(control, &QComboBox::currentIndexChanged, this, [this, control, key] {
            apply({{key, control->currentData().toString()}});
        });
    };
    auto* footprint = new QGroupBox("Footprint", page);
    auto* rows = new QFormLayout(footprint);
    combo(rows, footprint, "footprintIntensity", "Volume scale", {{"Per candle", "bar"}, {"Visible window", "window"}}, "Scale outward bars against the largest single-side cell in this candle or visible window.");
    combo(rows, footprint, "footprintCandle", "Candle", {{"Spine", "spine"}, {"Full candle", "full"}}, "Use a narrow candle at the left of each flow card, or the full candle appearance.");
    auto* numbers = new QCheckBox("Show numbers", footprint); numbers->setObjectName("footprintNumbers");
    rows->addRow("Numbers", numbers);
    describe(rows, numbers, "Show 13 px bid and ask amounts when both columns fit. Zero sides stay blank.");
    connect(numbers, &QCheckBox::toggled, this, [this](bool on) { apply({{"footprintNumbers", on}}); });
    auto* dust = new QDoubleSpinBox(footprint); dust->setObjectName("footprintDustNotional");
    dust->setRange(0, 9007199254740991.0); dust->setDecimals(2); dust->setSingleStep(100);
    rows->addRow("Dust threshold (quote)", dust);
    describe(rows, dust, "Side volume times its row price below this quote amount gets faint text and no volume fill.");
    connect(dust, &QDoubleSpinBox::valueChanged, this, [this](double value) { apply({{"footprintDustNotional", value}}); });
    form->addRow(footprint);
    auto* cvd = new QGroupBox("Order flow", page); rows = new QFormLayout(cvd);
    auto* footer = new QCheckBox("Show flow footer", cvd); footer->setObjectName("flowFooter");
    rows->addRow("Flow footer", footer);
    describe(rows, footer, "Show per-bar delta, cumulative delta and volume above the CVD strip.");
    connect(footer, &QCheckBox::toggled, this, [this](bool on) { apply({{"flowFooter", on}}); });
    auto* height = new QSpinBox(cvd); height->setObjectName("cvdStripPx"); height->setRange(0, 400);
    height->setSuffix(" px"); height->setSpecialValueText("Off"); rows->addRow("Strip height", height);
    describe(rows, height, "Cumulative volume delta strip height in pixels. Zero hides the strip.");
    connect(height, &QSpinBox::valueChanged, this, [this](int value) { apply({{"cvdStripPx", value}}); });
    combo(rows, cvd, "cvdReset", "Resets at", {{"UTC day", "utcDay"}, {"Visible window", "visible"}, {"TPO session", "tpoSession"}}, "Anchor cumulative delta at UTC midnight, the visible window, or the TPO session open.");
    combo(rows, cvd, "cvdStyle", "Style", {{"Line", "line"}, {"Area", "area"}}, "Draw cumulative volume delta as a line or a filled area around zero.");
    combo(rows, cvd, "cvdFillAnchor", "Area fill anchor", {{"Auto", "auto"}, {"Zero", "zero"}, {"Plot edge", "edge"}, {"None", "none"}},
          "Auto fills to zero when crossed, or to the near plot edge for one-sign data. Edge also fills to zero when crossed. None draws the line only.");
    form->addRow(cvd);
}
void HeatmapSettingsDialog::addTimeZoneRow(QFormLayout* form, QWidget* page) {
    auto* zone = new QComboBox(page); zone->setObjectName("timeZone");
    zone->addItem("UTC", "utc"); zone->addItem("Local", "local");
    form->addRow("Time zone", zone);
    describe(form, zone, "Show every chart time in UTC or in this computer's local time zone. Candles and sessions still start at their UTC times.");
    connect(zone, &QComboBox::currentIndexChanged, this, [this, zone] { apply({{"timeZone", zone->currentData().toString()}}); });
}
void HeatmapSettingsDialog::refreshFlowControls() {
    const auto values = heatmap::settingsJson(m_model->settings());
    for (const auto* key : {"footprintIntensity", "footprintCandle", "cvdReset", "cvdStyle", "cvdFillAnchor"}) {
        auto* control = findChild<QComboBox*>(key); const QSignalBlocker block(control);
        control->setCurrentIndex(control->findData(values[key].toString()));
    }
    auto* footer = findChild<QCheckBox*>("flowFooter"); const QSignalBlocker d(footer);
    footer->setChecked(values["flowFooter"].toBool());
    auto* numbers = findChild<QCheckBox*>("footprintNumbers"); const QSignalBlocker a(numbers);
    numbers->setChecked(values["footprintNumbers"].toBool());
    auto* dust = findChild<QDoubleSpinBox*>("footprintDustNotional"); const QSignalBlocker b(dust);
    dust->setValue(values["footprintDustNotional"].toDouble());
    auto* height = findChild<QSpinBox*>("cvdStripPx"); const QSignalBlocker c(height);
    height->setValue(values["cvdStripPx"].toInt());
}

void HeatmapSettingsDialog::apply(const QJsonObject &patch, bool persist) {
    if (m_loading || !m_model) return;
    const auto error = m_model->apply(patch, persist);
    if (!error.isEmpty()) {
        showStatus(error, true);
        refreshFromModel(); // the widgets return to the model's values
        return;
    }
    // The model may clamp (S6a): show what it kept, e.g. max raised above min.
    refreshFromModel();
    showStatus(persist ? QStringLiteral("Applied and saved") : QStringLiteral("Applied for this session"), false);
}

void HeatmapSettingsDialog::applyBudgets() {
    if (m_loading || !m_model) return;
    heatmap::HeatmapBudgets b = m_model->budgets();
    b.decodedChunks = size_t(m_decodedMiB->value()) * MiB;
    b.spanSources = size_t(m_spanMiB->value()) * MiB;
    b.cpuCeiling = size_t(m_ceilingMiB->value()) * MiB;
    // An invalid combination stays in the widgets (the user may be mid-edit) and
    // changes nothing until it is valid.
    if (const auto error = m_model->setBudgets(b); !error.isEmpty()) showStatus(error, true);
    else showStatus(QStringLiteral("Process budgets applied and saved"), false);
}

// Only offered presets are selectable; a shown value no loaded data builds (a locked
// Manual tick) is the current item, marked unavailable and disabled; with nothing to
// list the combo shows emptyText and is disabled.
static void fillTickPresetCombo(QComboBox *combo, const chartheader::TickSelectorState &state, const QString &emptyText) {
    const QSignalBlocker block(combo);
    combo->clear();
    auto *model = qobject_cast<QStandardItemModel *>(combo->model());
    int current = -1;
    for (const auto &entry : chartheader::tickPresetEntries(state)) {
        combo->addItem(entry.text, qlonglong(entry.units));
        if (entry.current) current = combo->count() - 1;
        if (!entry.offered && model) {
            auto *item = model->item(combo->count() - 1);
            item->setEnabled(false);
            item->setToolTip(entry.toolTip);
        }
    }
    combo->setPlaceholderText(emptyText);
    combo->setCurrentIndex(current);
}

void HeatmapSettingsDialog::setTickSelectorState(const chartheader::TickSelectorState &state) {
    m_tickState = state;
    fillTickPresetCombo(m_manualTick, state, state.enabled ? QStringLiteral("Loading…") : QStringLiteral("No presets"));
    sizeField(m_manualTick);
    m_manualTick->setEnabled(!state.offeredUnits.empty());
    // With no presets the reason is live state and stays when tooltips are quiet.
    const QString none = QStringLiteral("No loaded data offers presets yet (the GPU renderer loads them).");
    const QString tip = state.offeredUnits.empty() ? none : QStringLiteral("Presets some loaded data can build. Picking one locks Manual.");
    const QString quiet = state.offeredUnits.empty() ? none : QString();
    auto *form = qobject_cast<QFormLayout *>(m_manualTick->parentWidget()->layout());
    if (form) describe(form, m_manualTick, tip, quiet);
    else TooltipHelp::instance().setToolTip(m_manualTick, quiet, tip);
}

void HeatmapSettingsDialog::refreshFromModel() {
    refreshBubbleStyle();
    if (!m_model) return;
    const auto &s = m_model->settings();
    const bool was = m_loading;
    m_loading = true;
    const auto set = [](auto *widget, auto value) {
        const QSignalBlocker block(widget);
        widget->setValue(value);
    };
    {
        const QSignalBlocker block(m_tickMode);
        m_tickMode->setCurrentIndex(s.tickMode == heatmap::TickMode::Manual ? 1 : 0);
    }
    set(m_minRowPx, s.minRowPx);
    set(m_hysteresis, s.hysteresis);
    refreshFlowControls();
    if (auto *zone = findChild<QComboBox *>("timeZone")) { const QSignalBlocker block(zone); zone->setCurrentIndex(std::max(0, zone->findData(QString::fromStdString(s.timeZone)))); }
    {
        const QSignalBlocker a(m_showLabels), b(m_labelCurrency);
        m_showLabels->setChecked(s.showLabels);
        const QSignalBlocker placement(m_bubblePlacement);
        m_bubblePlacement->setCurrentIndex(m_bubblePlacement->findData(QString::fromStdString(s.bubblePlacement)));
        const QSignalBlocker trades(m_tradesAboveCandles);
        m_tradesAboveCandles->setChecked(s.tradesAboveCandles);
        const QSignalBlocker priceLine(m_showPriceLine);
        m_showPriceLine->setChecked(s.showPriceLine);
        m_labelCurrency->setCurrentIndex(std::max(0, m_labelCurrency->findData(QString::fromStdString(s.labelCurrency))));
    }
    {
        const QSignalBlocker mode(m_tradeMinMode);
        m_tradeMinMode->setCurrentIndex(s.tradeMinNotional == 0 ? 0 : s.tradeMinNotional < 0 ? 1 : 2);
        m_tradeMinNotional->setEnabled(s.tradeMinNotional > 0);
    }
    if (s.tradeMinNotional > 0) set(m_tradeMinNotional, s.tradeMinNotional);
    set(m_textMinPx, s.textMinPx);
    set(m_textMaxPx, s.textMaxPx);
    set(m_textPadPx, s.textPadPx);
    auto swatch = [](QPushButton *button, const std::string &value) {
        const QString color = QString::fromStdString(value);
        button->setText(color == "auto" ? "Body colour" : color.toUpper());
        button->setStyleSheet(color == "auto" ? QString{} : swatchStyle(color));
    };
    swatch(m_candleUpColor, s.candleUpColor);
    swatch(m_candleDownColor, s.candleDownColor);
    swatch(m_candleWickColor, s.candleWickColor);
    m_candleWickAuto->setEnabled(s.candleWickColor != "auto");
    set(m_candleBodyOpacity, int(std::lround(s.candleBodyOpacity * 100)));
    set(m_candleBodyFraction, int(std::lround(s.candleBodyFraction * 100)));
    set(m_candleMaxBodyPx, s.candleMaxBodyPx);
    set(m_candleWickWidth, s.candleWickWidth);
    { const QSignalBlocker block(m_showVolumeBars); m_showVolumeBars->setChecked(s.showVolumeBars); }
    set(m_volumeBandPercent, int(std::lround(s.volumeBandPercent)));
    set(m_volumeOpacity, int(std::lround(s.volumeOpacity * 100)));
    m_volumeBandPercent->setEnabled(s.showVolumeBars);
    m_volumeOpacity->setEnabled(s.showVolumeBars);
    m_candlePreview->update();
    {
        const QSignalBlocker block(m_palette);
        m_palette->setCurrentIndex(std::max<qsizetype>(0, kPalettes.indexOf(QString::fromStdString(s.palettePreset))));
    }
    { const QSignalBlocker block(m_labelCurrencySymbol); m_labelCurrencySymbol->setChecked(s.labelCurrencySymbol); }
    {
        const QSignalBlocker block(m_paperPositionStyle);
        m_paperPositionStyle->setCurrentIndex(std::max(0, m_paperPositionStyle->findData(QString::fromStdString(s.paperPositionStyle))));
    }
    {
        const QSignalBlocker block(m_bubblesOverFootprint);
        m_bubblesOverFootprint->setCurrentIndex(std::max(0, m_bubblesOverFootprint->findData(QString::fromStdString(s.bubblesOverFootprint))));
    }
    m_bidGradient->setStops(s.bidGradient);
    m_askGradient->setStops(s.askGradient);
    set(m_sensitivityMin, s.sensitivityMin);
    set(m_sensitivityMax, s.sensitivityMax);
    set(m_opacity, s.opacity);
    {
        const QSignalBlocker block(m_smoothZoomOut);
        m_smoothZoomOut->setChecked(s.smoothZoomOut);
    }
    {
        const QSignalBlocker block(m_crossfadeOn);
        m_crossfadeOn->setChecked(s.crossfadeMs > 0);
    }
    if (s.crossfadeMs > 0) set(m_crossfadeMs, s.crossfadeMs);
    m_crossfadeMs->setEnabled(s.crossfadeMs > 0);
    set(m_gpuCapMiB, int(std::max<uint64_t>(1, s.gpuCapBytes / MiB)));
    set(m_uploadKiB, int(std::max<uint64_t>(1, s.uploadBudgetBytes / KiB)));
    const auto b = m_model->budgets();
    set(m_decodedMiB, int(b.decodedChunks / MiB));
    set(m_spanMiB, int(b.spanSources / MiB));
    set(m_ceilingMiB, int(b.cpuCeiling / MiB));
    set(m_liveMinInterval, s.liveMinIntervalMs);
    {
        const QSignalBlocker block(m_showTelemetry);
        m_showTelemetry->setChecked(s.showTelemetry);
    }
    m_loading = was;
}

void HeatmapSettingsDialog::refreshFromRenderer() {
    if (!m_renderer) return;
    const bool was = m_loading;
    m_loading = true;
    m_gammaSlider->setValue(static_cast<int>(m_renderer->candles()->gamma() * 100));
    m_contrastSlider->setValue(static_cast<int>(m_renderer->candles()->contrast() * 100));
    m_floorSlider->setValue(static_cast<int>(m_renderer->candles()->shaderFloor() * 100));
    m_gammaLabel->setText(QString::number(m_renderer->candles()->gamma(), 'f', 2));
    m_contrastLabel->setText(QString::number(m_renderer->candles()->contrast(), 'f', 2));
    m_floorLabel->setText(QString::number(m_renderer->candles()->shaderFloor(), 'f', 3));
    m_candleStyle->setCurrentIndex(std::clamp(m_renderer->candles()->candleStyle(), 0, 2));
    if (const int i = m_tpoTimeframeCombo->findData(m_renderer->tpo()->tpoTimeframeMs()); i >= 0) m_tpoTimeframeCombo->setCurrentIndex(i);
    if (const int i = m_tpoSessionCombo->findData(m_renderer->tpo()->tpoSessionType()); i >= 0) m_tpoSessionCombo->setCurrentIndex(i);
    m_tpoLayoutCombo->setCurrentIndex(std::max(0, m_tpoLayoutCombo->findData(m_renderer->tpo()->tpoLayout())));
    m_tpoThemeCombo->setCurrentIndex(std::max(0, m_tpoThemeCombo->findData(m_renderer->tpo()->tpoTheme())));
    m_tpoStyleEditor->setStyleModel(m_renderer->tpo()->tpoLook());
    m_loading = was;
}

void HeatmapSettingsDialog::showStatus(const QString &text, bool error) {
    m_status->setText(text);
    m_status->setStyleSheet(error ? "QLabel { color: #F07A6A; }" : "QLabel { color: #8198A6; }");
}

QString HeatmapSettingsDialog::statusText() const { return m_status->text(); }

QSize HeatmapSettingsDialog::restoredSize(const QVariant &saved, const QRect &available) {
    constexpr int kMaxSide = 16384; // larger than any display: a corrupt value
    QSize size = saved.metaType().id() == QMetaType::QSize ? saved.toSize() : QSize();
    if (size.width() <= 0 || size.height() <= 0 || size.width() > kMaxSide || size.height() > kMaxSide)
        size = QSize(600, 720);
    if (available.width() > 0 && available.height() > 0) size = size.boundedTo(available.size());
    return size;
}

void HeatmapSettingsDialog::hideEvent(QHideEvent *event) {
    sizeSettings().setValue(kSizeKey, size());
    QDialog::hideEvent(event);
}

void HeatmapSettingsDialog::logSettings() const {
    if (m_model)
        sLog_App("Heatmap settings chart=" << m_model->chartId() << " "
                 << QJsonDocument(heatmap::settingsJson(m_model->settings())).toJson(QJsonDocument::Compact));
    if (m_renderer)
        sLog_App("Heatmap tone: gamma=" << m_renderer->candles()->gamma() << " contrast=" << m_renderer->candles()->contrast()
                 << " shader_floor=" << m_renderer->candles()->shaderFloor());
}

std::string HeatmapSettingsDialog::bubbleProduct() const {
    return m_model && !m_model->activeSymbol().empty() ? m_model->activeSymbol() : "BTC-USD";
}
void HeatmapSettingsDialog::refreshBubbleStyle() {
    if (m_bubbleStyleEditor) m_bubbleStyleEditor->setStyleModel(m_bubbleStyleStore->load(bubbleProduct()));
}
void HeatmapSettingsDialog::setBubbleStyleStore(std::shared_ptr<chart::TradeBubbleStyleStore> store) {
    m_bubbleStyleStore = std::move(store);
    refreshBubbleStyle();
}
