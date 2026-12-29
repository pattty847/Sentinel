/*
Sentinel — CandlestickOverlayItem
GPU-batched candlestick overlay over server candles and covered interior gaps.
*/
#include "CandlestickOverlayItem.hpp"
#include "../models/ChartInstrument.hpp"
#include "chart/core/FootprintLod.hpp"
#include "CandlePixelGeometry.hpp"
#include "PremultipliedColor.hpp"
#include "PaneRenderSource.hpp"
#include "chart/feeds/VolumeFeed.hpp"
#include "chart/layers/VolumeBarLayer.hpp"
#include "chart/shell/IChartCameraSource.hpp"
#include "chart/shell/ChartViewQml.hpp"
#include <QQuickWindow>
#include "../chart/core/CandleInterval.hpp"
#include "../datasources/CandleSeriesBuffer.hpp"
#include "SentinelLogging.hpp"

#include "chart/layers/ChartStack.hpp"
#include <QSGGeometryNode>
#include <QSGVertexColorMaterial>
#include <QElapsedTimer>
#include <algorithm>
#include <cmath>


// Each window keeps its own root link. Only render sync follows the layer
// pointer, after the chart has submitted the camera for this frame.
struct chart::VolumeLink {
    std::shared_ptr<PaneRenderSource> panes;
    std::shared_ptr<VolumeState> state;
    MappingFrameContext standalone;
    VolumeBarLayer* layer = nullptr;
    bool paneActive = false;

    void sync() const {
        if (!layer || paneActive) return;
        const auto& submitted = panes ? panes->mapping : standalone;
        auto frame = paneFrame(submitted, submitted.surfaceBounds);
        frame.context.mapping.drawRect = submitted.mapping.drawRect;
        layer->render(frame);
    }
};

namespace {

class CandleOverlayNode final : public QSGNode {
public:
    explicit CandleOverlayNode(const std::shared_ptr<chart::VolumeLink>& link) : volumeLink(link) {
        wickNode = new QSGGeometryNode();
        bodyNode = new QSGGeometryNode();

        wickGeometry = new QSGGeometry(QSGGeometry::defaultAttributes_ColoredPoint2D(), 0);
        bodyGeometry = new QSGGeometry(QSGGeometry::defaultAttributes_ColoredPoint2D(), 0);
        wickGeometry->setDrawingMode(QSGGeometry::DrawTriangles);
        bodyGeometry->setDrawingMode(QSGGeometry::DrawTriangles);

        wickMaterial = new QSGVertexColorMaterial();
        bodyMaterial = new QSGVertexColorMaterial();

        wickNode->setGeometry(wickGeometry);
        wickNode->setMaterial(wickMaterial);
        bodyNode->setGeometry(bodyGeometry);
        bodyNode->setMaterial(bodyMaterial);

        wickNode->setFlag(QSGNode::OwnsGeometry, true);
        wickNode->setFlag(QSGNode::OwnsMaterial, true);
        bodyNode->setFlag(QSGNode::OwnsGeometry, true);
        bodyNode->setFlag(QSGNode::OwnsMaterial, true);

        appendChildNode(wickNode);
        appendChildNode(bodyNode);
        if (link) {
            volume = std::make_unique<chart::VolumeBarLayer>(link->state);
            appendChildNode(volume->createContainer());
            link->layer = volume.get();
        }
    }
    ~CandleOverlayNode() override {
        if (volumeLink && volumeLink->layer == volume.get()) volumeLink->layer = nullptr;
    }

