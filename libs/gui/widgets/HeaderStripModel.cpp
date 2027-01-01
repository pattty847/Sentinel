#include <QStandardPaths>
#include "WatchlistDock.hpp"
#include "config/GuiConfigStore.hpp"
#include "datasources/EquityFeed.hpp"
#include "chart/core/ExecutionAxis.hpp"
#include "chart/core/ChartNumberFormat.hpp"
#include "models/ChartInstrument.hpp"
#include <QFutureWatcher>
#include <QDir>
#include <QFileInfo>
// Menus pop up under the strip control that opens them; arrows/WASD navigate them
// without taking keystrokes from an active editor (the Heatmap menu's range slider).
#include "HeaderStripModel.hpp"
#include "mainwindow/ShortcutBinder.h"
#include "LiquidityRangeSlider.hpp"
#include "../config/TooltipHelp.hpp"
#include "LogString.hpp"
#include "SentinelLogging.hpp"
#include "models/LiquidityRangeScale.hpp"
#include "models/ChartTimeframes.hpp"
#include "chart/core/ProfileTimeframes.hpp"
#include "chart/core/FootprintGrouping.hpp"
#include "render/HeaderSvgIcon.hpp"
#include "render/heatmap/HeatmapSettingsStore.hpp"
#include "themes/HeaderMenuStyle.hpp"
#include <QAction>
#include <QActionEvent>
#include <QActionGroup>
#include <cmath>
#include <QApplication>
#include <QHBoxLayout>
#include <QIcon>
#include <QKeyEvent>
#include <QLabel>
#include <QMenu>
#include <QQuickItem>
#include <QQuickWindow>
#include <QScopedValueRollback>
#include <QScreen>
#include <QTimer>
#include <QVBoxLayout>
#include <QWidgetAction>
#include <QWindow>
#include <algorithm>
#include <functional>
#include <iterator>

namespace {
using chartheader::kTimeframesMs;
using chartheader::kCandleStyles;
// The footprint's dust threshold presets (quote); another saved value shows as its own row.
constexpr double kDustPresets[] = {0, 500, 1000, 2500, 10000, 50000};

QMenu *menuNamed(QMenu *parent, const QString &title, const char *name, const QString &tip = {}) {
    auto *menu = new HeaderMenu(title, parent);
    menu->setObjectName(name);
    menu->setToolTipsVisible(true);
    if (!tip.isEmpty()) menu->menuAction()->setToolTip(tip);
    parent->addMenu(menu);
    return menu;
}

// One entry of a choice of several: its saved value, name and what it does.
struct Choice {
    const char *value;
    const char *text;
    const char *tip = "";
};

// A submenu holding one choice of several (radio dots); `pick` gets the chosen value.
QMenu *choiceMenu(QMenu *parent, const char *title, const char *name, const char *tip,
                  std::initializer_list<Choice> choices, const std::function<void(const QString &)> &pick) {
    QMenu *menu = menuNamed(parent, QString::fromUtf8(title), name, QString::fromUtf8(tip));
    auto *group = new QActionGroup(menu);
    for (const Choice &choice : choices) {
        QAction *action = menu->addAction(QString::fromUtf8(choice.text));
        action->setCheckable(true);
        action->setData(QString::fromLatin1(choice.value));
        if (*choice.tip) action->setToolTip(QString::fromUtf8(choice.tip));
        group->addAction(action);
        QObject::connect(action, &QAction::triggered, menu, [pick, value = QString::fromLatin1(choice.value)] { pick(value); });
    }
    return menu;
}

// Marks the entry that holds `current` and names it on the submenu's own row.
void showChoice(QMenu *menu, const QVariant &current) {
    QString name;
    for (QAction *action : menu->actions()) {
        const bool on = action->data() == current;
        action->setChecked(on);
        if (on) name = headerMenuLabel(action);
    }
    setHeaderMenuValue(menu->menuAction(), name);
}

// The text column of a menu with both icons and check marks: Qt adds their columns to the row's
// left padding. The Heatmap menu's slider row starts on it (a test compares the pixels).
constexpr int kIconMenuTextLeft = 55;

// A submenu entry's icon from the owner's set, once its SVG is there (headerMenuIcon is null
// until then; TOKENS.md, Layer menus): Tick and Palette.
void setEntryIcon(QMenu *menu, const char *icon, const QString &root) {
    const QIcon pictured = headerMenuIcon(QString::fromLatin1(icon), root);
    if (pictured.isNull()) return;
    menu->menuAction()->setIcon(pictured);
    menu->menuAction()->setIconVisibleInMenu(true);
}

QMenu *topMenu(const char *name, const QString &title = {}) {
    auto *menu = new HeaderMenu(title);
    menu->setObjectName(name);
    menu->setToolTipsVisible(true);
    return menu;
}
} // namespace

const QStringList &HeaderStripModel::palettes() {
    return heatmap::paletteNames();
}

HeaderStripModel::HeaderStripModel(QObject *parent, const QString &iconRoot)
    : QObject(parent), m_iconRoot(iconRoot.isEmpty() ? headerIconRoot() : iconRoot) {
    m_chartMenu = topMenu("chartMenu");
    m_chartMenu->installEventFilter(this);
    m_chartMenu->setFocusPolicy(Qt::StrongFocus);
    connect(m_chartMenu, &QMenu::aboutToShow, this, &HeaderStripModel::refreshGearCommands);

    m_controlsMenu = topMenu("chartControlsMenu");
    m_profileMenu = topMenu("headerProfileMenu");
    m_candlesMenu = topMenu("headerCandlesMenu");
    m_heatmapMenu = topMenu("headerHeatmapMenu", "Heatmap options");
    m_footprintMenu = topMenu("headerFootprintMenu", "Footprint options");

    m_layoutsAction = new QAction("Layouts", this);
    m_layoutsAction->setToolTip("Save, restore or reset a workspace layout");
    m_layoutsAction->setObjectName("chartLayoutsAction");
    m_quickSearchAction = new QAction("Quick Search", this);
    setHeaderMenuValue(m_quickSearchAction, "/");
    m_quickSearchAction->setToolTip("Focus symbol search");
    m_quickSearchAction->setObjectName("chartQuickSearchAction");
    m_screenshotAction = new QAction("Screenshot", this);
    m_screenshotAction->setToolTip("Save chart PNG and copy the image");
    m_screenshotAction->setObjectName("chartScreenshotAction");
    m_shortcutsAction = new QAction("Keyboard Shortcuts…", this);
    setHeaderMenuValue(m_shortcutsAction, "F12");
    m_shortcutsAction->setObjectName("chartShortcutsAction");
    connect(m_shortcutsAction, &QAction::triggered, this, &HeaderStripModel::showShortcuts);
    m_fullscreenAction = new QAction(QIcon(":/svg/full_screen.svg"), "Fullscreen", this);
    setHeaderMenuValue(m_fullscreenAction, "F11");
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
    buildLayerMenus();
    refreshGearCommands();
}

HeaderStripModel::~HeaderStripModel() {
    // The gear shares its actions with the complete menu: release them first.
    if (m_overlaysMenu) m_overlaysMenu->clear();
    if (m_labelsMenu) m_labelsMenu->clear();
    if (m_layoutsMenu) m_layoutsMenu->clear();
    delete m_candlesMenu;
    delete m_heatmapMenu;
    delete m_footprintMenu;
    delete m_profileMenu;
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
    emit optionsChanged(); // the dust threshold's currency
}

QString HeaderStripModel::quoteAsset() const {
    const QString quote = m_symbol.contains(QLatin1Char('-')) ? m_symbol.section(QLatin1Char('-'), -1).trimmed() : QString();
    return quote.isEmpty() ? QStringLiteral("quote") : quote.toUpper();
}

bool HeaderStripModel::acceptsChartKeys() const {
    return !m_searchOpen && !QApplication::activeModalWidget() && !QApplication::activePopupWidget();
}

void HeaderStripModel::showShortcuts() {
    ShortcutBinder::showReference(qobject_cast<QWidget *>(parent()));
}

void HeaderStripModel::openSearch() {
    if (!m_searchOpen) {
        m_searchOpen = true;
        emit searchOpenChanged();
    }
    if (m_strip && m_strip->window()) m_strip->window()->requestActivate();
    emit searchFocusRequested();
}

QString HeaderStripModel::loadingImage() const {
    const QString file = qEnvironmentVariable("SENTINEL_EQUITY_LOADING_IMAGE",
        QDir(QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation))
            .filePath("Sentinel/avatars/casting.png"));
    return QFileInfo(file).isFile() ? QUrl::fromLocalFile(file).toString() : QString{};
}

