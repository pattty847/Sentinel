// Menus pop up under the strip control that opens them; arrows/WASD navigate them
// without taking keystrokes from an active editor (the overflow's range slider).
#include "HeaderStripModel.hpp"
#include "LiquidityRangeSlider.hpp"
#include "../config/TooltipHelp.hpp"
#include "LogString.hpp"
#include "SentinelLogging.hpp"
#include <QAction>
#include <QActionEvent>
#include <QApplication>
#include <QHBoxLayout>
#include <QIcon>
#include <QKeyEvent>
#include <QLabel>
#include <QMenu>
#include <QQuickItem>
#include <QQuickWindow>
#include <QScopedValueRollback>
#include <QTimer>
#include <QVBoxLayout>
#include <QWidgetAction>
#include <QWindow>
#include <algorithm>
#include <functional>

namespace {
constexpr int64_t kTimeframesMs[] = {100, 1000, 60000, 300000, 900000, 3600000, 14400000, 86400000};
constexpr const char *kCandleStyles[] = {"Candle", "Hollow", "Line"};
struct Choice {
    const char *name;
    int id;
};
constexpr Choice kTpoSessions[] = {{"New York", 0}, {"London", 1}, {"Asia", 2}, {"Australia", 3},
                                   {"24H", 4},      {"1W", 5},     {"1M", 6}};
const QString kUnservedTip = QStringLiteral("Not built yet: larger timeframes will be rolled up from 1m");
const QString kNoTickLayer = QStringLiteral("Enable the heatmap or footprint layer to change its tick");

QMenu *menuNamed(QMenu *parent, const QString &title, const char *name) {
    auto *menu = parent->addMenu(title);
    menu->setObjectName(name);
    menu->setToolTipsVisible(true);
    return menu;
}
} // namespace

HeaderStripModel::HeaderStripModel(QObject *parent) : QObject(parent) {
    m_chartMenu = new QMenu;
    m_chartMenu->setObjectName("chartMenu");
    m_chartMenu->setToolTipsVisible(true);
    m_chartMenu->installEventFilter(this);
    connect(m_chartMenu, &QMenu::aboutToShow, this, &HeaderStripModel::refreshGearCommands);

    m_controlsMenu = new QMenu;
    m_controlsMenu->setObjectName("chartControlsMenu");
    m_controlsMenu->setToolTipsVisible(true);
    // Only this menu tree: preserve the gear menu's existing theme policy.
    m_controlsMenu->setStyleSheet("QMenu::item:disabled { color: #8FA3B8; }");
    m_overflowMenu = new QMenu;
    m_overflowMenu->setObjectName("chartOverflowMenu");
    m_overflowMenu->setToolTipsVisible(true);
    connect(m_overflowMenu, &QMenu::aboutToShow, this, &HeaderStripModel::refreshOverflowMenu);
    connect(m_overflowMenu, &QMenu::aboutToHide, this, [this] {
        // aboutToHide fires before isVisible becomes false. Rebuild after the
        // popup closes, outside any editor's mouse/key event handler.
        if (m_overflowMenuDirty) QTimer::singleShot(0, this, &HeaderStripModel::refreshOverflowMenu);
    });

    m_layoutsAction = new QAction("Layouts", this);
    m_layoutsAction->setToolTip("Save, restore or reset a workspace layout");
    m_layoutsAction->setObjectName("chartLayoutsAction");
    m_quickSearchAction = new QAction("Quick Search", this);
    m_quickSearchAction->setToolTip("Focus symbol search");
    m_quickSearchAction->setObjectName("chartQuickSearchAction");
    m_screenshotAction = new QAction("Screenshot", this);
    m_screenshotAction->setToolTip("Save chart screenshot");
    m_screenshotAction->setObjectName("chartScreenshotAction");
    m_fullscreenAction = new QAction(QIcon(":/svg/full_screen.svg"), "Fullscreen", this);
    m_fullscreenAction->setObjectName("chartFullscreenAction");
    m_fullscreenAction->setCheckable(true);
    // F11 is already registered by ShortcutBinder; adding it here would make both
    // shortcuts ambiguous. Window-state changes update this action.
    m_fullscreenAction->setToolTip(fullscreenToolTip());
    connect(m_layoutsAction, &QAction::triggered, this, &HeaderStripModel::layoutsRequested);
    connect(m_quickSearchAction, &QAction::triggered, this, &HeaderStripModel::quickSearchRequested);
    connect(m_fullscreenAction, &QAction::triggered, this, [this] {
        m_fullscreenAction->setChecked(m_fullscreen); // the window's state decides
        emit fullscreenToggled();
    });
    connect(m_screenshotAction, &QAction::triggered, this, &HeaderStripModel::screenshotRequested);
    connect(m_controlsMenu, &QMenu::aboutToShow, this, &HeaderStripModel::refreshControlsMenu);
    connect(&TooltipHelp::instance(), &TooltipHelp::changed, this, &HeaderStripModel::tickChanged);
    buildControlsMenu();
    refreshGearCommands();
}

HeaderStripModel::~HeaderStripModel() {
    // The gear shares its actions with the complete menu: release them first.
    if (m_labelsMenu) m_labelsMenu->clear();
    if (m_layoutsMenu) m_layoutsMenu->clear();
    delete m_overflowMenu;
    delete m_controlsMenu;
    delete m_chartMenu;
}

void HeaderStripModel::setStrip(QQuickItem *strip) { m_strip = strip; }

QQuickItem *HeaderStripModel::strip() const { return m_strip; }

