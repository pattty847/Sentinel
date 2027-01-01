#pragma once
// The chart header strip's state and intents (GUI thread). The strip itself is drawn by
// the scene graph in the chart's QQuickView (qml/header/ChartHeader.qml over
// HeaderStrip.qml): it binds to the properties here and calls the invokables; this
// object turns them into the signals the main window and the chart controls handle.
//
// - Setters called by the app (setTimeframeMs, setModeState, setTickSelectorState,
//   setLiquidityRange, setProfileState, setCandleStyle, setPalettePreset,
//   setFootprintOptions, setSymbolText, ...) never emit an intent signal; only user
//   actions do.
// - Menus stay native QMenus (HeaderMenu), popped up under the strip control that opens
//   them: the gear (chart menu), layouts, timeframes, each layer's options menu (the
//   chevron right of its icon: Candles, Heatmap, Footprint, MP) and the complete keyboard
//   menu (Shift+F10), which reaches every one of them. A layer's options are live while the
//   layer is off.
// - Every menu follows one form: a check mark switches one thing, a dot is one choice of
//   several, a submenu's row shows the current choice with its unit, and the last entry opens
//   that feature's section of the settings (settingsSectionRequested).
// - Heatmap and the complete menu share a heatmap tick. The Footprint tick is
//   the effective price per row, either Adaptive or an exact manual price.
// - The liquidity range (the Heatmap menu's slider row) keeps LiquidityRangeScale's
//   values, log mapping and drag and keyboard rules; the slider works in 0..1 track
//   positions through liquidityPress/Move/Release/Cancel/Step.
#include "models/ChartHeaderRules.hpp"
#include "models/ChartInterval.hpp"
#include "models/LiquidityRangeScale.hpp"
#include <QColor>
#include <QObject>
#include <QFuture>
#include <functional>
#include <initializer_list>
#include <QPointer>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVariantList>
#include <cstdint>
#include <utility>
#include <vector>

namespace chart { struct FootprintGrouping; }
class QAction;
class QActionGroup;
class QLabel;
class QMenu;
class QQuickItem;
class QWidget;
class QWidgetAction;
class LiquidityRangeSlider;

class HeaderStripModel final : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString symbol READ symbol NOTIFY symbolChanged)
    Q_PROPERTY(QString symbolToolTip READ symbolToolTip NOTIFY symbolChanged)
    Q_PROPERTY(QVariantList matches READ matches NOTIFY matchesChanged)
    Q_PROPERTY(QString equityStatus READ equityStatus NOTIFY equityStatusChanged)
    Q_PROPERTY(bool waiting READ waiting NOTIFY waitingChanged)
    Q_PROPERTY(QString loadingImage READ loadingImage CONSTANT)
    Q_PROPERTY(bool equity READ equity NOTIFY timeframesChanged)
    Q_PROPERTY(bool searchOpen READ searchOpen NOTIFY searchOpenChanged)
    Q_PROPERTY(QString liveInterval READ liveInterval NOTIFY timeframesChanged)
    Q_PROPERTY(QVariantList timeframes READ timeframes NOTIFY timeframesChanged)
    Q_PROPERTY(QVariantMap unavailableTimeframes READ unavailableTimeframes NOTIFY timeframesChanged)
    Q_PROPERTY(qreal timeframeMs READ timeframeMsValue NOTIFY timeframesChanged)
    Q_PROPERTY(bool candles READ candles NOTIFY modeChanged)
    Q_PROPERTY(bool heatmap READ heatmap NOTIFY modeChanged)
    Q_PROPERTY(bool footprint READ footprint NOTIFY modeChanged)
    Q_PROPERTY(bool profiles READ profiles NOTIFY profilesChanged)
    Q_PROPERTY(QString profileTip READ profileTip NOTIFY profilesChanged)
    Q_PROPERTY(int primaryField READ primaryField NOTIFY modeChanged)
    Q_PROPERTY(bool chartAttached READ chartAttached NOTIFY chartAttachedChanged)
    // The Candles layer icon: the current style's SVG name (candles, candles-hollow, candles-line).
    Q_PROPERTY(QString candlesIcon READ candlesIcon NOTIFY candleStyleChanged)
    Q_PROPERTY(QString candlesMenuTip READ candlesMenuTip NOTIFY candleStyleChanged)
    // The tick's veil warning, marked on the Heatmap chevron (empty: none).
    Q_PROPERTY(QString tickWarning READ tickWarning NOTIFY tickChanged)
    Q_PROPERTY(QString heatmapMenuTip READ heatmapMenuTip NOTIFY optionsChanged)
    Q_PROPERTY(QString footprintMenuTip READ footprintMenuTip NOTIFY optionsChanged)
    Q_PROPERTY(QString footprintStatus READ footprintStatus NOTIFY optionsChanged)
    Q_PROPERTY(QString liquidityStatus READ liquidityStatus NOTIFY optionsChanged)
    Q_PROPERTY(bool showDepthScale READ showDepthScale NOTIFY optionsChanged)
    Q_PROPERTY(QColor bidTint READ bidTint NOTIFY optionsChanged)
    Q_PROPERTY(QColor askTint READ askTint NOTIFY optionsChanged)
    Q_PROPERTY(bool fullscreen READ fullscreen NOTIFY fullscreenChanged)
    Q_PROPERTY(QString fullscreenToolTip READ fullscreenToolTip NOTIFY fullscreenChanged)
    // The pointer mode: true the crosshair, false the regular arrow (the crosshair setting).
    Q_PROPERTY(bool crosshair READ crosshair NOTIFY crosshairChanged)
    // The menu open under a strip control, by its openMenu name (empty: none): its chevron shows it.
    Q_PROPERTY(QString openMenuName READ openMenuName NOTIFY openMenuChanged)
