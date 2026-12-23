#pragma once
class QFormLayout;
// Chart settings (S6c, S7b): every HeatmapChartSettings field in six tabs
// (Chart, Tick, Look, Budgets, Live, Debug) plus the chart's TPO controls. The
// Chart tab holds the liquidity labels and the candle style. Changes apply
// live through HeatmapSettingsModel::apply (persisted per chart) and the dialog
// follows the model's changed() signal, so Agent API and header changes show here.
// Widgets carry objectNames equal to the setting keys (tests and inspection).
#include "heatmap/HeatmapChartSettings.hpp"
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

class UnifiedGridRenderer;
class QCheckBox;
class QQuickItem;
class QComboBox;
class QDoubleSpinBox;
class QLabel;
class QPushButton;
class QScrollArea;
class QSlider;
class QSpinBox;
class QTabWidget;
class QTableWidget;
namespace heatmap { class HeatmapSettingsModel; }

// Edits one gradient: ordered stops (position 0..1, colour). Emits edited() on a
// user change; stops() may be invalid (the model's S6a validation decides).
class HeatmapGradientEditor : public QWidget {
    Q_OBJECT
public:
    explicit HeatmapGradientEditor(const QString &objectName, QWidget *parent = nullptr);
    void setStops(const std::vector<heatmap::GradientStop> &stops);
    std::vector<heatmap::GradientStop> stops() const;
    QTableWidget *table() const { return table_; }
    void addStop();
    void removeStop();
    void setStopColor(int row, const QString &color); // as the colour picker does
signals:
    void edited();
protected:
    void paintEvent(QPaintEvent *event) override;
private:
    void addRow(double position, const QString &color);
    QTableWidget *table_ = nullptr;
    QPushButton *add_ = nullptr, *remove_ = nullptr;
    bool loading_ = false;
};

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
    QTabWidget *tabs() const { return m_tabs; }
    QString statusText() const;
    // The settings keys each tab owns (its Reset button restores them).
    static QStringList tabKeys(const QString &tab);
    // The size to open at: the saved size if it is a sane QSize (else 600x720),
    // clamped to the screen's available area.
    static QSize restoredSize(const QVariant &saved, const QRect &available);
    // The fixed width a form field gets: 64, 96 or 128 px, a combo wider when its widest
    // choice (text, icon or both) needs it. The dialog sizes every field with it; tests measure.
    static int fieldWidth(QWidget *field);

protected:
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
    void addVolumeControls(QFormLayout *form, QWidget *page);
    QWidget *buildTickTab();
    QWidget *buildLookTab();
    QWidget *buildBudgetsTab();
    QWidget *buildLiveTab();
    QWidget *buildDebugTab();
    QWidget *buildTpoTab();
    QPushButton *resetButton(const QString &tab, QWidget *parent);
    void apply(const QJsonObject &patch, bool persist = true);
    void applyBudgets();
    void showStatus(const QString &text, bool error);
    void logSettings() const;

    heatmap::HeatmapSettingsModel *m_model = nullptr;
    QPointer<UnifiedGridRenderer> m_renderer;
    bool m_loading = false;
    chartheader::TickSelectorState m_tickState;
    ClientTpoConfig m_tpoDefaults;

    QTabWidget *m_tabs = nullptr;
    QScrollArea *m_chartScroll = nullptr;
    QLabel *m_status = nullptr;
    // Chart (S7b labels: chart settings; candle style: renderer state)
    QCheckBox *m_showLabels = nullptr;
    void addFlowControls(QFormLayout*, QWidget*);
    void addTimeZoneRow(QFormLayout*, QWidget*);
    void refreshFlowControls();
    void refreshBubbleStyle();
    std::string bubbleProduct() const;
    class TradeBubbleStyleEditor* m_bubbleStyleEditor = nullptr;
    std::shared_ptr<chart::TradeBubbleStyleStore> m_bubbleStyleStore = std::make_shared<chart::TradeBubbleStyleStore>();
    QComboBox *m_bubblePlacement = nullptr;
    QComboBox *m_tradeMinMode = nullptr;
    QDoubleSpinBox *m_tradeMinNotional = nullptr;
    QCheckBox *m_tradesAboveCandles = nullptr;
    QCheckBox *m_showPriceLine = nullptr;
    QCheckBox *m_crosshair = nullptr;
    QComboBox *m_labelCurrency = nullptr;
    QCheckBox *m_labelCurrencySymbol = nullptr;
    // Advanced: the chart text rule.
    void addTextRuleControls(QFormLayout *, QWidget *);
    QSpinBox *m_textMinPx = nullptr, *m_textMaxPx = nullptr, *m_textPadPx = nullptr;
    QComboBox *m_candleStyle = nullptr;
    QPushButton *m_candleUpColor = nullptr;
    QPushButton *m_candleDownColor = nullptr;
    QPushButton *m_candleWickColor = nullptr;
    QPushButton *m_candleWickAuto = nullptr;
    QSpinBox *m_candleBodyOpacity = nullptr;
    QSpinBox *m_candleBodyFraction = nullptr;
    QSpinBox *m_candleMaxBodyPx = nullptr;
    QSpinBox *m_candleWickWidth = nullptr;
    QWidget *m_candlePreview = nullptr;
    QPointer<QQuickItem> m_volumeAnchor;
    QCheckBox *m_showVolumeBars = nullptr;
    QComboBox *m_volumePlacement = nullptr;
    QSpinBox *m_volumePanePx = nullptr;
    QCheckBox *m_volumeCustomWidth = nullptr;
    QSpinBox *m_volumeBodyFraction = nullptr, *m_volumeMaxBodyPx = nullptr;
    QPushButton *m_volumeUpColor = nullptr, *m_volumeDownColor = nullptr;
    QPushButton *m_volumeUpAuto = nullptr, *m_volumeDownAuto = nullptr;
    QSpinBox *m_volumeBandPercent = nullptr, *m_volumeOpacity = nullptr;
    // Tick
    QComboBox *m_manualTick = nullptr;
    // Look
    QComboBox *m_palette = nullptr;
    QComboBox *m_paperPositionStyle = nullptr;
    QComboBox *m_bubblesOverFootprint = nullptr;
    HeatmapGradientEditor *m_bidGradient = nullptr;
    HeatmapGradientEditor *m_askGradient = nullptr;
    QDoubleSpinBox *m_sensitivityMin = nullptr;
    QDoubleSpinBox *m_sensitivityMax = nullptr;
    QDoubleSpinBox *m_opacity = nullptr;
    QCheckBox *m_smoothZoomOut = nullptr;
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
    // Live
    QSpinBox *m_liveMinInterval = nullptr;
    // Debug
    QCheckBox *m_showTelemetry = nullptr;
    // TPO (renderer state, not chart settings)
    QComboBox *m_tpoThemeCombo = nullptr;
    class TpoStyleEditor *m_tpoStyleEditor = nullptr;
};
