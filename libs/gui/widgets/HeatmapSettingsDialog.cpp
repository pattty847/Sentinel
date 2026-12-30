#include "HeatmapSettingsDialog.hpp"
#include "SettingsBinder.hpp"
#include "ChartSettingsPreviews.hpp"
#include "ChartSettingsNavigation.hpp"
#include "CompactDoubleSpinBox.hpp"
#include "chart/core/FlowInk.hpp"
#include "../themes/WidgetToolTips.hpp"
#include "../config/TooltipHelp.hpp"
#include <QAbstractItemView>
#include <QButtonGroup>
#include <QStackedWidget>
#include "../UnifiedGridRenderer.h"
#include "../render/HeaderSvgIcon.hpp"
#include "../render/heatmap/HeatmapSettingsModel.hpp"
#include "SentinelLogging.hpp"
#include "TpoStyleEditor.hpp"
#include "TradeBubbleStyleEditor.hpp"
#include "../themes/ThemePalette.hpp"
#include <QCheckBox>
#include <QColorDialog>
#include <QComboBox>
#include <QCompleter>
#include <QLineEdit>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QKeyEvent>
#include <QLabel>
#include <QPointer>
#include <QPushButton>
#include <QScopedValueRollback>
#include <QGuiApplication>
#include <QHideEvent>
#include <QQuickItem>
#include <QQuickWindow>
#include <QScrollArea>
#include <QScrollBar>
#include <QScreen>
#include <QSettings>
#include <QSignalBlocker>
#include <QStandardItemModel>
#include <QSlider>
#include <QSpinBox>
#include <QStyle>
#include <QStyleOptionComboBox>
#include <QTabWidget>
#include <QTabBar>
#include <QToolButton>
#include <QToolTip>
#include <QVBoxLayout>
#include <algorithm>
#include <cmath>
#include <iterator>

