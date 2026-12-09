#pragma once
// The chart header strip's state and intents (GUI thread). The strip itself is drawn by
// the scene graph in the chart's QQuickView (qml/header/ChartHeader.qml over
// HeaderStrip.qml): it binds to the properties here and calls the invokables; this
// object turns them into the signals the main window and the chart controls handle.
//
// - Setters called by the app (setTimeframeMs, setModeState, setTickSelectorState,
//   setLiquidityRange, setProfileState, setCandleStyle, setSymbolText, ...) never emit an
//   intent signal; only user actions do.
// - Menus stay native QMenus, popped up under the strip control that opens them: the
//   gear (chart menu), layouts, tick, timeframes, candle style, the profile menus,
//   the ">>" overflow (what the strip has no room for) and the complete keyboard menu
//   (Shift+F10). The overflow entries come from the strip's fit, which reports what it
//   moved behind ">>" (setOverflow).
// - The liquidity range keeps LiquidityRangeScale's values, log mapping and drag and
//   keyboard rules; the strip works in 0..1 track positions.
#include "models/ChartHeaderRules.hpp"
#include "models/LiquidityRangeScale.hpp"
#include <QObject>
#include <QPointer>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

class QAction;
class QMenu;
class QQuickItem;
class QWidget;
class LiquidityRangeSlider;
class QLabel;

class HeaderStripModel final : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString symbol READ symbol NOTIFY symbolChanged)
    Q_PROPERTY(QString symbolToolTip READ symbolToolTip NOTIFY symbolChanged)
    Q_PROPERTY(bool searchOpen READ searchOpen NOTIFY searchOpenChanged)
    Q_PROPERTY(QVariantList timeframes READ timeframes CONSTANT)
    Q_PROPERTY(QVariantList unavailableTimeframes READ unavailableTimeframes NOTIFY timeframesChanged)
    Q_PROPERTY(qreal timeframeMs READ timeframeMsValue NOTIFY timeframesChanged)
    Q_PROPERTY(bool candles READ candles NOTIFY modeChanged)
    Q_PROPERTY(bool heatmap READ heatmap NOTIFY modeChanged)
    Q_PROPERTY(bool footprint READ footprint NOTIFY modeChanged)
    Q_PROPERTY(bool heatmapExtend READ heatmapExtend NOTIFY modeChanged)
    Q_PROPERTY(bool profiles READ profiles NOTIFY profilesChanged)
    Q_PROPERTY(QString profileTip READ profileTip NOTIFY profilesChanged)
    Q_PROPERTY(int primaryField READ primaryField NOTIFY modeChanged)
    Q_PROPERTY(bool chartAttached READ chartAttached NOTIFY chartAttachedChanged)
    Q_PROPERTY(bool tickAvailable READ tickAvailable NOTIFY tickChanged)
    Q_PROPERTY(QString tickText READ tickButtonText NOTIFY tickChanged)
    Q_PROPERTY(QString tickWarning READ tickWarning NOTIFY tickChanged)
    Q_PROPERTY(QString tickToolTip READ tickToolTip NOTIFY tickChanged)
    Q_PROPERTY(QString candleStyle READ candleStyleText NOTIFY candleStyleChanged)
    Q_PROPERTY(QString candleStyleToolTip READ candleStyleToolTip NOTIFY candleStyleChanged)
    Q_PROPERTY(qreal liqLow READ liqLow NOTIFY rangeChanged)
    Q_PROPERTY(qreal liqHigh READ liqHigh NOTIFY rangeChanged)
    Q_PROPERTY(QString liqText READ liqText NOTIFY rangeChanged)
    Q_PROPERTY(QString liqSlotText READ liqSlotText NOTIFY rangeChanged)
    Q_PROPERTY(bool liquidityDragging READ liquidityDragging NOTIFY rangeChanged)
    Q_PROPERTY(QString liqTextToolTip READ liqTextToolTip NOTIFY rangeChanged)
    Q_PROPERTY(QString liqToolTip READ liqToolTip NOTIFY rangeChanged)
    Q_PROPERTY(bool fullscreen READ fullscreen NOTIFY fullscreenChanged)
    Q_PROPERTY(QString fullscreenToolTip READ fullscreenToolTip NOTIFY fullscreenChanged)
    Q_PROPERTY(QString headerIconStyle READ headerIconStyle NOTIFY headerIconStyleChanged)