public:
    using TickSelectorState = chartheader::TickSelectorState;
    using ModeState = chartheader::ModeState;
    using ControlVisibility = chartheader::ControlVisibility;
    // The heatmap palettes the Heatmap menu offers (palettePreset).
    static const QStringList &palettes();

    // `iconRoot`: the folder the menus take their icons from (headerIconRoot when empty, the
    // owner's set; a test passes its own).
    explicit HeaderStripModel(QObject *parent = nullptr, const QString &iconRoot = {});
    ~HeaderStripModel() override;

    // The strip item (HeaderStrip.qml) the menus anchor to and the screenshot grabs.
    Q_INVOKABLE void setStrip(QQuickItem *strip);
    QQuickItem *strip() const;
    // A control of the strip by objectName (tests, menu anchors); null when absent.
    QQuickItem *control(const QString &objectName) const;

    // ---- symbol and search
    QString symbol() const { return m_symbol; }
    QString symbolToolTip() const;
    // A programmatic symbol change (no submit).
    void setSymbolText(const QString &symbol);
    QVariantList matches() const { return m_matches; }
    QString equityStatus() const { return m_equityStatus; }
    void setEquityStatus(const QString& text) {
        if (m_equityStatus == text) return;
        m_equityStatus = text;
        emit equityStatusChanged();
    }
    bool waiting() const { return m_waiting; }
    QString loadingImage() const;
    void setWaiting(bool wait) {
        if (m_waiting == wait) return;
        m_waiting = wait;
        emit waitingChanged();
    }
    bool equity() const { return m_equity; }
    std::function<QFuture<QVariantList>(QString)> searchProvider;
    Q_INVOKABLE void lookup(const QString& text);
    bool searchOpen() const { return m_searchOpen; }
    // Opens the field, focused with its text selected (the quick-search command).
    Q_INVOKABLE void openSearch();
    Q_INVOKABLE bool acceptsChartKeys() const;
    Q_INVOKABLE void showShortcuts();
    // Enter in the field: the trimmed, upper-case text becomes the symbol and is submitted.
    Q_INVOKABLE void submitSearch(const QString &text);
    // Escape or focus leaving the field: closes it without submitting.
    Q_INVOKABLE void closeSearch();

    // ---- timeframes
    // Clock values stay numeric. Live labels are distinct string tokens
    // across QML, menu data and keyboard entry, even on a BTC clock chart.
    QVariantList timeframes() const;
    QString liveInterval() const;
    // At most one live selection is active: a tick count or the 1 BTC quantity.
    void setLiveIntervals(bool confirmed, int64_t activeTicks, bool activeVolume = false);
    static QString volumeIntervalLabel() { return QStringLiteral("1 BTC"); }
    Q_INVOKABLE void selectLiveInterval(const QString& token);
    QVariantMap unavailableTimeframes() const;
    int64_t timeframeMs() const { return m_timeframeMs; }
    qreal timeframeMsValue() const { return qreal(m_timeframeMs); }
    void setTimeframeMs(int64_t ms);
    // An empty list serves every timeframe. A current timeframe the server does not
    // serve moves to the first served one (no signal).
    void setAvailableTimeframes(const std::vector<int64_t> &servedTimeframesMs, bool providerOnly = false);
    bool timeframeAvailable(int64_t ms) const;
    static QString timeframeLabel(int64_t ms);
    Q_INVOKABLE void selectTimeframe(qreal ms);
    // Empty on success, including reselecting the current interval.
    Q_INVOKABLE QString submitTimeframe(const QString &entry);

    // ---- layers and mode
    bool candles() const { return m_mode.candles; }
    bool heatmap() const { return m_mode.heatmap; }
    bool footprint() const { return m_mode.footprint; }
    // The heatmap's Extend option (the saved extendHeatmap): owner state, no intent signal.
    bool heatmapExtend() const { return m_heatmapExtend; }
    void setHeatmapExtend(bool on);
    void setProfileState(bool enabled, const QString& measure);
    bool profiles() const { return m_profiles; }
    QString profileMeasureText() const { return m_profileMeasure == QLatin1String("volume") ? "Volume" : "Time"; }
    // The MP squares ("15m", "30m") and session ("day", "week", "month", "sessions") the chart draws.
    void setProfileLook(const QString& squares, const QString& session);
    QString profileSquares() const { return m_profileSquares; }
    QString profileSession() const { return m_profileSession; }
    QString profileSessionText() const {
        if (m_profileSession == QLatin1String("week")) return "Week";
        if (m_profileSession == QLatin1String("month")) return "Month";
        return m_profileSession == QLatin1String("sessions") ? "Sessions" : "Day";
    }
    // The MP naked levels ("off", "poc", "all") the chart draws.
    void setProfileNaked(const QString& naked); // no signal
    QString profileNaked() const { return m_profileNaked; }
    QString profileNakedText() const {
        if (m_profileNaked == QLatin1String("poc")) return "nPOC";
        return m_profileNaked == QLatin1String("all") ? "nPOC+VA" : "Off";
    }
    // The MP options button's tooltip: every current choice of its menu.
    QString profileTip() const;
    void setModeState(const ModeState &mode);
    const ModeState &modeState() const { return m_mode; }
    void setLayerToggleStates(bool heatmapEnabled, bool footprintEnabled);
    bool candlesChecked() const { return m_mode.candles; }
    void setCandlesChecked(bool checked); // no signal
    // The primary layer, as ChartModeController holds it (its PrimaryField values; -1 until
    // the owner seeds it). The strip marks that layer while it is on. Owner state, no signal.
    int primaryField() const { return m_primaryField; }
    void setPrimaryField(int field);
    // Controls available for the active mode.
    ControlVisibility shownControls() const { return chartheader::controlVisibility(m_mode); }
    Q_INVOKABLE void toggleLayer(const QString &layer, bool on);

    // A chart renderer is attached (every chart control and menu acts on it).
    bool chartAttached() const { return m_chartAttached; }
    void setChartAttached(bool attached);

    // ---- tick
    void setTickSelectorState(const TickSelectorState &state);
    const TickSelectorState &tickSelectorState() const { return m_tick; }
    bool tickAvailable() const { return m_tick.enabled; }
    QString tickButtonText() const;
    QString tickWarning() const { return m_tick.indicator; }
    QString tickToolTip() const;
    // The shown preset's text as the tick menu lists it (empty: none).
    QString presetText() const;

    // ---- candle style (0 Candle, 1 Hollow, 2 Line)
    int candleStyle() const { return m_candleStyle; }
    QString candleStyleText() const;
    QString candlesIcon() const;
    QString candlesMenuTip() const;
    void setCandleStyle(int style); // no signal

    // ---- heatmap and footprint options (owner state, no intent signal)
    QString palettePreset() const { return m_palette; }
    void setPalettePreset(const QString &preset);
    void setFootprintOptions(const QString &fill, const QString &intensity, const QString &candle, double dustNotional, bool numbers);
    struct RowChoice { qint64 units, scale; QString price; };
    void setFootprintRows(const chart::FootprintGrouping &rows, const QString &price, const QString &reason, bool opening,
                          const std::vector<RowChoice> &choices = {});
    QString heatmapMenuTip() const;
    QString footprintMenuTip() const;
    QString footprintStatus() const;

    struct DepthScale {
        QString notice;
        QColor bid, ask;
        double factor = 1;
        bool manual = false, fitted = false;
        bool operator==(const DepthScale &) const = default;
    };
    void setDepthScale(const DepthScale &scale);
    QString liquidityStatus() const;
    bool showDepthScale() const { return m_depthScale.notice.isEmpty(); }
    QColor bidTint() const { return m_depthScale.bid; }
    QColor askTint() const { return m_depthScale.ask; }

    // ---- liquidity range (base-asset sizes)
    void setLiquidityRange(double domainLo, double domainHi, double low, double high);
    void setBaseAssetSymbol(const QString &symbol);
    // The units of sizes and of notional amounts ("BTC", "USD"; "quote" when the symbol names none).
    QString baseAsset() const { return m_baseAsset; }
    QString quoteAsset() const;
    const LiquidityRangeScale &liquidityRange() const { return m_range; }
    qreal liqLow() const { return m_range.positionOf(m_range.low()); }
    qreal liqHigh() const { return m_range.positionOf(m_range.high()); }
    QString liqText() const { return m_range.rangeText(m_baseAsset); }
    QString liqTextToolTip() const;
    QString liqToolTip() const { return m_range.toolTip(m_baseAsset); }
    // The slider: handle 0 low, 1 high, -1 the nearer one; positions 0..1.
    void liquidityPress(int handle, qreal position);
    void liquidityMove(qreal position);
    void liquidityRelease(qreal position);
    // The drag ended without a release (the menu closed under it): the value shown so far
    // is the edit, committed as final like a release where the pointer last was. (A chart
    // detach or symbol switch mid-drag instead restores the range at the press: liquidityAbort.)
    void liquidityCancel();
    void liquidityStep(int handle, int direction, bool big);
    // Ends a drag without an edit: the range returns to its value at the press, process-only,
    // nothing persisted (a chart detach, a symbol switch or Escape mid-drag). Emits
    // liquidityDragAborted so the slider drops its press.
    void liquidityAbort();

    // ---- actions
    bool fullscreen() const { return m_fullscreen; }
    QString fullscreenToolTip() const;
    void setFullscreen(bool fullscreen);
    Q_INVOKABLE void toggleFullscreen();
    Q_INVOKABLE void requestScreenshot();
    // ---- pointer mode
    bool crosshair() const { return m_crosshair; }
    void setCrosshair(bool on); // owner state, no intent signal
    // The pointer toggle asks for the crosshair (true) or the arrow (false); ignored without a chart.
    Q_INVOKABLE void selectPointer(bool crosshair);

    // ---- menus
    QMenu *chartMenu() const { return m_chartMenu; }
    QMenu *controlsMenu() const { return m_controlsMenu; }
    // The layer options menus (each layer chevron's).
    QMenu *candlesMenu() const { return m_candlesMenu; }
    QMenu *heatmapMenu() const { return m_heatmapMenu; }
    QMenu *footprintMenu() const { return m_footprintMenu; }
    // MP's options: Measure, Squares, Session and Naked levels as sections of one menu (the
    // complete menu's profile submenus' own actions, shared).
    QMenu *profileMenu() const { return m_profileMenu; }
    QMenu *tickMenu() const { return m_tickMenu; }
    // A menu of the header's graph (gear, complete menu, layer menus and their submenus).
    bool isHeaderMenu(const QMenu *menu) const;
    // The layer menu a name opens ("candles", "heatmap", "footprint", "profile"), refreshed
    // as it would show; null for another name.
    QMenu *layerMenu(const QString &which);
    // Opens a menu under the strip control that asked: "chart", "layouts", "timeframes",
    // or a layer menu ("candles", "heatmap", "footprint", "profile").
    Q_INVOKABLE void openMenu(const QString &which, QQuickItem *anchor);
    QString openMenuName() const { return m_openMenuName; }
    // The complete keyboard menu at the strip's right edge.
    void showControlsMenu();
    void showLayoutsMenu();