    std::shared_ptr<chart::VolumeLink> volumeLink;
    std::unique_ptr<chart::VolumeBarLayer> volume;
    QSGGeometryNode* wickNode = nullptr;
    QSGGeometryNode* bodyNode = nullptr;
    QSGGeometry* wickGeometry = nullptr;
    QSGGeometry* bodyGeometry = nullptr;
    QSGVertexColorMaterial* wickMaterial = nullptr;
    QSGVertexColorMaterial* bodyMaterial = nullptr;
    int wickCapacity = 0, bodyCapacity = 0;
    candle_pixels::AxisSnap snap;
    bool footprintSpine = false;
    uint64_t footprintRevision = 0;
    double surfaceDpr = 0;
    void setCounts(int wickCount, int bodyCount) {
        candle_pixels::setGeometryCount(*wickGeometry, wickCapacity, wickCount);
        candle_pixels::setGeometryCount(*bodyGeometry, bodyCapacity, bodyCount);
    }
};

inline void addQuad(QSGGeometry::ColoredPoint2D*& v,
                    float x0, float y0, float x1, float y1, premultiplied::Rgba c) {
    premultiplied::set(v[0], x0, y0, c);
    premultiplied::set(v[1], x0, y1, c);
    premultiplied::set(v[2], x1, y0, c);
    premultiplied::set(v[3], x1, y0, c);
    premultiplied::set(v[4], x0, y1, c);
    premultiplied::set(v[5], x1, y1, c);
    v += 6;
}

// Draws a diagonal line segment as a thin quad (2 triangles).
inline void addLineSegment(QSGGeometry::ColoredPoint2D*& v,
                           float x1, float y1, float x2, float y2,
                           float thickness, premultiplied::Rgba c) {
    const float dx = x2 - x1;
    const float dy = y2 - y1;
    const float len = std::sqrt(dx * dx + dy * dy);
    if (len < 0.5f) {
        // Degenerate segment — emit invisible (collapsed) verts
        for (int i = 0; i < 6; ++i) v[i].set(x1, y1, 0, 0, 0, 0);
        v += 6;
        return;
    }
    const float ht = thickness * 0.5f;
    const float px = -dy / len * ht;
    const float py =  dx / len * ht;
    premultiplied::set(v[0], x1 + px, y1 + py, c);
    premultiplied::set(v[1], x1 - px, y1 - py, c);
    premultiplied::set(v[2], x2 + px, y2 + py, c);
    premultiplied::set(v[3], x1 - px, y1 - py, c);
    premultiplied::set(v[4], x2 - px, y2 - py, c);
    premultiplied::set(v[5], x2 + px, y2 + py, c);
    v += 6;
}

CandleOverlayBar carryBar(qint64 t, int64_t timeframeMs, double close) {
    CandleOverlayBar synthetic;
    synthetic.timeStartMs = t;
    synthetic.timeEndMs = t + timeframeMs;
    synthetic.open = synthetic.high = synthetic.low = synthetic.close = close;
    return synthetic;
}

// Appends flat carry bars for the empty buckets after `from` up to `until`, only
// where the series was fetched: a covered empty bucket had no trades, an uncovered
// one was never loaded and draws nothing.
void appendCarryBars(const CandleOverlayBar& from, qint64 until, int64_t timeframeMs,
                     const CandleCoverage& coverage, int maxColumns, int& budget,
                     std::vector<CandleOverlayBar>& out) {
    qint64 t = from.timeStartMs + timeframeMs;
    while (t < until && budget > 0 && static_cast<int>(out.size()) < maxColumns) {
        if (!coverage.covers(t)) {
            const int64_t next = coverage.nextCovered(t);
            if (next >= until) return;
            t += (next - t + timeframeMs - 1) / timeframeMs * timeframeMs;
            continue;
        }
        out.push_back(carryBar(t, timeframeMs, from.close));
        --budget;
        t += timeframeMs;
    }
}

// REST backfill can omit quiet buckets (CandleHistoryCache), and the aggregator
// caps long jumps at 300 carried bars. Bridge only fetched gaps between received
// bars. The server owns the live end, including flat bars.
void buildContinuousBars(const std::vector<CandleOverlayBar>& source,
                         int64_t timeframeMs,
                         const CandleCoverage& coverage,
                         int maxColumns, std::vector<CandleOverlayBar>& out) {
    out.clear();
    if (source.empty() || timeframeMs <= 0 || maxColumns <= 0) {
        return;
    }
    out.reserve(static_cast<size_t>(maxColumns));

    int syntheticBudget = std::max(0, maxColumns - static_cast<int>(source.size()));
    auto pushBar = [&out, maxColumns](const CandleOverlayBar& bar) {
        if (static_cast<int>(out.size()) < maxColumns) {
            out.push_back(bar);
        }
    };

    pushBar(source.front());
    for (size_t i = 1; i < source.size() && static_cast<int>(out.size()) < maxColumns; ++i) {
        appendCarryBars(source[i - 1], source[i].timeStartMs, timeframeMs, coverage, maxColumns,
                        syntheticBudget, out);
        pushBar(source[i]);
    }
}

// Geometry invalidation includes both snap axes and DPR even when mapped bounds match.
bool mappingChanged(const TimeAxisMapping& a, const TimeAxisMapping& b) {
    // INV-005: timeOffset is shader-only ring wrap for heatmap sampling.
    // Candle geometry uses mapping helpers (world->screen), so timeOffset must not drive dirty.
    return a.valid != b.valid ||
        a.drawRect != b.drawRect ||
        a.srcRect != b.srcRect ||
        a.dataStartMs != b.dataStartMs ||
        a.actualDataStartMs != b.actualDataStartMs ||
        a.actualDataEndMs != b.actualDataEndMs ||
        a.appendMs != b.appendMs ||
        a.gridWidth != b.gridWidth ||
        a.filledColumns != b.filledColumns ||
        a.cellW != b.cellW ||
        a.viewStartMs != b.viewStartMs ||
        a.viewEndMs != b.viewEndMs ||
        a.viewMinPrice != b.viewMinPrice ||
        a.viewMaxPrice != b.viewMaxPrice;
}

} // namespace

CandlestickOverlayItem::CandlestickOverlayItem(QQuickItem* parent) : CandlestickOverlayItem(parent, false) {}
CandlestickOverlayItem::CandlestickOverlayItem(QQuickItem* parent, bool volumeOnly)
    : QQuickItem(parent) {
    setFlag(ItemHasContents, true);
    setZ(chart::depth(volumeOnly ? chart::ChartDepth::Volume : chart::ChartDepth::Candles));
    if (volumeOnly) bindVolume(window(), nullptr);
}
CandlestickOverlayItem::~CandlestickOverlayItem() {
    disconnect(m_volumeSync);
    if (m_volumeFeed) m_volumeFeed->withdraw();
}