public:
    using TickSelectorState = chartheader::TickSelectorState;
    using ModeState = chartheader::ModeState;
    using ControlVisibility = chartheader::ControlVisibility;

    explicit HeaderStripModel(QObject *parent = nullptr);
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
    bool searchOpen() const { return m_searchOpen; }
    // Opens the field, focused with its text selected (the quick-search command).
    Q_INVOKABLE void openSearch();
    // Enter in the field: the trimmed, upper-case text becomes the symbol and is submitted.
    Q_INVOKABLE void submitSearch(const QString &text);
    // Escape or focus leaving the field: closes it without submitting.
    Q_INVOKABLE void closeSearch();

    // ---- timeframes
    QVariantList timeframes() const;
    QVariantList unavailableTimeframes() const;
    int64_t timeframeMs() const { return m_timeframeMs; }
    qreal timeframeMsValue() const { return qreal(m_timeframeMs); }
    void setTimeframeMs(int64_t ms);
    // An empty list serves every timeframe. A current timeframe the server does not
    // serve moves to the first served one (no signal).
    void setAvailableTimeframes(const std::vector<int64_t> &servedTimeframesMs);
    bool timeframeAvailable(int64_t ms) const;
    static QString timeframeLabel(int64_t ms);
    Q_INVOKABLE void selectTimeframe(qreal ms);

    // ---- layers and mode
    bool candles() const { return m_mode.candles; }
    bool heatmap() const { return m_mode.heatmap; }
    bool footprint() const { return m_mode.footprint; }
    // The heatmap's Extend toggle (the saved extendHeatmap): owner state, no intent signal.
    bool heatmapExtend() const { return m_heatmapExtend; }
    void setHeatmapExtend(bool on);
    void setProfileState(bool enabled, const QString& measure);
    bool profiles() const { return m_profiles; }
    QString profileMeasureText() const { return m_profileMeasure == QLatin1String("volume") ? "Volume" : "Time"; }
    // The MP squares ("15m", "30m") and session ("day", "week", "month", "sessions") the chart draws.
    void setProfileLook(const QString& squares, const QString& session); // no signal
    QString profileSquares() const { return m_profileSquares; }
    QString profileSession() const { return m_profileSession; }
    QString profileSquaresText() const { return m_profileSquares; }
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
    // Controls available for the active mode, including those moved into overflow.
    ControlVisibility shownControls() const { return chartheader::controlVisibility(m_mode); }
    Q_INVOKABLE void toggleLayer(const QString &layer, bool on);

    // A chart renderer is attached (candle style and the profile menus act on it).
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
    QString candleStyleToolTip() const;
    void setCandleStyle(int style); // no signal

    // ---- liquidity range (base-asset sizes)
    void setLiquidityRange(double domainLo, double domainHi, double low, double high);
    void setBaseAssetSymbol(const QString &symbol);
    const LiquidityRangeScale &liquidityRange() const { return m_range; }
    qreal liqLow() const { return m_range.positionOf(m_range.low()); }
    qreal liqHigh() const { return m_range.positionOf(m_range.high()); }
    QString liqText() const { return m_range.rangeText(m_baseAsset); }
    // The widest text the range can show (the strip's fixed slot): eight characters per
    // amount ("0.000235", "<0.0001"), more only when the view's largest end needs them.
    QString liqSlotText() const;
    // A drag in either range slider (the strip's or the overflow menu's): the fit holds.
    bool liquidityDragging() const;
    QString liqTextToolTip() const;
    QString liqToolTip() const { return m_range.toolTip(m_baseAsset); }
    // The strip slider: handle 0 low, 1 high, -1 the nearer one; positions 0..1.
    Q_INVOKABLE void liquidityPress(int handle, qreal position);
    Q_INVOKABLE void liquidityMove(qreal position);
    Q_INVOKABLE void liquidityRelease(qreal position);
    // Qt cancelled the drag (the slider hid under it): the value shown so far is the
    // edit, committed as final like a release where the pointer last was.
    Q_INVOKABLE void liquidityCancel();
    Q_INVOKABLE void liquidityStep(int handle, int direction, bool big);

    // ---- actions
    bool fullscreen() const { return m_fullscreen; }
    QString fullscreenToolTip() const;
    void setFullscreen(bool fullscreen);
    Q_INVOKABLE void toggleFullscreen();
    Q_INVOKABLE void requestScreenshot();

    // ---- layer icons: "colorWhenOn", "monoAmber" or "allColor" (the saved headerIconStyle;
    // owner state, no intent signal)
    QString headerIconStyle() const { return m_headerIconStyle; }
    void setHeaderIconStyle(const QString &style);

    // ---- menus
    QMenu *chartMenu() const { return m_chartMenu; }
    QMenu *controlsMenu() const { return m_controlsMenu; }
    QMenu *overflowMenu() const { return m_overflowMenu; }
    // MP's options: Measure, Squares, Session and Naked levels as sections of one menu (the
    // complete menu's profile submenus' own actions, shared).
    QMenu *profileMenu() const { return m_profileMenu; }
    QMenu *tickMenu() const { return m_tickMenu; }
    // Opens a menu under the strip control that asked: "chart", "layouts", "tick",
    // "timeframes", "candleStyle", "profileMeasure", "profile" (MP's one options menu), "overflow".
    Q_INVOKABLE void openMenu(const QString &which, QQuickItem *anchor);
    // The complete keyboard menu at the strip's right edge.
    void showControlsMenu();
    void showLayoutsMenu();
    // What the strip moved behind ">>" (the strip's fit reports it).
    Q_INVOKABLE void setOverflow(bool candleStyle, bool modeSpecific);
    bool candleStyleInOverflow() const { return m_styleInOverflow; }
    bool modeSpecificInOverflow() const { return m_specificInOverflow; }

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
    void timeframeSelected(qlonglong timeframeMs);
    void candleStyleSelected(int style);
    void layoutsRequested();
    void liquidityRangeSettingsRequested();
    void fullscreenToggled();
    void screenshotRequested();
    void tickPresetRequested(qint64 units); // user picked a preset (locks Manual)
    void liquidityRangeEdited(double low, double high, bool final);
    // The strip moves keyboard focus into the open search field.
    void searchFocusRequested();

    // Property changes.
    void symbolChanged();
    void searchOpenChanged();
    void timeframesChanged();
    void modeChanged();
    void chartAttachedChanged();
    void tickChanged();
    void candleStyleChanged();
    void rangeChanged();
    void profilesChanged();
    void fullscreenChanged();
    void headerIconStyleChanged();

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    void buildControlsMenu();
    void refreshControlsMenu();
    void refreshGearCommands();
    void refreshOverflowMenu();
    void addOverflowRange();
    void prepareControlsMenu(QMenu *menu);
    void prepareControlsEditor(QWidget *editor);
    void popup(QMenu *menu, QQuickItem *anchor, bool alignRight);
    void emitRangeEdit(bool final);
    void emitLayer(int field, bool on);

    QPointer<QQuickItem> m_strip;
    QString m_symbol = QStringLiteral("BTC-USD");
    bool m_searchOpen = false;
    std::vector<int64_t> m_served; // empty: every timeframe is served
    int64_t m_timeframeMs = 1000;
    ModeState m_mode;
    int m_primaryField = -1; // none until the owner seeds it
    bool m_chartAttached = true;
    TickSelectorState m_tick;
    bool m_tickSet = false;
    int m_candleStyle = 0;
    bool m_heatmapExtend = false;
    bool m_profiles = false;
    QString m_profileMeasure = QStringLiteral("time");
    QString m_profileSquares = QStringLiteral("15m");
    QString m_profileSession = QStringLiteral("day");
    QString m_profileNaked = QStringLiteral("off");
    LiquidityRangeScale m_range;
    QString m_baseAsset = QStringLiteral("BTC");
    bool m_fullscreen = false;
    QString m_headerIconStyle = QStringLiteral("colorWhenOn");
    bool m_styleInOverflow = false;
    bool m_specificInOverflow = false;

    QMenu *m_chartMenu = nullptr;
    QMenu *m_profileMenu = nullptr;
    QMenu *m_controlsMenu = nullptr;
    QMenu *m_overflowMenu = nullptr;
    QMenu *m_tickMenu = nullptr;
    QMenu *m_labelsMenu = nullptr;
    QMenu *m_layoutsMenu = nullptr;
    QMenu *m_timeframesMenu = nullptr;
    QMenu *m_stylesMenu = nullptr;
    QAction *m_layoutsAction = nullptr;
    QAction *m_quickSearchAction = nullptr;
    QAction *m_screenshotAction = nullptr;
    QAction *m_fullscreenAction = nullptr;
    QAction *m_rangeMenuAction = nullptr;
    QPointer<LiquidityRangeSlider> m_overflowRangeSlider;
    QPointer<QLabel> m_overflowRangeLabel;
    std::optional<std::pair<double, double>> m_overflowDragStart; // the range when an overflow drag began
    bool m_overflowMenuDirty = false;
    bool m_gearRefreshPending = false;
    bool m_dispatchingEditorKey = false;
};
