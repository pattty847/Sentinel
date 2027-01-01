// Render-thread text consumes snapshots captured on the GUI thread. Never read
// live QObject or QAbstractItemModel state from updatePaintNode or rendering.
#include "AxisTextService.hpp"
#include "AxisLabelFit.hpp"

#include "models/AxisModel.hpp"
#include "models/PriceAxisModel.hpp"
#include "SentinelLogging.hpp"
#include "ChartTextLayout.hpp"
#include "themes/ThemePalette.hpp"

#include <QQuickWindow>
#include <QScreen>
#include <QElapsedTimer>
#include <algorithm>
#include <cmath>
#include <utility>

namespace {
bool priceTickFits(const QRectF& tick, const QRectF& safe, const QRectF& label) {
    if (!safe.contains(tick)) return false;
    // Keep two logical pixels of clear space around the live badge's ink.
    return label.isEmpty() || !tick.intersects(label.adjusted(0, -2, 0, 2));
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
} // namespace

AxisTextService::AxisTextService(const ChartTextAtlas& atlas, QObject* parent, std::shared_ptr<TimeAxisText> timeText)
    : QObject(parent)
    , m_timeText(std::move(timeText))
    , m_atlas(atlas)
{
}

PriceAxisModel *AxisTextService::priceColumn() const { return m_priceColumn; }

QColor AxisTextService::textColor() { return theme::text2(); }

void AxisTextService::setPriceAxisSource(QObject *source) {
    if (source == m_priceAxisSource) return;
    auto *price = qobject_cast<PriceAxisModel *>(source);
    m_priceColumn = price;
    m_minimumPriceWidth = price ? price->minimumColumnWidth() : 0;
    syncAxisTicks(m_priceAxisSource, m_priceAxisConnections, m_priceAxisTicks,
                  m_priceAxisSource, source);
    if (price) {
        m_priceAxisConnections.push_back(connect(price, &PriceAxisModel::minimumColumnWidthChanged,
                                                  this, [this](int width) {
            m_minimumPriceWidth = width;
            refreshAxisLayout();
        }));
        m_priceAxisConnections.push_back(connect(price, &PriceAxisModel::columnCharsChanged,
                                                  this, &AxisTextService::refreshAxisLayout));
        refreshAxisLayout(); // axisSourcesChanged may have given it a last price already
    }
}

void AxisTextService::setTimeAxisSource(QObject *source) {
    syncAxisTicks(m_timeAxisSource, m_timeAxisConnections, m_timeAxisTicks,
                  m_timeAxisSource, source);
}

void AxisTextService::setAxisLabelPxOverride(int px) {
    m_axisLabelPxOverride = px;
}

void AxisTextService::syncAxisTicks(
    AxisModel *currentModel, std::vector<QMetaObject::Connection> &connections,
    std::vector<AxisTickSnapshot> &storage, AxisModel *&target,
    QObject *source) {
    AxisModel *nextModel = qobject_cast<AxisModel *>(source);
    if (currentModel == nextModel) {
        return;
    }

    for (const auto &connection : connections) {
        disconnect(connection);
    }
    connections.clear();
    target = nextModel;

    if (target) {
        auto refresh = [this, &storage, model = target]() {
            refreshAxisTickSnapshot(model, storage);
            emit needsUpdate();
        };
        connections.push_back(connect(
            target, &QAbstractItemModel::dataChanged, this,
            [refresh](const auto &, const auto &, const auto &) { refresh(); }));
        connections.push_back(connect(target, &QAbstractItemModel::modelReset, this,
                                      [refresh]() { refresh(); }));
        refresh();
    } else {
        {
            std::lock_guard<std::mutex> lock(m_axisSnapshotMutex);
            storage.clear();
        }
        refreshAxisLayout();
        emit needsUpdate();
    }

    emit axisSourcesChanged();
}

void AxisTextService::refreshAxisTickSnapshot(
    AxisModel *model, std::vector<AxisTickSnapshot> &storage) {
    {
        std::lock_guard<std::mutex> lock(m_axisSnapshotMutex);
        storage.clear();
        if (model) {
            std::vector<AxisModel::TickSnapshot> ticks;
            model->copyTicks(ticks);
            storage.reserve(ticks.size());
            for (const auto &tick : ticks) {
                storage.push_back({tick.position, tick.label, tick.isMajorTick});
            }
        }
    }
    refreshAxisLayout();
}

void AxisTextService::bindAxisLayoutWindow(QQuickWindow *window) {
    if (m_axisLayoutWindowConnection) {
        disconnect(m_axisLayoutWindowConnection);
        m_axisLayoutWindowConnection = {};
    }
    if (m_axisLayoutScreenConnection) {
        disconnect(m_axisLayoutScreenConnection);
        m_axisLayoutScreenConnection = {};
    }
    m_axisLayoutWindowScreen.clear();

    auto bindScreen = [this](QScreen *screen) {
        if (m_axisLayoutScreenConnection) {
            disconnect(m_axisLayoutScreenConnection);
            m_axisLayoutScreenConnection = {};
        }
        m_axisLayoutWindowScreen = screen;
        if (screen) {
            m_axisLayoutScreenConnection =
                connect(screen, &QScreen::logicalDotsPerInchChanged, this,
                        [this](qreal) { refreshAxisLayout(); });
        }
        refreshAxisLayout();
    };

    if (window) {
        m_axisLayoutWindowConnection =
            connect(window, &QQuickWindow::screenChanged, this, bindScreen);
        bindScreen(window->screen());
    } else {
        refreshAxisLayout();
    }
}

void AxisTextService::refreshAxisLayout() {
    m_refreshAgain = true;
    if (m_refreshing) return;
    m_refreshing = true;
    while (std::exchange(m_refreshAgain, false)) updateAxisLayout();
    m_refreshing = false;
}

void AxisTextService::updateAxisLayout() {
    int envAxisLabelPx = 0;
    envIntValue("SENTINEL_AXIS_LABEL_PX", envAxisLabelPx);

    double logicalDpiY = 96.0;
    // Try the parent QQuickItem's window first, fall back to cached screen.
    if (auto *item = qobject_cast<QQuickItem *>(parent())) {
        if (QQuickWindow *itemWindow = item->window();
            itemWindow && itemWindow->screen()) {
            logicalDpiY = itemWindow->screen()->logicalDotsPerInchY();
        } else if (m_axisLayoutWindowScreen) {
            logicalDpiY = m_axisLayoutWindowScreen->logicalDotsPerInchY();
        }
    } else if (m_axisLayoutWindowScreen) {
        logicalDpiY = m_axisLayoutWindowScreen->logicalDotsPerInchY();
    }

    const int resolvedLabelPx = AxisLayout::resolveEffectiveAxisLabelPx(
        logicalDpiY, m_axisLabelPxOverride, envAxisLabelPx);
    const float axisScale =
        (m_atlas.fontPx() > 0)
            ? (static_cast<float>(resolvedLabelPx) /
               static_cast<float>(m_atlas.fontPx()))
            : 1.0f;

    std::vector<QString> priceLabels;
    if (const auto *price = priceColumn()) {
        // The font is monospaced: equal digits give one width per length, whatever the price.
        if (price->columnChars() > 0)
            priceLabels.emplace_back(std::max(price->columnChars(), AxisLayout::kPriceAxisMinChars), u'0');
    } else {
        std::lock_guard<std::mutex> lock(m_axisSnapshotMutex);
        priceLabels.reserve(m_priceAxisTicks.size());
        for (const auto &tick : m_priceAxisTicks) {
            if (!tick.label.isEmpty()) {
                priceLabels.push_back(tick.label);
            }
        }
    }

    const int nextPriceAxisWidth = std::max(m_minimumPriceWidth, AxisLayout::measurePriceAxisWidthPx(
        m_atlas, axisScale, priceLabels, m_priceAxisWidthPx));
    const int nextTimeAxisHeight = AxisLayout::measureTimeAxisHeightPx(
        m_atlas, axisScale, m_timeAxisHeightPx);

    {
        std::lock_guard<std::mutex> lock(m_axisLayoutMutex);
        m_axisLayoutSnapshot = AxisLayoutSnapshot{
            static_cast<float>(resolvedLabelPx), axisScale, nextPriceAxisWidth,
            nextTimeAxisHeight};
    }

    {
        std::lock_guard snapshotLock(m_axisSnapshotMutex);
        m_timeText->publish(m_timeAxisTicks, axisScale);
    }
    m_timeText->setPriceColumn(nextPriceAxisWidth);

    const bool changed =
        !qFuzzyCompare(m_effectiveAxisLabelPx + 1.0,
                       static_cast<double>(resolvedLabelPx) + 1.0) ||
        m_priceAxisWidthPx != nextPriceAxisWidth ||
        m_timeAxisHeightPx != nextTimeAxisHeight;
    m_effectiveAxisLabelPx = static_cast<double>(resolvedLabelPx);
    m_priceAxisWidthPx = nextPriceAxisWidth;
    m_timeAxisHeightPx = nextTimeAxisHeight;
    if (changed) {
        sLog_Probe("axis.layout", "labelPx=" << resolvedLabelPx << " dpiY=" << logicalDpiY
                   << " scale=" << axisScale << " priceAxisW=" << nextPriceAxisWidth
                   << " timeAxisH=" << nextTimeAxisHeight << " atlasFontPx=" << m_atlas.fontPx());
        emit layoutChanged();
    }
    emit needsUpdate();
}

int AxisTextService::renderPriceAxisWidth() const {
    std::lock_guard<std::mutex> lock(m_axisLayoutMutex);
    return m_axisLayoutSnapshot.priceAxisWidthPx;
}

void AxisTextService::submitAxisText(ChartTextRenderer& renderer,
                                     const ChartTextAtlas& atlas,
                                     qreal canvasWidth,
                                     qreal canvasHeight,
                                     qreal priceGutter,
                                     const QRectF& reserved) {
    if (atlas.fontPx() <= 0) {
        return;
    }
    const bool axisPixelSnap =
        !qEnvironmentVariableIsSet("SENTINEL_CHART_TEXT_NO_PIXEL_SNAP");

    std::vector<AxisTickSnapshot> priceTicks;
    AxisLayoutSnapshot axisLayout;
    {
        std::lock_guard<std::mutex> lock(m_axisSnapshotMutex);
        priceTicks = m_priceAxisTicks;
    }
    {
        std::lock_guard<std::mutex> lock(m_axisLayoutMutex);
        axisLayout = m_axisLayoutSnapshot;
    }

    // Probe text.axis: axis snapshot + first glyph sample, at most once per second.
    static const bool kAxisTextProbe = sentinel::logging::probeEnabled("text.axis");
    if (kAxisTextProbe) {
        static QElapsedTimer chartTextDebugTimer;
        static bool chartTextDebugStarted = false;
        if (!chartTextDebugStarted) {
            chartTextDebugTimer.start();
            chartTextDebugStarted = true;
        }
        if (chartTextDebugTimer.elapsed() > 1000) {
            const QString firstPrice = priceTicks.empty() ? QStringLiteral("<none>")
                                                          : priceTicks.front().label;
            sLog_Probe("text.axis",
                QString("snapshot: price=%1 firstPrice=%2 atlasFontPx=%3 pxRange=%4 padding=%5 "
                        "lineHeight=%6 scale=%7 snap=%8")
                    .arg(static_cast<int>(priceTicks.size()))
                    .arg(firstPrice)
                    .arg(atlas.fontPx())
                    .arg(atlas.pxRange(), 0, 'f', 2)
                    .arg(atlas.paddingPx())
                    .arg(atlas.lineHeightPx(), 0, 'f', 2)
                    .arg(axisLayout.axisScale *
                             static_cast<float>(atlas.fontPx()),
                         0,
                         'f', 2)
                    .arg(axisPixelSnap ? 1 : 0));
            auto logSample = [&](const char *label, const QString &text,
                                 const QPointF &anchor) {
                ChartTextRun sampleRun;
                sampleRun.text = text;
                sampleRun.anchor = anchor;
                sampleRun.color = Qt::white;
                sampleRun.scale = axisLayout.axisScale;
                sampleRun.hAlign =
                    (QString::fromLatin1(label) == QStringLiteral("price"))
                        ? ChartTextRun::HorizontalAlign::Left
                        : ChartTextRun::HorizontalAlign::Center;
                sampleRun.vAlign = ChartTextRun::VerticalAlign::Center;
                sampleRun.useStableMetrics = true;
                sampleRun.pixelSnap = axisPixelSnap;
                ChartGlyphInstance sampleGlyph;
                float renderPx = 0.0f;
                if (ChartTextLayout::buildDebugSample(atlas, sampleRun,
                                                      sampleGlyph, renderPx)) {
                    const float fracX = static_cast<float>(
                        sampleGlyph.rect.left() - std::floor(sampleGlyph.rect.left()));
                    const float fracY = static_cast<float>(
                        sampleGlyph.rect.top() - std::floor(sampleGlyph.rect.top()));
                    sLog_Probe("text.axis",
                        QString("sample[%1]: text=%2 renderPx=%3 rect=[%4,%5 "
                                "%6x%7] frac=[%8,%9] uv=[%10,%11 %12x%13]")
                            .arg(QString::fromLatin1(label))
                            .arg(text)
                            .arg(renderPx, 0, 'f', 2)
                            .arg(sampleGlyph.rect.left(), 0, 'f', 2)
                            .arg(sampleGlyph.rect.top(), 0, 'f', 2)
                            .arg(sampleGlyph.rect.width(), 0, 'f', 2)
                            .arg(sampleGlyph.rect.height(), 0, 'f', 2)
                            .arg(fracX, 0, 'f', 2)
                            .arg(fracY, 0, 'f', 2)
                            .arg(sampleGlyph.uv.left(), 0, 'f', 4)
                            .arg(sampleGlyph.uv.top(), 0, 'f', 4)
                            .arg(sampleGlyph.uv.width(), 0, 'f', 4)
                            .arg(sampleGlyph.uv.height(), 0, 'f', 4));
                }
            };
            if (!priceTicks.empty()) {
                logSample("price", priceTicks.front().label,
                          QPointF(canvasWidth + priceGutter + 6.0, priceTicks.front().position));
            }
            chartTextDebugTimer.restart();
        }
    }

    const QRectF priceSafeRect = AxisLayout::priceLabelRect(
        canvasWidth, canvasHeight, priceGutter, axisLayout.priceAxisWidthPx);
    // Leave room for the pixel snap within the four-pixel safe inset.
    const qreal priceAnchorX = priceSafeRect.right() - 1;
    const qreal stableMetricCenterOffset =
        0.5 * static_cast<qreal>(atlas.glyphTopPx() +
                                 atlas.glyphBottomPx()) *
        static_cast<qreal>(axisLayout.axisScale);
    const QColor axisColor = textColor();
    for (const auto &tick : priceTicks) {
        ChartTextRun run;
        run.text = tick.label;
        run.anchor = QPointF(priceAnchorX, tick.position + stableMetricCenterOffset);
        run.color = axisColor;
        run.scale = axisLayout.axisScale;
        run.hAlign = ChartTextRun::HorizontalAlign::Right;
        run.vAlign = ChartTextRun::VerticalAlign::Center;
        run.useStableMetrics = true;
        run.pixelSnap = axisPixelSnap;
        QRectF runRect;
        if (!ChartTextLayout::measureRunRect(atlas, run, runRect)) {
            continue;
        }
        if (!priceTickFits(runRect, priceSafeRect, reserved)) {
            continue;
        }
        renderer.submitRun(run, ChartTextRenderer::Priority::High);
    }
}