void CandlestickOverlayItem::bindVolume(QQuickWindow* window, std::shared_ptr<PaneRenderSource> panes) {
    disconnect(m_volumeSync);
    if (m_volumeFeed) m_volumeFeed->withdraw();
    auto link = std::make_shared<chart::VolumeLink>();
    link->paneActive = paneActive();
    link->panes = std::move(panes);
    link->state = link->panes ? link->panes->volume : std::make_shared<chart::VolumeState>();
    m_volumeFeed = std::make_unique<chart::VolumeFeed>(*link->state);
    m_volumeLink = link;
    if (window) m_volumeSync = connect(window, &QQuickWindow::afterSynchronizing, window,
                                       [link] { link->sync(); }, Qt::DirectConnection);
}

void CandlestickOverlayItem::itemChange(ItemChange change, const ItemChangeData& value) {
    QQuickItem::itemChange(change, value);
    if (!m_volumeLink) return;
    if (change == ItemSceneChange) bindVolume(value.window, m_volumeLink->panes);
    if (change == ItemSceneChange || change == ItemVisibleHasChanged || change == ItemDevicePixelRatioHasChanged)
        markGeometryDirty();
}

bool CandlestickOverlayItem::paneActive() const { return m_volumeLink && m_volumeLink->paneActive; }

void CandlestickOverlayItem::setPaneActive(bool active) {
    if (!m_volumeLink || m_volumeLink->paneActive == active) return;
    m_volumeLink->paneActive = active;
    markGeometryDirty();
    emit appearanceChanged();
}

void CandlestickOverlayItem::updatePolish() {
    QQuickItem::updatePolish();
    if (!m_volumeLink) return;
    // Both placements use this one GUI producer. The hidden price overlay
    // yields the render callback to the pane, but keeps the feed current.
    if (!m_mappingProvider || !window() || (!isVisible() && !paneActive()) || width() <= 0 || height() <= 0 ||
        (m_volumeChartSymbol && *m_volumeChartSymbol != m_symbol)) {
        m_volumeFeed->withdraw();
        return;
    }
    m_volumeLink->state->style = {m_upColor, m_downColor, m_bodyFraction, double(m_maxBodyPx),
                                 m_volumeBandPercent, m_volumeOpacity};
    // currentFrameContext() on a chart still describes the previous sync.
    // Use the same camera as the next frame, including a drag or glide.
    TimeAxisMapping mapping;
    auto* camera = dynamic_cast<chart::IChartCameraSource*>(m_mappingProvider);
    if (camera && m_volumeLink->panes) {
        mapping = chart_raster::toMapping(camera->rasterCameraNow());
    } else {
        m_volumeLink->standalone = m_mappingProvider->currentFrameContext();
        mapping = m_volumeLink->standalone.mapping;
    }
    m_volumeFeed->publish(m_candleBuffer, m_symbol, m_timeframeMs, mapping);
}

QObject* CandlestickOverlayItem::candleBuffer() const {
    return static_cast<QObject*>(m_candleBuffer.data());
}

QObject* CandlestickOverlayItem::mappingProvider() const {
    return m_mappingProviderObject.data();
}

void CandlestickOverlayItem::setCandleBuffer(QObject* buffer) {
    if (m_candleBuffer == buffer) {
        return;
    }
    disconnectCandleSignals();
    m_candleBuffer = qobject_cast<CandleSeriesBuffer*>(buffer);
    connectCandleSignals();
    invalidateSelection();
    emit candleBufferChanged();
}

void CandlestickOverlayItem::setMappingProvider(QObject* provider) {
    if (m_mappingProviderObject == provider && (provider || !m_mappingProvider)) {
        return;
    }
    disconnect(m_mappingDestroyConn);
    disconnect(m_mappingAnchorConn);
    disconnect(m_footprintConn);
    if (m_mappingViewportConn) {
        disconnect(m_mappingViewportConn);
    }
    if (m_mappingPanConn) {
        disconnect(m_mappingPanConn);
    }
    if (m_mappingTimeframeConn) {
        disconnect(m_mappingTimeframeConn);
    }
    m_mappingProviderObject = provider;
    m_mappingProvider = qobject_cast<ITimeAxisMappingProvider*>(provider);
    if (m_volumeLink) {
        disconnect(m_volumeSymbolConn);
        m_volumeChartSymbol.reset();
        bindVolume(window(), m_mappingProvider ? m_mappingProvider->paneRenderSource() : nullptr);
    }
    if (m_mappingProviderObject) {
        m_mappingDestroyConn = connect(provider, &QObject::destroyed, this,
                                       [this] { setMappingProvider(nullptr); });
        if (!m_volumeLink && m_mappingProvider && m_mappingProvider->footprintNotifications())
            m_footprintConn = connect(m_mappingProvider->footprintNotifications(), SIGNAL(layerVisibilityChanged()),
                                      this, SLOT(onPanVisualOffsetChanged()));
        if (auto* view = m_mappingProvider ? m_mappingProvider->viewNotifications() : nullptr) {
            auto* model = qobject_cast<chart::ChartViewQml*>(view);
            auto* state = model ? model->getViewState() : nullptr;
            if (state)
                m_mappingAnchorConn = connect(state, &GridViewState::rasterAnchorXChanged, this,
                                              m_volumeLink ? &QQuickItem::polish : &QQuickItem::update);
            if (m_volumeLink && state) {
                auto* controller = &model->controller();
                // A mapping-only provider may have no symbol. Once selected,
                // even clearing that selection must withdraw the previous bars.
                if (!controller->session().symbol.isEmpty()) m_volumeChartSymbol = controller->session().symbol;
                m_volumeSymbolConn = connect(controller, &chart::ChartViewController::symbolChanged, this, [this, controller] {
                    m_volumeChartSymbol = controller->session().symbol;
                    invalidateSelection();
                });
            }
            const auto refresh = m_volumeLink ? SLOT(onPanVisualOffsetChanged()) : SLOT(update());
            m_mappingViewportConn = connect(view, SIGNAL(viewportChanged()), this, refresh);
            m_mappingPanConn = connect(view, SIGNAL(panVisualOffsetChanged()), this, SLOT(onPanVisualOffsetChanged()));
            m_mappingTimeframeConn = connect(view, SIGNAL(timeframeChanged()), this, refresh);
        }
    }
    markGeometryDirty();
    emit mappingProviderChanged();
}

