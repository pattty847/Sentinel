// UnifiedGridRenderer initialization and data-thread wiring.
#include "UnifiedGridRenderer.h"
#include "SentinelLogging.hpp"
#include "chart/shell/LadderBinding.hpp"
#include "config/GuiConfigStore.hpp"
#include "render/heatmap/HeatmapGpuLayer.hpp"
#include "chart/shell/HeatmapChartPort.hpp"
void UnifiedGridRenderer::init() {
    const auto& store = GuiConfigStore::instance();
    const auto defaultTimeframeMs = store.hasServerConfig() && store.serverConfig().chart.defaultTimeframeMs > 0
                                        ? store.serverConfig().chart.defaultTimeframeMs : 100;
    const auto& client = store.clientConfig();
    m_look.setInitialTone(client);
    qRegisterMetaType<Trade>("Trade");
    m_clock.frame.start();
    m_activeTimeframeMs = defaultTimeframeMs;
    m_layers.heatmap.initialize();
    m_heatmapPort = std::make_unique<chart::HeatmapChartPort>(*this, *m_layers.heatmap.gpu);
    m_view = std::make_unique<chart::ChartViewController>(*m_heatmapPort, *m_heatmapPort, *m_heatmapPort, m_frames.published, this);
    m_layers.input = std::make_unique<chart::ChartInputRouter>(*this, *m_view, m_layers.drawings.mailbox, m_layers.crosshair);
    bindLivePlacement();
    bindTimeframeSwitch();
    m_view->session().timeframeMs = defaultTimeframeMs;
    m_look.syncGpuTone();
    bindViewReactions(ReactionPhase::Heatmap);
    connect(m_layers.heatmap.gpu.get(), &heatmap::gpu::HeatmapGpuLayer::labelsChanged, this, [this] { update(); });
    connect(m_layers.heatmap.gpu.get(), &heatmap::gpu::HeatmapGpuLayer::buildFailed, this, [](const QString& message) {
        sLog_Warning("GPU heatmap span build failed: " << message);
    });
    m_layers.text.buildMsdfAtlas();
    m_layers.text.axes = std::make_unique<AxisTextService>(m_layers.text.atlas, this, m_layers.panes->timeText);
    connect(m_layers.text.axes.get(), &AxisTextService::axisSourcesChanged,
            this, &UnifiedGridRenderer::axisSourcesChanged);
    connect(m_layers.text.axes.get(), &AxisTextService::layoutChanged,
            this, &UnifiedGridRenderer::axisLayoutChanged);
    connect(m_layers.text.axes.get(), &AxisTextService::needsUpdate,
            this, [this]() { update(); });
    m_layers.text.axes->refreshAxisLayout();
    applyClientConfig(store.clientConfig());
    if (store.hasServerConfig()) {
        applyServerConfig(store.serverConfig());
    }
    connect(&store, &GuiConfigStore::clientConfigUpdated, this,
            [this](const ClientConfig& config) { applyClientConfig(config); });
    connect(&store, &GuiConfigStore::serverConfigUpdated, this,
            [this](const ServerConfig& config) { applyServerConfig(config); });
    if (width() > 0 && height() > 0) {
        getViewState()->setViewportSize(width(), height());
    }
    connect(getViewState(), &GridViewState::viewportChanged, view(), &chart::ChartViewQml::viewportChanged);
    connect(getViewState(), &GridViewState::viewportChanged, this, &UnifiedGridRenderer::onViewportChanged);
    connect(getViewState(), &GridViewState::panVisualOffsetChanged, view(), &chart::ChartViewQml::panVisualOffsetChanged);
    connect(getViewState(), &GridViewState::autoScrollEnabledChanged, view(), &chart::ChartViewQml::autoScrollEnabledChanged);
    bindViewReactions(ReactionPhase::ViewState);
    // Auto price scale (gpu): every setViewport takes its price from the visible candles.
    getViewState()->setPriceFit([this](qint64 start, qint64 end, double& priceMin, double& priceMax) {
        return m_view->priceFitter().autoPriceFit(start, end, priceMin, priceMax);
    });
    // Whole-pixel mapping: a drag commits exactly the whole device pixels it shows, and
    // a zoom keeps what is drawn under the cursor.
    getViewState()->setPanShift([this](QPointF drag, qint64& timeShiftMs, double& priceShift) {
        return m_view->camera().panShift(drag, timeShiftMs, priceShift);
    });
    connect(getViewState(), &GridViewState::priceInteracted, this, [this]() {
        m_view->priceCarry().priceInteracted();
    });
    chart::bindLadder({*this, m_layers, m_visibility, *getViewState(), m_frames.published,
                       [this](double bid, double ask) { m_view->livePlacement().setLiveBookTop(bid, ask); }});
    connect(this, &UnifiedGridRenderer::rasterChanged, &m_layers.ladderFeed, &chart::BookLadderFeed::onFrameChanged);
    const auto syncCandles = [this] {
        if (m_layers.heatmap.gpu)
            m_layers.text.setLabelCandles(m_layers.heatmap.gpu->settings().showLabels, m_look);
        update();
    };
    connect(&m_look, &chart::ChartLookSettings::candleStyleChanged, this, syncCandles);
    connect(&m_look, &chart::ChartLookSettings::candleAppearanceChanged, this, syncCandles);
    syncCandles();
    m_layers.bindFlowFeeds(*m_view, m_frames.published, m_visibility, m_look.profiles, m_candleSource);
    connect(this, &UnifiedGridRenderer::rasterChanged, &m_layers.cvdFeed, [this] { m_layers.onFlowFrameChanged(); });
    m_layers.heatmap.gpu->setSymbol(m_view->session().symbol.toStdString());
    m_layers.heatmap.gpu->setTimeframeMs(m_view->session().timeframeMs);
    m_layers.heatmap.gpu->setActive(true);
    getViewState()->setAutoPriceScale(true);
    m_view->applyGpuLimits();
    m_view->livePlacement().bootstrapGpuTimeView();
}
