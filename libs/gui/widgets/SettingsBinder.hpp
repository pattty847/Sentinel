#pragma once
// Private to HeatmapSettingsDialog.cpp: the one place a chart setting key the dialog's tabs own
// is spelled, and the binder that ties an ordinary control to one key.
//
// HEATMAP_DIALOG_*_KEYS list the keys each tab's Reset restores, in order
// (HeatmapSettingsDialog::tabKeys). A key no control shows (showBandEdges, prefetchTiles) is
// still reset with its tab. Each entry also defines settingkey::<name>, the spelling the
// dialog's code uses for it: a name that is not listed here does not compile there. The
// per-symbol range (sensitivityMin, sensitivityMax) belongs to no tab's Reset and is not listed.
//
// SettingsBinder binds an ordinary control: one whose edit applies {key: value} and that shows
// the model's value for the same key. That one key names the control (objectName), is the patch
// its edit applies and selects the value its refresh shows. A refresh blocks the control's
// signals, so it never applies. A control that depends on another setting, on the renderer or
// on several keys stays written out in the dialog and takes only its key from here.
#include "HeatmapSettingsDialog.hpp"
#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QJsonObject>
#include <QJsonValue>
#include <QLatin1String>
#include <QObject>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QString>
#include <QStringList>
#include <algorithm>
#include <cmath>
#include <functional>
#include <utility>
#include <vector>

// Chart, before its Volume appearance keys.
#define HEATMAP_DIALOG_CHART_KEYS(KEY) \
    KEY(bubblePlacement) KEY(tradeMinNotional) KEY(tradesAboveCandles) KEY(showPriceLine) KEY(crosshair) \
    KEY(showLabels) KEY(labelCurrency) KEY(labelCurrencySymbol) KEY(textMinPx) KEY(textMaxPx) KEY(textPadPx) \
    KEY(timeZoneId) \
    KEY(candleUpColor) KEY(candleDownColor) KEY(candleWickColor) KEY(candleBodyOpacity) KEY(candleBodyFraction) \
    KEY(candleMaxBodyPx) KEY(candleWickWidth) \
    KEY(showVolumeBars) KEY(volumePlacement) KEY(volumePanePx) \
    KEY(footprintFill) KEY(footprintIntensity) KEY(footprintCandle) KEY(footprintNumbers) \
    KEY(footprintDustNotional) KEY(flowFooter) KEY(cvdStripPx) KEY(cvdReset) KEY(cvdStyle) KEY(cvdFillAnchor)
// Chart's Reset restores these after the keys above; "Reset volume appearance" restores only these.
#define HEATMAP_DIALOG_VOLUME_APPEARANCE_KEYS(KEY) \
    KEY(volumeBandPercent) KEY(volumeOpacity) KEY(volumeUpColor) KEY(volumeDownColor) \
    KEY(volumeCustomWidth) KEY(volumeBodyFraction) KEY(volumeMaxBodyPx)
#define HEATMAP_DIALOG_LOOK_KEYS(KEY) \
    KEY(palettePreset) KEY(bidGradient) KEY(askGradient) KEY(opacity) KEY(crossfadeMs) KEY(showBandEdges) \
    KEY(smoothZoomOut) KEY(paperPositionStyle) KEY(bubblesOverFootprint)
#define HEATMAP_DIALOG_BUDGETS_KEYS(KEY) KEY(gpuCapBytes) KEY(uploadBudgetBytes) KEY(prefetchTiles)
#define HEATMAP_DIALOG_LIVE_KEYS(KEY) KEY(liveMinIntervalMs)
#define HEATMAP_DIALOG_DEBUG_KEYS(KEY) KEY(showTelemetry)

namespace settingkey {
#define HEATMAP_DIALOG_KEY_NAME(name) inline constexpr char name[] = #name;
HEATMAP_DIALOG_CHART_KEYS(HEATMAP_DIALOG_KEY_NAME)
HEATMAP_DIALOG_VOLUME_APPEARANCE_KEYS(HEATMAP_DIALOG_KEY_NAME)
HEATMAP_DIALOG_LOOK_KEYS(HEATMAP_DIALOG_KEY_NAME)
HEATMAP_DIALOG_BUDGETS_KEYS(HEATMAP_DIALOG_KEY_NAME)
HEATMAP_DIALOG_LIVE_KEYS(HEATMAP_DIALOG_KEY_NAME)
HEATMAP_DIALOG_DEBUG_KEYS(HEATMAP_DIALOG_KEY_NAME)
#undef HEATMAP_DIALOG_KEY_NAME
} // namespace settingkey

// A child of the dialog and the context of the connections it makes: they end with it.
class HeatmapSettingsDialog::SettingsBinder final : public QObject {
public:
    using Apply = std::function<void(const QJsonObject &patch)>;
    using Describe = std::function<void(QFormLayout *form, QWidget *field, const QString &help)>;
    // What a choice shows for a model value it does not list: no selection, or its first choice.
    enum class Unlisted { Blank, First };