void CandlestickOverlayItem::setSymbol(const QString& symbol) {
    if (m_symbol == symbol) {
        return;
    }
    sLog_Render("Candle overlay symbol: " << m_symbol << "->" << symbol << " tfMs=" << m_timeframeMs);
    m_symbol = symbol;
    invalidateSelection();
    emit symbolChanged();
}

void CandlestickOverlayItem::setTimeframeMs(qint64 ms) {
    if (m_timeframeMs == ms) {
        return;
    }
    sLog_Render("Candle overlay timeframe: tfMs=" << m_timeframeMs << "->" << ms << " symbol=" << m_symbol);
    m_timeframeMs = ms;
    invalidateSelection();
    emit timeframeMsChanged();
}

void CandlestickOverlayItem::setVolumeBandPercent(double value) {
    if (!std::isfinite(value)) return;
    value = std::clamp(value, 10.0, 40.0);
    if (m_volumeBandPercent == value) return;
    m_volumeBandPercent = value; markGeometryDirty(); emit appearanceChanged();
}
void CandlestickOverlayItem::setVolumeOpacity(double value) {
    if (!std::isfinite(value)) return;
    value = std::clamp(value, 0.1, 1.0);
    if (m_volumeOpacity == value) return;
    m_volumeOpacity = value; markGeometryDirty(); emit appearanceChanged();
}
void CandlestickOverlayItem::setCandleStyle(int style) {
    style = std::clamp(style, 0, 2);
    if (m_candleStyle == style) return;
    m_candleStyle = style;
    markGeometryDirty();
    emit candleStyleChanged();
}

void CandlestickOverlayItem::setUpColor(const QColor& value) {
    if (!value.isValid() || m_upColor == value) return;
    m_upColor = value; markGeometryDirty(); emit appearanceChanged();
}
void CandlestickOverlayItem::setDownColor(const QColor& value) {
    if (!value.isValid() || m_downColor == value) return;
    m_downColor = value; markGeometryDirty(); emit appearanceChanged();
}
void CandlestickOverlayItem::setWickColor(const QString& value) {
    const QColor parsed = value == "auto" ? QColor{} : QColor(value);
    if (value != "auto" && !parsed.isValid()) return;
    if (m_wickColor == value) return;
    m_wickColor = value;
    m_customWickColor = parsed;
    markGeometryDirty(); emit appearanceChanged();
}
void CandlestickOverlayItem::setBodyOpacity(double value) {
    if (!std::isfinite(value)) return;
    value = std::clamp(value, 0.0, 1.0);
    if (m_bodyOpacity == value) return;
    m_bodyOpacity = value; markGeometryDirty(); emit appearanceChanged();
}
void CandlestickOverlayItem::setWickWidth(int value) {
    value = std::clamp(value, 1, 3);
    if (m_wickWidth == value) return;
    m_wickWidth = value; markGeometryDirty(); emit appearanceChanged();
}
void CandlestickOverlayItem::setContrastEdges(bool enabled) {
    if (m_contrastEdges == enabled) return;
    m_contrastEdges = enabled;
    markGeometryDirty();
    emit appearanceChanged();
}
void CandlestickOverlayItem::setBodyFraction(double value) {
    if (!std::isfinite(value)) return;
    value = std::clamp(value, 0.3, 1.0);
    if (m_bodyFraction == value) return;
    m_bodyFraction = value; markGeometryDirty(); emit appearanceChanged();
}
void CandlestickOverlayItem::setMaxBodyPx(int value) {
    value = std::clamp(value, 5, 120);
    if (m_maxBodyPx == value) return;
    m_maxBodyPx = value; markGeometryDirty(); emit appearanceChanged();
}