static auto localMarkets() {
    auto local = WatchlistDock::cryptoPresets();
    for (const auto& configured : GuiConfigStore::instance().serverConfig().defaultSymbols) {
        const auto pair = QString::fromStdString(configured).trimmed().toUpper();
        if (pair.contains('-') && std::none_of(local.begin(), local.end(),
                [&](const auto& row) { return row.first == pair; }))
            local.append({pair, {}});
    }
    return local;
}

static bool ambiguousBase(const QString& query) {
    const auto local = localMarkets();
    return std::any_of(local.begin(), local.end(), [&](const auto& row) {
        return row.first.section('-', 0, 0) == query;
    });
}

void HeaderStripModel::lookup(const QString& text) {
    const auto id = ++m_query;
    const auto query = text.trimmed().toUpper().left(64);
    m_matches.clear();
    if (!query.isEmpty()) {
        for (const auto& [pair, name] : localMarkets())
            if (pair.contains(query) || name.contains(query, Qt::CaseInsensitive))
                m_matches << QVariantMap{{"symbol", pair}, {"name", name}, {"venue", "Crypto"}};
        if (ambiguousBase(query))
            m_matches << QVariantMap{{"symbol", "EQ:" + query}, {"name", "Exact ticker"}, {"venue", "US"}};
        m_matches << QVariantMap{{"symbol", ""}, {"name", "Searching…"}, {"venue", ""}};
        QTimer::singleShot(250, this, [this, id, query] {
            if (id != m_query) return;
            auto* watcher = new QFutureWatcher<QVariantList>(this);
            connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, id] {
                watcher->deleteLater();
                if (id != m_query) return;
                m_matches.removeLast();
                if (watcher->future().resultCount()) {
                    for (auto row : watcher->result()) {
                        const auto key = row.toMap()["symbol"];
                        auto it = std::find_if(m_matches.begin(), m_matches.end(),
                            [&](const QVariant& v) { return v.toMap()["symbol"] == key; });
                        if (it == m_matches.end()) m_matches << row;
                        else *it = row;
                    }
                    if (m_matches.isEmpty())
                        m_matches << QVariantMap{{"symbol", ""}, {"name", "No results"}, {"venue", ""}};
                } else {
                    m_matches << QVariantMap{{"symbol", ""}, {"name", "Offline · enter exact ticker"}, {"venue", ""}};
                }
                emit matchesChanged();
            });
            watcher->setFuture(searchProvider ? searchProvider(query) : lookupEquities(query));
        });
    }
    emit matchesChanged();
}

void HeaderStripModel::submitSearch(const QString &text) {
    const QString symbol = text.trimmed().toUpper();
    if (ambiguousBase(symbol)) {
        lookup(symbol);
        return;
    }
    sLog_App("ui: header symbol submitted symbol=" << sentinel::logging::logString(symbol.toStdString()));
    setSymbolText(symbol);
    closeSearch();
    emit symbolSubmitted(symbol);
}

void HeaderStripModel::closeSearch() {
    if (!m_searchOpen) return;
    ++m_query;
    m_matches.clear();
    emit matchesChanged();
    m_searchOpen = false;
    emit searchOpenChanged();
}

// ------------------------------------------------------------------ timeframes
QString HeaderStripModel::timeframeLabel(int64_t ms) {
    if (ms == 604800000) return QStringLiteral("1W");
    if (ms == 2592000000LL) return QStringLiteral("1M");
    if (ms < 1000) return QString::number(ms) + "ms";
    if (ms < 60000) return QString::number(ms / 1000) + "s";
    if (ms < 3600000) return QString::number(ms / 60000) + "m";
    if (ms < 86400000) return QString::number(ms / 3600000) + "h";
    return QString::number(ms / 86400000) + "D";
}

namespace {
QString liveToken(int64_t ticks) { return QString::number(ticks) + u'T'; }
}

QString HeaderStripModel::liveInterval() const {
    if (m_liveVolume) return volumeIntervalLabel();
    return m_liveTicks ? liveToken(m_liveTicks) : QString{};
}

void HeaderStripModel::setLiveIntervals(bool confirmed, int64_t activeTicks, bool activeVolume) {
    if (activeVolume) activeTicks = 0;
    if (m_liveConfirmed == confirmed && m_liveTicks == activeTicks && m_liveVolume == activeVolume) return;
    const bool hadTicks = m_liveConfirmed || liveActive();
    const bool active = activeTicks || activeVolume;
    m_liveConfirmed = confirmed;
    if (active && !m_equity) liquidityAbort();
    if (active || liveActive()) m_equity = active;
    m_liveTicks = activeTicks;
    m_liveVolume = activeVolume;
    if (hadTicks != (confirmed || active)) rebuildTimeframes();
    emit timeframesChanged();
}

void HeaderStripModel::selectLiveInterval(const QString& token) {
    if (!m_chartAttached || !m_liveConfirmed) return;
    // A quantity, never a duration or a count of trades.
    if (token == volumeIntervalLabel())
        return emit intervalSelected({ChartInterval::Kind::LiveVolume, ChartInterval::oneBtc});
    for (auto n : ChartInterval::liveSizes) {
        if (token != liveToken(n)) continue;
        // The window commits the selection only after the feed accepts it.
        emit intervalSelected({ChartInterval::Kind::LiveTicks, n});
        return;
    }
}

QVariantList HeaderStripModel::timeframes() const {
    QVariantList list;
    for (const int64_t ms : m_choices) list << qreal(ms);
    if (m_liveConfirmed || liveActive()) {
        for (auto n : ChartInterval::liveSizes) list << liveToken(n);
        list << volumeIntervalLabel();
    }
    return list;
}

bool HeaderStripModel::timeframeAvailable(int64_t ms) const {
    return m_served.empty() || std::find(m_served.begin(), m_served.end(), ms) != m_served.end();
}

QString HeaderStripModel::timeframeDisabledReason(int64_t ms) const {
    if (!timeframeAvailable(ms)) return QStringLiteral("This provider does not serve this timeframe.");
    if ((!m_equity || liveActive()) && m_profiles && !chart::profileSessionFits(m_profileSession.toStdString(), ms))
        return QStringLiteral("A full %1 profile session exceeds the chart limit of %2 bars.")
            .arg(profileSessionText()).arg(heatmap::kMaxChartColumns);
    return {};
}

QVariantMap HeaderStripModel::unavailableTimeframes() const {
    QVariantMap reasons;
    for (const int64_t ms : m_choices) {
        const auto reason = timeframeDisabledReason(ms);
        if (!reason.isEmpty()) reasons.insert(QString::number(ms), reason);
    }
    if (liveActive() && !m_liveConfirmed) {
        const auto waiting = QStringLiteral("Waiting for the BTC-USD subscription.");
        for (auto n : ChartInterval::liveSizes) reasons.insert(liveToken(n), waiting);
        reasons.insert(volumeIntervalLabel(), waiting);
    }
    return reasons;
}

void HeaderStripModel::setTimeframeMs(int64_t ms) {
    if (ms == m_timeframeMs || std::find(m_choices.begin(), m_choices.end(), ms) == m_choices.end())
        return;
    m_timeframeMs = ms;
    emit timeframesChanged();
}

void HeaderStripModel::setAvailableTimeframes(const std::vector<int64_t> &servedTimeframesMs, bool providerOnly) {
    if (providerOnly && !m_equity) liquidityAbort();
    m_equity = providerOnly || liveActive();
    const auto choices = providerOnly ? servedTimeframesMs : std::vector<int64_t>(std::begin(kTimeframesMs), std::end(kTimeframesMs));
    if (choices != m_choices) {
        m_choices = choices;
        rebuildTimeframes();
    }
    m_served = servedTimeframesMs;
    if (!timeframeAvailable(m_timeframeMs))
        for (const int64_t ms : m_choices)
            if (timeframeAvailable(ms)) {
                m_timeframeMs = ms;
                break;
            }
    emit timeframesChanged();
}

