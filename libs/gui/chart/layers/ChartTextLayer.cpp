// Axis text uses captured itemBounds; heatmap labels use surfaceDpr and registry
// containers are the roots. Repeated profiler marks accumulate per frame; afterRendering
// reads retained atomics and queues label-signature checks on the GUI thread.
#include "chart/layers/ChartTextLayer.hpp"
#include "chart/layers/HeatmapLayer.hpp"
#include "chart/layers/LadderLayer.hpp"
#include "chart/layers/FootprintCellsLayer.hpp"
#include "chart/layers/RenderSequence.hpp"
#include "chart/core/ChartFrame.hpp"
#include "chart/core/ChartViewController.hpp"
#include "chart/shell/CandleBufferSource.hpp"
#include "chart/shell/LayerVisibility.hpp"
#include "render/FrameProfiler.hpp"
#include "render/CandlePixelGeometry.hpp"
#include "chart/core/CandleInterval.hpp"
#include "chart/shell/ChartLookSettings.hpp"
#include "config/GuiConfigStore.hpp"
#include "SentinelLogging.hpp"
#include <QSGSimpleRectNode>

namespace {
bool envFloatValue(const char *name, float &out) {
  const QByteArray value = qgetenv(name);
  if (value.isEmpty()) {
    return false;
  }
  bool ok = false;
  const float parsed = value.toFloat(&ok);
  if (!ok) {
    return false;
  }
  out = parsed;
  return true;
}

bool envIntValue(const char *name, int &out) {
  const QByteArray value = qgetenv(name);
  if (value.isEmpty()) {
    return false;
  }
  bool ok = false;
  const int parsed = value.toInt(&ok);
  if (!ok) {
    return false;
  }
  out = parsed;
  return true;
}
bool candleCrosses(const std::vector<chart::CandleBar>& bars, int64_t windowEnd,
                   const chart_raster::RasterCamera& raster, const QRectF& plot, const QRectF& box) {
  if (!(raster.dpr > 0) || !(raster.tick > 0) || !(raster.tfMs > 0)) return false;
  const auto crosses = [&](double from, double to, double high, double low) {
    const double x1 = plot.left() + raster.xDev(from) / raster.dpr;
    const double x2 = plot.left() + raster.xDev(to) / raster.dpr;
    if (std::max(x1, x2) < box.left() - 3 || std::min(x1, x2) > box.right() + 3) return false;
    const double y1 = plot.top() + raster.yDev(high) / raster.dpr;
    const double y2 = plot.top() + raster.yDev(low) / raster.dpr;
    return std::max(y1, y2) >= box.top() - 3 && std::min(y1, y2) <= box.bottom() + 3;
  };
  for (size_t i = 0; i < bars.size(); ++i) {
    const auto& bar = bars[i];
    if (crosses(bar.timeStartMs, bar.timeEndMs, bar.high, bar.low)) return true;
    // The candle overlay carries the previous close through covered quiet buckets.
    // Guard that span conservatively so a carried wick cannot cross the label.
    const double next = i + 1 < bars.size() ? bars[i + 1].timeStartMs : windowEnd;
    if (next > bar.timeEndMs && crosses(bar.timeEndMs, next, bar.close, bar.close)) return true;
  }
  return false;
}
bool fitsEmptyRun(const FrameContext& frame, const ChartTextAtlas& atlas, const ChartTextRun& run,
                  const std::vector<chart::CandleBar>& bars, int64_t candleEnd, double bottom) {
  QRectF box;
  return ChartTextLayout::measureRunRect(atlas, run, box) && frame.surfaceBounds.contains(box) &&
         box.bottom() <= bottom && !candleCrosses(bars, candleEnd, frame.raster, frame.surfaceBounds, box);
}
struct PauseText {
    QString message, reason, shortReason, compact;
    QString action = QStringLiteral("Unlock rows"), shortAction = QStringLiteral("Unlock rows");
};
PauseText pauseText(chart::FootprintRowIssue issue) {
    if (issue == chart::FootprintRowIssue::Loading)
        return {QStringLiteral("Footprint paused. Checking rows. Unlock rows"),
                QStringLiteral("Checking rows"), QStringLiteral("Checking rows"), QStringLiteral("Rows paused. Unlock rows")};
    if (issue == chart::FootprintRowIssue::Capacity)
        return {QStringLiteral("Footprint paused. Too many rows. Zoom in or unlock rows"),
                QStringLiteral("Too many rows"), QStringLiteral("Too many rows"), QStringLiteral("Too many rows. Zoom in"),
                QStringLiteral("Zoom in or unlock rows"), QStringLiteral("Zoom in")};
    if (issue == chart::FootprintRowIssue::Invalid)
        return {QStringLiteral("Footprint paused. Invalid trade data. Unlock rows"),
                QStringLiteral("Invalid trade data"), QStringLiteral("Invalid data"), QStringLiteral("Invalid data. Unlock rows")};
    return {QStringLiteral("Footprint paused. Rows do not align. Unlock rows"),
            QStringLiteral("Rows do not align"), QStringLiteral("Grid mismatch"), QStringLiteral("Grid mismatch. Unlock rows")};
}
} // namespace