void CandlestickOverlayItem::connectCandleSignals() {
    if (!m_candleBuffer) {
        return;
    }
    if (m_volumeFeed) {
        m_bufferDestroyConn = connect(m_candleBuffer, &QObject::destroyed, this, [this] {
            invalidateSelection();
            emit candleBufferChanged();
        });
    }
    m_candleDirtyConn = connect(m_candleBuffer, &CandleSeriesBuffer::candlesDirty,
                                this,
                                [this](const QString& symbol,
                                       int64_t timeframeMs,
                                       qint64 dirtyStartMs,
                                       qint64 dirtyEndMs) {
                                    if (symbol != m_symbol || timeframeMs != m_timeframeMs) {
                                        return;
                                    }
                                    if (!m_mappingProvider) {
                                        return;
                                    }
                                    if (m_volumeFeed) {
                                        if (m_candleBuffer && m_volumeFeed->markDirty(*m_candleBuffer, symbol,
                                                                                     dirtyStartMs, dirtyEndMs))
                                            markGeometryDirty();
                                        return;
                                    }
                                    const MappingFrameContext frame = m_mappingProvider->currentFrameContext();
                                    if (!frame.viewportValid) {
                                        return;
                                    }
                                    const qint64 viewStart = frame.viewportTimeStart;
                                    const qint64 viewEnd = frame.viewportTimeEnd;
                                    if (dirtyEndMs < viewStart || dirtyStartMs > viewEnd) {
                                        return;
                                    }
                                    markGeometryDirty();
                                });
}

void CandlestickOverlayItem::disconnectCandleSignals() {
    disconnect(m_bufferDestroyConn);
    if (m_candleDirtyConn) {
        disconnect(m_candleDirtyConn);
    }
}

void CandlestickOverlayItem::geometryChange(const QRectF& newGeometry, const QRectF& oldGeometry) {
    QQuickItem::geometryChange(newGeometry, oldGeometry);
    if (newGeometry.size() != oldGeometry.size()) {
        markGeometryDirty();
    }
}

void CandlestickOverlayItem::invalidateSelection() {
    if (m_volumeFeed) m_volumeFeed->withdraw();
    markGeometryDirty();
}

void CandlestickOverlayItem::markGeometryDirty() {
    m_geometryDirty = true;
    if (m_volumeFeed) polish();
    update();
}

void CandlestickOverlayItem::onPanVisualOffsetChanged() {
    markGeometryDirty();
}

