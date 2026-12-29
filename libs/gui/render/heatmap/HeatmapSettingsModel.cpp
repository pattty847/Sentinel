#include "HeatmapSettingsModel.hpp"
#include "../../chart/core/FootprintGrouping.hpp"
#include "SentinelLogging.hpp"
#include <QDateTime>
#include <QMetaObject>
#include <algorithm>
#include <cmath>
#include <utility>

namespace heatmap {
namespace {
QString offThreadError() { return QStringLiteral("Heatmap settings change only on the GUI thread"); }
constexpr double kBtcReferenceUsd = 100'000.0;
constexpr double kAutoLowUsd = 0.05 * kBtcReferenceUsd;
constexpr double kAutoHighUsd = 50.0 * kBtcReferenceUsd;
// W-0425: agent screenshots need a visible-liquidity floor and less colour sensitivity.
// Keep this profile here; the normal GUI's automatic range and settings are unchanged.
constexpr double kAgentHostLowUsd = 50'000.0;
constexpr double kAgentHostHighUsd = 10'000'000.0;
constexpr double kAgentHostVisibleFloorFraction = 0.05;
constexpr double kAgentHostVisibleHighScale = 2.0;
std::pair<double, double> initialRange(double price, bool readableAgentHostDefaults) {
    return readableAgentHostDefaults
        ? std::pair{kAgentHostLowUsd / price, kAgentHostHighUsd / price}
        : std::pair{kAutoLowUsd / price, kAutoHighUsd / price};
}
std::pair<double, double> visibleRange(double lo, double hi, bool readableAgentHostDefaults) {
    return readableAgentHostDefaults
        ? std::pair{std::max(lo, hi * kAgentHostVisibleFloorFraction), hi * kAgentHostVisibleHighScale}
        : std::pair{lo, hi};
}
}
QString validateBudgets(const HeatmapBudgets &b) {
    for (const size_t v : {b.decodedChunks, b.spanSources, b.cpuCeiling})
        if (v < kMinBudgetBytes || v > kMaxBudgetBytes) return QStringLiteral("Each budget must be 1..4096 MiB");
    if (b.decodedChunks + b.spanSources > b.cpuCeiling)
        return QStringLiteral("The CPU ceiling must be at least decoded chunks + span sources");
    return {};
}

HeatmapSettingsModel::HeatmapSettingsModel(HeatmapSettingsStore &store, QString chartId, ClientHeatmapConfig defaults,
                                           QObject *parent, bool readableAgentHostDefaults)
    : QObject(parent), store_(store), chartId_(std::move(chartId)), defaults_(std::move(defaults)),
      readableAgentHostDefaults_(readableAgentHostDefaults), unsavedRangeWarningTimer_(this) {
    settings_ = store_.load(chartId_, defaults_);
    store_.removeLegacySensitivity(chartId_);
    settings_.sensitivityReady = false;
    budgets_ = store_.loadBudgets(defaults_);
    unsavedRangeWarningTimer_.setSingleShot(true);
    unsavedRangeWarningTimer_.setInterval(10'000);
    connect(&unsavedRangeWarningTimer_, &QTimer::timeout, this, [this] {
        if (activeSymbol_.empty() || activeRangeSaved_) return;
        sLog_Warning("Heatmap range unsaved symbol=" << activeSymbol_
                      << " reason=" << (userEditedRange_ ? "pending_user_edit" :
                                         currentPrice_ > 0 ? "waiting_for_visible_liquidity" : "waiting_for_price_or_liquidity"));
    });
}

void HeatmapSettingsModel::setContextProvider(std::function<Context()> provider) {
    if (onOwnerThread("setContextProvider")) context_ = std::move(provider);
}
void HeatmapSettingsModel::setVisibleLiquidityProvider(
    std::function<std::optional<VisibleLiquidity>(const std::string &)> provider) {
    if (onOwnerThread("setVisibleLiquidityProvider")) visibleLiquidity_ = std::move(provider);
}
void HeatmapSettingsModel::setCurrentPriceProvider(std::function<double()> provider) {
    if (onOwnerThread("setCurrentPriceProvider")) currentPriceProvider_ = std::move(provider);
}
void HeatmapSettingsModel::setBudgetSink(std::function<bool(const HeatmapBudgets &)> sink) {
    if (onOwnerThread("setBudgetSink")) budgetSink_ = std::move(sink);
}

void HeatmapSettingsModel::selectSymbol(const std::string &symbol) {
    if (!onOwnerThread("selectSymbol")) return;
    if (activeSymbol_ == symbol) return;
    const bool inheritPendingEdit = activeSymbol_.empty() && userEditedRange_;
    const double pendingMin = settings_.sensitivityMin, pendingMax = settings_.sensitivityMax;
    activeSymbol_ = symbol;
    currentPrice_ = 0;
    userEditedRange_ = false;
    settings_.sensitivitySymbol = symbol;
    if (const auto saved = store_.loadSensitivity(symbol)) {
        activeRangeSaved_ = true;
        userEditedRange_ = saved->origin == HeatmapSettingsStore::RangeOrigin::User;
        settings_.sensitivityMin = saved->min;
        settings_.sensitivityMax = saved->max;
        settings_.sensitivityReady = true;
    } else {
        activeRangeSaved_ = false;
        const auto [low, high] = initialRange(kBtcReferenceUsd, readableAgentHostDefaults_);
        settings_.sensitivityMin = inheritPendingEdit ? pendingMin : low;
        settings_.sensitivityMax = inheritPendingEdit ? pendingMax : high;
        settings_.sensitivityReady = inheritPendingEdit;
        userEditedRange_ = inheritPendingEdit;
    }
    if (symbol.empty()) {
        unsavedRangeWarningTimer_.stop();
    } else {
        unsavedRangeWarningTimer_.start();
    }
    emit changed(false);
}

void HeatmapSettingsModel::notePrice(const std::string &symbol, double price) {
    if (!onOwnerThread("notePrice")) return;
    if (activeSymbol_ != symbol || !std::isfinite(price) || price <= 0) return;
    currentPrice_ = price;
    if (settings_.sensitivityReady) return;
    const auto [low, high] = initialRange(price, readableAgentHostDefaults_);
    settings_.sensitivityMin = low;
    settings_.sensitivityMax = high;
    clampSettings(settings_);
    settings_.sensitivityReady = true;
    emit changed(false);
}

void HeatmapSettingsModel::refreshCurrentPrice() {
    if (!currentPriceProvider_) return;
    const double price = currentPriceProvider_();
    if (std::isfinite(price) && price > 0) currentPrice_ = price;
}

void HeatmapSettingsModel::noteVisibleLiquidity(const std::string &symbol, double lo, double hi) {
    if (!onOwnerThread("noteVisibleLiquidity")) return;
    if (symbol != activeSymbol_ || symbol.empty() || activeRangeSaved_ || userEditedRange_ ||
        !std::isfinite(lo) || !std::isfinite(hi) || lo <= 0 || hi <= lo) return;
    refreshCurrentPrice();
    const auto [rangeLow, rangeHigh] = visibleRange(lo, hi, readableAgentHostDefaults_);
    HeatmapSettingsStore::SensitivityRange range{rangeLow, rangeHigh, HeatmapSettingsStore::RangeOrigin::Auto,
                                                  QDateTime::currentMSecsSinceEpoch(), currentPrice_};
    if (!store_.saveSensitivity(symbol, range)) return;
    activeRangeSaved_ = true;
    settings_.sensitivityMin = rangeLow;
    settings_.sensitivityMax = rangeHigh;
    settings_.sensitivityReady = true;
    emit changed(false);
}

QString HeatmapSettingsModel::resetSensitivityToAuto() {
    if (!onOwnerThread("resetSensitivityToAuto")) return offThreadError();
    refreshCurrentPrice();
    if (activeSymbol_.empty()) return QStringLiteral("Waiting for a symbol");
    store_.removeSensitivity(activeSymbol_);
    activeRangeSaved_ = false;
    userEditedRange_ = false;
    settings_.sensitivityReady = false;
    if (visibleLiquidity_) {
        const auto visible = visibleLiquidity_(activeSymbol_);
        if (visible) {
            noteVisibleLiquidity(activeSymbol_, visible->lo, visible->hi);
            if (activeRangeSaved_) return {};
        }
    }
    const auto [low, high] = initialRange(kBtcReferenceUsd, readableAgentHostDefaults_);
    settings_.sensitivityMin = low;
    settings_.sensitivityMax = high;
    if (currentPrice_ > 0) notePrice(activeSymbol_, currentPrice_);
    else emit changed(false);
    return {};
}

QString HeatmapSettingsModel::apply(const QJsonObject &patch, bool persist) {
    if (!onOwnerThread("apply")) return offThreadError();
    const Context context = context_ ? context_() : Context{};
    const bool rangeEdited = patch.contains("sensitivityMin") || patch.contains("sensitivityMax");
    const bool changedOrigin = rangeEdited && !userEditedRange_;
    if (rangeEdited && persist) refreshCurrentPrice();
    std::optional<HeatmapSettingsStore::SensitivityRange> sensitivity;
    if (rangeEdited && persist)
        sensitivity = HeatmapSettingsStore::SensitivityRange{0, 0, HeatmapSettingsStore::RangeOrigin::User,
                                                               QDateTime::currentMSecsSinceEpoch(), currentPrice_};
    auto next = settings_;
    const std::string symbol = rangeEdited ? activeSymbol_ : context.symbol;
    const auto error = store_.applyChartPatch(chartId_, next, patch, persist, defaults_, symbol, context.tfMs, sensitivity);
    if (!error.isEmpty()) return error;
    if (rangeEdited) {
        next.sensitivityReady = true;
        userEditedRange_ = true;
        if (persist && symbol == activeSymbol_ && !symbol.empty()) activeRangeSaved_ = true;
    }
    const bool explicitTick = patch.contains("manualTick");
    if (next == settings_ && !explicitTick && !changedOrigin) return {};
    settings_ = std::move(next);
    sLog_App("Heatmap settings changed chart=" << chartId_ << " keys=" << patch.keys().join(',')
             << " persist=" << persist);
    emit changed(explicitTick);
    return {};
}

QString HeatmapSettingsModel::applyFootprintRows(const QString &symbol, int64_t timeframe,
                                                 chart::FootprintStep step, const QJsonObject &options) {
    if (!onOwnerThread("applyFootprintRows")) return offThreadError();
    if (chartId_.isEmpty() || symbol.isEmpty() || timeframe <= 0 ||
        (step != chart::FootprintStep{} && !chart::footprintStep(step.units, step.scale).units))
        return QStringLiteral("Invalid Footprint selection");
    auto next = settings_;
    if (!options.isEmpty()) {
        const auto error = store_.applyChartPatch(chartId_, next, options, true, defaults_, {}, 0);
        if (!error.isEmpty()) return error;
    }
    if (!store_.saveFootprintRows(chartId_, symbol, timeframe, step)) return offThreadError();
    if (next != settings_) {
        settings_ = std::move(next);
        emit changed(false);
    }
    return {};
}

void HeatmapSettingsModel::requestApply(const QJsonObject &patch, bool persist) {
    QMetaObject::invokeMethod(this, [this, patch, persist] {
        if (const auto error = apply(patch, persist); !error.isEmpty())
            sLog_Warning("Heatmap settings request refused chart=" << chartId_ << " error=" << error);
    }, Qt::QueuedConnection);
}

QString HeatmapSettingsModel::resetManualTick() {
    if (!onOwnerThread("resetManualTick")) return offThreadError();
    const Context context = context_ ? context_() : Context{};
    if (context.symbol.empty() || context.tfMs <= 0) return QStringLiteral("Waiting for a symbol and timeframe");
    store_.removeManualTick(context.symbol, context.tfMs);
    emit manualTickReset();
    return {};
}

QString HeatmapSettingsModel::resetKeys(const QStringList &keys) {
    if (!onOwnerThread("resetKeys")) return offThreadError();
    const auto defaults = settingsJson(defaultSettings());
    QJsonObject patch;
    for (const auto &key : keys)
        if (defaults.contains(key)) patch[key] = defaults[key];
    if (patch.isEmpty()) return {};
    return apply(patch, true);
}

void HeatmapSettingsModel::saveLayout(const QString &name) {
    if (!onOwnerThread("saveLayout")) return;
    store_.saveLayout(name, chartId_, defaults_);
}

void HeatmapSettingsModel::restoreLayout(const QString &name) {
    if (!onOwnerThread("restoreLayout")) return;
    if (name == QLatin1String("_last_session")) return; // live per-chart settings win (INV-088)
    auto next = settings_;
    store_.restoreLayoutInto(name, chartId_, next, defaults_);
    next.sensitivitySymbol = activeSymbol_;
    next.sensitivityReady = settings_.sensitivityReady;
    next.sensitivityMin = settings_.sensitivityMin;
    next.sensitivityMax = settings_.sensitivityMax;
    if (next == settings_) return;
    settings_ = std::move(next);
    sLog_App("Heatmap settings restored from workspace=" << name << " chart=" << chartId_);
    emit changed(false);
}

HeatmapBudgets HeatmapSettingsModel::defaultBudgets() const {
    const auto clamp = [](uint64_t v) { return size_t(std::clamp<uint64_t>(v, kMinBudgetBytes, kMaxBudgetBytes)); };
    HeatmapBudgets b;
    b.decodedChunks = clamp(defaults_.decodedChunkBytes);
    b.spanSources = clamp(defaults_.spanSourceBytes);
    b.cpuCeiling = std::max(clamp(defaults_.cpuCeilingBytes), b.decodedChunks + b.spanSources);
    b.gpuPerChart = defaultSettings().gpuCapBytes;
    return b;
}

QString HeatmapSettingsModel::setBudgets(const HeatmapBudgets &requested) {
    if (!onOwnerThread("setBudgets")) return offThreadError();
    auto b = requested;
    b.gpuPerChart = budgets_.gpuPerChart; // per chart: gpuCapBytes in the chart settings
    if (const auto error = validateBudgets(b); !error.isEmpty()) return error;
    if (b.decodedChunks == budgets_.decodedChunks && b.spanSources == budgets_.spanSources &&
        b.cpuCeiling == budgets_.cpuCeiling)
        return {};
    if (budgetSink_ && !budgetSink_(b)) return QStringLiteral("The data service refused the budgets");
    store_.saveBudgets(b);
    budgets_ = b;
    sLog_App("Heatmap process budgets decoded=" << b.decodedChunks << " spans=" << b.spanSources
             << " ceiling=" << b.cpuCeiling);
    emit budgetsChanged();
    return {};
}
} // namespace heatmap
