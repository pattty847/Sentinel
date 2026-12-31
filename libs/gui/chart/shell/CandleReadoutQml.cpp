#include "chart/shell/CandleReadoutQml.hpp"
#include "chart/core/CandleHover.hpp"
#include "chart/core/ChartViewController.hpp"
#include "models/ChartInstrument.hpp"
#include "models/PriceUnits.hpp"
#include <QDateTime>

namespace chart {
using candle_readout::State;
namespace {
constexpr double kCent = 0.01;
// The row the prices print to; 0 leaves them to their own digits. A stock has no heatmap to
// supply a tick: it is read to the cent or finer, as on its last-price badge (LastPriceLabel).
double rowTick(const chart_raster::RasterCamera& cam, const QString& symbol) {
    if (cam.tickSupplied) return cam.tick;
    return instrument::calendarBars(symbol) ? kCent : 0;
}
bool sameValues(const CandleBar& a, const CandleBar& b) {
    return a.open == b.open && a.high == b.high && a.low == b.low && a.close == b.close && a.volume == b.volume &&
           a.ticks == b.ticks;
}
} // namespace

void CandleReadoutQml::bind(ChartViewController& view) {
    view_ = &view;
    const auto again = [this] { refresh(); };
    onCandleHoverChange(view, this, again);
    connect(&view.commands(), &ViewCommands::heatmapTickSizeChanged, this, again);
    connect(&PriceUnits::instance(), &PriceUnits::unitChanged, this, again);
    refresh();
}

void CandleReadoutQml::point(const crosshair::Pointer& pointer) {
    if (pointer == pointer_) return;
    pointer_ = pointer;
    refresh();
}

void CandleReadoutQml::setActive(bool on) {
    if (on == active_) return;
    active_ = on;
    if (on) refresh();
    emit activeChanged();
}

bool CandleReadoutQml::refreshTitle() {
    const auto& session = view_->session();
    const auto unit = PriceUnits::instance().unitFor(session.symbol);
    if (symbol_ == session.symbol && timeframeMs_ == session.timeframeMs && displayUnit_ == unit) return false;
    symbol_ = session.symbol;
    timeframeMs_ = session.timeframeMs;
    displayUnit_ = unit;
    unit_ = candle_readout::baseUnit(symbol_);
    title_ = instrument::providerSymbol(symbol_);
    if (unit.scaled()) title_ += u' ' + QString::fromLatin1(unit.tag());
    title_ += QStringLiteral(" · ") + candle_readout::timeframeLabel(timeframeMs_, instrument::executionAxis(symbol_));
    return true;
}

void CandleReadoutQml::refresh() {
    if (!active_ || !view_) return;
    const bool renamed = refreshTitle();
    candle_readout::Reading reading;
    double tick = 0;
    if (pointer_.inside) {
        const auto cam = view_->camera().rasterCameraNow();
        const auto guides = crosshair::place(cam, pointer_, cam.widthDev, cam.heightDev);
        if (guides.shown) {
            ++reads_;
            const auto now = std::max<int64_t>(QDateTime::currentMSecsSinceEpoch(), view_->session().lastTradeMs);
            reading = candle_readout::read(view_->priceFitter().candleSource(), symbol_, timeframeMs_, guides.timeMs, scratch_, now);
            tick = rowTick(cam, symbol_);
        }
    }
    if (!renamed && state_ == reading.state) {
        if (!hasBar() || (lastTick_ == tick && sameValues(lastBar_, reading.bar))) return;
    }
    state_ = reading.state;
    lastBar_ = reading.bar;
    lastTick_ = tick;
    text_ = hasBar() ? candle_readout::format(lastBar_, tick, displayUnit_, unit_) : candle_readout::Text{};
    prices_ = hasBar() ? QStringLiteral("O %1 H %2 L %3 C %4").arg(text_.open, text_.high, text_.low, text_.close) : QString();
    volume_ = text_.volume.isEmpty() ? QString() : QStringLiteral("Vol ") + text_.volume;
    emit changed();
}

QString CandleReadoutQml::note() const {
    if (instrument::liveTicks(symbol_)) {
        const auto note = candle_readout::tickNote(state_, lastBar_.ticks, timeframeMs_);
        if (!note.isEmpty()) return note;
    }
    switch (state_) {
    case State::Quiet: return QStringLiteral("No trades");
    case State::Future: return QStringLiteral("No candle yet");
    case State::Unknown: return QStringLiteral("No candle data");
    default: return {};
    }
}

QString CandleReadoutQml::line() const {
    QString out = title_;
    for (const auto& part : {prices_, text_.change, volume_, note()})
        if (!part.isEmpty()) out += QStringLiteral(" · ") + part;
    return out;
}
} // namespace chart