QSGNode* CandlestickOverlayItem::updatePaintNode(QSGNode* oldNode, UpdatePaintNodeData*) {
    auto* root = static_cast<CandleOverlayNode*>(oldNode);
    if (root && root->volumeLink != m_volumeLink) { delete root; root = nullptr; }
    if (!root) {
        root = new CandleOverlayNode(m_volumeLink);
    }
    if (m_volumeLink) return root;

    if (!m_mappingProvider || m_timeframeMs <= 0) {
        m_geometryDirty = true;
        root->setCounts(0, 0);
        root->wickNode->markDirty(QSGNode::DirtyGeometry);
        root->bodyNode->markDirty(QSGNode::DirtyGeometry);
        return root;
    }

    const MappingFrameContext frame = m_mappingProvider->currentFrameContext();
    const TimeAxisMapping mapping = frame.mapping;
    const auto snap = candle_pixels::axisSnap(frame.raster);
    auto* footprint = m_mappingProvider->footprintPresentation();
    const bool footprintSpine = footprint && footprint->spine(frame.raster);
    const auto footprintRevision = footprint ? footprint->coverage.revision : 0;
    if (root->footprintSpine != footprintSpine || root->footprintRevision != footprintRevision) {
        root->footprintRevision = footprintRevision;
        root->footprintSpine = footprintSpine;
        m_geometryDirty = true;
    }
    if (mappingChanged(mapping, m_lastMapping) || root->snap != snap ||
        root->surfaceDpr != frame.surfaceDpr) {
        root->snap = snap;
        root->surfaceDpr = frame.surfaceDpr;
        m_lastMapping = mapping;
        m_geometryDirty = true;
    }
    if (!mapping.valid || !frame.viewportValid) {
        m_geometryDirty = true;
        root->setCounts(0, 0);
        root->wickNode->markDirty(QSGNode::DirtyGeometry);
        root->bodyNode->markDirty(QSGNode::DirtyGeometry);
        return root;
    }

    const QSizeF currentSize(width(), height());
    const qint64 expectedTfMs = m_timeframeMs;
    const bool cadenceMatches = (expectedTfMs > 0 && frame.activeTimeframeMs == expectedTfMs);
    if (!m_geometryDirty && m_lastSize == currentSize) {
        return root;
    }

    m_lastSize = currentSize;
    m_geometryDirty = false;

    const qint64 timeStart = frame.viewportTimeStart;
    const qint64 timeEnd = frame.viewportTimeEnd;
    if (timeEnd <= timeStart) {
        return root;
    }

    bool hasData = false;
    m_visibleCandles.clear();
    if (m_candleBuffer && !m_symbol.isEmpty() && m_timeframeMs > 0) {
        m_bufferSlice.clear();
        // gpu renderer: from the bucket under the (drag-panned) left edge, so the candle
        // that starts before the view and ends inside it is drawn (the slice selects by
        // bar start). Legacy keeps the viewport bounds.
        qint64 sliceStart = timeStart, sliceEnd = timeEnd;
        if (mapping.viewportColumns && mapping.appendMs > 0) {
            const double tf = mapping.appendMs;
            // Session hours, weeks and calendar months can straddle UTC grid boundaries.
            sliceStart = instrument::calendarBars(m_symbol) ? timeStart - 2 * m_timeframeMs
                         : static_cast<qint64>(std::floor(mapping.viewStartMs / tf) * tf);
            sliceEnd = static_cast<qint64>(std::ceil(mapping.viewEndMs));
        }
        hasData = m_candleBuffer->getVisibleSlice(m_symbol,
                                                  m_timeframeMs,
                                                  sliceStart,
                                                  sliceEnd,
                                                  m_bufferSlice);
        if (hasData) {
            m_visibleCandles.reserve(m_bufferSlice.size());
            for (const auto& bar : m_bufferSlice) {
                if (!chart::drawsCandle(m_timeframeMs, bar.volume)) continue;
                CandleOverlayBar out;
                out.timeStartMs = bar.timeStartMs;
                out.timeEndMs = bar.timeEndMs;
                out.open = bar.open;
                out.high = bar.high;
                out.low = bar.low;
                out.close = bar.close;
                out.volume = bar.volume;
                m_visibleCandles.push_back(out);
            }
        }
    }
    if (!hasData) {
        sLog_Probe("candles.empty", "symbol=" << m_symbol << " tfMs=" << m_timeframeMs
                   << " view=[" << timeStart << ".." << timeEnd << "] buffer=" << (m_candleBuffer != nullptr));
        root->setCounts(0, 0);
        root->wickNode->markDirty(QSGNode::DirtyGeometry);
        root->bodyNode->markDirty(QSGNode::DirtyGeometry);
        return root;
    }

    // Filter candles to visible data range using TimeAxisMapping
    const double visStartMs = mapping.visibleDataStartMs();
    const double visEndMs = mapping.visibleDataEndMs();
    const bool haveActualRange = (mapping.actualDataEndMs > mapping.actualDataStartMs);

    auto& filtered = m_filteredCandles;
    filtered.clear();
    filtered.reserve(m_visibleCandles.size());
    const bool explicitEnds = instrument::calendarBars(m_symbol);
    const auto endOf = [&](const auto& c) {
        return explicitEnds ? double(c.timeEndMs) : double(c.timeStartMs) + mapping.appendMs;
    };
    for (const auto& c : m_visibleCandles) {
        if (!std::isfinite(c.open) || !std::isfinite(c.high) || !std::isfinite(c.low) || !std::isfinite(c.close))
            continue;
        if (haveActualRange && !mapping.viewportColumns) {
            if (c.timeStartMs < static_cast<qint64>(mapping.actualDataStartMs) ||
                c.timeStartMs >= static_cast<qint64>(mapping.actualDataEndMs)) {
                continue;
            }
        }
        const double candleEndMs = endOf(c);
        if (candleEndMs <= visStartMs || static_cast<double>(c.timeStartMs) >= visEndMs) {
            continue;
        }
        filtered.push_back(c);
    }
    const int baseVisibleCount = static_cast<int>(filtered.size());
    const int64_t tfMs = static_cast<int64_t>(std::llround(mapping.appendMs));
    const int maxColumns = std::max(0, mapping.gridWidth);
    const bool synthesize = cadenceMatches && tfMs > 0 && maxColumns > 0 &&
                            chart::synthesizesQuietBars(m_timeframeMs) && !instrument::candlesOnly(m_symbol);
    static const CandleCoverage kNoCoverage;
    const CandleCoverage* coveragePtr = m_candleBuffer ? m_candleBuffer->coverage(m_symbol, m_timeframeMs) : nullptr;
    const CandleCoverage& coverage = coveragePtr ? *coveragePtr : kNoCoverage;
    if (synthesize) {
        buildContinuousBars(filtered, tfMs, coverage, maxColumns, m_continuousCandles);
    }
    const double dpr = frame.surfaceDpr > 0 && std::isfinite(frame.surfaceDpr) ? frame.surfaceDpr : 1.0;
    const auto& sourceBars = synthesize ? m_continuousCandles : filtered;
    const bool aggregate = !explicitEnds && m_candleStyle != 2 && mapping.cellW * dpr < 1.0;
    if (aggregate) candle_pixels::aggregateColumns(sourceBars, mapping, dpr, m_pixelCandles);
    const auto& drawBars = aggregate ? m_pixelCandles : sourceBars;
    const int visibleCount = static_cast<int>(drawBars.size());
    const int syntheticCount = std::max(0, int(sourceBars.size()) - baseVisibleCount);

    // Probe candles.frame: overlay/mapping state, at most once per second.
    static const bool kCandleProbe = sentinel::logging::probeEnabled("candles.frame");
    if (kCandleProbe) {
        static QElapsedTimer timer;
        static bool started = false;
        if (!started) {
            timer.start();
            started = true;
        }
        if (timer.elapsed() > 1000) {
            const double spanMs = static_cast<double>(timeEnd - timeStart);
            const double msPerPixel = (width() > 0.0) ? (spanMs / width()) : 0.0;
            const QPointF pan = frame.viewportPanVisualOffset;
            const bool dragging = frame.viewportDragging;
            const qint64 visFirst = (visibleCount > 0) ? drawBars.front().timeStartMs : 0;
            const qint64 visLast = (visibleCount > 0) ? drawBars.back().timeStartMs : 0;
            const bool autoScroll = frame.viewportAutoScrollEnabled;
            sLog_Probe("candles.frame", QString("overlay: symbol=%1 tfMs=%2 view=[%3..%4] visible=%5 base_visible=%6 synthetic=%7 source=%8 cadence_match=%9")
                       .arg(m_symbol)
                       .arg(m_timeframeMs)
                       .arg(timeStart)
                       .arg(timeEnd)
                       .arg(visibleCount)
                       .arg(baseVisibleCount)
                       .arg(syntheticCount)
                       .arg(hasData ? "live" : "none")
                       .arg(cadenceMatches ? "true" : "false"));
            sLog_Probe("candles.frame", QString("mapping: dataStart=%1 appendMs=%2 gridWidth=%3 srcX=%4 srcW=%5 drawX=%6 drawW=%7")
                       .arg(static_cast<qint64>(mapping.dataStartMs))
                       .arg(static_cast<qint64>(mapping.appendMs))
                       .arg(mapping.gridWidth)
                       .arg(mapping.srcRect.x(), 0, 'f', 3)
                       .arg(mapping.srcRect.width(), 0, 'f', 3)
                       .arg(mapping.drawRect.x(), 0, 'f', 1)
                       .arg(mapping.drawRect.width(), 0, 'f', 1));
            sLog_Probe("candles.frame", QString("overlay scale: spanMs=%1 msPerPx=%2 width=%3 autoScroll=%4")
                       .arg(spanMs, 0, 'f', 1)
                       .arg(msPerPixel, 0, 'f', 3)
                       .arg(width(), 0, 'f', 1)
                       .arg(autoScroll ? "true" : "false"));
            sLog_Probe("candles.frame", QString("overlay pan: dragging=%1 pan=(%2,%3) visFirst=%4 visLast=%5")
                       .arg(dragging ? "true" : "false")
                       .arg(pan.x(), 0, 'f', 1)
                       .arg(pan.y(), 0, 'f', 1)
                       .arg(visFirst)
                       .arg(visLast));
            timer.restart();
        }
    }

    if (visibleCount <= 0) {
        root->setCounts(0, 0);
        root->wickNode->markDirty(QSGNode::DirtyGeometry);
        root->bodyNode->markDirty(QSGNode::DirtyGeometry);
        return root;
    }

    const bool isHollow = m_candleStyle == 1 && !aggregate;
    const int wickWidth = m_wickWidth;
    const bool isLine   = !footprintSpine && (m_candleStyle == 2);

    // Bodies take the up/down RGB at the body opacity; wicks stay opaque.
    const uchar bodyA = candle_pixels::bodyAlpha(m_bodyOpacity);
    const auto bullBody = premultiplied::rgba(m_upColor, bodyA);
    const auto bearBody = premultiplied::rgba(m_downColor, bodyA);
    const auto bullWick = premultiplied::rgba(m_upColor, 255);
    const auto bearWick = premultiplied::rgba(m_downColor, 255);
    const auto customWick = premultiplied::rgba(m_customWickColor, 255);
    const bool autoWick = m_wickColor == "auto";

    // ── Line mode: continuous line connecting all close prices, no candle shapes ─
    if (isLine) {
        auto& pts = m_closePoints;
        pts.clear();
        pts.reserve(static_cast<size_t>(visibleCount));
        for (const auto& c : drawBars) {
            const bool bullish = c.close >= c.open;
            const double x    = mapping.timeToScreenX(static_cast<double>(c.timeStartMs));
            const double xEnd = mapping.timeToScreenX(endOf(c));
            const double cw   = xEnd - x;
            const float cx    = static_cast<float>(x + cw * 0.5);
            const auto colour = bullish ? bullBody : bearBody;
            pts.push_back({cx,
                           static_cast<float>(mapping.priceToScreenY(c.close)),
                           colour.r, colour.g, colour.b, colour.a});
        }
        // The line does not cross a span that was never fetched.
        const auto joined = [&](int i) {
            const auto& bar = drawBars[size_t(i)];
            const qint64 from = explicitEnds ? bar.timeEndMs : bar.timeStartMs + m_timeframeMs;
            const qint64 to = drawBars[size_t(i) + 1].timeStartMs;
            return from >= to || coverage.coversRange(from, to);
        };
        int segCount = 0;
        for (int i = 0; i + 1 < visibleCount; ++i) segCount += joined(i) ? 1 : 0;
        root->setCounts(0, segCount * 6);
        auto* bodyVerts = root->bodyGeometry->vertexDataAsColoredPoint2D();

        for (int i = 0; i + 1 < visibleCount; ++i) {
            if (!joined(i)) continue;
            addLineSegment(bodyVerts,
                           pts[i].cx, pts[i].cy, pts[i + 1].cx, pts[i + 1].cy,
                           1.5f, {pts[i].r, pts[i].g, pts[i].b, pts[i].a});
        }

        root->wickNode->markDirty(QSGNode::DirtyGeometry);
        root->bodyNode->markDirty(QSGNode::DirtyGeometry);
        return root;
    }

    // ── Candle / Hollow mode ───────────────────────────────────────────────────
    // Hollow bullish bodies need 4 border quads (24 verts) instead of 1 filled (6 verts)
    const int bodyVertices = isHollow ? 24 : 6;
    const float edge = m_contrastEdges && !explicitEnds
        ? candle_pixels::edgeWidth(mapping.cellW, dpr, m_candleStyle, m_bodyOpacity) : 0;
    root->setCounts(visibleCount * (edge ? 18 : 6), visibleCount * bodyVertices);
    auto* wickVerts = root->wickGeometry->vertexDataAsColoredPoint2D();
    auto* bodyVerts = root->bodyGeometry->vertexDataAsColoredPoint2D();

    for (const auto& c : drawBars) {
        const bool bullish = c.close >= c.open;

        const double x    = mapping.timeToScreenX(static_cast<double>(c.timeStartMs));
        const double xEnd = mapping.timeToScreenX(endOf(c));
        const double yOpen = mapping.priceToScreenY(c.open);
        const double yClose = mapping.priceToScreenY(c.close);
        const bool spine = footprintSpine && footprint->spineBar(frame.raster, double(c.timeStartMs));
        auto body = candle_pixels::body(x, xEnd, yOpen, yClose, dpr, snap.x, snap.y,
                                        m_bodyFraction, m_maxBodyPx);
        if (aggregate) {
            const int pixel = candle_pixels::columnPixel(double(c.timeStartMs), mapping, dpr);
            body.x = {float(pixel / dpr), float((pixel + 1) / dpr)};
        }
        if (spine) body.x = candle_pixels::footprintSpine(x, dpr, snap.x);
        const float bodyX0 = body.x.lo, bodyX1 = body.x.hi;
        const float bodyY0 = body.y.lo, bodyY1 = body.y.hi;
        const float bodyWidth = bodyX1 - bodyX0;
        const auto wickSpan = aggregate ? body.x : candle_pixels::wick(body.x, wickWidth, dpr, snap.x);
        const float wickX0 = wickSpan.lo;
        const float wickX1 = wickSpan.hi;
        const float yHighF = static_cast<float>(mapping.priceToScreenY(c.high));
        const float yLowF = static_cast<float>(mapping.priceToScreenY(c.low));

        const auto bodyColour = bullish ? bullBody : bearBody;
        const auto wickColour = !autoWick ? customWick : bullish ? bullWick : bearWick;

        if (edge) {
            // Reuse the wick batch. Neither outline extends the high or low.
            constexpr auto ink = premultiplied::rgba(9, 12, 16, 190);
            addQuad(wickVerts, wickX0 - edge, yHighF, wickX1 + edge, yLowF, ink);
            const float top = yHighF <= bodyY0 - edge ? bodyY0 - edge : bodyY0;
            const float bottom = yLowF >= bodyY1 + edge ? bodyY1 + edge : bodyY1;
            addQuad(wickVerts, bodyX0 - edge, top, bodyX1 + edge, bottom, ink);
        }
        addQuad(wickVerts, wickX0, yHighF, wickX1, yLowF, wickColour);

        auto* bodyStart = bodyVerts;
        if (spine) {
            addQuad(bodyVerts, bodyX0, bodyY0, bodyX1, bodyY1, bodyColour);
        } else if (isHollow && bullish && c.open != c.close) {
            // Hollow bullish: border outline only (4 quads)
            const float bw = std::max(1.0f, std::min(bodyWidth * 0.12f, 3.0f));
            addQuad(bodyVerts, bodyX0, bodyY0, bodyX1, bodyY0 + bw, bodyColour); // top
            addQuad(bodyVerts, bodyX0, bodyY1 - bw, bodyX1, bodyY1, bodyColour); // bottom
            addQuad(bodyVerts, bodyX0, bodyY0, bodyX0 + bw, bodyY1, bodyColour); // left
            addQuad(bodyVerts, bodyX1 - bw, bodyY0, bodyX1, bodyY1, bodyColour); // right
        } else {
            // Normal filled body (also bearish candles in Hollow mode)
            addQuad(bodyVerts, bodyX0, bodyY0, bodyX1, bodyY1, bodyColour);
            if (isHollow) {
                // Pad 3 unused body quads with collapsed (invisible) entries
                addQuad(bodyVerts, bodyX0, bodyY0, bodyX0, bodyY0, {0, 0, 0, 0});
                addQuad(bodyVerts, bodyX0, bodyY0, bodyX0, bodyY0, {0, 0, 0, 0});
                addQuad(bodyVerts, bodyX0, bodyY0, bodyX0, bodyY0, {0, 0, 0, 0});
            }
        }
        while (bodyVerts - bodyStart < bodyVertices) {
            bodyVerts->set(0, 0, 0, 0, 0, 0); ++bodyVerts;
        }
    }

    root->wickNode->markDirty(QSGNode::DirtyGeometry);
    root->bodyNode->markDirty(QSGNode::DirtyGeometry);
    return root;
}