QString HeaderStripModel::submitTimeframe(const QString &entry) {
    if (!m_chartAttached || instrument::executionAxis(m_symbol))
        return QStringLiteral("Timeframes are unavailable on this chart.");
    const auto text = entry.trimmed();
    if (m_liveConfirmed) {
        for (auto n : ChartInterval::liveSizes) {
            if (text.toUpper() != liveToken(n)) continue;
            selectLiveInterval(liveToken(n));
            return {};
        }
        // "1 BTC" in full, with or without the space. A bare 1 stays one minute.
        if (text.toUpper().simplified().remove(u' ') == QStringLiteral("1BTC")) {
            selectLiveInterval(volumeIntervalLabel());
            return {};
        }
    }
    for (const auto ms : m_choices) {
        if (!chartheader::matchesTimeframeEntry(text, timeframeLabel(ms))) continue;
        if (const auto reason = timeframeDisabledReason(ms); !reason.isEmpty()) return reason;
        selectTimeframe(qreal(ms));
        return {};
    }
    return QStringLiteral("Choose one of the available timeframes.");
}

void HeaderStripModel::selectTimeframe(qreal value) {
    if (!std::isfinite(value) || value <= 0 || value > 2592000000. || std::floor(value) != value) return;
    const auto ms = int64_t(value);
    if (!m_chartAttached || (!liveActive() && ms == m_timeframeMs) || !timeframeDisabledReason(ms).isEmpty() ||
        std::find(m_choices.begin(), m_choices.end(), ms) == m_choices.end())
        return;
    if (!liveActive()) {
        m_timeframeMs = ms;
        emit timeframesChanged();
    }
    emit intervalSelected(instrument::executionAxis(m_symbol)
        ? ChartInterval{ChartInterval::Kind::Replay, chart::ExecutionAxis::executions(ms)}
        : ChartInterval{ChartInterval::Kind::Clock, ms});
    emit timeframeSelected(qlonglong(ms));
}

// -------------------------------------------------------------- layers and mode
void HeaderStripModel::setModeState(const ModeState &mode) {
    if (mode == m_mode) return;
    m_mode = mode;
    emit modeChanged();
}

void HeaderStripModel::setLayerToggleStates(bool heatmapEnabled, bool footprintEnabled) {
    sLog_Probe("ui.layers", "header sync heatmap=" << heatmapEnabled << " footprint=" << footprintEnabled);
    auto mode = m_mode;
    mode.heatmap = heatmapEnabled;
    mode.footprint = footprintEnabled;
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
    default: return;
    }
    if (on) emit primaryFieldRequested(field);
}

void HeaderStripModel::toggleLayer(const QString &layer, bool on) {
    if (!m_chartAttached || m_equity) return; // only search, layouts, fullscreen and settings stay live
    sLog_App("ui: header layer=" << layer.toStdString() << " checked=" << on);
    if (layer == QLatin1String("profiles")) { // independent of the primary layer modes
        setProfileState(on, m_profileMeasure);
        emit profilesToggled(on);
        return;
    }
    if (layer == QLatin1String("heatmapExtend")) { // a heatmap option, not a layer mode
        setHeatmapExtend(on);
        emit heatmapExtendToggled(on);
        return;
    }
    auto mode = m_mode;
    int field = -2;
    const std::pair<const char *, bool ModeState::*> layers[] = {
        {"candles", &ModeState::candles}, {"heatmap", &ModeState::heatmap}, {"footprint", &ModeState::footprint}};
    for (int i = 0; i < 3; ++i)
        if (layer == QLatin1String(layers[i].first)) {
            mode.*layers[i].second = on;
            field = i - 1; // the primary fields: heatmap 0, footprint 1
        }
    if (field < -1) return; // not a layer
    setModeState(mode);
    if (field < 0) emit candlesToggled(on);
    else emitLayer(field, on);
}

// With no chart attached only symbol search, layouts, fullscreen and settings stay
// live (TOKENS.md): every other strip control and menu entry is disabled, and the
// invokables refuse. A range drag the detach interrupts is ignored (owner decision): the
// range snaps back to its value at the press, process-only, nothing persisted, and the
// drag ends so a later sync is accepted.
void HeaderStripModel::setChartAttached(bool attached) {
    if (m_chartAttached == attached) return;
    if (!attached) liquidityAbort();
    m_chartAttached = attached;
    refreshControlsMenu();
    refreshLayerMenus();
    emit chartAttachedChanged();
}

// ------------------------------------------------------------------------- tick
void HeaderStripModel::setTickSelectorState(const TickSelectorState &state) {
    if (m_tickSet && state == m_tick) return;
    m_tickSet = true;
    m_tick = state;
    refreshTickEntry();
    emit tickChanged();
    emit optionsChanged();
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
    if (!m_tick.enabled) return m_tick.disabledReason;
    QString tip = m_tick.suggested
        ? QStringLiteral("Suggested from the reference price. Select a preset to keep it for this symbol and timeframe.")
        : QStringLiteral("Manual tick for this symbol and timeframe. Presets depend on the loaded data.");
    if (!m_tick.indicator.isEmpty()) tip += QStringLiteral("\n") + m_tick.indicator;
    // Quiet tooltips keep the live state (the veil indicator); the preset
    // explanation needs learning mode.
    return TooltipHelp::instance().text(m_tick.indicator, presetText() + QStringLiteral("\n") + tip);
}

// ----------------------------------------------------------------- candle style
QString HeaderStripModel::candleStyleText() const { return QString::fromLatin1(kCandleStyles[m_candleStyle].name); }

QString HeaderStripModel::candlesIcon() const { return QString::fromLatin1(kCandleStyles[m_candleStyle].icon); }

QString HeaderStripModel::candlesMenuTip() const {
    return QStringLiteral("Candle style: %1").arg(candleStyleText());
}

void HeaderStripModel::setCandleStyle(int style) {
    style = std::clamp(style, 0, 2);
    if (style == m_candleStyle) return;
    m_candleStyle = style;
    showChoice(m_stylesMenu, m_candleStyle);
    emit candleStyleChanged();
}

// ------------------------------------------------- heatmap and footprint options
void HeaderStripModel::setPalettePreset(const QString &preset) {
    if (m_palette == preset) return;
    m_palette = preset;
    refreshLayerMenus();
    emit optionsChanged();
}

void HeaderStripModel::setFootprintOptions(const QString &fill, const QString &intensity, const QString &candle,
                                           double dustNotional, bool numbers) {
    if (m_footprintFill == fill && m_footprintIntensity == intensity && m_footprintCandle == candle &&
        m_footprintDust == dustNotional && m_footprintNumbers == numbers)
        return;
    m_footprintFill = fill;
    m_footprintIntensity = intensity;
    m_footprintCandle = candle;
    m_footprintDust = dustNotional;
    m_footprintNumbers = numbers;
    refreshLayerMenus();
    emit optionsChanged();
}

namespace {
QString rowIssue(chart::FootprintRowIssue issue) {
    using Issue = chart::FootprintRowIssue;
    switch (issue) {
    case Issue::None: return {};
    case Issue::Hidden: return QStringLiteral("Hidden");
    case Issue::Unsupported: return QStringLiteral("Use 1s+");
    case Issue::Loading: return QStringLiteral("Loading");
    case Issue::Unavailable: return QStringLiteral("Unavailable");
    case Issue::Incomplete: return QStringLiteral("Partial");
    case Issue::Empty: return QStringLiteral("No trades");
    case Issue::Outside: return QStringLiteral("Offscreen");
    case Issue::Invalid: return QStringLiteral("Invalid");
    case Issue::Mixed: return QStringLiteral("Mixed sizes");
    case Issue::Incompatible: return QStringLiteral("Grid mismatch");
    case Issue::Capacity: return QStringLiteral("Too many rows");
    }
    return {};
}
} // namespace

namespace {
QString rowPrice(const QString &price) {
    return price.isEmpty() || price.contains(" x") ? price : QStringLiteral("$") + price;
}
} // namespace

void HeaderStripModel::refreshFootprintSteps(const chart::FootprintGrouping &rows, const QString &step,
                                             const std::vector<RowChoice> &choices) {
    auto *menu = m_footprintRowsAction->menu();
    menu->clear();
    delete menu->findChild<QActionGroup *>();
    auto *group = new QActionGroup(menu);
    const auto add = [&](const QString &label, const char *name, qint64 units, qint64 scale, bool checked) {
        auto *action = menu->addAction(label);
        action->setObjectName(name);
        action->setCheckable(true);
        group->addAction(action);
        action->setChecked(checked);
        connect(action, &QAction::triggered, this, [this, units, scale] { emit footprintStepRequested(units, scale); });
        return action;
    };
    auto *adaptive = add("Adaptive", "footprintMenuAdaptive", 0, 1, !rows.fixed);
    adaptive->setToolTip("Group price levels as you zoom so the rows stay readable.");
    if (rows.canLock()) setHeaderMenuValue(adaptive, step);
    menu->addSeparator();
    auto *heading = menu->addAction("Manual · price per row");
    heading->setEnabled(false);
    bool selected = false;
    for (const auto &choice : choices) {
        const bool current = rows.step == chart::FootprintStep{choice.units, choice.scale};
        auto *action = add(rowPrice(choice.price), "footprintMenuManual", choice.units, choice.scale, rows.fixed && current);
        action->setToolTip("Keep this price per row for this symbol and timeframe, even when zooming.");
        selected |= current;
    }
    if (rows.fixed && !selected)
        add(step, "footprintMenuSaved", rows.step.units, rows.step.scale, true)->setEnabled(false);
    if (choices.empty()) heading->setText("Manual · no compatible prices");
}