QQuickItem *HeaderStripModel::control(const QString &objectName) const {
    if (!m_strip) return nullptr;
    std::function<QQuickItem *(QQuickItem *)> visit = [&](QQuickItem *item) -> QQuickItem * {
        if (item->objectName() == objectName && item->isVisible()) return item;
        for (auto *child : item->childItems())
            if (auto *found = visit(child)) return found;
        return nullptr;
    };
    return visit(m_strip);
}

// ------------------------------------------------------------- symbol and search
QString HeaderStripModel::symbolToolTip() const {
    // The button can clip a long symbol: its tooltip always names it in full.
    return m_symbol.isEmpty() ? QStringLiteral("Search Symbol") : m_symbol;
}

void HeaderStripModel::setSymbolText(const QString &symbol) {
    if (symbol == m_symbol) return;
    m_symbol = symbol;
    emit symbolChanged();
}

void HeaderStripModel::openSearch() {
    if (!m_searchOpen) {
        m_searchOpen = true;
        emit searchOpenChanged();
    }
    if (m_strip && m_strip->window()) m_strip->window()->requestActivate();
    emit searchFocusRequested();
}

void HeaderStripModel::submitSearch(const QString &text) {
    const QString symbol = text.trimmed().toUpper();
    sLog_App("ui: header symbol submitted symbol=" << sentinel::logging::logString(symbol.toStdString()));
    setSymbolText(symbol);
    closeSearch();
    emit symbolSubmitted(symbol);
}

void HeaderStripModel::closeSearch() {
    if (!m_searchOpen) return;
    m_searchOpen = false;
    emit searchOpenChanged();
}

// ------------------------------------------------------------------ timeframes
QString HeaderStripModel::timeframeLabel(int64_t ms) {
    if (ms < 1000) return QString::number(ms) + "ms";
    if (ms < 60000) return QString::number(ms / 1000) + "s";
    if (ms < 3600000) return QString::number(ms / 60000) + "m";
    if (ms < 86400000) return QString::number(ms / 3600000) + "h";
    return QString::number(ms / 86400000) + "D";
}

QVariantList HeaderStripModel::timeframes() const {
    QVariantList list;
    for (const int64_t ms : kTimeframesMs) list << qreal(ms);
    return list;
}

bool HeaderStripModel::timeframeAvailable(int64_t ms) const {
    return m_served.empty() || std::find(m_served.begin(), m_served.end(), ms) != m_served.end();
}

QVariantList HeaderStripModel::unavailableTimeframes() const {
    QVariantList list;
    for (const int64_t ms : kTimeframesMs)
        if (!timeframeAvailable(ms)) list << qreal(ms);
    return list;
}

void HeaderStripModel::setTimeframeMs(int64_t ms) {
    if (ms == m_timeframeMs || std::find(std::begin(kTimeframesMs), std::end(kTimeframesMs), ms) == std::end(kTimeframesMs))
        return;
    m_timeframeMs = ms;
    emit timeframesChanged();
}

void HeaderStripModel::setAvailableTimeframes(const std::vector<int64_t> &servedTimeframesMs) {
    m_served = servedTimeframesMs;
    if (!timeframeAvailable(m_timeframeMs))
        for (const int64_t ms : kTimeframesMs)
            if (timeframeAvailable(ms)) {
                m_timeframeMs = ms;
                break;
            }
    emit timeframesChanged();
}

void HeaderStripModel::selectTimeframe(qreal value) {
    const auto ms = int64_t(value);
    if (!m_chartAttached || ms == m_timeframeMs || !timeframeAvailable(ms) ||
        std::find(std::begin(kTimeframesMs), std::end(kTimeframesMs), ms) == std::end(kTimeframesMs))
        return;
    m_timeframeMs = ms;
    emit timeframesChanged();
    emit timeframeSelected(qlonglong(ms));
}

// -------------------------------------------------------------- layers and mode
void HeaderStripModel::setModeState(const ModeState &mode) {
    if (mode == m_mode) return;
    m_mode = mode;
    // The overflow lists the active mode's hidden controls (the slider, TPO choices).
    if (m_styleInOverflow || m_specificInOverflow) refreshOverflowMenu();
    emit modeChanged();
    emit tickChanged(); // the tick's availability and tooltip follow the layers
    emit candleStyleChanged();
}

void HeaderStripModel::setLayerToggleStates(bool heatmapEnabled, bool footprintEnabled, bool tpoEnabled,
                                            bool volumeProfileEnabled) {
    sLog_Probe("ui.layers", "header sync heatmap=" << heatmapEnabled << " footprint=" << footprintEnabled
                                                   << " tpo=" << tpoEnabled << " volumeProfile=" << volumeProfileEnabled);
    auto mode = m_mode;
    mode.heatmap = heatmapEnabled;
    mode.footprint = footprintEnabled;
    mode.tpo = tpoEnabled;
    mode.volumeProfile = volumeProfileEnabled;
    setModeState(mode);
}

void HeaderStripModel::setCandlesChecked(bool checked) {
    auto mode = m_mode;
    mode.candles = checked;
    setModeState(mode);
}

void HeaderStripModel::setPrimaryField(int field) {
    if (field == m_primaryField) return;
    m_primaryField = field;
    emit modeChanged();
}

void HeaderStripModel::emitLayer(int field, bool on) {
    switch (field) {
    case 0: emit heatmapToggled(on); break;
    case 1: emit footprintToggled(on); break;
    case 2: emit tpoToggled(on); break;
    case 3: emit volumeProfileToggled(on); break;
    default: return;
    }
    if (on) emit primaryFieldRequested(field);
}

