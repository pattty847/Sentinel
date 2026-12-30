#pragma once
class QFormLayout;
// Feature pages share the same settings model as the header, chart menu and
// Agent API. Controls keep their stable setting keys as object names.
#include "HeatmapGradientEditor.hpp"
#include "config/ConfigTypes.hpp"
#include "models/ChartHeaderRules.hpp"
#include <QDialog>
#include <QJsonObject>
#include <QPointer>
#include <QVariant>
#include <QWidget>
#include <vector>
#include "chart/shell/TradeBubbleStyleStore.hpp"
#include <memory>
#include <array>
#include <initializer_list>
#include <utility>

class UnifiedGridRenderer;
class QCheckBox;
class QQuickItem;
class QComboBox;
class QDoubleSpinBox;
class QLabel;
class QPushButton;
class ChartSettingsNavigation;
class QSlider;
class QSpinBox;
class QTabWidget;
namespace chartsettings { class PalettePreview; }
namespace heatmap { class HeatmapSettingsModel; }

class HeatmapSettingsDialog : public QDialog {
    Q_OBJECT
public:
    void setBubbleStyleStore(std::shared_ptr<chart::TradeBubbleStyleStore> store);

    HeatmapSettingsDialog(heatmap::HeatmapSettingsModel *model, UnifiedGridRenderer *renderer,
                          QWidget *parent = nullptr);
    void setRenderer(UnifiedGridRenderer *renderer);
    // The chart's tick state, as the header shows it (HeatmapChartControls): the
    // preset combo lists only offered presets; a saved tick outside the menu
    // remains current, marked hidden if buildable or unavailable otherwise.
    void setTickSelectorState(const chartheader::TickSelectorState &state);
    // The TPO tab's Reset (the configured tpo.theme).
    void setTpoDefaults(const ClientTpoConfig &defaults) { m_tpoDefaults = defaults; }
    void refreshFromModel();
    void refreshFromRenderer();
    void focusVolume(QQuickItem *anchor);
    // Open a feature by name, accepting legacy deep links. Invalid names leave the dialog unchanged.
    bool selectSection(const QString &name);
    QTabWidget *tabs() const { return m_tabs; }
    QString statusText() const;
    // Stable keys restored by each reset action. Tick and Advanced have two distinct scopes.
    static QStringList tabKeys(const QString &tab);
    // The size to open at: the saved size if it is a sane QSize (else 600x720),
    // clamped to the screen's available area.
    static QSize restoredSize(const QVariant &saved, const QRect &available);
    // Preferred widths expand for numbers, units and named choices.
    static int fieldWidth(QWidget *field);

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;
    void hideEvent(QHideEvent *event) override; // remembers the dialog's size

signals:
    // Tick actions go through the chart's controls, as the header's do (a preset
    // locks Manual and is remembered; entering Manual restores the remembered
    // tick or locks the drawn one).
    void tickPresetRequested(qint64 units);

private:
    void buildUi();
    QWidget *buildChartTab();
    QWidget *buildTickTab();
    QWidget *buildCandlesTab();
    QWidget *buildVolumeTab();
    QWidget *buildHeatmapTab();
    QWidget *buildFootprintTab();
    QWidget *buildOrderFlowTab();
    QWidget *buildTradesTab();
    QWidget *buildAdvancedTab();
    QWidget *buildTpoTab();
    QPushButton *resetButton(const QString &tab, QWidget *parent);
    void apply(const QJsonObject &patch, bool persist = true);
    void applyBudgets();
    void showStatus(const QString &text, bool error);
    void logSettings() const;

    // Ordinary controls bind to their setting key through it (SettingsBinder.hpp).
    class SettingsBinder;
    SettingsBinder *m_binder = nullptr;
    heatmap::HeatmapSettingsModel *m_model = nullptr;
    QPointer<UnifiedGridRenderer> m_renderer;
    bool m_loading = false;
    chartheader::TickSelectorState m_tickState;
    ClientTpoConfig m_tpoDefaults;