namespace chart {
void ChartTextLayer::bindCandles(ChartViewController& view, CandleBufferSource& source, LayerVisibility& visibility) {
    candleView_ = &view;
    candleSource_ = &source;
    auto refresh = [this] { if (candleCaptureEnabled_) refreshCandles(); };
    QObject::connect(view.viewPtr(), &GridViewState::viewportChanged, &view, refresh);
    QObject::connect(view.viewPtr(), &GridViewState::panVisualOffsetChanged, &view, refresh);
    QObject::connect(&view, &ChartViewController::timeframeChanged, &view, refresh);
    auto onVisibility = [this, &visibility] {
        if (visible_ == visibility.candlesVisible() && footprintEnabled_ == visibility.footprintEnabled()) return;
        visible_ = visibility.candlesVisible();
        footprintEnabled_ = visibility.footprintEnabled();
        candleCaptureEnabled_ = footprintEnabled_ || (visible_ && labelCandles_);
        refreshCandles();
        if (heatmap_.queueUpdate) heatmap_.queueUpdate();
    };
    QObject::connect(&visibility, &LayerVisibility::layerVisibilityChanged, &view, onVisibility);
    onVisibility();
}

void ChartTextLayer::setLabelCandles(bool enabled, const ChartLookSettings& look) {
    labelCandles_ = enabled;
    candleStyle_ = look.candleStyle();
    wickWidth_ = look.candleWickWidth();
    fraction_ = look.candleBodyFraction();
    maxBody_ = look.candleMaxBodyPx();
    opacity_ = look.candleBodyOpacity();
    candleCaptureEnabled_ = footprintEnabled_ || (visible_ && enabled);
    refreshCandles();
}

void ChartTextLayer::refreshCandles() {
    if (!candleCaptureEnabled_ || !candleView_ || !candleSource_) return;
    ++candleRefreshCount_;
    auto* view = candleView_->viewPtr();
    const auto [start, end] = view->displayedTimeWindow();
    const int64_t tf = candleView_->session().timeframeMs;
    captureCandles_.clear();
    if (candleSource_->available() && end > start && tf > 0)
        candleSource_->visibleBars(candleView_->session().symbol, tf, start - tf, end, captureCandles_);
    if (visible_ && labelCandles_) fillQuietBars(start, end, tf);
    std::lock_guard lock(candleMutex_);
    pendingCandles_.swap(captureCandles_);
    pendingEnd_ = end;
    candlePending_ = true;
}

// Match the overlay's covered interior gaps. No carry into the live tail.
void ChartTextLayer::fillQuietBars(int64_t start, int64_t end, int64_t tf) {
    if (!synthesizesQuietBars(tf) || captureCandles_.size() < 2 || (end - start) / tf >= 4096) return;
    const auto* coverage = candleSource_->buffer()->coverage(candleView_->session().symbol, tf);
    if (!coverage) return;
    auto& filled = filledCandles_;
    filled.clear();
    for (const auto& bar : captureCandles_) {
        if (!filled.empty() && filled.back().timeEndMs > start) {
            for (auto t = filled.back().timeStartMs + tf; t < bar.timeStartMs; t += tf) {
                if (!coverage->covers(t)) continue;
                const double price = filled.back().close;
                filled.push_back({t, t + tf, price, price, price, price});
            }
        }
        filled.push_back(bar);
    }
    captureCandles_.swap(filled);
}

void ChartTextLayer::candlesDirty(const QString& symbol, int64_t timeframeMs, int64_t start, int64_t end) {
    if (!candleCaptureEnabled_ || !candleView_ || symbol != candleView_->session().symbol ||
        timeframeMs != candleView_->session().timeframeMs) return;
    const auto [visibleStart, visibleEnd] = candleView_->viewPtr()->displayedTimeWindow();
    if (end > visibleStart && start < visibleEnd) {
        refreshCandles();
        if (visible_ && labelCandles_ && heatmap_.queueUpdate) heatmap_.queueUpdate();
    }
}

void ChartTextLayer::setCandleEnvelope(std::vector<CandleBar> bars, int64_t end) {
    std::lock_guard lock(candleMutex_);
    pendingCandles_.swap(bars);
    pendingEnd_ = end;
    candlePending_ = true;
}

void ChartTextLayer::sync(const ChartFrame&) {
    std::lock_guard lock(candleMutex_);
    if (!candlePending_) return;
    candles_.swap(pendingCandles_);
    candleEnd_ = pendingEnd_;
    candlePending_ = false;
}

void ChartTextLayer::updateNodes(const ChartFrame& frame, LayerNodeContext& context) {
    submitChartText(context.text,
        [&] { context.text.beginFrame(context.root, context.window, context.atlas); },
        [&] { if (axes) axes->submitAxisText(context.text, context.atlas, frame.context.itemBounds.width(),
                                            frame.context.itemBounds.height(), frame.context.rightGutterPx,
                                            axisReserved ? *axisReserved : QRectF()); },
        [&] {
            const bool partialLadder = ladder_.drawing() && !ladder_.current().complete;
            if (partialLadder) ladder_.submitLabels(frame, context);
            submitOverlayLabels(frame, context);
            if (!partialLadder) ladder_.submitLabels(frame, context);
        },
        [&](int stage) {
            if (context.profiler && stage < 2)
                context.profiler->mark(stage == 0 ? FrameProfiler::AxisText : FrameProfiler::Labels);
        });
}

// A pause needs a recovery action even if candles fill the plot. Use the text
// plane's own opaque backing, sized from the actual atlas, above the candles.
QRectF ChartTextLayer::preparePause(const ChartFrame& frame, LayerNodeContext& context) {
    const auto issue = footprint_.pauseIssue(frame);
    if (issue == FootprintRowIssue::None || !context.atlasReady || context.atlas.fontPx() <= 0) return {};
    const auto bounds = frame.context.surfaceBounds;
    const auto layout = [&](std::initializer_list<QString> lines) {
        emptyGlyphs_.clear();
        ChartTextRun run;
        run.scale = 14.0f / context.atlas.fontPx();
        run.pixelSnap = true;
        run.color = QColor(235, 241, 248);
        run.anchor = bounds.center() - QPointF(0, 10.0 * (lines.size() - 1));
        for (const auto& line : lines) {
            run.text = line;
            ChartTextLayout::appendRun(context.atlas, run, emptyGlyphs_);
            run.anchor.ry() += 20;
        }
        QRectF box;
        for (const auto& glyph : emptyGlyphs_) box |= glyph.rect;
        box.adjust(-6, -5, 6, 5);
        return bounds.contains(box) ? box : QRectF{};
    };
    const auto text = pauseText(issue);
    auto box = layout({text.message});
    if (box.isEmpty()) box = layout({QStringLiteral("Footprint paused"), text.reason, text.action});
    if (box.isEmpty()) box = layout({QStringLiteral("Rows paused"), text.shortReason, text.shortAction});
    if (box.isEmpty()) box = layout({text.compact});
    if (box.isEmpty()) {
        const auto line = issue == FootprintRowIssue::Loading ? QStringLiteral("Rows paused") : text.shortReason;
        box = layout({line, text.shortAction});
    }
    if (box.isEmpty()) box = layout({QStringLiteral("Rows paused")});
    return box;
}

bool ChartTextLayer::needsCandleStrokes(const ChartFrame& frame) const {
    const auto& m = frame.context.mapping;
    return visible_ && labelCandles_ && m.valid && frame.drawHeatmap &&
           !(m.cellW < heatmap_.textRule().minCellHeight() / 2);
}

static bool visibleStrokeBar(const ChartFrame& frame, const CandleBar& bar) {
    const auto& m = frame.context.mapping;
    return drawsCandle(frame.context.raster.tfMs, bar.volume) &&
           bar.timeStartMs + m.appendMs > m.visibleDataStartMs() && bar.timeStartMs < m.visibleDataEndMs() &&
           std::isfinite(bar.open) && std::isfinite(bar.close) && std::isfinite(bar.low) && std::isfinite(bar.high);
}

void ChartTextLayer::prepareStrokes(const ChartFrame& frame) {
    strokes_.clear();
    if (!needsCandleStrokes(frame)) return;
    const auto& f = frame.context;
    const auto& m = f.mapping;
    auto& fp = footprint_.presentation();
    const bool spines = fp.spine(f.raster);
    if (!spines && candleStyle_ == 2) return;
    const auto snap = candle_pixels::axisSnap(f.raster);
    const double dpr = f.surfaceDpr;
    for (const auto& bar : candles_) {
        if (!visibleStrokeBar(frame, bar)) continue;
        const double x = m.timeToScreenX(bar.timeStartMs);
        auto body = candle_pixels::body(x, m.timeToScreenX(bar.timeStartMs + m.appendMs),
            m.priceToScreenY(bar.open), m.priceToScreenY(bar.close), dpr, snap.x, snap.y, fraction_, maxBody_);
        const bool spine = spines && fp.spineBar(f.raster, bar.timeStartMs);
        if (spine) body.x = candle_pixels::footprintSpine(x);
        const double mid = (double(body.x.lo) + body.x.hi) / 2;
        const double half = spine ? 0.75 : wickWidth_ * 0.5 / dpr;
        const auto wick = !spine && snap.x ? candle_pixels::stroke(mid, wickWidth_, dpr)
            : candle_pixels::Span{float(mid - half), float(mid + half)};
        if (candle_pixels::bodyAlpha(opacity_))
            strokes_.emplace_back(QPointF(body.x.lo, body.y.lo), QPointF(body.x.hi, body.y.hi));
        if (bar.high > bar.low)
            strokes_.emplace_back(QPointF(wick.lo, float(m.priceToScreenY(bar.high))),
                                  QPointF(wick.hi, float(m.priceToScreenY(bar.low))));
    }
}

void ChartTextLayer::submitOverlayLabels(const ChartFrame& frame, LayerNodeContext& context) {
    prepareStrokes(frame);
    const auto pause = preparePause(frame, context);
    if (!pause.isEmpty() && !pauseBackground_) {
        pauseBackground_ = new QSGSimpleRectNode(pause, QColor(23, 33, 47));
        context.root->prependChildNode(pauseBackground_);
    }
    if (pauseBackground_ && pauseBackground_->rect() != pause) pauseBackground_->setRect(pause);
    const auto cards = pause.isEmpty() ? footprint_.cards() : std::span(&pause, 1);
    heatmapOcclusion_.clear();
    if (ladder_.drawing() && !ladder_.current().complete) {
        const auto& pills = ladder_.badges().pills();
        if (heatmapOcclusion_.capacity() == 0)
            heatmapOcclusion_.reserve(FlowSnapshot::kMaxBars + kMaxBadges + kEdgePills);
        heatmapOcclusion_.insert(heatmapOcclusion_.end(), cards.begin(), cards.end());
        for (const auto& pill : pills) heatmapOcclusion_.push_back(pill.rect);
        heatmap_.submitLabels(frame, context, heatmapOcclusion_, strokes_);
    } else {
        heatmap_.submitLabels(frame, context, cards, strokes_);
    }
    footprint_.submitLabels(frame, context, heatmap_.textRule());
    if (!pause.isEmpty()) context.text.submitGlyphs(emptyGlyphs_, ChartTextRenderer::Priority::High);
    else submitEmptyLabels(frame, context);
}

void ChartTextLayer::submitEmptyLabels(const ChartFrame& frame, LayerNodeContext& context) {
    emptyGlyphs_.clear();
    if (!context.atlasReady || context.atlas.fontPx() <= 0) return;
    const QString footprint = footprint_.emptyStateText(frame);
    if (footprint.isEmpty()) return;
    const auto bounds = frame.context.surfaceBounds;
    const double bottom = bounds.bottom();
    if (bounds.width() <= 0 || bottom <= bounds.top()) return;
    const auto makeRun = [&](const QString& label, double y) {
        ChartTextRun run;
        run.text = label;
        run.anchor = {bounds.center().x(), y};
        run.color = QColor(143, 163, 184);
        run.scale = 14.0f / context.atlas.fontPx();
        run.pixelSnap = true;
        return run;
    };
    const double height = bottom - bounds.top();
    const std::array<double, 4> bands{bounds.top() + height * 0.5, bounds.top() + height * 0.25,
                                       bounds.top() + height * 0.75, bounds.top() + 18.0};
    for (const double band : bands) {
        const auto run = makeRun(footprint, band);
        if (!fitsEmptyRun(frame.context, context.atlas, run, candles_, candleEnd_, bottom)) continue;
        ChartTextLayout::appendRun(context.atlas, run, emptyGlyphs_);
        break;
    }
    context.text.submitGlyphs(emptyGlyphs_, ChartTextRenderer::Priority::High);
}

void ChartTextLayer::buildMsdfAtlas() {
  if (atlasBuilt) {
    return;
  }
  ChartTextAtlas::BuildParams params;
  params.fontFamily = "Roboto Mono";
  params.fontPx = 64;
  params.pxRange = 4.0f;
  // Append new glyphs at the end: a glyph's atlas cell follows its charset index
  // (MsdfAtlas.cpp), so appending leaves every existing glyph on the same texels.
  params.charset = QStringLiteral(
      " 0123456789.+-,:/<>"
      "$%kMBABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"
      "\u0394\u00B1\u00B7\u2212\u03A3"); // Delta, plus-minus, middle dot, minus, Sigma
  params.resourceFont =
      QStringLiteral(":/fonts/RobotoMono/RobotoMono-Regular.ttf");
  const QByteArray envFont = qgetenv("SENTINEL_MSDF_FONT");
  if (!envFont.isEmpty()) {
    params.fontPath = QString::fromUtf8(envFont);
  } else {
    const auto &client = GuiConfigStore::instance().clientConfig();
    if (!client.gui.msdfFontPath.empty()) {
      params.fontPath = QString::fromStdString(client.gui.msdfFontPath);
    }
  }
  envIntValue("SENTINEL_CHART_TEXT_FONT_PX", params.fontPx);
  envFloatValue("SENTINEL_CHART_TEXT_PX_RANGE", params.pxRange);
  sLog_Probe("text.atlas",
             "build fontPx=" << params.fontPx << " pxRange=" << params.pxRange
             << " charset=" << params.charset.size()
             << " fontPath=" << params.fontPath);
  if (!atlas.build(params)) {
    sLog_Warning("Chart text atlas build failed; chart text disabled: fontPath="
                 << params.fontPath << " resourceFont=" << params.resourceFont
                 << " fontPx=" << params.fontPx);
  } else {
    atlasBuilt = true;
  }
}

QString ChartTextLayer::getMsdfAtlasMemory() const {
  if (!atlas.isBuilt()) {
    return "MSDF atlas: N/A";
  }
  const QImage &image = atlas.image();
  if (image.isNull()) {
    return "MSDF atlas: N/A";
  }
  const double mb =
      static_cast<double>(image.sizeInBytes()) / (1024.0 * 1024.0);
  return QString("MSDF atlas: %1 MB").arg(mb, 0, 'f', 2);
}
} // namespace chart