void HeaderStripModel::toggleLayer(const QString &layer, bool on) {
    if (!m_chartAttached) return; // only search, layouts, fullscreen and settings stay live
    sLog_App("ui: header layer=" << layer.toStdString() << " checked=" << on);
    if (layer == QLatin1String("profiles")) { // independent of the primary layer modes
        setProfileState(on, m_profileMeasure);
        emit profilesToggled(on);
        return;
    }
    auto mode = m_mode;
    int field = -2;
    const std::pair<const char *, bool ModeState::*> layers[] = {
        {"candles", &ModeState::candles}, {"heatmap", &ModeState::heatmap}, {"footprint", &ModeState::footprint},
        {"tpo", &ModeState::tpo}, {"volumeProfile", &ModeState::volumeProfile}};
    for (int i = 0; i < 5; ++i)
        if (layer == QLatin1String(layers[i].first)) {
            mode.*layers[i].second = on;
            field = i - 1; // the primary fields: heatmap 0, footprint 1, TPO 2, volume profile 3
        }
    if (field < -1) return; // not a layer
    setModeState(mode);
    if (field < 0) emit candlesToggled(on);
    else emitLayer(field, on);
}

// With no chart attached only symbol search, layouts, fullscreen and settings stay
// live (TOKENS.md): every other strip control and menu entry is disabled, and the
// invokables refuse. A drag in progress commits first.
void HeaderStripModel::setChartAttached(bool attached) {
    if (m_chartAttached == attached) return;
    if (!attached) liquidityCancel();
    // An overflow-slider drag the detach interrupts is ignored (owner decision): the
    // range snaps back to its value at the drag's start, process-only, nothing is
    // persisted, and the drag ends so a later sync is accepted.
    if (!attached && m_overflowRangeSlider && m_overflowRangeSlider->dragging()) {
        m_overflowRangeSlider->dropDrag();
        emit rangeChanged(); // the fit is free again
        if (m_overflowDragStart) {
            const auto [low, high] = *m_overflowDragStart;
            m_overflowDragStart.reset();
            m_range.setValues(low, high);
            m_overflowRangeSlider->setValues(low, high);
            emitRangeEdit(false);
        }
    }
    m_chartAttached = attached;
    if (m_overflowRangeSlider) m_overflowRangeSlider->setEnabled(attached);
    refreshControlsMenu();
    emit chartAttachedChanged();
    emit candleStyleChanged();
}

// ------------------------------------------------------------------------- tick
void HeaderStripModel::setTickSelectorState(const TickSelectorState &state) {
    if (m_tickSet && state == m_tick) return;
    m_tickSet = true;
    m_tick = state;
    emit tickChanged();
}

QString HeaderStripModel::tickButtonText() const {
    return chartheader::tickText(m_tick.shownUnits(), m_tick.priceScale, m_tick.unit);
}

QString HeaderStripModel::presetText() const {
    for (const auto &entry : chartheader::tickPresetEntries(m_tick))
        if (entry.current) return entry.text;
    return {};
}

QString HeaderStripModel::tickToolTip() const {
    // A slot whose layer is off stays in place, disabled, and says why.
    if (!m_mode.tickLayerOn()) return kNoTickLayer;
    if (!m_tick.enabled) return m_tick.disabledReason;
    QString tip = QStringLiteral("Locked tick %1. Presets: what some loaded data can build.")
                      .arg(chartheader::tickText(m_tick.manualUnits, m_tick.priceScale, m_tick.unit));
    if (!m_tick.indicator.isEmpty()) tip += QStringLiteral("\n") + m_tick.indicator;
    // Quiet tooltips keep the live state (the veil indicator); the preset
    // explanation needs learning mode. The strip never elides the tick.
    return TooltipHelp::instance().text(m_tick.indicator, presetText() + QStringLiteral("\n") + tip);
}

// ----------------------------------------------------------------- candle style
QString HeaderStripModel::candleStyleText() const { return QString::fromLatin1(kCandleStyles[m_candleStyle]); }

QString HeaderStripModel::candleStyleToolTip() const {
    return !m_chartAttached ? QStringLiteral("No chart is attached")
           : m_mode.candles ? QStringLiteral("Candle style")
                            : QStringLiteral("Enable candles to change their style");
}

void HeaderStripModel::setCandleStyle(int style) {
    style = std::clamp(style, 0, 2);
    if (style == m_candleStyle) return;
    m_candleStyle = style;
    emit candleStyleChanged();
}

// -------------------------------------------------------------- liquidity range
bool HeaderStripModel::liquidityDragging() const {
    return m_range.dragging() || (m_overflowRangeSlider && m_overflowRangeSlider->dragging());
}

QString HeaderStripModel::liqSlotText() const {
    const auto chars = std::max<qsizetype>(8, LiquidityRangeScale::amountText(m_range.endHi()).size());
    const QString amount(chars, QLatin1Char('0'));
    return amount + QStringLiteral(" \u2013 ") + amount + QStringLiteral(" ") + m_baseAsset;
}

QString HeaderStripModel::liqTextToolTip() const {
    return QStringLiteral("Base-asset size per heatmap cell: %1").arg(liqText());
}