void HeaderStripModel::setFootprintRows(const chart::FootprintGrouping &rows, const QString &price,
                                        const QString &reason, bool opening, const std::vector<RowChoice> &choices) {
    const bool locked = rows.fixed;
    const auto status = rowIssue(rows.issue);
    const auto step = rowPrice(price);
    if (opening) refreshFootprintSteps(rows, step, choices);
    const auto show = [&](const QString &state, bool showMode = true) {
        QStringList parts;
        if (!step.isEmpty() && (locked || state.isEmpty())) {
            if (showMode) parts << (locked ? QStringLiteral("Manual") : QStringLiteral("Adaptive"));
            parts << step;
        }
        if (!state.isEmpty()) parts << state;
        setHeaderMenuValue(m_footprintRowsAction, parts.join(QStringLiteral(" · ")));
    };
    show(status, status.isEmpty());
    // Retain the exact increment on narrow displays. The submenu shows the mode.
    if (opening && locked && m_footprintMenu->screen()) {
        const int width = m_footprintMenu->screen()->availableGeometry().width();
        const auto tooWide = [&] { return m_footprintMenu->sizeHint().width() > width; };
        if (rows.paused() && tooWide()) show(QStringLiteral("Paused"), false);
        if (rows.issue == chart::FootprintRowIssue::Unavailable && tooWide()) show(QStringLiteral("No data"), false);
        if (tooWide()) show({}, false);
    }
    m_footprintRowsAction->setEnabled(m_chartAttached && (locked || rows.canLock() || !choices.empty()));
    const auto help = QStringLiteral("Adaptive groups prices as you zoom. Choose a manual price to keep each row the same size "
                                     "for this symbol and timeframe. Only whole trade bins can be combined.");
    m_footprintRowsAction->setToolTip(reason.isEmpty() ? help : reason + '\n' + help);
    QString info = status;
    QString tip = locked ? QStringLiteral("\nManual rows at %1").arg(step) : QString{};
    if (!price.isEmpty() && rows.issue != chart::FootprintRowIssue::Mixed && !rows.paused() &&
        (locked || rows.canLock())) {
        info = QStringLiteral("%1/row · %2").arg(step, locked ? "Manual" : "Adaptive");
        if (!status.isEmpty()) info += QStringLiteral(" · ") + status;
        if (!locked) tip = QStringLiteral("\nAdaptive rows currently span %1 each.").arg(step);
    }
    if (!reason.isEmpty()) tip += (locked ? QStringLiteral(". ") : QStringLiteral("\n")) + reason;
    const bool available = rows.issue == chart::FootprintRowIssue::None && !price.isEmpty();
    if (m_footprintRowsTip == tip && m_footprintRowsText == info && m_footprintRowsAvailable == available) return;
    m_footprintRowsAvailable = available;
    m_footprintRowsTip = tip;
    m_footprintRowsText = info;
    emit optionsChanged();
}

QString HeaderStripModel::footprintStatus() const {
    if (m_footprintRowsText.isEmpty()) return {};
    QString text = QStringLiteral("Footprint · ") + m_footprintRowsText;
    if (!m_footprintRowsAvailable) return text;
    text += QStringLiteral(" · Dust < %1 %2").arg(QString::number(chart::kFlowBaseFloor), m_baseAsset);
    if (m_footprintDust > 0) text += QStringLiteral(" or < %1").arg(dustText(m_footprintDust));
    return text;
}

void HeaderStripModel::setDepthScale(const DepthScale &scale) {
    if (m_depthScale == scale) return;
    m_depthScale = scale;
    refreshRangeRow();
    emit optionsChanged();
}

QString HeaderStripModel::rangeMode() const {
    return m_depthScale.manual ? QStringLiteral("Fixed") : m_depthScale.fitted ? QStringLiteral("Auto fit") : QStringLiteral("Fitting");
}

QString HeaderStripModel::liquidityStatus() const {
    if (!showDepthScale()) return m_depthScale.notice;
    const auto level = [this](double base) { return LiquidityRangeScale::amountText(base * m_depthScale.factor); };
    auto text = QStringLiteral("%1–%2 %3 · %4 · Log").arg(level(m_range.low()), level(m_range.high()), m_baseAsset, rangeMode());
    if (m_tick.drawnUnits > 0) {
        const auto drawn = chartheader::tickText(m_tick.drawnUnits, m_tick.priceScale, m_tick.unit);
        text += m_tick.manualUnits > 0 && m_tick.manualUnits != m_tick.drawnUnits
                    ? QStringLiteral(" · Drawn %1/row").arg(drawn)
                    : QStringLiteral(" · Tick ") + drawn;
    }
    return text;
}

void HeaderStripModel::emitFootprint(const char *key, const QVariant &value) {
    if (!m_chartAttached) return;
    sLog_App("ui: header footprint option " << key << "=" << value.toString().toStdString());
    emit footprintOptionSelected(QString::fromLatin1(key), value);
}

QString HeaderStripModel::heatmapMenuTip() const {
    QString tip = QStringLiteral("Heatmap options: tick %1, liquidity %2, %3 palette, extend %4")
                      .arg(tickButtonText(), liqText(), m_palette, m_heatmapExtend ? "on" : "off");
    if (!m_tick.indicator.isEmpty()) tip += QStringLiteral("\n") + m_tick.indicator;
    return tip;
}

QString HeaderStripModel::dustText(double quote) const {
    return quote <= 0 ? QStringLiteral("Off") : LiquidityRangeScale::amountText(quote) + QLatin1Char(' ') + quoteAsset();
}

QString HeaderStripModel::footprintMenuTip() const {
    return QStringLiteral("Footprint options: numbers %1, fill by %2, brightness %3, %4 candle, dust %5")
        .arg(m_footprintNumbers ? "on" : "off",
             m_footprintFill == QLatin1String("both") ? QStringLiteral("brightness and length") : m_footprintFill,
             m_footprintIntensity == QLatin1String("window") ? "across visible window" : "per candle",
             m_footprintCandle == QLatin1String("full") ? "full" : "spine", dustText(m_footprintDust)) + m_footprintRowsTip;
}

// -------------------------------------------------------------- liquidity range
QString HeaderStripModel::liqTextToolTip() const {
    return QStringLiteral("Base-asset size per heatmap cell: %1").arg(liqText());
}

void HeaderStripModel::setLiquidityRange(double domainLo, double domainHi, double low, double high) {
    if (m_range.dragging()) return; // The user's drag owns the handles.
    const bool domain = m_range.setDomain(domainLo, domainHi);
    const bool values = m_range.setValues(low, high);
    if (!domain && !values) return;
    refreshRangeRow();
    emit rangeChanged();
    emit optionsChanged();
}

void HeaderStripModel::setBaseAssetSymbol(const QString &symbol) {
    const QString base = symbol.section('-', 0, 0).trimmed().toUpper();
    if (base.isEmpty() || base == m_baseAsset) return;
    m_baseAsset = base;
    refreshRangeRow();
    emit rangeChanged();
    emit optionsChanged();
}

// The range's value where the menus show it: the Heatmap menu's row and the complete menu's entry.
void HeaderStripModel::refreshRangeRow() {
    if (m_rangeTitle) m_rangeTitle->setText(QStringLiteral("Liquidity range · ") + rangeMode());
    if (m_rangeLabel) {
        m_rangeLabel->setText(liqText());
        m_rangeLabel->setToolTip(liqTextToolTip());
    }
    if (m_rangeMenuAction) setHeaderMenuValue(m_rangeMenuAction, liqText());
}

void HeaderStripModel::emitRangeEdit(bool final) {
    if (final) sLog_App("ui: liquidity range low=" << m_range.low() << " high=" << m_range.high());
    refreshRangeRow();
    emit rangeChanged();
    emit optionsChanged();
    emit liquidityRangeEdited(m_range.low(), m_range.high(), final);
}