    SettingsBinder(Apply apply, Describe describe, QObject *parent)
        : QObject(parent), apply_(std::move(apply)), describe_(std::move(describe)) {}

#define HEATMAP_DIALOG_KEY_STRING(name) QStringLiteral(#name),
    static QStringList volumeAppearanceKeys() {
        return QStringList{HEATMAP_DIALOG_VOLUME_APPEARANCE_KEYS(HEATMAP_DIALOG_KEY_STRING)};
    }
    static QStringList tabKeys(const QString &tab) {
        if (tab == QLatin1String("Chart"))
            return QStringList{HEATMAP_DIALOG_CHART_KEYS(HEATMAP_DIALOG_KEY_STRING)} + volumeAppearanceKeys();
        if (tab == QLatin1String("Look")) return QStringList{HEATMAP_DIALOG_LOOK_KEYS(HEATMAP_DIALOG_KEY_STRING)};
        if (tab == QLatin1String("Budgets")) return QStringList{HEATMAP_DIALOG_BUDGETS_KEYS(HEATMAP_DIALOG_KEY_STRING)};
        if (tab == QLatin1String("Live")) return QStringList{HEATMAP_DIALOG_LIVE_KEYS(HEATMAP_DIALOG_KEY_STRING)};
        if (tab == QLatin1String("Debug")) return QStringList{HEATMAP_DIALOG_DEBUG_KEYS(HEATMAP_DIALOG_KEY_STRING)};
        return {};
    }
#undef HEATMAP_DIALOG_KEY_STRING

    // Each bind takes a control that already has its range or choices, so naming and connecting
    // it applies nothing. With a form (the control's row is in it) the help is its description.
    void check(const char *key, QCheckBox *box, QFormLayout *form = nullptr, const QString &help = {}) {
        bind(key, box, form, help, [box](const QJsonValue &value) { box->setChecked(value.toBool()); });
        connect(box, &QCheckBox::toggled, this, [this, key](bool on) { apply(key, on); });
    }
    // The choice's item data is the setting value.
    void choice(const char *key, QComboBox *combo, QFormLayout *form = nullptr, const QString &help = {},
                Unlisted unlisted = Unlisted::Blank) {
        bind(key, combo, form, help, [combo, unlisted](const QJsonValue &value) {
            const int index = combo->findData(value.toString());
            combo->setCurrentIndex(unlisted == Unlisted::First ? std::max(0, index) : index);
        });
        connect(combo, &QComboBox::currentIndexChanged, this,
                [this, key, combo] { apply(key, combo->currentData().toString()); });
    }
    // The spin box shows the setting's number; a fractional setting rounds to the nearest step.
    void number(const char *key, QSpinBox *spin, QFormLayout *form = nullptr, const QString &help = {}) {
        bind(key, spin, form, help,
             [spin](const QJsonValue &value) { spin->setValue(int(std::lround(value.toDouble()))); });
        connect(spin, &QSpinBox::valueChanged, this, [this, key](int value) { apply(key, value); });
    }
    // The spin box shows 0..100 for a 0..1 setting.
    void percent(const char *key, QSpinBox *spin, QFormLayout *form = nullptr, const QString &help = {}) {
        bind(key, spin, form, help,
             [spin](const QJsonValue &value) { spin->setValue(int(std::lround(value.toDouble() * 100))); });
        connect(spin, &QSpinBox::valueChanged, this, [this, key](int value) { apply(key, value / 100.0); });
    }
    void number(const char *key, QDoubleSpinBox *spin, QFormLayout *form = nullptr, const QString &help = {}) {
        bind(key, spin, form, help, [spin](const QJsonValue &value) { spin->setValue(value.toDouble()); });
        connect(spin, &QDoubleSpinBox::valueChanged, this, [this, key](double value) { apply(key, value); });
    }

    // values: heatmap::settingsJson of the model's settings, read once for every bound control.
    void refresh(const QJsonObject &values) const {
        for (const auto &show : shows_) show(values);
    }

private:
    template <class Widget, class Show>
    void bind(const char *key, Widget *widget, QFormLayout *form, const QString &help, Show show) {
        widget->setObjectName(key);
        if (form) describe_(form, widget, help);
        shows_.push_back([key, widget, show](const QJsonObject &values) {
            const QSignalBlocker block(widget);
            show(values.value(QLatin1String(key)));
        });
    }
    void apply(const char *key, const QJsonValue &value) const {
        QJsonObject patch;
        patch.insert(QLatin1String(key), value);
        apply_(patch);
    }

    Apply apply_;
    Describe describe_;
    std::vector<std::function<void(const QJsonObject &)>> shows_;
};