void HeaderStripModel::setLiquidityRange(double domainLo, double domainHi, double low, double high) {
    if (m_range.dragging() || (m_overflowRangeSlider && m_overflowRangeSlider->dragging()))
        return; // The user's drag in either surface owns the handles.
    const bool domain = m_range.setDomain(domainLo, domainHi);
    const bool values = m_range.setValues(low, high);
    if (m_overflowRangeSlider) {
        m_overflowRangeSlider->setDomain(domainLo, domainHi);
        m_overflowRangeSlider->setValues(low, high);
    }
    if (m_overflowRangeLabel) m_overflowRangeLabel->setText(liqText());
    if (m_rangeMenuAction) m_rangeMenuAction->setText(QStringLiteral("Liquidity range: %1...").arg(liqText()));
    if (domain || values) emit rangeChanged();
}

void HeaderStripModel::setBaseAssetSymbol(const QString &symbol) {
    const QString base = symbol.section('-', 0, 0).trimmed().toUpper();
    if (base.isEmpty() || base == m_baseAsset) return;
    m_baseAsset = base;
    if (m_overflowRangeSlider) m_overflowRangeSlider->setBaseUnit(base);
    if (m_overflowRangeLabel) m_overflowRangeLabel->setText(liqText());
    emit rangeChanged();
}

void HeaderStripModel::emitRangeEdit(bool final) {
    if (final) sLog_App("ui: liquidity range low=" << m_range.low() << " high=" << m_range.high());
    if (m_overflowRangeSlider && !m_overflowRangeSlider->dragging()) {
        m_overflowRangeSlider->setDomain(m_range.domainLo(), m_range.domainHi());
        m_overflowRangeSlider->setValues(m_range.low(), m_range.high());
    }
    if (m_overflowRangeLabel) m_overflowRangeLabel->setText(liqText());
    if (m_rangeMenuAction) m_rangeMenuAction->setText(QStringLiteral("Liquidity range: %1...").arg(liqText()));
    emit rangeChanged();
    emit liquidityRangeEdited(m_range.low(), m_range.high(), final);
}

void HeaderStripModel::liquidityPress(int handle, qreal position) {
    if (!m_chartAttached || m_range.dragging()) return;
    if (handle < 0) m_range.press(position);
    else m_range.pressHandle(handle == 0 ? LiquidityRangeScale::Handle::Low : LiquidityRangeScale::Handle::High);
    if (m_range.moveTo(position)) emitRangeEdit(false);
    else emit rangeChanged();
}

void HeaderStripModel::liquidityMove(qreal position) {
    if (m_range.dragging() && m_range.moveTo(position)) emitRangeEdit(false);
}

void HeaderStripModel::liquidityRelease(qreal position) {
    if (!m_range.dragging()) return;
    m_range.moveTo(position);
    m_range.release();
    emitRangeEdit(true);
}

void HeaderStripModel::liquidityCancel() {
    if (!m_range.dragging()) return;
    m_range.release();
    emitRangeEdit(true);
}

void HeaderStripModel::liquidityStep(int handle, int direction, bool big) {
    if (!m_chartAttached) return;
    const auto which = handle == 0 ? LiquidityRangeScale::Handle::Low : LiquidityRangeScale::Handle::High;
    if (m_range.step(which, direction, big)) emitRangeEdit(true);
}

// ------------------------------------------------------------------------- TPO
QString HeaderStripModel::tpoSessionText() const {
    for (const auto &session : kTpoSessions)
        if (session.id == m_tpoSession) return QString::fromLatin1(session.name);
    return {};
}

QString HeaderStripModel::tpoLayoutText() const {
    return m_tpoLayout == QLatin1String("split") ? QStringLiteral("Split") : QStringLiteral("Collapsed");
}

void HeaderStripModel::setTpoState(int sessionType, const QString &layout) {
    const bool knownSession = std::any_of(std::begin(kTpoSessions), std::end(kTpoSessions),
                                          [sessionType](const Choice &session) { return session.id == sessionType; });
    const bool knownLayout = layout == QLatin1String("collapsed") || layout == QLatin1String("split");
    const int session = knownSession ? sessionType : m_tpoSession;
    const QString next = knownLayout ? layout : m_tpoLayout;
    if (session == m_tpoSession && next == m_tpoLayout) return;
    m_tpoSession = session;
    m_tpoLayout = next;
    emit tpoChanged();
}

// --------------------------------------------------------------------- actions
QString HeaderStripModel::fullscreenToolTip() const {
    return m_fullscreen ? QStringLiteral("Exit fullscreen (F11)") : QStringLiteral("Enter fullscreen (F11)");
}

void HeaderStripModel::setFullscreen(bool fullscreen) {
    m_fullscreenAction->setChecked(fullscreen);
    if (m_fullscreen == fullscreen) return;
    m_fullscreen = fullscreen;
    m_fullscreenAction->setToolTip(fullscreenToolTip());
    emit fullscreenChanged();
}

void HeaderStripModel::toggleFullscreen() { emit fullscreenToggled(); }

void HeaderStripModel::requestScreenshot() {
    if (m_chartAttached) emit screenshotRequested();
}