signals:
    // Intents (user actions only).
    void symbolSubmitted(const QString &symbol);
    void quickSearchRequested();
    void primaryFieldRequested(int field);
    void heatmapToggled(bool enabled);
    void heatmapExtendToggled(bool enabled);
    void footprintToggled(bool enabled);
    void profilesToggled(bool enabled);
    void profileMeasureSelected(const QString& measure);
    void profileSquaresSelected(const QString& squares);
    void profileSessionSelected(const QString& session);
    void profileNakedSelected(const QString& naked);
    void candlesToggled(bool enabled);
    void intervalSelected(ChartInterval interval);
    void timeframeSelected(qlonglong timeframeMs);
    void candleStyleSelected(int style);
    void palettePresetSelected(const QString &preset);
    // A footprint option and its new value.
    void footprintOptionSelected(const QString &key, const QVariant &value);
    void footprintRowsOpening();
    void footprintStepRequested(qint64 units, qint64 scale);
    void layoutsRequested();
    void liquidityRangeSettingsRequested();
    // A menu's settings entry: "Candles", "Volume", "Heatmap", "Footprint" or "TPO".
    void settingsSectionRequested(const QString &section);
    void volumeSettingsRequested(QQuickItem *anchor);
    void fullscreenToggled();
    void screenshotRequested();
    void crosshairSelected(bool crosshair);
    void tickPresetRequested(qint64 units); // user picked a preset (locks Manual)
    void liquidityRangeEdited(double low, double high, bool final);
    void liquidityDragAborted();
    // The strip moves keyboard focus into the open search field.
    void searchFocusRequested();

    // Property changes.
    void symbolChanged();
    void matchesChanged();
    void equityStatusChanged();
    void waitingChanged();
    void searchOpenChanged();
    void timeframesChanged();
    void modeChanged();
    void chartAttachedChanged();
    void tickChanged();
    void candleStyleChanged();
    void rangeChanged();
    void profilesChanged();
    void optionsChanged(); // a heatmap or footprint option, the tick or the range: the menu tooltips
    void fullscreenChanged();
    void crosshairChanged();
    void openMenuChanged();

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    void buildControlsMenu();
    void buildProfileMenus();
    void buildLayerMenus();
    void buildFootprintMenu();
    void refreshFootprintSteps(const chart::FootprintGrouping &rows, const QString &step, const std::vector<RowChoice> &choices);
    void addRangeRow();
    void refreshControlsMenu();
    void refreshLayerMenus();
    void refreshTickMenu();
    void refreshTickEntry();
    void refreshGearCommands();
    void refreshRangeRow();
    QString rangeMode() const;
    QString dustText(double quote) const;
    void addSettingsEntry(QMenu *menu, const QString &text, const char *name, const QString &section);
    void shareGearEntries(QMenu *into, std::initializer_list<const char *> names);
    void prepareControlsMenu(QMenu *menu);
    void prepareControlsEditor(QWidget *editor);
    void popup(const QString &name, QMenu *menu, QQuickItem *anchor, bool alignRight);
    void setOpenMenu(const QString &name);
    static void handKeyboardTo(QMenu *menu);
    void emitRangeEdit(bool final);
    void emitLayer(int field, bool on);
    void emitFootprint(const char *key, const QVariant &value);

    QPointer<QQuickItem> m_strip;
    QString m_symbol = QStringLiteral("BTC-USD");
    QVariantList m_matches;
    quint64 m_query = 0;
    QString m_equityStatus;
    bool m_waiting = false;
    bool m_equity = false;
    bool m_liveConfirmed = false;
    int64_t m_liveTicks = 0;
    bool m_liveVolume = false;
    bool liveActive() const { return m_liveTicks || m_liveVolume; }
    bool m_searchOpen = false;
    QString timeframeDisabledReason(int64_t ms) const;
    void rebuildTimeframes();
    std::vector<int64_t> m_choices;
    std::vector<int64_t> m_served; // empty: every timeframe is served
    int64_t m_timeframeMs = 1000;
    ModeState m_mode;
    int m_primaryField = -1; // none until the owner seeds it
    bool m_chartAttached = true;
    QString m_iconRoot; // the menus' icon folder (constructor)
    TickSelectorState m_tick;
    bool m_tickSet = false;
    int m_candleStyle = 0;
    bool m_heatmapExtend = false;
    QString m_palette = QStringLiteral("Tide");
    QString m_footprintFill = QStringLiteral("brightness");
    QString m_footprintIntensity = QStringLiteral("bar");
    QString m_footprintCandle = QStringLiteral("spine");
    double m_footprintDust = 2500;
    bool m_footprintNumbers = true;
    QString m_footprintRowsTip;
    QString m_footprintRowsText;
    bool m_footprintRowsAvailable = false;
    DepthScale m_depthScale;
    bool m_profiles = false;
    QString m_profileMeasure = QStringLiteral("time");
    QString m_profileSquares = QStringLiteral("15m");
    QString m_profileSession = QStringLiteral("day");
    QString m_profileNaked = QStringLiteral("off");
    LiquidityRangeScale m_range;
    std::pair<double, double> m_dragStart; // the range at the drag's press (a detach restores it)
    QString m_baseAsset = QStringLiteral("BTC");
    bool m_fullscreen = false;
    bool m_crosshair = true;
    QString m_openMenuName;

    QMenu *m_chartMenu = nullptr;
    QMenu *m_profileMenu = nullptr;
    QMenu *m_controlsMenu = nullptr;
    QMenu *m_candlesMenu = nullptr;
    QMenu *m_heatmapMenu = nullptr;
    QMenu *m_footprintMenu = nullptr;
    QMenu *m_tickMenu = nullptr;
    QMenu *m_paletteMenu = nullptr;
    QMenu *m_dustMenu = nullptr;
    QMenu *m_overlaysMenu = nullptr;
    QMenu *m_labelsMenu = nullptr;
    QMenu *m_layoutsMenu = nullptr;
    QMenu *m_timeframesMenu = nullptr;
    QMenu *m_stylesMenu = nullptr;
    QAction *m_extendAction = nullptr;
    QAction *m_footprintNumbersAction = nullptr;
    QAction *m_footprintRowsAction = nullptr;
    QAction *m_layoutsAction = nullptr;
    QAction *m_quickSearchAction = nullptr;
    QAction *m_screenshotAction = nullptr;
    QAction *m_shortcutsAction = nullptr;
    QAction *m_fullscreenAction = nullptr;
    QAction *m_rangeMenuAction = nullptr;
    QWidgetAction *m_rangeRow = nullptr;
    QPointer<LiquidityRangeSlider> m_rangeSlider;
    QPointer<QLabel> m_rangeTitle;
    QPointer<QLabel> m_rangeLabel;
    bool m_gearRefreshPending = false;
    bool m_dispatchingEditorKey = false;
};