void HeaderStripModel::liquidityPress(int handle, qreal position) {
    if (m_equity || !m_chartAttached || m_range.dragging()) return;
    m_dragStart = {m_range.low(), m_range.high()};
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

void HeaderStripModel::liquidityAbort() {
    if (!m_range.dragging()) return;
    m_range.release();
    m_range.setValues(m_dragStart.first, m_dragStart.second);
    emitRangeEdit(false);
    emit liquidityDragAborted();
}

void HeaderStripModel::liquidityStep(int handle, int direction, bool big) {
    if (!m_chartAttached) return;
    const auto which = handle == 0 ? LiquidityRangeScale::Handle::Low : LiquidityRangeScale::Handle::High;
    if (m_range.step(which, direction, big)) emitRangeEdit(true);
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

// The pointer mode: the header's pointer toggle (the crosshair setting).
void HeaderStripModel::setCrosshair(bool on) {
    if (m_crosshair == on) return;
    m_crosshair = on;
    emit crosshairChanged();
}

void HeaderStripModel::selectPointer(bool crosshair) {
    if (!m_chartAttached || crosshair == m_crosshair) return;
    setCrosshair(crosshair);
    emit crosshairSelected(crosshair);
}

// ------------------------------------------------------------------------ menus
void HeaderStripModel::buildControlsMenu() {
    auto layer = [this](const char *name, const QString &text, const QString &key) {
        QAction *action = m_controlsMenu->addAction(text);
        action->setObjectName(name);
        action->setCheckable(true);
        connect(action, &QAction::triggered, this, [this, key] {
            const ModeState &m = m_mode;
            const bool on = key == "candles" ? m.candles : key == "heatmap" ? m.heatmap : m.footprint;
            toggleLayer(key, !on);
        });
    };
    layer("controlsCandles", "Candles", "candles");
    layer("controlsHeatmap", "Heatmap", "heatmap");
    layer("controlsFootprint", "Footprint", "footprint");
    auto* profiles = m_controlsMenu->addAction("Market profile");
    profiles->setObjectName("controlsProfiles"); profiles->setCheckable(true);
    connect(profiles, &QAction::triggered, this, [this](bool on) { emit profilesToggled(on); });
    m_controlsMenu->addSeparator();

    m_timeframesMenu = menuNamed(m_controlsMenu, "Timeframe", "controlsTimeframes");
    m_choices.assign(std::begin(kTimeframesMs), std::end(kTimeframesMs));
    rebuildTimeframes();
    // The candle styles: also the Candles layer menu's entries (shared actions).
    m_stylesMenu = menuNamed(m_controlsMenu, "Candle style", "controlsCandleStyles");
    auto *styles = new QActionGroup(m_stylesMenu);
    for (int i = 0; i < int(std::size(kCandleStyles)); ++i) {
        QAction *action = m_stylesMenu->addAction(headerMenuIcon(QString::fromLatin1(kCandleStyles[i].icon), m_iconRoot),
                                                  kCandleStyles[i].name);
        action->setObjectName("controlsCandleStyle");
        action->setData(i);
        action->setCheckable(true);
        action->setIconVisibleInMenu(true);
        styles->addAction(action);
        connect(action, &QAction::triggered, this, [this, i] {
            if (!m_chartAttached) return;
            sLog_App("ui: header candle style=" << kCandleStyles[i].name);
            setCandleStyle(i);
            emit candleStyleSelected(i);
        });
    }
    m_controlsMenu->addMenu(m_heatmapMenu);
    m_controlsMenu->addMenu(m_footprintMenu);
    buildProfileMenus();
    m_controlsMenu->addSeparator();

    // One tick menu: the heatmap's and the footprint's (the footprint bins on it).
    m_tickMenu = menuNamed(m_controlsMenu, "Tick size", "controlsTick");
    setEntryIcon(m_tickMenu, "tick", m_iconRoot);
    // Opened from any of its three parents, the tick lists the presets of the moment.
    connect(m_tickMenu, &QMenu::aboutToShow, this, &HeaderStripModel::refreshTickMenu);
    m_rangeMenuAction = m_controlsMenu->addAction(QStringLiteral("Liquidity range…"));
    m_rangeMenuAction->setObjectName("controlsLiquidityRange");
    connect(m_rangeMenuAction, &QAction::triggered, this, &HeaderStripModel::liquidityRangeSettingsRequested);
    refreshRangeRow();
    // The gear's own entries, shared (shareGearEntries).
    m_overlaysMenu = menuNamed(m_controlsMenu, "Overlays", "controlsOverlays", "Trade bubbles, the order book ladder and wall radar");
    m_labelsMenu = menuNamed(m_controlsMenu, "Liquidity labels", "controlsLabels", "Liquidity label visibility, currency and size");
    m_controlsMenu->addSeparator();
    m_layoutsMenu = menuNamed(m_controlsMenu, "Layouts", "controlsLayouts");
    m_controlsMenu->addAction(m_quickSearchAction);
    m_controlsMenu->addAction(m_fullscreenAction);
    m_controlsMenu->addAction(m_screenshotAction);
    m_controlsMenu->addAction(m_shortcutsAction);
    refreshControlsMenu();
}

// The MP choices: submenus of the complete menu, and the same entries as sections of the
// strip's one MP menu. refreshControlsMenu disables them while no chart is attached.
void HeaderStripModel::buildProfileMenus() {
    const auto choices = [this](const char *title, const char *name, const char *tip, std::initializer_list<Choice> entries,
                                void (HeaderStripModel::*selected)(const QString &)) {
        choiceMenu(m_controlsMenu, title, name, tip, entries, [this, selected](const QString &value) {
            sLog_App("ui: header profile choice=" << value.toStdString());
            emit (this->*selected)(value);
        });
    };
    choices("Profile measure", "controlsProfileMeasure", "What makes a price row longer: time spent there or volume traded there",
            {{"time", "Time", "A square for each period that traded at the price (TPO)"},
             {"volume", "Volume", "The volume traded at the price"}},
            &HeaderStripModel::profileMeasureSelected);
    choices("Profile squares", "controlsProfileSquares", "How much time one profile square covers",
            {{"15m", "15 min"}, {"30m", "30 min"}}, &HeaderStripModel::profileSquaresSelected);
    choices("Profile session", "controlsProfileSession",
            "The time each profile covers. Day and Week also switch the chart to 15m and 4h bars when the server has them.",
            {{"day", "Day", "Midnight to midnight in the chart time zone, with 15m bars"},
             {"week", "Week", "From Monday midnight in the chart time zone, with 4h bars"},
             {"month", "Month", "The calendar month in the chart time zone"},
             {"sessions", "Sessions", "Each day split into Asia, London and New York"}},
            &HeaderStripModel::profileSessionSelected);
    choices("Naked levels", "controlsProfileNaked", "Levels of finished profiles that price has not traded at since",
            {{"off", "Off"}, {"poc", "nPOC", "Naked point of control: the longest row of a finished profile"},
             {"all", "nPOC+VA", "The point of control and both edges of the value area"}},
            &HeaderStripModel::profileNakedSelected);
    // A section the owner's icon set draws (resources/icons/header) carries its colour icon.
    struct Section { const char* title; const char* menu; const char* icon; };
    for (const auto& [title, name, icon] : {Section{"Measure", "controlsProfileMeasure", nullptr},
                                            Section{"Squares", "controlsProfileSquares", "squares"},
                                            Section{"Session", "controlsProfileSession", "sessions"},
                                            Section{"Naked levels", "controlsProfileNaked", "naked-levels"}}) {
        if (!m_profileMenu->isEmpty()) m_profileMenu->addSeparator();
        auto* heading = addHeaderMenuHeading(m_profileMenu, QString::fromLatin1(title), "headerProfileMenuSection");
        if (icon) {
            // The heading is a disabled row: its icon draws dimmed (iconOffOpacity), as its text3 title.
            heading->setIcon(headerMenuIcon(QString::fromLatin1(icon), m_iconRoot));
            heading->setIconVisibleInMenu(true);
        }
        for (auto* action : m_controlsMenu->findChild<QMenu*>(name)->actions()) m_profileMenu->addAction(action);
    }
    addSettingsEntry(m_profileMenu, "Market profile settings…", "profileMenuSettings", "TPO");
    prepareControlsMenu(m_profileMenu); // popup focus handoff and W/S like every strip menu
}

// The last entry of a layer's menu: its section of the chart settings, chart attached or not.
void HeaderStripModel::addSettingsEntry(QMenu *menu, const QString &text, const char *name, const QString &section) {
    QAction *entry = menu->addAction(text);
    entry->setObjectName(name);
    connect(entry, &QAction::triggered, this, [this, section] { emit settingsSectionRequested(section); });
    if (menu->actions().size() == 1 || menu->actions().at(menu->actions().size() - 2)->objectName().endsWith("Settings")) return;
    menu->insertSeparator(entry);
}

// Each layer chevron's menu. Entries are shared where another menu offers the same choice
// (the candle styles, the tick), so a pick anywhere shows everywhere.
void HeaderStripModel::buildLayerMenus() {
    for (auto *style : m_stylesMenu->actions()) m_candlesMenu->addAction(style);
    addSettingsEntry(m_candlesMenu, "Candle settings…", "candlesMenuSettings", "Candles");
    addSettingsEntry(m_candlesMenu, "Volume settings…", "volumeMenuSettings", "Volume");

    m_extendAction = m_heatmapMenu->addAction(headerMenuIcon("extend", m_iconRoot), "Extend to price axis");
    m_extendAction->setObjectName("heatmapMenuExtend");
    m_extendAction->setCheckable(true);
    m_extendAction->setIconVisibleInMenu(true);
    m_extendAction->setToolTip("Draw the newest book column forward from the live edge to the price axis");
    connect(m_extendAction, &QAction::triggered, this, [this] { toggleLayer("heatmapExtend", !m_heatmapExtend); });
    m_heatmapMenu->addMenu(m_tickMenu);
    m_heatmapMenu->addSeparator();
    addRangeRow();
    m_heatmapMenu->addSeparator();
    m_paletteMenu = menuNamed(m_heatmapMenu, "Palette", "heatmapMenuPalette",
                              "Bid and ask colours, from low to high liquidity. Custom uses the gradients in Heatmap settings.");
    setEntryIcon(m_paletteMenu, "palette", m_iconRoot);
    auto *palettes = new QActionGroup(m_paletteMenu);
    for (const QString &preset : HeaderStripModel::palettes()) {
        QAction *action = m_paletteMenu->addAction(preset);
        action->setObjectName("heatmapMenuPalettePreset");
        action->setData(preset);
        action->setCheckable(true);
        palettes->addAction(action);
        connect(action, &QAction::triggered, this, [this, preset] {
            if (!m_chartAttached) return;
            sLog_App("ui: header palette=" << preset.toStdString());
            setPalettePreset(preset);
            emit palettePresetSelected(preset);
        });
    }
    addSettingsEntry(m_heatmapMenu, "Heatmap settings…", "heatmapMenuSettings", "Heatmap");
    buildFootprintMenu();

    for (QMenu *menu : {m_candlesMenu, m_heatmapMenu, m_footprintMenu}) {
        connect(menu, &QMenu::aboutToShow, this, [this] {
            refreshControlsMenu();
            refreshLayerMenus();
        });
        prepareControlsMenu(menu);
    }
    refreshLayerMenus();
}

void HeaderStripModel::buildFootprintMenu() {
    m_footprintNumbersAction = m_footprintMenu->addAction("Numbers");
    m_footprintNumbersAction->setObjectName("footprintMenuNumbers");
    m_footprintNumbersAction->setCheckable(true);
    m_footprintNumbersAction->setToolTip("Print bid and ask sizes when every number in view fits. A blank side can be untraded, "
                                         "under the dust threshold or missing data.");
    connect(m_footprintNumbersAction, &QAction::triggered, this,
            [this] { emitFootprint("footprintNumbers", !m_footprintNumbers); });
    auto *rows = menuNamed(m_footprintMenu, "Tick size", "footprintMenuRows");
    setEntryIcon(rows, "tick", m_iconRoot);
    m_footprintRowsAction = rows->menuAction();
    m_footprintRowsAction->setObjectName("footprintMenuRows");
    m_footprintRowsAction->setEnabled(false);
    connect(m_footprintMenu, &QMenu::aboutToShow, this, &HeaderStripModel::footprintRowsOpening);
    m_footprintMenu->addSeparator();
    const auto choices = [this](const char *title, const char *name, const char *key, const char *tip,
                                std::initializer_list<Choice> entries) {
        choiceMenu(m_footprintMenu, title, name, tip, entries, [this, key](const QString &value) { emitFootprint(key, value); });
    };
    choices("Fill", "footprintMenuFill", "footprintFill", "How a cell shows the volume traded at its price",
            {{"brightness", "Brightness", "The stronger the colour, the more volume"},
             {"length", "Profile (length)", "A bar for each price, bid to the left and ask to the right. The largest single side in the "
                                            "whole candle, prices outside the view included, fills its half. Narrow candles use brightness."},
             {"both", "Both", "Profile bars that are also brighter where more traded"}});
    choices("Brightness scale", "footprintMenuIntensity", "footprintIntensity",
            "What full brightness stands for. Profile bar lengths always compare prices within one candle.",
            {{"bar", "Per candle", "The largest volume in each candle, so every candle shows its own shape"},
             {"window", "Visible window", "The largest volume in view, so candles compare with each other"}});
    choices("Candle", "footprintMenuCandle", "footprintCandle", "How the candle is drawn with its cells",
            {{"spine", "Spine", "A narrow candle at the left of the cells, clear of the numbers"},
             {"full", "Full candle", "The style chosen in the Candles menu"}});
    m_dustMenu = menuNamed(m_footprintMenu, "Dust threshold", "footprintMenuDust");
    auto *dust = new QActionGroup(m_dustMenu);
    for (const double quote : kDustPresets) {
        QAction *action = m_dustMenu->addAction(dustText(quote));
        action->setCheckable(true);
        action->setData(quote);
        dust->addAction(action);
        connect(action, &QAction::triggered, this, [this, quote] { emitFootprint("footprintDustNotional", quote); });
    }
    // A saved value that is no preset (the settings dialog takes any): shown, checked, not a choice.
    QAction *other = m_dustMenu->addAction(QString());
    other->setObjectName("footprintMenuDustOther");
    other->setCheckable(true);
    other->setEnabled(false);
    dust->addAction(other);
    addSettingsEntry(m_footprintMenu, "Footprint settings…", "footprintMenuSettings", "Footprint");
}

// The Heatmap menu's liquidity range: the strip slider's row, a title over the slider and
// its value. Keyboard focus reaches the slider when the row becomes current.
void HeaderStripModel::addRangeRow() {
    auto *row = new QWidget(m_heatmapMenu);
    row->setObjectName("heatmapMenuRangeRow");
    auto *layout = new QVBoxLayout(row);
    layout->setContentsMargins(kIconMenuTextLeft, 4, 14, 6);
    layout->setSpacing(4);
    m_rangeTitle = new QLabel(row);
    m_rangeTitle->setObjectName("heatmapMenuRangeTitle");
    m_rangeTitle->setToolTip("Auto fit takes the liquidity in view once for each symbol. Moving a handle fixes the range; "
                             "Heatmap settings can fit it again.");
    layout->addWidget(m_rangeTitle);
    auto *values = new QHBoxLayout;
    values->setSpacing(10);
    layout->addLayout(values);
    m_rangeSlider = new LiquidityRangeSlider(this, row);
    values->addWidget(m_rangeSlider);
    m_rangeLabel = new QLabel(liqText(), row);
    m_rangeLabel->setObjectName("heatmapMenuRangeText");
    m_rangeLabel->setToolTip(liqTextToolTip());
    m_rangeLabel->setStyleSheet(QStringLiteral("color: %1;").arg(headertokens::text2().name()));
    values->addWidget(m_rangeLabel);
    values->addStretch(1);
    row->setFocusPolicy(Qt::StrongFocus);
    row->setFocusProxy(m_rangeSlider);
    m_rangeRow = new LiquidityRangeRow(m_heatmapMenu, m_rangeSlider);
    m_rangeRow->setObjectName("heatmapMenuLiquidityRange");
    m_rangeRow->setText("Liquidity range");
    m_rangeRow->setDefaultWidget(row);
    m_rangeSlider->setRow(m_rangeRow);
    m_heatmapMenu->addAction(m_rangeRow);
    refreshRangeRow();
}

void HeaderStripModel::refreshLayerMenus() {
    if (!m_extendAction) return; // still building
    m_extendAction->setChecked(m_heatmapExtend);
    m_extendAction->setEnabled(m_chartAttached);
    m_rangeRow->setEnabled(m_chartAttached);
    refreshRangeRow();
    m_paletteMenu->menuAction()->setEnabled(m_chartAttached);
    showChoice(m_paletteMenu, m_palette);
    m_footprintNumbersAction->setChecked(m_footprintNumbers);
    m_footprintNumbersAction->setEnabled(m_chartAttached);
    for (const auto &[name, current] : {std::pair<const char *, const QString *>{"footprintMenuFill", &m_footprintFill},
                                        {"footprintMenuIntensity", &m_footprintIntensity},
                                        {"footprintMenuCandle", &m_footprintCandle}}) {
        auto *menu = m_footprintMenu->findChild<QMenu *>(name);
        menu->menuAction()->setEnabled(m_chartAttached);
        showChoice(menu, *current);
    }
    m_dustMenu->menuAction()->setEnabled(m_chartAttached);
    setHeaderMenuValue(m_dustMenu->menuAction(), dustText(m_footprintDust));
    m_dustMenu->menuAction()->setToolTip(
        QStringLiteral("Hide the number of a side worth less than this (size × price, in %1). Its colour stays and totals do not "
                       "change. Candles too narrow to split into bid and ask hide the whole row instead. Sizes under 0.01 %2 "
                       "never print, even with this off.").arg(quoteAsset(), m_baseAsset));
    auto *other = m_dustMenu->findChild<QAction *>("footprintMenuDustOther");
    QAction *next = nullptr; // the first larger preset: another value sits before it
    bool preset = false;
    for (QAction *a : m_dustMenu->actions()) {
        if (a == other) continue;
        const double quote = a->data().toDouble();
        a->setText(dustText(quote));
        a->setChecked(quote == m_footprintDust);
        preset = preset || quote == m_footprintDust;
        if (!next && quote > m_footprintDust) next = a;
    }
    other->setVisible(!preset);
    other->setText(dustText(m_footprintDust) + QStringLiteral(" (current)"));
    if (!preset) {
        other->setChecked(true);
        m_dustMenu->insertAction(next, other);
    }
}

void HeaderStripModel::refreshControlsMenu() {
    auto action = [this](const char *name) { return m_controlsMenu->findChild<QAction *>(name); };
    // The gear owns these actions and their persisted settings. Refresh them before
    // sharing them; clearing this menu does not delete externally-owned actions,
    // including after the host rebuilds its hooks.
    emit m_chartMenu->aboutToShow();
    if (auto *flow = m_chartMenu->findChild<QMenu *>("chartMenuOrderFlow"))
        if (!m_controlsMenu->actions().contains(flow->menuAction()))
            m_controlsMenu->insertMenu(m_overlaysMenu->menuAction(), flow);
    shareGearEntries(m_overlaysMenu, {"chartMenuTrades", "chartMenuTradeSize", "chartMenuLadder", "chartMenuLadderWidth",
                                      "chartMenuWallRadar", "chartMenuWallMultiple"});
    m_overlaysMenu->menuAction()->setEnabled(!m_equity && m_chartAttached && !m_overlaysMenu->isEmpty());
    shareGearEntries(m_labelsMenu, {"chartMenuLabels", "chartMenuCurrency", "chartMenuLabelSize"});
    m_labelsMenu->menuAction()->setEnabled(!m_equity && m_mode.heatmap && !m_labelsMenu->isEmpty());
    const auto *labels = m_chartMenu->findChild<QAction *>("chartMenuLabels");
    setHeaderMenuValue(m_labelsMenu->menuAction(), !labels ? QString() : labels->isChecked() ? QStringLiteral("On") : QStringLiteral("Off"));
    m_layoutsMenu->clear();
    if (auto *layouts = m_chartMenu->findChild<QMenu *>("chartMenuLayouts"))
        for (auto *entry : layouts->actions()) m_layoutsMenu->addAction(entry);
    m_layoutsMenu->menuAction()->setEnabled(!m_layoutsMenu->isEmpty());
    for (const char *name : {"controlsCandles", "controlsHeatmap", "controlsFootprint"})
        action(name)->setEnabled(m_chartAttached && !m_equity);
    m_screenshotAction->setEnabled(m_chartAttached);
    action("controlsCandles")->setChecked(m_equity || m_mode.candles);
    action("controlsHeatmap")->setChecked(!m_equity && m_mode.heatmap);
    action("controlsFootprint")->setChecked(!m_equity && m_mode.footprint);
    action("controlsProfiles")->setChecked(!m_equity && m_profiles);
    action("controlsProfiles")->setEnabled(m_chartAttached && !m_equity);
    for (const auto& [name, current] : {std::pair<const char*, const QString*>{"controlsProfileMeasure", &m_profileMeasure},
                                        {"controlsProfileSquares", &m_profileSquares},
                                        {"controlsProfileSession", &m_profileSession},
                                        {"controlsProfileNaked", &m_profileNaked}}) {
        auto* menu = m_controlsMenu->findChild<QMenu*>(name);
        menu->setEnabled(m_chartAttached && !m_equity);
        showChoice(menu, *current);
        for (auto* entry : menu->actions()) entry->setEnabled(m_chartAttached && !m_equity);
    }
    const auto unavailable = unavailableTimeframes();
    for (QAction *a : m_timeframesMenu->actions()) {
        const auto reason = unavailable.value(a->data().toString()).toString();
        a->setEnabled(m_chartAttached && reason.isEmpty());
        a->setToolTip(reason);
    }
    showChoice(m_timeframesMenu, liveActive() ? QVariant(liveInterval()) : QVariant(qlonglong(m_timeframeMs)));
    // A layer's options are live while it is off.
    m_stylesMenu->menuAction()->setEnabled(m_chartAttached && !liveActive());
    showChoice(m_stylesMenu, m_candleStyle);
    for (QAction *a : m_stylesMenu->actions()) a->setEnabled(m_chartAttached && !liveActive());
    for (QMenu *options : {m_heatmapMenu, m_footprintMenu}) options->menuAction()->setEnabled(m_chartAttached && !m_equity);
    refreshTickMenu();
    m_rangeMenuAction->setEnabled(!m_equity && m_mode.heatmap && m_chartAttached);
    refreshRangeRow();
    m_rangeMenuAction->setToolTip(QStringLiteral("Edit the cell sizes that start and saturate the colours, in Heatmap settings"));
    prepareControlsMenu(m_controlsMenu);
}

// The gear's own rows, in the gear's order, inside a submenu of the complete menu.
void HeaderStripModel::shareGearEntries(QMenu *into, std::initializer_list<const char *> names) {
    into->clear();
    for (const char *name : names) {
        if (auto *menu = m_chartMenu->findChild<QMenu *>(name)) into->addMenu(menu);
        else if (auto *entry = m_chartMenu->findChild<QAction *>(name)) into->addAction(entry);
    }
}

// The tick submenu's entry (in the Heatmap, Footprint and complete menus) follows the tick
// state at once; its presets are rebuilt each time it opens (refreshTickMenu).
void HeaderStripModel::refreshTickEntry() {
    if (!m_tickMenu) return;
    m_tickMenu->menuAction()->setEnabled(!m_equity && m_chartAttached && m_tick.enabled);
    const QString mode = m_tick.suggested ? QStringLiteral("Suggested ") : QStringLiteral("Manual ");
    setHeaderMenuValue(m_tickMenu->menuAction(), m_tick.enabled && m_tick.shownUnits() > 0 ? mode + tickButtonText() : QString());
    m_tickMenu->menuAction()->setToolTip(
        !m_tick.enabled               ? m_tick.disabledReason
        : !m_tick.indicator.isEmpty() ? m_tick.indicator
                                      : QStringLiteral("The price step of a heatmap cell, kept for each symbol and timeframe. "
                                                       "Set the price per trade row in Footprint → Tick size."));
}

void HeaderStripModel::refreshTickMenu() {
    refreshTickEntry();
    m_tickMenu->clear();
    delete m_tickMenu->findChild<QActionGroup *>();
    auto *group = new QActionGroup(m_tickMenu);
    // Every offered preset, plus a retained current tick outside the menu: it
    // remains visible and checked, but cannot be selected here.
    for (const auto &entry : chartheader::tickPresetEntries(m_tick)) {
        QAction *preset = m_tickMenu->addAction(entry.text);
        preset->setObjectName("controlsTickPreset");
        preset->setData(qlonglong(entry.units));
        preset->setCheckable(true);
        group->addAction(preset);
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
    // The host's menu keeps these commands with its other utilities; without one they are the gear's own.
    QMenu *home = m_chartMenu->findChild<QMenu *>("chartMenuUtilities");
    QAction *before = home && !home->isEmpty() ? home->actions().first() : nullptr;
    if (!home) home = m_chartMenu;
    for (auto *command : {m_quickSearchAction, m_screenshotAction, m_shortcutsAction}) {
        if (home != m_chartMenu && m_chartMenu->actions().contains(command)) m_chartMenu->removeAction(command);
        if (!home->actions().contains(command)) home->insertAction(before, command);
    }
    for (auto *entry : m_chartMenu->actions())
        if (entry->menu()) prepareControlsMenu(entry->menu());
}

void HeaderStripModel::popup(const QString &name, QMenu *menu, QQuickItem *anchor, bool alignRight) {
    if (!menu) return;
    if (!anchor) anchor = m_strip;
    QPoint at;
    if (anchor && anchor->window()) {
        const QPointF bottomLeft = anchor->mapToGlobal(QPointF(0, anchor->height()));
        at = bottomLeft.toPoint();
        if (alignRight) {
            emit menu->aboutToShow(); // the values it will show set its width
            at.setX(qRound(anchor->mapToGlobal(QPointF(anchor->width(), 0)).x()) - menu->sizeHint().width());
        }
    }
    menu->popup(at);
    if (!menu->isVisible()) return;
    setOpenMenu(name);
    // A control has the focus only when Tab reached it (a click leaves it with the chart): the
    // keys that opened the menu go on in it, the gear and layouts included.
    if (anchor && anchor->hasActiveFocus()) {
        HeaderMenu::showKeyboardFocus();
        handKeyboardTo(menu);
    }
    connect(menu, &QMenu::aboutToHide, this, [this, name] { if (m_openMenuName == name) setOpenMenu({}); },
            Qt::SingleShotConnection);
}

// The chart is an embedded QWindow: once the pop-up (or a nested submenu) has a native window,
// move the keyboard to it and make its first entry current.
void HeaderStripModel::handKeyboardTo(QMenu *menu) {
    QTimer::singleShot(0, menu, [menu] {
        if (!menu->isVisible() || QApplication::activePopupWidget() != menu) return;
        menu->activateWindow();
        if (auto *window = menu->windowHandle()) window->requestActivate();
        menu->setFocus(Qt::PopupFocusReason);
        if (menu->activeAction()) return;
        for (auto *action : menu->actions()) {
            if (action->isVisible() && action->isEnabled() && !action->isSeparator()) {
                menu->setActiveAction(action);
                break;
            }
        }
    });
}

void HeaderStripModel::setOpenMenu(const QString &name) {
    if (m_openMenuName == name) return;
    m_openMenuName = name;
    emit openMenuChanged();
}

bool HeaderStripModel::isHeaderMenu(const QMenu *menu) const {
    if (!menu) return false;
    std::function<bool(const QMenu *)> reaches = [&](const QMenu *root) {
        if (root == menu) return true;
        for (const QAction *action : root->actions())
            if (action->menu() && action->menu() != root && reaches(action->menu())) return true;
        return false;
    };
    for (const QMenu *root : {m_chartMenu, m_controlsMenu, m_candlesMenu, m_heatmapMenu, m_footprintMenu, m_profileMenu})
        if (root && reaches(root)) return true;
    return false;
}

QMenu *HeaderStripModel::layerMenu(const QString &which) {
    QMenu *menu = which == QLatin1String("candles")     ? m_candlesMenu
                  : which == QLatin1String("heatmap")   ? m_heatmapMenu
                  : which == QLatin1String("footprint") ? m_footprintMenu
                  : which == QLatin1String("profile")   ? m_profileMenu
                                                        : nullptr;
    if (!menu) return nullptr;
    refreshControlsMenu();
    refreshLayerMenus();
    return menu;
}

void HeaderStripModel::openMenu(const QString &which, QQuickItem *anchor) {
    if (which == QLatin1String("chart")) return popup(which, m_chartMenu, anchor, true);
    if (which == QLatin1String("layouts")) {
        QMenu *layouts = m_chartMenu->findChild<QMenu *>("chartMenuLayouts");
        return popup(which, layouts, anchor, true);
    }
    if (!m_chartAttached) return; // the rest act on the chart
    if (which == QLatin1String("timeframes")) {
        refreshControlsMenu();
        return popup(which, m_timeframesMenu, anchor, false);
    }
    if (m_equity && (liveActive() || which != "candles")) return;
    if (QMenu *menu = layerMenu(which)) popup(which, menu, anchor, false);
}

void HeaderStripModel::showLayoutsMenu() { openMenu(QStringLiteral("layouts"), control("headerLayouts")); }

void HeaderStripModel::showControlsMenu() {
    QPoint at;
    refreshControlsMenu(); // the values it will show set its width
    if (m_strip && m_strip->window())
        at = m_strip->mapToGlobal(QPointF(m_strip->width(), m_strip->height())).toPoint() -
             QPoint(m_controlsMenu->sizeHint().width(), 0);
    m_controlsMenu->popup(at);
    HeaderMenu::showKeyboardFocus(); // Shift+F10 opened it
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
    if (auto *menu = qobject_cast<QMenu *>(watched)) {
        if (event->type() == QEvent::ActionAdded) {
            if (auto *editor = qobject_cast<QWidgetAction *>(static_cast<QActionEvent *>(event)->action()))
                prepareControlsEditor(editor->defaultWidget());
        } else if (event->type() == QEvent::Show && menu != m_chartMenu) { // the gear: popup() decides
            handKeyboardTo(menu);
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
        // QMenu::clear decides ownership/deletion. Otherwise old actions remain
        // associated with the complete menu and survive the rebuild.
        for (QMenu *shared : {m_overlaysMenu, m_labelsMenu}) shared->removeAction(static_cast<QActionEvent *>(event)->action());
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

void HeaderStripModel::setProfileLook(const QString& squares, const QString& session) {
    if (m_profileSquares == squares && m_profileSession == session) return;
    const bool availabilityChanged = m_profiles && m_profileSession != session;
    m_profileSquares = squares; m_profileSession = session;
    refreshControlsMenu();
    if (availabilityChanged) emit timeframesChanged();
    emit profilesChanged();
}

void HeaderStripModel::setHeatmapExtend(bool on) {
    if (m_heatmapExtend == on) return;
    m_heatmapExtend = on;
    refreshLayerMenus();
    emit modeChanged();
    emit optionsChanged();
}

QString HeaderStripModel::profileTip() const {
    return QStringLiteral("Market profile options: %1, %2 squares, %3, naked levels %4")
        .arg(profileMeasureText(), m_profileSquares, profileSessionText(), profileNakedText());
}

void HeaderStripModel::setProfileNaked(const QString& naked) {
    if (m_profileNaked == naked) return;
    m_profileNaked = naked;
    refreshControlsMenu();
    emit profilesChanged();
}

void HeaderStripModel::setProfileState(bool enabled, const QString& measure) {
    if (m_profiles == enabled && m_profileMeasure == measure) return;
    const bool availabilityChanged = m_profiles != enabled;
    m_profiles = enabled; m_profileMeasure = measure;
    refreshControlsMenu();
    if (availabilityChanged) emit timeframesChanged();
    emit profilesChanged();
}

void HeaderStripModel::rebuildTimeframes() {
    m_timeframesMenu->clear();
    delete m_timeframesMenu->findChild<QActionGroup *>();
    auto *group = new QActionGroup(m_timeframesMenu);
    for (const int64_t ms : m_choices) {
        QAction *action = m_timeframesMenu->addAction(instrument::executionAxis(m_symbol)
            ? QStringLiteral("%1T").arg(chart::ExecutionAxis::executions(ms)) : timeframeLabel(ms));
        action->setObjectName("controlsTimeframe");
        action->setData(qlonglong(ms));
        action->setCheckable(true);
        group->addAction(action);
        connect(action, &QAction::triggered, this, [this, ms] { selectTimeframe(qreal(ms)); });
    }
    if (!m_liveConfirmed && !liveActive()) return;
    const auto live = [&](const QString& token, const char* name) {
        auto *action = m_timeframesMenu->addAction(token);
        action->setObjectName(name);
        action->setData(token);
        action->setCheckable(true);
        group->addAction(action);
        connect(action, &QAction::triggered, this, [this, token] { selectLiveInterval(token); });
    };
    for (auto n : ChartInterval::liveSizes) live(liveToken(n), "controlsLiveTicks");
    live(volumeIntervalLabel(), "controlsLiveVolume");
}