// ------------------------------------------------------------------------ menus
void HeaderStripModel::buildControlsMenu() {
    auto layer = [this](const char *name, const QString &text, const QString &key) {
        QAction *action = m_controlsMenu->addAction(text);
        action->setObjectName(name);
        action->setCheckable(true);
        connect(action, &QAction::triggered, this, [this, key] {
            const ModeState &m = m_mode;
            const bool on = key == "candles" ? m.candles : key == "heatmap" ? m.heatmap : key == "footprint" ? m.footprint
                          : key == "tpo" ? m.tpo : m.volumeProfile;
            toggleLayer(key, !on);
        });
    };
    layer("controlsCandles", "Candles", "candles");
    layer("controlsHeatmap", "Heatmap", "heatmap");
    layer("controlsFootprint", "Footprint", "footprint");
    layer("controlsTpo", "TPO", "tpo");
    auto* profiles = m_controlsMenu->addAction("Profiles (new)");
    profiles->setObjectName("controlsProfiles"); profiles->setCheckable(true);
    connect(profiles, &QAction::triggered, this, [this](bool on) { emit profilesToggled(on); });
    auto* measure = menuNamed(m_controlsMenu, "Profile measure", "controlsProfileMeasure");
    for (const auto& value : {QStringLiteral("time"), QStringLiteral("volume")}) {
        auto* action = measure->addAction(value == "time" ? "Time" : "Volume");
        action->setCheckable(true); action->setData(value);
        connect(action, &QAction::triggered, this, [this, value] { emit profileMeasureSelected(value); });
    }
    layer("controlsVolumeProfile", "Volume profile", "volumeProfile");
    m_controlsMenu->addSeparator();

    m_timeframesMenu = menuNamed(m_controlsMenu, "Timeframe", "controlsTimeframes");
    for (const int64_t ms : kTimeframesMs) {
        QAction *action = m_timeframesMenu->addAction(timeframeLabel(ms));
        action->setObjectName("controlsTimeframe");
        action->setData(qlonglong(ms));
        action->setCheckable(true);
        connect(action, &QAction::triggered, this, [this, ms] { selectTimeframe(qreal(ms)); });
    }
    m_stylesMenu = menuNamed(m_controlsMenu, "Candle style", "controlsCandleStyles");
    for (int i = 0; i < 3; ++i) {
        QAction *action = m_stylesMenu->addAction(kCandleStyles[i]);
        action->setObjectName("controlsCandleStyle");
        action->setData(i);
        action->setCheckable(true);
        connect(action, &QAction::triggered, this, [this, i] {
            setCandleStyle(i);
            emit candleStyleSelected(i);
        });
    }
    m_sessionsMenu = menuNamed(m_controlsMenu, "TPO / volume profile session", "controlsTpoSession");
    for (const auto &session : kTpoSessions) {
        QAction *action = m_sessionsMenu->addAction(session.name);
        action->setData(session.id);
        action->setCheckable(true);
        connect(action, &QAction::triggered, this, [this, id = session.id] {
            sLog_App("ui: header tpo session=" << id);
            setTpoState(id, m_tpoLayout);
            emit tpoSessionSelected(id);
        });
    }
    m_tpoLayoutsMenu = menuNamed(m_controlsMenu, "TPO layout", "controlsTpoLayout");
    for (const auto &[text, id] : {std::pair{"Collapsed", "collapsed"}, std::pair{"Split", "split"}}) {
        QAction *action = m_tpoLayoutsMenu->addAction(text);
        action->setData(QString::fromLatin1(id));
        action->setCheckable(true);
        connect(action, &QAction::triggered, this, [this, layout = QString::fromLatin1(id)] {
            sLog_App("ui: header tpo layout=" << layout.toStdString());
            setTpoState(m_tpoSession, layout);
            emit tpoLayoutSelected(layout);
        });
    }
    m_tickMenu = menuNamed(m_controlsMenu, "Heatmap tick", "controlsTick");
    m_rangeMenuAction = m_controlsMenu->addAction(QStringLiteral("Liquidity range: %1...").arg(liqText()));
    m_rangeMenuAction->setObjectName("controlsLiquidityRange");
    connect(m_rangeMenuAction, &QAction::triggered, this, &HeaderStripModel::liquidityRangeSettingsRequested);
    m_labelsMenu = menuNamed(m_controlsMenu, "Liquidity labels", "controlsLabels");
    m_controlsMenu->addSeparator();
    m_layoutsMenu = menuNamed(m_controlsMenu, "Layouts", "controlsLayouts");
    m_controlsMenu->addAction(m_quickSearchAction);
    m_controlsMenu->addAction(m_fullscreenAction);
    m_controlsMenu->addAction(m_screenshotAction);
    refreshControlsMenu();
}