    QTabWidget *m_tabs = nullptr;
    ChartSettingsNavigation *m_navigation = nullptr;
    QLabel *m_status = nullptr;
    QCheckBox *m_wallRadar = nullptr;
    void addTimeZoneRow(QFormLayout*, QWidget*);
    void addChoice(QFormLayout *, const char *key, const char *label,
                   std::initializer_list<std::pair<const char *, const char *>> choices, const char *help);
    void refreshBubbleStyle();
    std::string bubbleProduct() const;
    class TradeBubbleStyleEditor* m_bubbleStyleEditor = nullptr;
    std::shared_ptr<chart::TradeBubbleStyleStore> m_bubbleStyleStore = std::make_shared<chart::TradeBubbleStyleStore>();
    QComboBox *m_tradeMinMode = nullptr;
    QDoubleSpinBox *m_tradeMinNotional = nullptr;
    QComboBox *m_labelCurrency = nullptr;
    // Premarket, after-hours and overnight, in that order.
    struct SessionBand { QPushButton *colour = nullptr; QSpinBox *opacity = nullptr; };
    void addStockSessionControls(QFormLayout *, QWidget *);
    std::array<SessionBand, 3> m_sessionBands;
    // Chart text shared by heatmap, footprint and TPO.
    void addTextRuleControls(QFormLayout *, QWidget *);
    QSpinBox *m_textMinPx = nullptr, *m_textMaxPx = nullptr;
    QComboBox *m_candleStyle = nullptr;
    QPushButton *m_candleUpColor = nullptr;
    QPushButton *m_candleDownColor = nullptr;
    QPushButton *m_candleWickColor = nullptr;
    QPushButton *m_candleWickAuto = nullptr;
    QDoubleSpinBox *m_dust = nullptr;
    QPointer<QQuickItem> m_volumeAnchor;
    QCheckBox *m_showVolumeBars = nullptr;
    QSpinBox *m_volumePanePx = nullptr;
    QCheckBox *m_volumeConnected = nullptr, *m_volumeCustomWidth = nullptr;
    QSpinBox *m_volumeBodyFraction = nullptr, *m_volumeMaxBodyPx = nullptr;
    QPushButton *m_volumeUpColor = nullptr, *m_volumeDownColor = nullptr;
    QPushButton *m_volumeUpAuto = nullptr, *m_volumeDownAuto = nullptr;
    QSpinBox *m_volumeBandPercent = nullptr, *m_volumeOpacity = nullptr;
    // Tick
    QComboBox *m_manualTick = nullptr;
    // Heatmap
    void refreshTone();
    QComboBox *m_palette = nullptr;
    chartsettings::PalettePreview *m_palettePreview = nullptr;
    QWidget *m_custom = nullptr;
    QPushButton *m_editCustom = nullptr;
    HeatmapGradientEditor *m_bidGradient = nullptr;
    HeatmapGradientEditor *m_askGradient = nullptr;
    QLabel *m_rangeSource = nullptr;
    QDoubleSpinBox *m_sensitivityMin = nullptr;
    QDoubleSpinBox *m_sensitivityMax = nullptr;
    QCheckBox *m_crossfadeOn = nullptr;
    QSpinBox *m_crossfadeMs = nullptr;
    QSlider *m_gammaSlider = nullptr;
    QLabel *m_gammaLabel = nullptr;
    QSlider *m_contrastSlider = nullptr;
    QLabel *m_contrastLabel = nullptr;
    QSlider *m_floorSlider = nullptr;
    QLabel *m_floorLabel = nullptr;
    // Budgets
    QSpinBox *m_gpuCapMiB = nullptr;
    QSpinBox *m_uploadKiB = nullptr;
    QSpinBox *m_decodedMiB = nullptr;
    QSpinBox *m_spanMiB = nullptr;
    QSpinBox *m_ceilingMiB = nullptr;
    // TPO (renderer state, not chart settings)
    QComboBox *m_tpoThemeCombo = nullptr;
    class TpoStyleEditor *m_tpoStyleEditor = nullptr;
};