namespace {
constexpr uint64_t MiB = 1ull << 20, KiB = 1ull << 10;
// The dialog remembers its size (window geometry, not a chart setting).
constexpr auto kSizeKey = "chartSettingsDialog/size";
QSettings sizeSettings() { return QSettings(QSettings::defaultFormat(), QSettings::UserScope, "Sentinel", "SentinelTerminal"); }

// The dialog's own stylesheet, written with @token names (theme::themed).
using theme::themed;
QString dialogStyle() {
    return themed(QStringLiteral(
        "QDialog { background-color: @surface; } QLabel, QCheckBox { color: @text2; }"
        // Checkboxes: an empty box when off, a white tick on the selection fill when on.
        "QCheckBox { spacing: 6px; }"
        "QCheckBox::indicator { width: 14px; height: 14px; background: @raised; border: 1px solid @line; border-radius: 3px; }"
        "QCheckBox::indicator:checked { background: @sel; border-color: @accent; image: url(:/svg/checkbox_tick.svg); }"
        "QCheckBox::indicator:disabled { border-color: @textOff; }"
        // Buttons: action by default; quiet (Reset, Log settings) is text only; Close is the one primary.
        "QPushButton { background: @raised; color: @text; border: 1px solid @line; border-radius: 3px; padding: 4px 10px; }"
        "QPushButton:hover { border-color: @selLine; }"
        "QPushButton:checked { background: @sel; border-color: @selLine; }"
        "QPushButton:disabled { color: @textOff; }"
        "QPushButton[settingsRole=\"quiet\"] { background: transparent; border-color: transparent; color: @text3; padding: 2px 6px; }"
        "QPushButton[settingsRole=\"quiet\"]:hover { color: @text; border-color: @line; }"
        "QPushButton#settingsClose { background: @primary; border-color: @primary; color: #FFFFFF; padding: 6px 16px; }"
        "QPushButton#settingsClose:hover { background: #3472A0; border-color: #3472A0; }"
        // Sections: a dim title over a hairline, no box, so their rows share the page's grid.
        "QGroupBox { color: @text2; border: none; border-top: 1px solid @line; margin-top: 22px; padding: 0; }"
        "QGroupBox::title { subcontrol-origin: margin; subcontrol-position: top left; left: 0; top: 4px; padding: 0; }"
        "QToolButton#settingsHelp { color: @text3; background: transparent; border: 1px solid @line; border-radius: 10px;"
        " min-width: 18px; max-width: 18px; min-height: 18px; max-height: 18px; padding: 0; }"
        "QToolButton#settingsHelp:hover { color: @text; border-color: @selLine; }"
        "QLabel#settingsNote { color: @text3; }"
        // Fields: one look for combos and spin boxes, chevrons inside the border.
        "QComboBox, QAbstractSpinBox { background: @raised; color: @text; border: 1px solid @line; border-radius: 3px;"
        " padding: 0 22px 0 6px; }"
        "QAbstractSpinBox { padding-right: 2px; }"
        "QComboBox:focus, QAbstractSpinBox:focus { border-color: @accent; }"
        "QComboBox:disabled, QAbstractSpinBox:disabled { color: @textOff; }"
        "QComboBox::drop-down { subcontrol-origin: border; subcontrol-position: center right; width: 20px; border: none; background: transparent; }"
        "QComboBox::down-arrow { image: url(:/svg/chevron_down.svg); width: 8px; height: 8px; }"
        "QComboBox QAbstractItemView { background: @raised; color: @text; border: 1px solid @popupLine; selection-background-color: @sel; }"
        "QAbstractSpinBox::up-button { subcontrol-origin: border; subcontrol-position: top right; width: 20px; border: none; background: transparent; }"
        "QAbstractSpinBox::down-button { subcontrol-origin: border; subcontrol-position: bottom right; width: 20px; border: none; background: transparent; }"
        "QAbstractSpinBox::up-arrow { image: url(:/svg/chevron_up.svg); width: 8px; height: 8px; }"
        "QAbstractSpinBox::down-arrow { image: url(:/svg/chevron_down.svg); width: 8px; height: 8px; }"
        "QTabWidget#heatmapSettingsTabs::pane { border: none; background: @surface; }"
        "QListWidget#settingsSections { background: @surface; border: none; border-right: 1px solid @divider; outline: none; }"
        "QListWidget#settingsSections::item { color: @text2; border-left: 2px solid transparent; padding: 7px 8px; margin-right: 6px; }"
        "QListWidget#settingsSections::item:hover { color: @text; background: @hover; }"
        "QListWidget#settingsSections::item:selected { color: @text; background: @sel; border-left-color: @accent; }"
        "QListWidget#settingsSections::item:selected:focus { border: 1px solid @accent; border-left: 2px solid @accent; padding: 6px 7px 6px 8px; }"
        "QLabel#settingsHeading { color: @text; font-weight: 600; font-size: 15px; }"
        "QLabel#settingsEmpty, QLabel#settingsHint { color: @text3; }"
        "QLabel[settingsMatch=\"true\"] { color: @accent; }"
        "QLineEdit#settingsSearch { background: @raised; border: 1px solid @line; border-radius: 3px; color: @text; padding: 5px; }"
        "QComboBox#settingsPicker { min-height: 26px; }"
        "QPushButton:focus, QPushButton[settingsRole=\"quiet\"]:focus, QToolButton#settingsHelp:focus,"
        "QLineEdit#settingsSearch:focus, QCheckBox::indicator:focus { border-color: @accent; }"
        "QPushButton#settingsClose:focus { border-color: @text; }"
        "QCheckBox:disabled, QLabel:disabled { color: @textOff; }"));
}

// Fields share one height and three preferred widths. Combos may grow beyond
// the largest width to fit every choice with their styled arrow and padding;
// the searchable time zone also leaves room for its editor and IANA IDs.
constexpr int kFieldHeight = 24, kFieldChrome = 30; // 6 px inset, 22 px chevrons, 2 px border
constexpr int kFieldWidths[] = {72, 96, 128};
// A combo item's content is its text plus, when it has one, its icon and the 4 px gap Qt puts
// after it (QComboBox's own size hint): an icon-only choice (addIconChoice) is the icon alone.
int fieldTextWidth(const QWidget *field) {
    const QFontMetrics metrics(field->font());
    int widest = 0;
    const auto take = [&](const QString &text) { widest = std::max(widest, metrics.horizontalAdvance(text)); };
    if (auto *combo = qobject_cast<const QComboBox *>(field)) {
        for (int i = 0; i < combo->count(); ++i)
            widest = std::max(widest, metrics.horizontalAdvance(combo->itemText(i))
                                          + (combo->itemIcon(i).isNull() ? 0 : combo->iconSize().width() + 4));
        take(combo->placeholderText());
    } else if (auto *spin = qobject_cast<const QSpinBox *>(field)) {
        for (int v : {spin->minimum(), spin->maximum()}) take(spin->prefix() + QString::number(v) + spin->suffix());
        take(spin->specialValueText());
    } else if (auto *spin = qobject_cast<const QDoubleSpinBox *>(field)) {
        take(spin->text());
        if (spin->decimals() > 2) {
            // At most 17 significant decimal digits can be meaningful in a double.
            take(spin->prefix() + QString(18, '8') + spin->suffix());
        } else {
            for (double v : {spin->minimum(), spin->maximum()}) {
                auto value = QString::number(v, 'f', spin->decimals());
                if (spin->isGroupSeparatorShown()) {
                    const int point = value.indexOf('.');
                    for (int i = point - 3; i > 0; i -= 3) value.insert(i, spin->locale().groupSeparator());
                }
                take(spin->prefix() + value + spin->suffix());
            }
        }
    }
    return widest;
}
int formFieldWidth(QWidget *field) {
    const int textWidth = fieldTextWidth(field);
    int need = std::max(textWidth + 40, field->minimumWidth());
    auto *combo = qobject_cast<QComboBox *>(field);
    if (combo) {
        combo->ensurePolished();
        QStyleOptionComboBox option;
        option.initFrom(combo);
        option.editable = combo->isEditable();
        option.currentText = combo->currentText();
        need = combo->style()->sizeFromContents(QStyle::CT_ComboBox, &option,
                                                QSize(textWidth, kFieldHeight), combo).width();
    }
    int width = kFieldWidths[std::size(kFieldWidths) - 1];
    for (int w : kFieldWidths)
        if (need <= w) { width = w; break; }
    width = std::max(width, need);
    // The editable combo also reserves space inside its line edit; leave room
    // for those insets and the cursor as well as the outer field chrome.
    if (field->objectName() == settingkey::timeZoneId) width = std::max(width, need + kFieldChrome);
    return width;
}
void sizeField(QWidget *field) { field->setFixedSize(formFieldWidth(field), kFieldHeight); }
void sizeCheckBox(QCheckBox *box) {
    // QMacStyle subtracts native control margins from the size hint, but
    // our stylesheet paints the whole 14 px indicator plus its two borders.
    const auto fm = box->fontMetrics();
    const int caption = fm.horizontalAdvance(box->text());
    box->setMinimumSize(16 + 6 + caption + 2, std::max(20, fm.height() + 2));
}
void applyFieldStyle(QWidget *page) {
    for (auto *field : page->findChildren<QWidget *>()) {
        // The Cocoa style's native checkbox margins can extend into the
        // adjacent field. Use the QSS widget bounds in compound form rows.
        if (auto *box = qobject_cast<QCheckBox *>(field); box && !box->text().isEmpty()) {
            box->setAttribute(Qt::WA_LayoutUsesWidgetRect);
            sizeCheckBox(box);
        }
        if (!qobject_cast<QComboBox *>(field) && !qobject_cast<QAbstractSpinBox *>(field)) continue;
        bool inTable = false;
        for (auto *p = field->parentWidget(); p && p != page; p = p->parentWidget())
            inTable = inTable || qobject_cast<QAbstractItemView *>(p);
        if (!inTable) sizeField(field);
    }
}

// One form grid on every tab: a right-aligned label column, then the fields.
constexpr int kLabelColumn = 136, kGridGap = 8, kPageMargin = 10;
void applyFormGrid(QWidget *page) {
    if (auto *layout = page->layout()) layout->setContentsMargins(kPageMargin, kPageMargin, kPageMargin, kPageMargin);
    for (auto *group : page->findChildren<QGroupBox *>())
        if (auto *layout = group->layout()) layout->setContentsMargins(0, kGridGap, 0, 0);
    for (auto *form : page->findChildren<QFormLayout *>()) {
        form->setLabelAlignment(Qt::AlignRight | Qt::AlignVCenter);
        form->setFormAlignment(Qt::AlignLeft | Qt::AlignTop);
        form->setFieldGrowthPolicy(QFormLayout::FieldsStayAtSizeHint);
        form->setRowWrapPolicy(QFormLayout::WrapLongRows);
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
    slider->setMinimumWidth(148);
    slider->setStyleSheet(
        themed("QSlider::groove:horizontal { background: @hover; height: 6px; border-radius: 3px; }"
               "QSlider::handle:horizontal { background: @primary; width: 16px; height: 16px; margin: -5px 0; border-radius: 8px; }"
               "QSlider::handle:horizontal:hover { background: #3472A0; }"));
    auto *label = new QLabel(parent);
    label->setMinimumWidth(50);
    label->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    label->setStyleSheet("QLabel { color: #E6EDF3; font-weight: 600; }");
    return {slider, label};
}
// Without a name: for a control SettingsBinder names after its key.
QDoubleSpinBox *doubleSpin(QWidget *parent, double lo, double hi, double step, int decimals) {
    QDoubleSpinBox *spin = decimals > 2 ? new CompactDoubleSpinBox(parent) : new QDoubleSpinBox(parent);
    spin->setDecimals(decimals);
    spin->setRange(lo, hi);
    spin->setSingleStep(step);
    spin->setKeyboardTracking(false); // apply on Enter, focus-out or a step, not per keystroke
    return spin;
}
QDoubleSpinBox *doubleSpin(QWidget *parent, const char *name, double lo, double hi, double step, int decimals) {
    auto *spin = doubleSpin(parent, lo, hi, step, decimals);
    spin->setObjectName(name);
    return spin;
}
QSpinBox *intSpin(QWidget *parent, int lo, int hi, int step, const QString &suffix) {
    auto *spin = new QSpinBox(parent);
    spin->setRange(lo, hi);
    spin->setSingleStep(step);
    spin->setSuffix(suffix);
    spin->setKeyboardTracking(false);
    return spin;
}
QSpinBox *intSpin(QWidget *parent, const char *name, int lo, int hi, int step, const QString &suffix) {
    auto *spin = intSpin(parent, lo, hi, step, suffix);
    spin->setObjectName(name);
    return spin;
}
// A group's longer explanation sits behind a "?" (hover or click) instead of a
// permanent paragraph.
void addHelp(QFormLayout *form, const QString &text, QWidget *parent, const QString &summary) {
    auto *button = new QToolButton(parent);
    button->setObjectName("settingsHelp");
    button->setText("?");
    button->setAccessibleName("Help");
    button->setAccessibleDescription(text);
    // WidgetToolTips escapes plain input on hover. Apply that same formatter once on click.
    button->setToolTip(text);
    QObject::connect(button, &QToolButton::clicked, button, [button] {
        QToolTip::showText(button->mapToGlobal(QPoint(0, button->height())),
                           WidgetToolTips::wrappedText(button->toolTip()), button);
    });
    auto *label = new QLabel(summary, parent);
    label->setObjectName("settingsHint");
    label->setWordWrap(true);
    label->setToolTip(text);
    auto *row = new QHBoxLayout;
    row->addWidget(button);
    row->addWidget(label, 1);
    form->addRow(row);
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
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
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
// Compare the actual contrast against both inks, including on saturated
// red and green swatches. Keep the hex regular weight so it reads at 1x.
QString swatchStyle(const QString &color) {
    const QColor c(color.left(7));
    const chart::FlowRgb fill{uint8_t(c.red()), uint8_t(c.green()), uint8_t(c.blue())};
    const bool light = chart::flowInkIsLight(fill, 1, {}, {255, 255, 255}, {});
    return QStringLiteral("QPushButton { background: %1; color: %2; font-weight: normal; }")
        .arg(color.left(7), light ? "#FFFFFF" : "#000000");
}
} // namespace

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
    for (int i = 0; i < m_tabs->count(); ++i)
        applyFieldStyle(static_cast<QScrollArea *>(m_tabs->widget(i))->widget());
    for (auto *box : m_tabs->findChildren<QCheckBox *>())
        if (!box->text().isEmpty()) box->installEventFilter(this);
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
    if (m_renderer) {
        disconnect(m_renderer->candles(), nullptr, this, nullptr);
        disconnect(m_renderer->tpo(), nullptr, this, nullptr);
    }
    m_renderer = renderer;
    if (renderer) {
        // Renderer-backed controls follow changes made elsewhere (header, chart
        // menu, Agent API) without echoing them back.
        for (auto signal : {&chart::ChartLookSettings::heatmapGammaChanged, &chart::ChartLookSettings::heatmapContrastChanged,
                            &chart::ChartLookSettings::heatmapShaderFloorChanged})
            connect(renderer->candles(), signal, this, &HeatmapSettingsDialog::refreshTone);
        connect(renderer->candles(), &chart::ChartLookSettings::candleStyleChanged, this, [this] {
            if (!m_renderer) return;
            // Keep the preview and the accessible name in sync on a renderer change.
            const QScopedValueRollback loading(m_loading, true);
            m_candleStyle->setCurrentIndex(std::clamp(m_renderer->candles()->candleStyle(), 0, 2));
        });
        connect(renderer->tpo(), &chart::ChartTpoQml::tpoStyleChanged, this, [this] {
            if (!m_renderer) return;
            const QSignalBlocker block(m_tpoThemeCombo);
            m_tpoThemeCombo->setCurrentIndex(std::max(0, m_tpoThemeCombo->findData(m_renderer->tpo()->tpoTheme())));
            m_tpoStyleEditor->setStyleModel(m_renderer->tpo()->tpoLook());
        });
    }
    refreshFromRenderer();
}

QStringList HeatmapSettingsDialog::tabKeys(const QString &tab) { return SettingsBinder::tabKeys(tab); }

bool HeatmapSettingsDialog::eventFilter(QObject *watched, QEvent *event) {
    if (event->type() == QEvent::FontChange)
        if (auto *box = qobject_cast<QCheckBox *>(watched)) sizeCheckBox(box);
    return QDialog::eventFilter(watched, event);
}

bool HeatmapSettingsDialog::selectSection(const QString &name) { return m_navigation->selectSection(name); }

void HeatmapSettingsDialog::buildUi() {
    m_binder = new SettingsBinder(
        [this](const QJsonObject &patch) { apply(patch); },
        [](QFormLayout *form, QWidget *field, const QString &help) { describe(form, field, help); }, this);
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(10, 10, 10, 8);
    layout->setSpacing(6);
    m_tabs = new QTabWidget(this);
    m_tabs->setObjectName("heatmapSettingsTabs");
    const auto add = [this](const QString &name, QWidget *page, const char *scrollName) {
        applyFormGrid(page);
        m_tabs->addTab(scrollTab(page, scrollName), name);
    };
    add("Chart", buildChartTab(), "chartSettingsScroll");
    add("Candles", buildCandlesTab(), "candlesSettingsScroll");
    add("Volume", buildVolumeTab(), "volumeSettingsScroll");
    add("Heatmap", buildHeatmapTab(), "heatmapSettingsScroll");
    add("Footprint", buildFootprintTab(), "footprintSettingsScroll");
    add("Order Flow", buildOrderFlowTab(), "orderFlowSettingsScroll");
    add("Trades", buildTradesTab(), "tradesSettingsScroll");
    add("TPO", buildTpoTab(), "tpoSettingsScroll");
    add("Tick", buildTickTab(), "tickSettingsScroll");
    add("Advanced", buildAdvancedTab(), "advancedSettingsScroll");
    auto *actions = new QWidget(this);
    m_navigation = new ChartSettingsNavigation(m_tabs, actions, this);
    layout->addWidget(m_navigation, 1);
    m_status = new QLabel(this);
    m_status->setObjectName("settingsStatus");
    m_status->setAccessibleName("Settings status");
    m_status->setTextFormat(Qt::PlainText);
    m_status->setWordWrap(true);
    m_status->setMinimumHeight(fontMetrics().height());
    layout->addWidget(m_status);

    // Keep reset scopes independent when two formerly separate controls share
    // a page (symbol tick vs. live refresh, memory budgets vs. telemetry).
    auto *footer = new QHBoxLayout;
    auto *resets = new QHBoxLayout(actions);
    resets->setContentsMargins(0, 0, 0, 0);
    for (int i = 0; i < m_tabs->count(); ++i) {
        const auto name = m_tabs->tabText(i);
        QStringList scopes{name};
        if (name == "Tick") scopes << "Live";
        if (name == "Advanced") scopes = {"Budgets", "Debug"};
        for (const auto &scope : scopes) {
            auto *button = resetButton(scope, actions);
            button->setVisible(i == m_tabs->currentIndex());
            resets->addWidget(button);
            connect(m_tabs, &QTabWidget::currentChanged, button, [button, i](int index) {
                button->setVisible(i == index);
            });
        }
    }
    footer->addWidget(actions);
    footer->addStretch();
    auto *buttons = new QDialogButtonBox(this);
    auto *closeButton = buttons->addButton(QDialogButtonBox::Close);
    closeButton->setObjectName("settingsClose");
    closeButton->setAutoDefault(false);
    closeButton->setToolTip("Close settings. Changes are already applied. Session controls last until the app closes.");
    footer->addWidget(buttons);
    layout->addLayout(footer);
    connect(closeButton, &QPushButton::clicked, this, &QDialog::close);
}

QPushButton *HeatmapSettingsDialog::resetButton(const QString &tab, QWidget *parent) {
    const QString name = tab == "Live" ? "refresh" : tab == "Debug" ? "telemetry" : tab;
    auto *button = new QPushButton("Reset " + name, parent);
    button->setObjectName("reset" + QString(tab).remove(' '));
    button->setProperty("settingsRole", "quiet");
    QString help = "Restore the configured defaults for " + name + ".";
    if (tab == "Tick") help = "Forget this symbol and timeframe's tick choice and return to its reference default.";
    if (tab == "Trades") help += " This also resets shared trade bubble colours, sizes and the active product's minimum.";
    if (tab == "TPO") help += " The theme and style apply to every chart.";
    if (tab == "Budgets") help += " This resets GPU limits for this chart and RAM limits for every chart.";
    if (tab == "Heatmap") help += " This includes both custom gradients and session tone controls. Your symbol's range stays.";
    if (tab == "Footprint") help += " Manual row prices stay in place.";
    button->setToolTip(help);
    connect(button, &QPushButton::clicked, this, [this, tab] {
        if (!m_model) return;
        const auto error = tab == "Tick" ? m_model->resetManualTick() : m_model->resetKeys(tabKeys(tab));
        QString budgetError;
        if (tab == "Budgets") budgetError = m_model->setBudgets(m_model->defaultBudgets());
        // Renderer-backed controls return to their configured values too.
        if (tab == "Heatmap" && m_renderer) {
            const auto &d = m_model->configDefaults();
            m_renderer->candles()->setHeatmapGamma(d.gamma);
            m_renderer->candles()->setHeatmapContrast(d.contrast);
            m_renderer->candles()->setHeatmapShaderFloor(d.shaderFloor);
        }
        if (tab == "Candles" && m_renderer)
            m_renderer->candles()->setCandleStyle(std::max(0, m_candleStyle->findData(QString::fromStdString(m_model->settings().candleStyle))));
        if (tab == "Trades") m_bubbleStyleStore->clear(bubbleProduct());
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
    auto *showPriceLine = new QCheckBox("Live price line", page);
    form->addRow("Price line", showPriceLine);
    m_binder->check(settingkey::showPriceLine, showPriceLine, form, "Draw a dotted line across the chart at the last traded price.");
    auto *crosshair = new QCheckBox("Crosshair", page);
    form->addRow("Pointer", crosshair);
    m_binder->check(settingkey::crosshair, crosshair, form, "Follow the pointer with thin dashed guides and show its price and time on the axes. "
                    "Over a candle, the vertical guide stands on its wick and shows when it started. "
                    "Off: the regular arrow. Also the header's pointer toggle.");
    auto *paperPositionStyle = new QComboBox(page);
    paperPositionStyle->addItem("Compact tag", "tag");
    paperPositionStyle->addItem("PnL band", "band");
    form->addRow("Paper position", paperPositionStyle);
    m_binder->choice(settingkey::paperPositionStyle, paperPositionStyle, form, "Show a compact position and live PnL tag at the entry line, or shade the full interval between entry and mark.",
                     SettingsBinder::Unlisted::First);
    auto *skipWeekends = new QCheckBox("Skip weekends", page);
    form->addRow("Daily stocks", skipWeekends);
    m_binder->check(settingkey::skipStockWeekends, skipWeekends, form, "Put Monday next to Friday on 1D stock charts, with New York dates. Holidays keep their gap. "
                    "Off: weekends take up space. A chart with a candle dated on a weekend always shows them.");
    addStockSessionControls(form, page);
    addTextRuleControls(form, page);
    return page;
}

QWidget *HeatmapSettingsDialog::buildCandlesTab() {
    auto *page = new QWidget(this);
    auto *form = new QFormLayout(page);
    auto *candles = new QGroupBox("Body and wick", page);
    auto *candleForm = new QFormLayout(candles);
    m_candleStyle = new QComboBox(candles);
    m_candleStyle->setObjectName(settingkey::candleStyle);
    constexpr const char *keys[]{"candle", "hollow", "line"};
    for (const auto &style : chartheader::kCandleStyles) {
        const int index = m_candleStyle->count();
        m_candleStyle->addItem(headerMenuIcon(style.icon), style.name, keys[index]);
        m_candleStyle->setItemData(index, style.name, Qt::ToolTipRole);
        m_candleStyle->setItemData(index, style.name, Qt::AccessibleTextRole);
    }
    candleForm->addRow("Style", m_candleStyle);
    candleForm->addRow(chartsettings::candlePreview(m_model, m_candleStyle, candles));
    m_candleUpColor = new QPushButton(candles);
    m_candleUpColor->setObjectName(settingkey::candleUpColor);
    m_candleDownColor = new QPushButton(candles);
    m_candleDownColor->setObjectName(settingkey::candleDownColor);
    m_candleWickColor = new QPushButton(candles);
    m_candleWickColor->setObjectName(settingkey::candleWickColor);
    m_candleWickAuto = new QPushButton("Use body colour", candles);
    m_candleWickAuto->setObjectName("candleWickAuto");
    auto *wickRow = new QHBoxLayout;
    wickRow->addWidget(m_candleWickColor);
    wickRow->addWidget(m_candleWickAuto);
    candleForm->addRow("Up colour", m_candleUpColor);
    candleForm->addRow("Down colour", m_candleDownColor);
    candleForm->addRow("Wick colour", wickRow);
    auto *geometry = new QGroupBox("Opacity and width", page);
    auto *candleBodyOpacity = intSpin(geometry, 0, 100, 5, "%");
    auto *candleBodyFraction = intSpin(geometry, 30, 100, 5, "%");
    auto *candleMaxBodyPx = intSpin(geometry, 5, 120, 1, " px");
    auto *candleWickWidth = intSpin(geometry, 1, 3, 1, " px");
    auto *sizes = new QFormLayout(geometry);
    sizes->addRow("Body opacity", candleBodyOpacity);
    sizes->addRow("Body width", candleBodyFraction);
    sizes->addRow("Max body width", candleMaxBodyPx);
    sizes->addRow("Wick width", candleWickWidth);
    form->addRow(candles);
    form->addRow(geometry);
    const QString styleHelp = "Choose filled candles, hollow up candles, or a line through closes. Use the line for a simpler price view. Saved per chart; also in the header's Candles menu.";
    describe(candleForm, m_candleStyle, styleHelp);
    const auto nameStyle = [this, styleHelp] {
        m_candleStyle->setAccessibleName(m_candleStyle->currentText());
        TooltipHelp::instance().setToolTip(m_candleStyle, m_candleStyle->currentText(), styleHelp);
    };
    connect(m_candleStyle, &QComboBox::currentIndexChanged, this, nameStyle);
    nameStyle();
    describe(candleForm, m_candleUpColor, "Choose the colour for candles that close at or above their open. Change it to make up bars easier to spot.");
    describe(candleForm, m_candleDownColor, "Choose the colour for candles that close below their open. Change it to make down bars easier to spot.");
    describe(candleForm, wickRow, "Use a fixed wick colour to separate highs and lows from candle bodies, or Use body colour to match each bar.");
    m_binder->percent(settingkey::candleBodyOpacity, candleBodyOpacity, sizes, "Candle body opacity: 0% = transparent, 100% = solid; also applies to the close-price line. Lower it to see the heatmap underneath.");
    m_binder->percent(settingkey::candleBodyFraction, candleBodyFraction, sizes, "Body width as a percentage of its time column (30-100%). Narrow columns keep their existing pixel widths.");
    m_binder->number(settingkey::candleMaxBodyPx, candleMaxBodyPx, sizes, "Maximum candle body width in logical pixels (5-120), independent of display scale.");
    m_binder->number(settingkey::candleWickWidth, candleWickWidth, sizes, "Wick thickness in device pixels (1-3). Raise it when highs and lows are hard to see.");
    connect(m_candleStyle, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int index) {
        if (m_loading || index < 0) return;
        // The chart normally saves renderer changes. A detached dialog still owns
        // a model, so it can persist the choice when no chart is connected.
        if (m_renderer) m_renderer->candles()->setCandleStyle(index);
        const auto value = m_candleStyle->itemData(index).toString();
        if (m_model && value.toStdString() != m_model->settings().candleStyle)
            apply({{settingkey::candleStyle, value}});
    });
    auto pick = [this](QPushButton *button, const char *key) {
        connect(button, &QPushButton::clicked, this, [this, key] {
            const auto current = m_model ? heatmap::settingsJson(m_model->settings())[key].toString() : QString{};
            const QColor picked = QColorDialog::getColor(QColor(current == "auto" ? "#E6EDF3" : current), this,
                "Candle colour", QColorDialog::DontUseNativeDialog);
            if (picked.isValid()) apply({{key, picked.name(QColor::HexRgb).toUpper()}});
        });
    };
    pick(m_candleUpColor, settingkey::candleUpColor);
    pick(m_candleDownColor, settingkey::candleDownColor);
    pick(m_candleWickColor, settingkey::candleWickColor);
    connect(m_candleWickAuto, &QPushButton::clicked, this, [this] { apply({{settingkey::candleWickColor, "auto"}}); });
    return page;
}

void HeatmapSettingsDialog::focusVolume(QQuickItem *anchor) {
    m_volumeAnchor = anchor;
    selectSection("Volume");
    m_showVolumeBars->setFocus(Qt::OtherFocusReason);
}

QWidget *HeatmapSettingsDialog::buildVolumeTab() {
    auto *page = new QWidget(this);
    auto *form = new QFormLayout(page);
    auto *volume = new QGroupBox("Placement and height", page);
    auto *rows = new QFormLayout(volume);
    form->addRow(volume);
    m_showVolumeBars = new QCheckBox("Show volume bars", volume);
    auto *placement = new QComboBox(volume);
    placement->addItem("Overlay", "overlay");
    placement->addItem("Separate pane", "pane");
    m_volumePanePx = intSpin(volume, 24, 400, 1, " px");
    m_volumeBandPercent = intSpin(volume, 10, 40, 1, "%");
    m_volumeOpacity = intSpin(volume, 10, 100, 5, "%");
    rows->addRow(QString(), m_showVolumeBars);
    rows->addRow("Placement", placement);
    rows->addRow("Band height", m_volumeBandPercent);
    rows->addRow("Pane height", m_volumePanePx);
    rows->addRow("Opacity", m_volumeOpacity);
    m_binder->check(settingkey::showVolumeBars, m_showVolumeBars, rows, "Show volume bars even when candles are hidden. Hiding Volume keeps its placement and size.");
    m_binder->choice(settingkey::volumePlacement, placement, rows, "Overlay bars on price or use a separate pane below price and the flow footer.");
    m_binder->number(settingkey::volumeBandPercent, m_volumeBandPercent, rows, "Overlay height as a share of the price pane (10-40%). The largest visible volume fills the band.");
    m_binder->number(settingkey::volumePanePx, m_volumePanePx, rows, "Preferred height of the separate pane (24-400 px). Drag its top edge to resize it.");
    m_binder->percent(settingkey::volumeOpacity, m_volumeOpacity, rows, "Volume bar opacity (10-100%). Lower values keep price easier to read.");

    volume = new QGroupBox("Colours and width", page);
    rows = new QFormLayout(volume);
    form->addRow(volume);
    const auto colourRow = [this, volume, rows](const QString &side, const char *colourKey, QPushButton *&swatch,
                                                QPushButton *&inherit) {
        const QString name = "volume" + side;
        const QString key = colourKey;
        swatch = new QPushButton(volume);
        swatch->setObjectName(key);
        swatch->setAccessibleName(side + " volume colour");
        inherit = new QPushButton("Use candle", volume);
        inherit->setObjectName(name + "Auto");
        inherit->setAccessibleName("Use " + side.toLower() + " candle colour");
        auto *line = new QHBoxLayout;
        line->addWidget(swatch);
        line->addWidget(inherit);
        rows->addRow(side + " colour", line);
        describe(rows, line, "Choose a volume bar colour or follow the corresponding candle colour.");
        connect(swatch, &QPushButton::clicked, this, [this, key, swatch] {
            const auto picked = QColorDialog::getColor(QColor(swatch->text()), this, "Volume colour",
                                                       QColorDialog::DontUseNativeDialog);
            if (picked.isValid()) apply({{key, picked.name().toUpper()}});
        });
        connect(inherit, &QPushButton::clicked, this, [this, key] { apply({{key, "auto"}}); });
    };
    colourRow("Up", settingkey::volumeUpColor, m_volumeUpColor, m_volumeUpAuto);
    colourRow("Down", settingkey::volumeDownColor, m_volumeDownColor, m_volumeDownAuto);
    m_volumeConnected = new QCheckBox("Join adjacent bars", volume);
    m_volumeConnected->setObjectName(settingkey::volumeConnected);
    m_volumeCustomWidth = new QCheckBox("Use independent widths", volume);
    m_volumeCustomWidth->setObjectName(settingkey::volumeCustomWidth);
    m_volumeBodyFraction = intSpin(volume, settingkey::volumeBodyFraction, 30, 100, 5, "%");
    m_volumeMaxBodyPx = intSpin(volume, settingkey::volumeMaxBodyPx, 5, 120, 1, " px");
    // The styled spin buttons take another 20 px beyond the field padding.
    // Leave room for the full suffix and cursor at 100%, 400 px and 120 px.
    for (auto *spin : {m_volumeBandPercent, m_volumeOpacity, m_volumeBodyFraction}) spin->setMinimumWidth(96);
    for (auto *spin : {m_volumePanePx, m_volumeMaxBodyPx}) spin->setMinimumWidth(128);
    rows->addRow(QString(), m_volumeConnected);
    rows->addRow(QString(), m_volumeCustomWidth);
    rows->addRow("Bar width", m_volumeBodyFraction);
    rows->addRow("Max bar width", m_volumeMaxBodyPx);
    describe(rows, m_volumeConnected, "Fill each time interval. Missing bars stay empty. Clear to match candle widths.");
    describe(rows, m_volumeCustomWidth, "Override the spacing with your own bar width and limit. Clear to restore the previous spacing.");
    connect(m_volumeConnected, &QCheckBox::toggled, this, [this](bool on) {
        apply({{settingkey::volumeConnected, on}});
    });
    describe(rows, m_volumeBodyFraction, "Width as a percentage of each time column.");
    describe(rows, m_volumeMaxBodyPx, "Limit volume bar width in logical pixels.");
    connect(m_volumeCustomWidth, &QCheckBox::toggled, this, [this](bool on) {
        if (!m_model) return;
        QJsonObject patch{{settingkey::volumeCustomWidth, on}};
        // A reset can originate outside this dialog. Treat the configured
        // default pair as unset and preserve any independently edited pair.
        const auto &s = m_model->settings();
        const auto &d = m_model->defaultSettings();
        if (on && !d.volumeCustomWidth && s.volumeBodyFraction == d.volumeBodyFraction &&
            s.volumeMaxBodyPx == d.volumeMaxBodyPx) {
            patch.insert(settingkey::volumeBodyFraction, s.candleBodyFraction);
            patch.insert(settingkey::volumeMaxBodyPx, s.candleMaxBodyPx);
        }
        apply(patch);
    });
    connect(m_volumeBodyFraction, &QSpinBox::valueChanged, this, [this](int v) { apply({{settingkey::volumeBodyFraction, v / 100.0}}); });
    connect(m_volumeMaxBodyPx, &QSpinBox::valueChanged, this, [this](int v) { apply({{settingkey::volumeMaxBodyPx, v}}); });
    auto *reset = new QPushButton("Reset volume appearance", volume);
    reset->setObjectName("volumeResetAppearance");
    reset->setProperty("settingsRole", "quiet");
    rows->addRow(QString(), reset);
    describe(rows, reset, "Restore colours, widths, band height and opacity. Keep visibility, placement and pane height.");
    connect(reset, &QPushButton::clicked, this, [this] {
        if (!m_model) return;
        const auto error = m_model->resetKeys(SettingsBinder::volumeAppearanceKeys());
        showStatus(error.isEmpty() ? "Volume appearance reset" : error, !error.isEmpty());
    });
    return page;
}

void HeatmapSettingsDialog::addStockSessionControls(QFormLayout *form, QWidget *page) {
    auto *group = new QGroupBox("Stock sessions", page);
    group->setObjectName("stockSessionsGroup");
    auto *rows = new QFormLayout(group);
    form->addRow(group);
    addHelp(rows, "Premarket and after-hours are the hours Yahoo lists for each day, even where nothing traded. "
                  "Overnight runs from one day’s after-hours close to the next day’s premarket open. "
                  "Weekends, holidays and days with missing hours stay unshaded.",
            group, "Shown on 15m and 4h stock charts");
    auto *shade = new QCheckBox("Shade extended hours", group);
    rows->addRow(QString(), shade);
    m_binder->check(settingkey::showStockSessions, shade, rows,
                    "Put a faint colour behind stock candles and volume outside regular hours. Regular hours keep the plain background.");
    const auto band = [this, group, rows](SessionBand &out, const QString &name, const char *colourKey,
                                          const char *opacityKey, const QString &help) {
        out.colour = new QPushButton(group);
        out.colour->setObjectName(colourKey);
        out.colour->setAccessibleName(name + " colour");
        out.opacity = intSpin(group, 0, 100, 1, "%");
        out.opacity->setMinimumWidth(96); // the full 100% beside the styled spin buttons
        out.opacity->setAccessibleName(name + " opacity");
        auto *line = new QHBoxLayout;
        line->addWidget(out.colour);
        line->addWidget(out.opacity);
        rows->addRow(name, line);
        m_binder->percent(opacityKey, out.opacity);
        describe(rows, line, help + " Set its colour and opacity. 0% hides it.");
        connect(out.colour, &QPushButton::clicked, this, [this, colourKey, swatch = out.colour] {
            const auto picked = QColorDialog::getColor(QColor(swatch->text()), this, "Stock session colour",
                                                       QColorDialog::DontUseNativeDialog);
            if (picked.isValid()) apply({{colourKey, picked.name().toUpper()}});
        });
    };
    band(m_sessionBands[0], "Premarket", settingkey::stockPremarketColor, settingkey::stockPremarketOpacity,
         "Announced trading before the regular open.");
    band(m_sessionBands[1], "After hours", settingkey::stockAfterHoursColor, settingkey::stockAfterHoursOpacity,
         "Announced trading after the regular close.");
    band(m_sessionBands[2], "Overnight", settingkey::stockOvernightColor, settingkey::stockOvernightOpacity,
         "The closed hours between two trading days in a row.");
}

// The chart text rule (chart/core/ChartTextRule.hpp) shared by heatmap labels,
// footprint numbers and TPO letters.
void HeatmapSettingsDialog::addTextRuleControls(QFormLayout *form, QWidget *page) {
    auto *group = new QGroupBox("Chart text", page);
    group->setObjectName("textRuleGroup");
    auto *rows = new QFormLayout(group);
    m_textMinPx = intSpin(group, settingkey::textMinPx, 10, 24, 1, " px");
    m_textMaxPx = intSpin(group, settingkey::textMaxPx, 10, 32, 1, " px");
    auto *textPadPx = intSpin(group, 0, 8, 1, " px");
    auto *coverage = new QLabel("Heatmap labels, footprint numbers and TPO letters", group);
    coverage->setObjectName("settingsHint");
    coverage->setWordWrap(true);
    rows->addRow(coverage);
    rows->addRow("Minimum size", m_textMinPx);
    rows->addRow("Maximum size", m_textMaxPx);
    rows->addRow("Text padding", textPadPx);
    m_binder->number(settingkey::textPadPx, textPadPx, rows, "Space kept free around cell text on each side.");
    describe(rows, m_textMinPx, "Smallest text in chart cells (heatmap, footprint, TPO letters). A layer whose text does not all fit at this size shows none.");
    describe(rows, m_textMaxPx, "Largest text in chart cells; text grows with its cells up to this size.");
    form->addRow(group);
    connect(m_textMinPx, &QSpinBox::valueChanged, this, [this](int v) {
        apply({{settingkey::textMinPx, v}, {settingkey::textMaxPx, std::max(v, m_textMaxPx->value())}});
    });
    connect(m_textMaxPx, &QSpinBox::valueChanged, this, [this](int v) {
        apply({{settingkey::textMinPx, std::min(v, m_textMinPx->value())}, {settingkey::textMaxPx, v}});
    });
}

QWidget *HeatmapSettingsDialog::buildHeatmapTab() {
    auto *page = new QWidget(this);
    auto *form = new QFormLayout(page);
    const auto group = [page, form](const QString &title) {
        auto *box = new QGroupBox(title, page);
        form->addRow(box);
        return new QFormLayout(box);
    };
    auto *range = group("Liquidity · base asset");
    m_sensitivityMin = doubleSpin(page, "sensitivityMin", 1e-9, 1e12, 0.01, 9);
    m_sensitivityMax = doubleSpin(page, "sensitivityMax", 1e-9, 1e15, 1, 9);
    m_sensitivityMin->setToolTip("Base-asset size for this symbol at its reference tick (about one basis point of "
                                 "price). Cells below this size have no colour or label.");
    m_sensitivityMax->setToolTip("Base-asset size for this symbol at its reference tick (about one basis point of "
                                 "price) where colour saturates.");
    m_rangeSource = new QLabel(page);
    m_rangeSource->setObjectName("rangeSource");
    range->addRow("Range", m_rangeSource);
    range->addRow("Low", m_sensitivityMin);
    range->addRow("High", m_sensitivityMax);
    auto *resetSensitivity = new QPushButton("Reset range to auto", page);
    resetSensitivity->setObjectName("sensitivityResetAuto");
    resetSensitivity->setToolTip("Fit this symbol's visible liquidity again when it is available.");
    range->addRow(QString(), resetSensitivity);
    connect(resetSensitivity, &QPushButton::clicked, this, [this] {
        if (!m_model) return;
        if (const auto error = m_model->resetSensitivityToAuto(); !error.isEmpty()) showStatus(error, true);
        else showStatus("Range returned to automatic fitting", false);
    });
    describe(range, m_sensitivityMin, m_sensitivityMin->toolTip());
    describe(range, m_sensitivityMax, m_sensitivityMax->toolTip());
    auto *colours = group("Colour scale");
    auto *preset = new QHBoxLayout;
    m_palette = new QComboBox(page);
    m_palette->setObjectName(settingkey::palettePreset);
    m_palette->addItems(heatmap::paletteNames());
    preset->addWidget(m_palette);
    m_editCustom = new QPushButton("Edit Custom", page);
    m_editCustom->setObjectName("editCustomGradient");
    preset->addWidget(m_editCustom);
    colours->addRow("Palette", preset);
    describe(colours, preset, "Compare both sides of the active palette. Choose Custom to edit your saved stops.");
    TooltipHelp::instance().setToolTip(m_editCustom, {}, "Switch to your saved Custom gradients. Presets stay unchanged.");
    connect(m_editCustom, &QPushButton::clicked, this, [this] { m_palette->setCurrentText("Custom"); });
    m_palettePreview = new chartsettings::PalettePreview(m_model, page);
    colours->addRow(m_palettePreview);
    m_custom = new QWidget(page);
    auto *customLayout = new QVBoxLayout(m_custom);
    customLayout->setContentsMargins(0, 0, 0, 0);
    customLayout->setSpacing(6);
    auto *selectors = new QHBoxLayout;
    auto *sides = new QButtonGroup(m_custom);
    auto *stack = new QStackedWidget(m_custom);
    m_bidGradient = new HeatmapGradientEditor(settingkey::bidGradient, stack);
    m_askGradient = new HeatmapGradientEditor(settingkey::askGradient, stack);
    for (auto *editor : {m_bidGradient, m_askGradient}) {
        const QString name = editor == m_bidGradient ? "Bid" : "Ask";
        auto *button = new QPushButton(name + " stops", m_custom);
        button->setObjectName("edit" + name + "Gradient");
        button->setCheckable(true);
        button->setChecked(editor == m_bidGradient);
        button->setToolTip("Edit the " + name.toLower() + " side of the Custom palette.");
        sides->addButton(button, stack->addWidget(editor));
        selectors->addWidget(button);
        connect(editor, &HeatmapGradientEditor::edited, this, [this, editor] {
            apply({{editor->objectName(), gradientJson(editor->stops())}, {settingkey::palettePreset, "Custom"}});
        });
        connect(editor, &HeatmapGradientEditor::restoreRequested, this, [this, editor, name] {
            if (!m_model) return;
            if (const auto error = m_model->resetKeys({editor->objectName()}); !error.isEmpty())
                showStatus(error, true);
            else showStatus(name + " gradient restored", false);
        });
    }
    connect(sides, &QButtonGroup::idClicked, stack, &QStackedWidget::setCurrentIndex);
    selectors->addStretch();
    customLayout->addLayout(selectors);
    customLayout->addWidget(stack);
    colours->addRow(m_custom);
    auto *layers = group("Display");
    auto *opacity = doubleSpin(page, 0, 1, 0.05, 2);
    layers->addRow("Opacity", opacity);
    m_binder->number(settingkey::opacity, opacity, layers, "GPU heatmap opacity: 0 = transparent, 1 = solid. Lower it to see other chart layers through the heatmap.");
    auto *smoothZoomOut = new QCheckBox("Blend small cells", page);
    layers->addRow("Zoom out", smoothZoomOut);
    m_binder->check(settingkey::smoothZoomOut, smoothZoomOut, layers, "Average covered heatmap cells when a cell is smaller than a screen pixel.");
    auto *fadeRow = new QHBoxLayout;
    fadeRow->setSpacing(10);
    m_crossfadeOn = new QCheckBox("Crossfade", page);
    m_crossfadeOn->setObjectName("crossfadeOn");
    m_crossfadeMs = intSpin(page, settingkey::crossfadeMs, 1, 2000, 25, " ms");
    // The value "on" restores while crossfade is off (0): the configured default.
    m_crossfadeMs->setValue(m_model && m_model->defaultSettings().crossfadeMs > 0 ? m_model->defaultSettings().crossfadeMs : 150);
    fadeRow->addWidget(m_crossfadeOn);
    fadeRow->addWidget(m_crossfadeMs);
    layers->addRow("Transition", fadeRow);
    auto *extend = new QCheckBox("Extend to price axis", page);
    layers->addRow("Live edge", extend);
    m_binder->check(settingkey::extendHeatmap, extend, layers, "Extend the latest order book column to the price axis while the heatmap is visible.");
    describe(layers, fadeRow, "Blend old and new GPU heatmap rows over 1-2000 milliseconds when the tick changes. Turn off for an immediate switch, or lower the duration for a quicker blend.");
    auto *showLabels = new QCheckBox("Show cell sizes", page);
    layers->addRow("Labels", showLabels);
    m_binder->check(settingkey::showLabels, showLabels, layers, "Show liquidity sizes on GPU heatmap cells above the range low when text fits. Turn off to reduce clutter.");
    auto *currencyRow = new QHBoxLayout;
    currencyRow->setSpacing(10);
    m_labelCurrency = new QComboBox(page);
    m_labelCurrency->setObjectName(settingkey::labelCurrency);
    m_labelCurrency->addItem("USD (1.24M)", "usd");
    m_labelCurrency->addItem("Asset (12.5)", "asset");
    currencyRow->addWidget(m_labelCurrency);
    auto *labelCurrencySymbol = new QCheckBox("Show $", page);
    m_binder->check(settingkey::labelCurrencySymbol, labelCurrencySymbol); // described with its row, below
    currencyRow->addWidget(labelCurrencySymbol);
    layers->addRow("Label currency", currencyRow);
    addHelp(layers, "GPU labels appear on coloured cells above the range low when every label fits. "
                  "Their size grows with the cell. Set the size limits in Chart.", page, "Labels appear when all visible values fit");
    describe(layers, currencyRow, "Show liquidity as USD notional or base-asset size. Use USD to compare value, or Asset to compare quantity.");
    // After describe(currencyRow): the $ toggle has its own description, also learning-mode help.
    TooltipHelp::instance().setToolTip(labelCurrencySymbol, {}, "Show a dollar sign before USD liquidity numbers in heatmap cells.");
    connect(m_labelCurrency, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int index) {
        if (index >= 0) apply({{settingkey::labelCurrency, m_labelCurrency->itemData(index).toString()}});
    });
    auto *tone = new QGroupBox("Advanced tone mapping · this session", page);
    tone->setObjectName("lookAdvanced");
    auto *toneForm = new QFormLayout(tone);
    auto [gammaSlider, gammaLabel] = makeSlider(tone, 10, 500, 85);
    m_gammaSlider = gammaSlider;
    m_gammaSlider->setObjectName("heatmapGamma");
    m_gammaLabel = gammaLabel;
    auto *gammaRow = new QHBoxLayout;
    gammaRow->addWidget(m_gammaSlider);
    gammaRow->addWidget(m_gammaLabel);
    toneForm->addRow("Gamma", gammaRow);
    auto [contrastSlider, contrastLabel] = makeSlider(tone, 10, 500, 160);
    m_contrastSlider = contrastSlider;
    m_contrastSlider->setObjectName("heatmapContrast");
    m_contrastLabel = contrastLabel;
    auto *contrastRow = new QHBoxLayout;
    contrastRow->addWidget(m_contrastSlider);
    contrastRow->addWidget(m_contrastLabel);
    toneForm->addRow("Contrast", contrastRow);
    auto [floorSlider, floorLabel] = makeSlider(tone, 0, 50, 0);
    m_floorSlider = floorSlider;
    m_floorSlider->setObjectName("heatmapShaderFloor");
    m_floorLabel = floorLabel;
    auto *floorRow = new QHBoxLayout;
    floorRow->addWidget(m_floorSlider);
    floorRow->addWidget(m_floorLabel);
    toneForm->addRow("Intensity floor", floorRow);
    form->addRow(tone);
    describe(toneForm, gammaRow, "Curve of heatmap colour intensity (0.1-5). Lower it to bring out weaker liquidity; higher values favour stronger liquidity, this session only.");
    describe(toneForm, contrastRow, "Spread heatmap colour intensity around its midpoint (0.1-5). Raise it for stronger separation, or lower it for a flatter scale; this session only.");
    describe(toneForm, floorRow, "Minimum intensity before the colour curve (0-0.5; 0 = off). Raise it to boost faint visible cells; cells below range low stay hidden, this session only.");

    connect(m_palette, &QComboBox::currentTextChanged, this, [this](const QString &p) { apply({{settingkey::palettePreset, p}}); });
    connect(m_sensitivityMin, &QDoubleSpinBox::valueChanged, this, [this](double v) { apply({{"sensitivityMin", v}}); });
    connect(m_sensitivityMax, &QDoubleSpinBox::valueChanged, this, [this](double v) { apply({{"sensitivityMax", v}}); });
    connect(m_crossfadeOn, &QCheckBox::toggled, this, [this](bool on) {
        apply({{settingkey::crossfadeMs, on ? m_crossfadeMs->value() : 0}});
    });
    connect(m_crossfadeMs, &QSpinBox::valueChanged, this, [this](int ms) {
        if (m_crossfadeOn->isChecked()) apply({{settingkey::crossfadeMs, ms}});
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

void HeatmapSettingsDialog::addChoice(QFormLayout *rows, const char *key, const char *label,
                                      std::initializer_list<std::pair<const char *, const char *>> choices,
                                      const char *help) {
    auto *control = new QComboBox(rows->parentWidget());
    for (const auto &[name, value] : choices) control->addItem(name, value);
    rows->addRow(label, control);
    m_binder->choice(key, control, rows, help);
}

QWidget *HeatmapSettingsDialog::buildFootprintTab() {
    auto *page = new QWidget(this);
    auto *form = new QFormLayout(page);
    auto* footprint = new QGroupBox("Per-price distribution", page);
    auto* rows = new QFormLayout(footprint);
    addChoice(rows, settingkey::footprintFill, "Fill", {{"Brightness", "brightness"}, {"Profile (Length)", "length"}, {"Both", "both"}},
          "Profile compares bid and ask bar lengths to the largest single side in the whole candle, including prices outside the view. Both adds brightness. Narrow strips use brightness only.");
    auto *sample = new QLabel("BTC-USD example · bid and ask size in BTC", footprint);
    sample->setObjectName("settingsHint");
    sample->setWordWrap(true);
    rows->addRow(sample);
    rows->addRow(chartsettings::footprintPreview(m_model, footprint));
    addChoice(rows, settingkey::footprintIntensity, "Brightness scale", {{"Per candle", "bar"}, {"Visible window", "window"}},
          "Scale brightness to the largest volume in each candle or across the visible window. Lengths stay the same.");
    addChoice(rows, settingkey::footprintCandle, "Candle", {{"Spine", "spine"}, {"Full candle", "full"}}, "Use a narrow candle at the left of each flow card, or the full candle appearance.");
    auto* numbers = new QCheckBox("Show numbers", footprint);
    rows->addRow("Numbers", numbers);
    m_binder->check(settingkey::footprintNumbers, numbers, rows, "Show bid and ask amounts when all labels fit. Blank sides can be untraded, filtered or missing.");
    m_dust = doubleSpin(footprint, 0, 9007199254740991.0, 100, 2);
    m_dust->setGroupSeparatorShown(true);
    rows->addRow("Dust threshold", m_dust);
    m_binder->number(settingkey::footprintDustNotional, m_dust, rows,
        "Minimum value in quote currency per side (size × row price). Smaller sides keep their colour but lose the number. Narrow strips test the whole row.");
    addHelp(rows, "At a price of $100,000 a $2,500 filter hides labels below 0.025 BTC. "
                  "Amounts below 0.01 base units are always filtered, even at zero threshold. "
                  "Narrow strips omit filtered rows using both sides combined. The filter never changes volume totals.", footprint,
            "Dust hides small numbers, preserving volume totals");
    form->addRow(footprint);
    auto *grouping = new QGroupBox("Row size", page);
    auto *groupRows = new QFormLayout(grouping);
    addHelp(groupRows, "Adaptive groups trade prices as you zoom. It starts from the heatmap grid when available. "
                       "Choose a manual price in Footprint → Tick size to keep that exact price per row for this symbol "
                       "and timeframe. Each choice combines whole trade levels.",
            grouping, "Footprint → Tick size offers Adaptive and manual prices");
    form->addRow(grouping);
    return page;
}

QWidget *HeatmapSettingsDialog::buildOrderFlowTab() {
    auto *page = new QWidget(this);
    auto *form = new QFormLayout(page);
    auto* flow = new QGroupBox("Flow footer", page);
    auto* footerRows = new QFormLayout(flow);
    auto* footer = new QCheckBox("Show flow footer", flow);
    footerRows->addRow("Visibility", footer);
    m_binder->check(settingkey::flowFooter, footer, footerRows,
                    "Show volume, delta and cumulative delta below the price chart.");
    addChoice(footerRows, settingkey::footerMode, "Display",
              {{"Colored cells", "exact"}, {"Adaptive text", "adaptive"}},
              "Colored cells show each interval with a readout under the pointer. Adaptive text spaces out numbers "
              "as you zoom out. The underlying totals stay the same.");
    form->addRow(flow);
    auto* cvd = new QGroupBox("Cumulative volume delta", page);
    auto* rows = new QFormLayout(cvd);
    auto* height = new QSpinBox(cvd); height->setRange(0, 400);
    height->setSuffix(" px"); height->setSpecialValueText("Off"); rows->addRow("CVD pane height", height);
    m_binder->number(settingkey::cvdStripPx, height, rows, "Cumulative volume delta strip height in pixels. Zero hides the strip.");
    addChoice(rows, settingkey::cvdReset, "CVD reset", {{"Visible window", "visible"}, {"Day", "day"}, {"Week", "week"}, {"Session", "session"}}, "Visible window starts at the first visible bar. Day starts at midnight and Week at Monday midnight in the chart time zone. Session starts with the market profile session (the header Session while MP is on): a calendar day, week or month in the chart time zone.");
    addChoice(rows, settingkey::cvdStyle, "Style", {{"Line", "line"}, {"Area", "area"}}, "Draw cumulative volume delta as a line or a filled area around zero.");
    addChoice(rows, settingkey::cvdFillAnchor, "Area fill anchor", {{"Auto", "auto"}, {"Zero", "zero"}, {"Plot edge", "edge"}, {"None", "none"}},
          "Auto fills to zero when crossed, or to the near plot edge for one-sign data. Edge also fills to zero when crossed. None draws the line only.");
    form->addRow(cvd);
    auto *rsi = new QGroupBox("Relative strength index", page);
    auto *rsiRows = new QFormLayout(rsi);
    auto *rsiHeight = new QSpinBox(rsi);
    rsiHeight->setRange(0, 400);
    rsiHeight->setSuffix(" px");
    rsiHeight->setSpecialValueText("Off");
    rsiRows->addRow("RSI 14 pane height", rsiHeight);
    m_binder->number(settingkey::rsiStripPx, rsiHeight, rsiRows,
                     "Show RSI over 14 periods on its own 0–100 scale. Set height to zero to hide it.");
    form->addRow(rsi);
    auto *ladder = new QGroupBox("Order book ladder", page);
    auto *book = new QFormLayout(ladder);
    auto *showLadder = new QCheckBox("Show ladder", ladder);
    book->addRow("Chart edge", showLadder);
    m_binder->check(settingkey::showLadder, showLadder, book,
        "Draw resting bid and ask sizes at the right edge of the price pane.");
    auto *width = intSpin(ladder, 60, 240, 5, " px");
    book->addRow("Maximum width", width);
    m_binder->number(settingkey::ladderWidthPx, width, book, "Maximum ladder bar length in logical pixels.");
    m_wallRadar = new QCheckBox("Highlight walls", ladder);
    m_wallRadar->setObjectName(settingkey::showWallRadar);
    book->addRow("Wall radar", m_wallRadar);
    describe(book, m_wallRadar, "Highlight unusually large resting sizes. Enabling wall radar also shows the ladder.");
    connect(m_wallRadar, &QCheckBox::toggled, this, [this](bool on) {
        QJsonObject patch{{settingkey::showWallRadar, on}};
        if (on) patch.insert(settingkey::showLadder, true);
        apply(patch);
    });
    auto *multiple = doubleSpin(ladder, 1.5, 20, .5, 2);
    multiple->setSuffix(" × median");
    book->addRow("Wall threshold", multiple);
    m_binder->number(settingkey::wallMultiple, multiple, book,
        "Compare each size with the median of nonempty rows on its side, within 32 rows of the best price.");
    form->addRow(ladder);
    return page;
}

QWidget *HeatmapSettingsDialog::buildTradesTab() {
    auto *page = new QWidget(this);
    auto *form = new QFormLayout(page);
    auto *showTrades = new QCheckBox("Show trade bubbles", page);
    form->addRow("Executions", showTrades);
    m_binder->check(settingkey::showTrades, showTrades, form, "Plot executions at their trade prices on the chart.");
    auto *tradesAboveCandles = new QCheckBox("Trades above candles", page);
    form->addRow("Layer order", tradesAboveCandles);
    m_binder->check(settingkey::tradesAboveCandles, tradesAboveCandles, form, "Keep translucent executions visible over opaque candle bodies.");
    auto *bubblesOverFootprint = new QComboBox(page);
    bubblesOverFootprint->addItem("Over footprint", "over");
    bubblesOverFootprint->addItem("Dim over numbers", "dim");
    form->addRow("Footprint overlap", bubblesOverFootprint);
    m_binder->choice(settingkey::bubblesOverFootprint, bubblesOverFootprint, form, "Keep trade bubbles at full opacity, or dim their fill and ring to 35% while footprint numbers are drawn.",
                     SettingsBinder::Unlisted::First);
    auto *bubblePlacement = new QComboBox(page);
    bubblePlacement->addItem("Individual", "individual");
    bubblePlacement->addItem("Auto", "auto");
    bubblePlacement->addItem("Slot", "slot");
    form->addRow("Bubble placement", bubblePlacement);
    m_binder->choice(settingkey::bubblePlacement, bubblePlacement, form, "Individual uses exchange time. Slot groups each candle side at its VWAP, "
                     "with the three largest executions at the candle centre. Auto switches near 40 pixels per candle; "
                     "timeframes of one second or less stay individual.");
    m_tradeMinMode = new QComboBox(page);
    m_tradeMinMode->setObjectName("tradeMinNotionalMode");
    m_tradeMinMode->addItem("All trades", 0);
    m_tradeMinMode->addItem("Auto (median)", -1);
    m_tradeMinMode->addItem("Custom minimum", 1);
    form->addRow("Quote filter", m_tradeMinMode);
    m_tradeMinNotional = doubleSpin(page, settingkey::tradeMinNotional, 0.01, 1e12, 100, 2);
    m_tradeMinNotional->setGroupSeparatorShown(true);
    m_tradeMinNotional->setValue(100);
    form->addRow("Minimum value", m_tradeMinNotional);
    connect(m_tradeMinMode, &QComboBox::currentIndexChanged, this, [this] {
        const double mode = m_tradeMinMode->currentData().toDouble();
        m_tradeMinNotional->setEnabled(mode > 0);
        apply({{settingkey::tradeMinNotional, mode > 0 ? m_tradeMinNotional->value() : mode}});
    });
    connect(m_tradeMinNotional, &QDoubleSpinBox::valueChanged, this, [this](double value) {
        if (m_tradeMinMode->currentData().toDouble() > 0) apply({{settingkey::tradeMinNotional, value}});
    });
    describe(form, m_tradeMinMode, "All trades adds no quote filter. The minimum base size below still applies. Auto hides marks below "
             "the visible median; Custom uses a fixed quote notional.");
    describe(form, m_tradeMinNotional, "Fixed minimum in quote currency. Sweep executions are combined before filtering.");
    auto* bubbleGroup = new QGroupBox("Appearance and base size", page);
    auto* bubbleLayout = new QVBoxLayout(bubbleGroup);
    m_bubbleStyleEditor = new TradeBubbleStyleEditor(bubbleGroup);
    bubbleLayout->addWidget(m_bubbleStyleEditor);
    form->addRow(bubbleGroup);
    connect(m_bubbleStyleEditor, &TradeBubbleStyleEditor::styleEdited, this,
            [this](const trade_bubbles::StyleModel& style, bool minimumEdited) {
                m_bubbleStyleStore->save(bubbleProduct(), style, minimumEdited);
            });
    return page;
}

QWidget *HeatmapSettingsDialog::buildTpoTab() {
    auto *page = new QWidget(this);
    auto *form = new QFormLayout(page);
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
    addHelp(form, "The market profile (MP) squares. Theme and style are saved for every chart; squares and session are in the chart header while MP is on.", page, "These styles apply to every chart");
    describe(form, m_tpoThemeCombo, "Choose the market profile square colours across the session. The value area, POC and level lines are set below.");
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

QWidget *HeatmapSettingsDialog::buildTickTab() {
    auto *page = new QWidget(this);
    auto *form = new QFormLayout(page);
    m_manualTick = new QComboBox(page);
    m_manualTick->setObjectName("manualTick");
    form->addRow("Heatmap tick", m_manualTick);
    addHelp(form, "The first suggestion is near 0.01% of the reference price. Picking a preset saves it for this symbol and timeframe. "
                  "At very wide zoom the heatmap can draw a coarser grid. Unsupported columns are dimmed. "
                  "Choose Adaptive or a manual price per row in Footprint → Tick size.", page, "Choose a preset to keep it across zooms");
    describe(form, m_manualTick, "Presets some loaded data can build. Picking one remembers it for this symbol and timeframe.");
    // activated: an explicit user choice, including the preset already shown.
    connect(m_manualTick, QOverload<int>::of(&QComboBox::activated), this, [this](int index) {
        if (m_loading || index < 0) return;
        emit tickPresetRequested(m_manualTick->itemData(index).toLongLong());
        refreshFromModel();
    });
    auto *live = new QGroupBox("Live heatmap", page);
    auto *refresh = new QFormLayout(live);
    form->addRow(live);
    auto *liveMinInterval = intSpin(page, 100, 5000, 50, " ms");
    refresh->addRow("Refresh interval", liveMinInterval);
    m_binder->number(settingkey::liveMinIntervalMs, liveMinInterval, refresh, "Minimum spacing of GPU refreshes of the newest heatmap columns in milliseconds (100-5000); the server publishes at 1 Hz. Raise it to reduce refresh work; slow refreshes back off to at least 5 seconds.");
    addHelp(refresh, "The shortest spacing of live-edge compositions (the server publishes at 1 Hz). Slow "
                  "compositions back off to at least 5 s.", live, "The server publishes once per second");
    return page;
}

QWidget *HeatmapSettingsDialog::buildAdvancedTab() {
    auto *page = new QWidget(this);
    auto *layout = new QVBoxLayout(page);
    auto *chart = new QGroupBox("GPU memory · this chart", page);
    auto *chartForm = new QFormLayout(chart);
    m_gpuCapMiB = intSpin(chart, settingkey::gpuCapBytes, 1, 4096, 32, " MiB");
    chartForm->addRow("GPU memory cap", m_gpuCapMiB);
    m_uploadKiB = intSpin(chart, settingkey::uploadBudgetBytes, 1, 128 * 1024, 512, " KiB");
    chartForm->addRow("Upload per frame", m_uploadKiB);
    addHelp(chartForm, "The upload budget is at most 128 MiB and at most the GPU cap.", chart, "Upload limits apply to each frame");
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
                         "decoded chunks + span sources; each tier is 1..4096 MiB.", process, "The CPU ceiling must cover both caches");
    layout->addWidget(process);
    describe(chartForm, m_gpuCapMiB, "GPU heatmap cache budget for this chart, in MiB. Raise it if panning reloads tiles; tiles on screen or kept as a stand-in while detail loads can keep usage above the cap.");
    describe(chartForm, m_uploadKiB, "GPU heatmap upload budget per frame, in KiB; capped at 128 MiB and the GPU memory cap. Lower it to spread uploads across frames, or raise it to load tiles sooner.");
    describe(processForm, m_decodedMiB, "Budget for recorded data unpacked in RAM across all charts, in MiB (1-4096). Raise it to keep more history cached when revisiting it.");
    describe(processForm, m_spanMiB, "RAM budget for ready-to-draw heatmap data built from recordings across all charts, in MiB (1-4096). Raise it to keep more chart data ready for reuse when panning.");
    describe(processForm, m_ceilingMiB, "Total RAM allowed for both of the above across all charts, in MiB (1-4096); must be at least their combined budgets. Raise it when the memory limit prevents loading more heatmap data.");

    connect(m_gpuCapMiB, &QSpinBox::valueChanged, this, [this](int mib) { apply({{settingkey::gpuCapBytes, qint64(mib) * qint64(MiB)}}); });
    connect(m_uploadKiB, &QSpinBox::valueChanged, this, [this](int kib) {
        apply({{settingkey::uploadBudgetBytes, qint64(kib) * qint64(KiB)}});
    });
    for (auto *spin : {m_decodedMiB, m_spanMiB, m_ceilingMiB})
        connect(spin, &QSpinBox::valueChanged, this, [this] { applyBudgets(); });
    auto *debug = new QGroupBox("Diagnostics", page);
    auto *form = new QFormLayout(debug);
    layout->addWidget(debug);
    layout->addStretch();
    auto *showTelemetry = new QCheckBox("Show telemetry dock", page);
    form->addRow("Telemetry", showTelemetry);
    m_binder->check(settingkey::showTelemetry, showTelemetry, form, "Show telemetry dock with tick, cache, upload and timing values. Use it to diagnose missing data or slow rendering.");
    auto *logButton = new QPushButton("Log settings", page);
    logButton->setObjectName("logSettings");
    logButton->setProperty("settingsRole", "quiet");
    form->addRow("Run log", logButton);
    describe(form, logButton, "Write this chart's settings and gamma, contrast and floor values to the Sentinel run log. Use it when diagnosing the chart.");
    connect(logButton, &QPushButton::clicked, this, &HeatmapSettingsDialog::logSettings);
    return page;
}

void HeatmapSettingsDialog::addTimeZoneRow(QFormLayout* form, QWidget* page) {
    auto* zone = new QComboBox(page); zone->setObjectName(settingkey::timeZoneId);
    zone->setEditable(true);
    zone->setInsertPolicy(QComboBox::NoInsert);
    zone->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    zone->setMaxVisibleItems(12);
    for (const auto& id : heatmap::availableTimeZoneIds())
        zone->addItem(id == "local" ? QStringLiteral("Local (system)") : id, id);
    zone->lineEdit()->setPlaceholderText("Search time zones");
    zone->setAccessibleName("Time zone");
    zone->completer()->setCaseSensitivity(Qt::CaseInsensitive);
    zone->completer()->setFilterMode(Qt::MatchContains);
    zone->completer()->setCompletionMode(QCompleter::PopupCompletion);
    form->addRow("Time zone", zone);
    describe(form, zone, "Search by city or region. Chart times and day, week and month grid lines follow this zone, including daylight saving. Unavailable zones fall back to Local (system).");
    connect(zone, &QComboBox::currentIndexChanged, zone, [zone] { zone->lineEdit()->setCursorPosition(0); });
    connect(zone, &QComboBox::activated, this, [this, zone](int index) {
        if (index >= 0) apply({{settingkey::timeZoneId, zone->itemData(index).toString()}});
        zone->lineEdit()->setCursorPosition(0); // also when reselecting the saved choice
    });
    // Unmatched search text is never a setting; restore the saved choice on blur.
    connect(zone->lineEdit(), &QLineEdit::editingFinished, this, [this] { refreshFromModel(); });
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

// Only offered presets are selectable; a saved tick outside the menu stays current
// and disabled, marked hidden or unavailable by the shared rules. With nothing to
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
    const QString tip = state.offeredUnits.empty() ? none : QStringLiteral("Choose a heatmap tick for this symbol and timeframe. Presets depend on the loaded data.");
    const QString quiet = state.offeredUnits.empty() ? none : QString();
    auto *form = qobject_cast<QFormLayout *>(m_manualTick->parentWidget()->layout());
    if (form) {
        auto *label = qobject_cast<QLabel *>(form->labelForField(m_manualTick));
        const QString title = !state.enabled || state.manualUnits <= 0 ? tr("Heatmap tick")
                              : state.suggested ? tr("Suggested tick") : tr("Manual tick");
        if (label) label->setText(title);
        m_manualTick->setAccessibleName(title);
        describe(form, m_manualTick, tip, quiet);
    }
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
    // Every ordinary control, from one snapshot; the controls below depend on more than their own key.
    m_binder->refresh(heatmap::settingsJson(s));
    {
        const QSignalBlocker block(m_wallRadar);
        m_wallRadar->setChecked(s.showWallRadar);
    }
    if (!m_renderer)
        m_candleStyle->setCurrentIndex(std::max(0, m_candleStyle->findData(QString::fromStdString(s.candleStyle))));
    if (auto *zone = findChild<QComboBox *>(settingkey::timeZoneId)) {
        const QSignalBlocker block(zone);
        zone->setCurrentIndex(std::max(0, zone->findData(QString::fromStdString(s.timeZoneId))));
        zone->lineEdit()->setCursorPosition(0);
    }
    {
        const QSignalBlocker block(m_labelCurrency);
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
    auto swatch = [](QPushButton *button, const std::string &value) {
        const QString color = QString::fromStdString(value);
        button->setText(color == "auto" ? "Body colour" : color.toUpper());
        button->setStyleSheet(color == "auto" ? QString{} : swatchStyle(color));
    };
    swatch(m_candleUpColor, s.candleUpColor);
    swatch(m_candleDownColor, s.candleDownColor);
    swatch(m_candleWickColor, s.candleWickColor);
    m_candleWickAuto->setEnabled(s.candleWickColor != "auto");
    swatch(m_sessionBands[0].colour, s.stockPremarketColor);
    swatch(m_sessionBands[1].colour, s.stockAfterHoursColor);
    swatch(m_sessionBands[2].colour, s.stockOvernightColor);
    for (const auto &band : m_sessionBands) band.opacity->setEnabled(s.showStockSessions);
    m_volumeBandPercent->setEnabled(s.showVolumeBars && s.volumePlacement == "overlay");
    m_volumePanePx->setEnabled(s.showVolumeBars && s.volumePlacement == "pane");
    m_volumeOpacity->setEnabled(s.showVolumeBars);
    swatch(m_volumeUpColor, s.volumeUpColor == "auto" ? s.candleUpColor : s.volumeUpColor);
    swatch(m_volumeDownColor, s.volumeDownColor == "auto" ? s.candleDownColor : s.volumeDownColor);
    m_volumeUpAuto->setEnabled(s.volumeUpColor != "auto");
    m_volumeDownAuto->setEnabled(s.volumeDownColor != "auto");
    { const QSignalBlocker block(m_volumeConnected); m_volumeConnected->setChecked(s.volumeConnected && !s.volumeCustomWidth); }
    m_volumeConnected->setEnabled(!s.volumeCustomWidth);
    { const QSignalBlocker block(m_volumeCustomWidth); m_volumeCustomWidth->setChecked(s.volumeCustomWidth); }
    set(m_volumeBodyFraction, int(std::lround((s.volumeCustomWidth ? s.volumeBodyFraction : s.candleBodyFraction) * 100)));
    set(m_volumeMaxBodyPx, s.volumeCustomWidth ? s.volumeMaxBodyPx : s.candleMaxBodyPx);
    m_volumeBodyFraction->setEnabled(s.volumeCustomWidth);
    m_volumeMaxBodyPx->setEnabled(s.volumeCustomWidth);
    const QString symbol = QString::fromStdString(m_model->activeSymbol());
    const bool pair = symbol.contains('-');
    const QString base = pair ? symbol.section('-', 0, 0) : QStringLiteral("base");
    const QString quote = pair ? symbol.section('-', -1) : QStringLiteral("quote");
    const auto unit = [](QDoubleSpinBox *field, const QString &suffix) {
        if (field->suffix() == " " + suffix) return;
        const QSignalBlocker block(field);
        field->setSuffix(" " + suffix);
        sizeField(field);
    };
    for (auto *field : {m_sensitivityMin, m_sensitivityMax}) {
        unit(field, base);
        field->setAccessibleDescription(tr("Base-asset size per heatmap cell in %1, independent of label currency.").arg(base));
    }
    unit(m_dust, quote);
    unit(m_tradeMinNotional, quote);
    if (symbol.isEmpty()) {
        m_rangeSource->setText("Waiting for symbol");
    } else {
        QString origin = s.sensitivityReady ? "Current" : "Waiting for price";
        const auto saved = m_model->store().loadSensitivity(m_model->activeSymbol());
        if (saved && saved->min == s.sensitivityMin && saved->max == s.sensitivityMax)
            origin = saved->origin == heatmap::HeatmapSettingsStore::RangeOrigin::User ? "Manual" : "Auto fit";
        m_rangeSource->setText(symbol + " · " + origin);
    }
    {
        const QSignalBlocker block(m_palette);
        m_palette->setCurrentIndex(std::max(0, m_palette->findText(QString::fromStdString(s.palettePreset))));
    }
    const bool custom = s.palettePreset == "Custom";
    m_custom->setVisible(custom);
    m_editCustom->setVisible(!custom);
    m_bidGradient->setStops(s.bidGradient);
    m_askGradient->setStops(s.askGradient);
    set(m_sensitivityMin, s.sensitivityMin);
    set(m_sensitivityMax, s.sensitivityMax);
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
    m_loading = was;
}

void HeatmapSettingsDialog::refreshTone() {
    const auto *look = m_renderer ? m_renderer->candles() : nullptr;
    const double gamma = look ? look->gamma() : m_model ? m_model->configDefaults().gamma : 1.05;
    const double contrast = look ? look->contrast() : m_model ? m_model->configDefaults().contrast : 1.15;
    const double floor = look ? look->shaderFloor() : m_model ? m_model->configDefaults().shaderFloor : .01;
    const auto show = [look](QSlider *slider, QLabel *label, double value, int decimals) {
        const QSignalBlocker block(slider);
        slider->setEnabled(look != nullptr);
        slider->setValue(qRound(value * 100));
        label->setText(QString::number(value, 'f', decimals));
    };
    show(m_gammaSlider, m_gammaLabel, gamma, 2);
    show(m_contrastSlider, m_contrastLabel, contrast, 2);
    show(m_floorSlider, m_floorLabel, floor, 3);
    m_palettePreview->setTone(float(gamma), float(contrast), float(floor));
}

void HeatmapSettingsDialog::refreshFromRenderer() {
    refreshTone();
    if (!m_renderer) return;
    const bool was = m_loading;
    m_loading = true;
    m_candleStyle->setCurrentIndex(std::clamp(m_renderer->candles()->candleStyle(), 0, 2));
    m_tpoThemeCombo->setCurrentIndex(std::max(0, m_tpoThemeCombo->findData(m_renderer->tpo()->tpoTheme())));
    m_tpoStyleEditor->setStyleModel(m_renderer->tpo()->tpoLook());
    m_loading = was;
}

void HeatmapSettingsDialog::showStatus(const QString &text, bool error) {
    m_status->setText(text);
    m_status->setStyleSheet(QStringLiteral("QLabel { color: %1; }").arg((error ? theme::error() : theme::text3()).name()));
}

QString HeatmapSettingsDialog::statusText() const { return m_status->text(); }

int HeatmapSettingsDialog::fieldWidth(QWidget *field) { return formFieldWidth(field); }

QSize HeatmapSettingsDialog::restoredSize(const QVariant &saved, const QRect &available) {
    constexpr int kMaxSide = 16384; // larger than any display: a corrupt value
    QSize size = saved.metaType().id() == QMetaType::QSize ? saved.toSize() : QSize();
    if (size.width() <= 0 || size.height() <= 0 || size.width() > kMaxSide || size.height() > kMaxSide)
        size = QSize(600, 720);
    if (available.width() > 0 && available.height() > 0) size = size.boundedTo(available.size());
    return size;
}

void HeatmapSettingsDialog::keyPressEvent(QKeyEvent *event) {
    if (event->key() == Qt::Key_Escape && m_navigation->clearSearch()) {
        event->accept();
        return;
    }
    // Editors commit before passing Enter up to the dialog. Never let that same
    // press activate an automatic default such as a colour swatch or reset action.
    if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
        auto *field = focusWidget();
        const bool editor = qobject_cast<QAbstractSpinBox *>(field) || qobject_cast<QLineEdit *>(field)
                         || qobject_cast<QComboBox *>(field);
        if (editor && !findChild<QPushButton *>("settingsClose")->isDefault()) {
            event->accept();
            return;
        }
    }
    QDialog::keyPressEvent(event);
}

void HeatmapSettingsDialog::hideEvent(QHideEvent *event) {
    sizeSettings().setValue(kSizeKey, size());
    QDialog::hideEvent(event);
    if (event->spontaneous()) m_volumeAnchor.clear();
    if (auto *anchor = m_volumeAnchor.data()) {
        m_volumeAnchor.clear();
        QMetaObject::invokeMethod(anchor, [anchor] {
            if (QGuiApplication::applicationState() != Qt::ApplicationActive ||
                !anchor->isVisible() || !anchor->window() || !anchor->window()->isVisible()) return;
            anchor->window()->requestActivate();
            anchor->forceActiveFocus(Qt::OtherFocusReason);
        }, Qt::QueuedConnection);
    }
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