void HeaderStripModel::refreshControlsMenu() {
    auto action = [this](const char *name) { return m_controlsMenu->findChild<QAction *>(name); };
    // The gear owns these actions and their persisted settings. Refresh them before
    // sharing them; clearing this menu does not delete externally-owned actions,
    // including after the host rebuilds its hooks.
    emit m_chartMenu->aboutToShow();
    m_labelsMenu->clear();
    for (auto *entry : m_chartMenu->actions())
        if (entry->objectName() == QLatin1String("chartMenuLabels")) m_labelsMenu->addAction(entry);
    for (const auto *name : {"chartMenuCurrency", "chartMenuLabelSize"})
        if (auto *menu = m_chartMenu->findChild<QMenu *>(name)) m_labelsMenu->addMenu(menu);
    m_labelsMenu->menuAction()->setEnabled(m_mode.heatmap && !m_labelsMenu->isEmpty());
    m_labelsMenu->menuAction()->setToolTip("Liquidity label visibility, currency and size");
    m_layoutsMenu->clear();
    if (auto *layouts = m_chartMenu->findChild<QMenu *>("chartMenuLayouts"))
        for (auto *entry : layouts->actions()) m_layoutsMenu->addAction(entry);
    m_layoutsMenu->menuAction()->setEnabled(!m_layoutsMenu->isEmpty());
    for (const char *name : {"controlsCandles", "controlsHeatmap", "controlsFootprint", "controlsTpo", "controlsVolumeProfile"})
        action(name)->setEnabled(m_chartAttached);
    m_screenshotAction->setEnabled(m_chartAttached);
    action("controlsCandles")->setChecked(m_mode.candles);
    action("controlsHeatmap")->setChecked(m_mode.heatmap);
    action("controlsFootprint")->setChecked(m_mode.footprint);
    action("controlsTpo")->setChecked(m_mode.tpo);
    action("controlsProfiles")->setChecked(m_profiles);
    action("controlsProfiles")->setEnabled(m_chartAttached);
    auto* measure = m_controlsMenu->findChild<QMenu*>("controlsProfileMeasure");
    measure->setEnabled(m_chartAttached);
    for (auto* entry : measure->actions()) entry->setChecked(entry->data().toString() == m_profileMeasure);
    action("controlsVolumeProfile")->setChecked(m_mode.volumeProfile);
    for (QAction *a : m_timeframesMenu->actions()) {
        const int64_t ms = a->data().toLongLong();
        a->setEnabled(m_chartAttached && timeframeAvailable(ms));
        a->setChecked(ms == m_timeframeMs);
        a->setToolTip(timeframeAvailable(ms) ? QString() : kUnservedTip);
    }
    m_stylesMenu->menuAction()->setEnabled(m_mode.candles && m_chartAttached);
    m_stylesMenu->menuAction()->setToolTip(candleStyleToolTip());
    for (QAction *a : m_stylesMenu->actions()) {
        a->setChecked(a->data().toInt() == m_candleStyle);
        a->setEnabled(m_chartAttached);
    }
    const auto visibility = chartheader::controlVisibility(m_mode);
    for (const auto &[menu, active, tip] : {
             std::tuple{m_sessionsMenu, visibility.tpoSession, QStringLiteral("TPO session (the volume profile follows it)")},
             std::tuple{m_tpoLayoutsMenu, visibility.tpoLayout, QStringLiteral("TPO layout")}}) {
        menu->menuAction()->setEnabled(active && m_chartAttached);
        menu->menuAction()->setToolTip(!active ? "Enable the corresponding chart layer to use this control"
                                       : !m_chartAttached ? "No chart renderer is attached" : tip);
        for (auto *entry : menu->actions()) {
            entry->setChecked(menu == m_sessionsMenu ? entry->data().toInt() == m_tpoSession
                                                     : entry->data().toString() == m_tpoLayout);
            entry->setEnabled(active && m_chartAttached);
        }
    }
    const bool tickOn = m_mode.tickLayerOn();
    m_tickMenu->menuAction()->setEnabled(m_chartAttached && tickOn && m_tick.enabled);
    m_tickMenu->menuAction()->setToolTip(!tickOn ? kNoTickLayer : m_tick.enabled ? m_tick.indicator : m_tick.disabledReason);
    m_tickMenu->clear();
    // Every offered preset, plus a retained current tick that loaded data cannot
    // build: it remains visible and checked, but cannot be selected.
    for (const auto &entry : chartheader::tickPresetEntries(m_tick)) {
        QAction *preset = m_tickMenu->addAction(entry.text);
        preset->setObjectName("controlsTickPreset");
        preset->setData(qlonglong(entry.units));
        preset->setCheckable(true);
        preset->setChecked(entry.current);
        preset->setEnabled(m_chartAttached && entry.offered && !m_tick.offeredUnits.empty());
        preset->setToolTip(entry.toolTip);
        connect(preset, &QAction::triggered, this, [this, units = entry.units] {
            sLog_App("ui: header tick preset units=" << units);
            emit tickPresetRequested(units);
        });
    }
    if (!m_tick.indicator.isEmpty()) {
        m_tickMenu->addSeparator();
        QAction *indicator = m_tickMenu->addAction(m_tick.indicator);
        indicator->setObjectName("controlsTickIndicator");
        indicator->setToolTip(m_tick.indicator);
        indicator->setEnabled(false);
    }
    m_rangeMenuAction->setEnabled(m_mode.heatmap && m_chartAttached);
    m_rangeMenuAction->setText(QStringLiteral("Liquidity range: %1...").arg(liqText()));
    m_rangeMenuAction->setToolTip(QStringLiteral("Edit base-asset cell sizes in Chart settings"));
    prepareControlsMenu(m_controlsMenu);
}

// The controller owns the settings menu and may rebuild it after binding hooks.
// Header-owned commands survive that rebuild and retain their signals.
void HeaderStripModel::refreshGearCommands() {
    if (auto *layouts = m_chartMenu->findChild<QMenu *>("chartMenuLayouts")) {
        // Use the submenu's own action: hiding it and assigning the menu to a second
        // QAction prevents Qt from opening it with the keyboard.
        auto *entry = layouts->menuAction();
        entry->setObjectName("chartLayoutsAction");
        connect(entry, &QAction::triggered, this, &HeaderStripModel::layoutsRequested, Qt::UniqueConnection);
        if (m_chartMenu->actions().contains(m_layoutsAction)) m_chartMenu->removeAction(m_layoutsAction);
    } else if (!m_chartMenu->actions().contains(m_layoutsAction)) {
        m_chartMenu->addAction(m_layoutsAction);
    }
    // The controller's hook action remains addressable for existing callers; the
    // visible Screenshot entry uses the header's signal.
    if (auto *shot = m_chartMenu->findChild<QAction *>("chartMenuScreenshot")) shot->setVisible(false);
    for (auto *command : {m_quickSearchAction, m_screenshotAction})
        if (!m_chartMenu->actions().contains(command)) m_chartMenu->addAction(command);
}

void HeaderStripModel::setOverflow(bool candleStyle, bool modeSpecific) {
    if (candleStyle == m_styleInOverflow && modeSpecific == m_specificInOverflow) return;
    m_styleInOverflow = candleStyle;
    m_specificInOverflow = modeSpecific;
    refreshOverflowMenu();
}

// The ">>" menu lists, in strip order, what the strip has no room for: candle style,
// then the mode-specific group (liquidity range, TPO session, TPO layout).
void HeaderStripModel::refreshOverflowMenu() {
    if (m_overflowMenu->isVisible()) {
        m_overflowMenuDirty = true;
        return; // Never destroy the editor a user is interacting with.
    }
    m_overflowMenuDirty = false;
    refreshControlsMenu();
    m_overflowMenu->clear();
    qDeleteAll(m_overflowMenu->findChildren<QMenu *>(QString(), Qt::FindDirectChildrenOnly));
    auto choices = [this](QMenu *source, bool enabled) {
        auto *menu = menuNamed(m_overflowMenu, source->title(), source->objectName().toLatin1().constData());
        menu->menuAction()->setEnabled(enabled);
        menu->menuAction()->setToolTip(source->menuAction()->toolTip());
        for (auto *entry : source->actions()) menu->addAction(entry);
        connect(menu, &QMenu::aboutToShow, this, &HeaderStripModel::refreshControlsMenu);
    };
    if (m_styleInOverflow) choices(m_stylesMenu, m_stylesMenu->menuAction()->isEnabled());
    const auto visibility = chartheader::controlVisibility(m_mode);
    if (m_specificInOverflow && (visibility.rangeSlider || visibility.tpoSession)) {
        if (!m_overflowMenu->isEmpty()) m_overflowMenu->addSeparator();
        if (visibility.rangeSlider) addOverflowRange();
        if (visibility.tpoSession) choices(m_sessionsMenu, m_sessionsMenu->menuAction()->isEnabled());
        if (visibility.tpoLayout) choices(m_tpoLayoutsMenu, m_tpoLayoutsMenu->menuAction()->isEnabled());
    }
    prepareControlsMenu(m_overflowMenu);
}

void HeaderStripModel::addOverflowRange() {
    auto *row = new QWidget(m_overflowMenu);
    auto *layout = new QVBoxLayout(row);
    layout->addWidget(new QLabel("Liquidity range", row));
    auto *values = new QHBoxLayout;
    layout->addLayout(values);
    auto *slider = new LiquidityRangeSlider(row);
    slider->setObjectName("overflowRangeSlider");
    slider->setFixedSize(120, 22);
    slider->setBaseUnit(m_baseAsset);
    slider->setDomain(m_range.domainLo(), m_range.domainHi());
    slider->setValues(m_range.low(), m_range.high());
    slider->setEnabled(m_chartAttached);
    values->addWidget(slider);
    m_overflowRangeSlider = slider;
    m_overflowDragStart.reset(); // a new editor has no drag
    m_overflowRangeLabel = new QLabel(liqText(), row);
    m_overflowRangeLabel->setObjectName("overflowRangeLabel");
    m_overflowRangeLabel->setToolTip(liqTextToolTip());
    values->addWidget(m_overflowRangeLabel);
    auto *entry = new QWidgetAction(m_overflowMenu);
    entry->setObjectName("overflowLiquidityRange");
    entry->setText("Liquidity range");
    entry->setDefaultWidget(row);
    m_overflowMenu->addAction(entry);
    // Edits take the strip's path: the same values, signal and persistence.
    connect(slider, &LiquidityRangeSlider::rangeEdited, row, [this](double low, double high, bool final) {
        if (!m_chartAttached) return;
        if (!final && !m_overflowDragStart) m_overflowDragStart = std::pair{m_range.low(), m_range.high()};
        if (final) m_overflowDragStart.reset();
        m_range.setValues(low, high);
        emitRangeEdit(final);
    });
}

void HeaderStripModel::popup(QMenu *menu, QQuickItem *anchor, bool alignRight) {
    if (!menu) return;
    if (!anchor) anchor = m_strip;
    QPoint at;
    if (anchor && anchor->window()) {
        const QPointF bottomLeft = anchor->mapToGlobal(QPointF(0, anchor->height()));
        at = bottomLeft.toPoint();
        if (alignRight) at.setX(qRound(anchor->mapToGlobal(QPointF(anchor->width(), 0)).x()) - menu->sizeHint().width());
    }
    menu->popup(at);
}

void HeaderStripModel::openMenu(const QString &which, QQuickItem *anchor) {
    if (which == QLatin1String("chart")) return popup(m_chartMenu, anchor, true);
    if (which == QLatin1String("layouts")) {
        QMenu *layouts = m_chartMenu->findChild<QMenu *>("chartMenuLayouts");
        return popup(layouts, anchor, true);
    }
    if (!m_chartAttached) return; // the rest act on the chart
    if (which == QLatin1String("overflow")) return popup(m_overflowMenu, anchor, false);
    // The submenus of the complete menu, opened on their own.
    refreshControlsMenu();
    if (which == QLatin1String("tick")) return popup(m_tickMenu, anchor, false);
    if (which == QLatin1String("timeframes")) return popup(m_timeframesMenu, anchor, false);
    if (which == QLatin1String("candleStyle")) return popup(m_stylesMenu, anchor, false);
    if (which == QLatin1String("tpoSession")) return popup(m_sessionsMenu, anchor, false);
    if (which == QLatin1String("tpoLayout")) return popup(m_tpoLayoutsMenu, anchor, false);
    if (which == QLatin1String("profileMeasure"))
        return popup(m_controlsMenu->findChild<QMenu *>("controlsProfileMeasure"), anchor, false);
}

void HeaderStripModel::showLayoutsMenu() { openMenu(QStringLiteral("layouts"), control("headerLayouts")); }

void HeaderStripModel::showControlsMenu() {
    QPoint at;
    if (m_strip && m_strip->window())
        at = m_strip->mapToGlobal(QPointF(m_strip->width(), m_strip->height())).toPoint() -
             QPoint(m_controlsMenu->sizeHint().width(), 0);
    m_controlsMenu->popup(at);
    for (QAction *action : m_controlsMenu->actions()) {
        if (action->isVisible() && action->isEnabled() && !action->isSeparator()) {
            m_controlsMenu->setActiveAction(action);
            break;
        }
    }
}

void HeaderStripModel::prepareControlsMenu(QMenu *menu) {
    menu->setFocusPolicy(Qt::StrongFocus);
    menu->installEventFilter(this);
    for (auto *action : menu->actions()) {
        if (action->menu()) prepareControlsMenu(action->menu());
        if (auto *editor = qobject_cast<QWidgetAction *>(action)) prepareControlsEditor(editor->defaultWidget());
    }
}

void HeaderStripModel::prepareControlsEditor(QWidget *editor) {
    if (!editor) return;
    editor->installEventFilter(this);
    for (auto *child : editor->findChildren<QWidget *>()) child->installEventFilter(this);
}

bool HeaderStripModel::eventFilter(QObject *watched, QEvent *event) {
    if (event->type() == QEvent::KeyPress) {
        auto *key = static_cast<QKeyEvent *>(event);
        const bool wasd = key->key() == Qt::Key_W || key->key() == Qt::Key_A || key->key() == Qt::Key_S ||
                          key->key() == Qt::Key_D;
        if (wasd && !(key->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier))) {
            if (qobject_cast<QMenu *>(watched) && m_dispatchingEditorKey) {
                // Cocoa can bubble ignored editor keys to the popup while
                // QApplication's focus widget names a different surface.
                // Consume only that propagation; the editor already handled it.
                key->accept();
                return true;
            }
            if (!qobject_cast<QMenu *>(watched) && !m_dispatchingEditorKey) {
                // These filters are installed only on QWidgetAction editors. Let the
                // actual receiver handle typing/slider input once and shield its
                // ignored WASD keys for the entire synchronous dispatch.
                QScopedValueRollback<bool> dispatch(m_dispatchingEditorKey, true);
                QApplication::sendEvent(watched, event);
                return true;
            }
        }
    }
    if (auto *menu = qobject_cast<QMenu *>(watched); menu && menu != m_chartMenu) {
        if (event->type() == QEvent::ActionAdded) {
            if (auto *editor = qobject_cast<QWidgetAction *>(static_cast<QActionEvent *>(event)->action()))
                prepareControlsEditor(editor->defaultWidget());
        } else if (event->type() == QEvent::Show) {
            // The chart is an embedded QWindow. Explicitly transfer focus after the
            // popup has a native window, including for nested submenus.
            QTimer::singleShot(0, menu, [menu] {
                if (!menu->isVisible() || QApplication::activePopupWidget() != menu) return;
                menu->activateWindow();
                if (auto *window = menu->windowHandle()) window->requestActivate();
                menu->setFocus(Qt::PopupFocusReason);
                if (!menu->activeAction()) {
                    for (auto *action : menu->actions()) {
                        if (action->isVisible() && action->isEnabled() && !action->isSeparator()) {
                            menu->setActiveAction(action);
                            break;
                        }
                    }
                }
            });
        } else if (event->type() == QEvent::KeyPress) {
            auto *key = static_cast<QKeyEvent *>(event);
            auto *focused = QApplication::focusWidget();
            const bool editing = focused && focused != menu && menu->isAncestorOf(focused);
            if (!editing && !(key->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier))) {
                const int arrow = key->key() == Qt::Key_W   ? Qt::Key_Up
                                  : key->key() == Qt::Key_S ? Qt::Key_Down
                                  : key->key() == Qt::Key_A ? Qt::Key_Left
                                  : key->key() == Qt::Key_D ? Qt::Key_Right
                                                            : 0;
                if (arrow) {
                    QKeyEvent navigation(QEvent::KeyPress, arrow, key->modifiers(), QString(), key->isAutoRepeat(),
                                         key->count());
                    QApplication::sendEvent(menu, &navigation);
                    return true;
                }
            }
        }
    }
    if (watched == m_chartMenu && event->type() == QEvent::ActionRemoved && m_labelsMenu) {
        // When host hooks rebuild the gear menu, release shared direct actions before
        // QMenu::clear decides ownership/deletion. Otherwise old labels actions remain
        // associated with the complete menu and survive the rebuild.
        m_labelsMenu->removeAction(static_cast<QActionEvent *>(event)->action());
    }
    if (watched == m_chartMenu && event->type() == QEvent::ActionRemoved && !m_gearRefreshPending) {
        m_gearRefreshPending = true;
        QTimer::singleShot(0, this, [this] {
            m_gearRefreshPending = false;
            refreshGearCommands();
        });
    }
    return QObject::eventFilter(watched, event);
}

void HeaderStripModel::setProfileState(bool enabled, const QString& measure) {
    if (m_profiles == enabled && m_profileMeasure == measure) return;
    m_profiles = enabled; m_profileMeasure = measure;
    refreshControlsMenu();
    emit profilesChanged();
}
