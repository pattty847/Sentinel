// Slice S0b: Metal frame-hash golden of the main chart.
//
// Scenes, each on a fresh 640x320 lab::OffscreenQuick scene (UGR, a C++-built
// CandlestickOverlayItem and a TradeBubbleOverlayItem), hashed only once the frame has
// settled: SHA-256 of the RGBA readback plus an explicit, named, hex-float serialization
// of the published mapping (never raw struct bytes). The manifest
// (golden/frames.json) is keyed by backend + device. On the owner's Mac M4 with Metal a
// missing baseline or scene FAILS; other machines skip loudly (exit 77).
//   --bless       write (merge) this machine's key into the manifest
// A mismatch dumps PNGs to $SENTINEL_GOLDEN_OUT_DIR (ctest sets <build>/golden-out); a hand run
// without it uses <build>/golden-out too, found from the executable (<build>/tests/render).
#include "UnifiedGridRenderer.h"
#include "render/ChartPaneItem.hpp"
#include "render/PaneRenderSource.hpp"
#include "chart/core/PaneLayout.hpp"
#include "../support/TestPaths.hpp"
#include "SyntheticHmc2Fixture.hpp"
#include "HeatmapNodeFixtures.hpp"
#include "chart/feeds/BookLadderFeed.hpp"
#include "chart/shell/LayerVisibility.hpp"
#include "heatmap/HeatmapSpanPlanner.hpp"
#include "render/heatmap/HeatmapGpuSource.hpp"
#include "GoldenFlowSource.hpp"
#include "golden/ProfileScene.hpp"
#include "render/profile/ProfileLevelNode.hpp"
#include <set>
#include "mainwindow/ChartAgentPort.hpp"
#include "models/DisplayTime.hpp"
#include "datasources/CandleSeriesBuffer.hpp"
#include "lab/LabData.hpp"
#include "lab/OffscreenQuick.hpp"
#include "lab/RhiBackend.hpp"
#include "marketdata/model/TradeData.h"
#include "render/CandlestickOverlayItem.hpp"
#include "chart/layers/ChartStack.hpp"
#include "render/TradeBubbleOverlayItem.hpp"
#include "render/heatmap/HeatmapGpuLayer.hpp"
#include "servermodel/Hmc2Store.hpp"
#include <QByteArray>
#include <numeric>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QGuiApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QQuickItem>
#include <QQuickWindow>
#include <QTemporaryDir>
#include <QSettings>
#include <rhi/qrhi.h>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <functional>
#include <list>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using namespace synthetic_hmc2;

constexpr const char* kRequiredKey = "Metal:Apple M4"; // the owner's Mac: baselines are mandatory there
const int64_t viewLo = epoch + 2 * kHourMs, viewHi = epoch + 2 * kHourMs + 40 * minute;

QString outDir();
struct Failure : std::runtime_error { using std::runtime_error::runtime_error; };

void appendDouble(std::string& out, const char* key, double value) {
    char text[96];
    std::snprintf(text, sizeof(text), " %s=%a", key, value);
    out += text;
}
template <class T> void appendInt(std::string& out, const char* key, T value) {
    out += " "; out += key; out += "="; out += std::to_string(value);
}
void appendRect(std::string& out, const char* key, const QRectF& r) {
    const std::string p(key);
    appendDouble(out, (p + ".x").c_str(), r.x()); appendDouble(out, (p + ".y").c_str(), r.y());
    appendDouble(out, (p + ".w").c_str(), r.width()); appendDouble(out, (p + ".h").c_str(), r.height());
}

// Every field is written by name in a fixed order. No wall-clock fields (presentationTimeMs,
// boundaries): they move with the clock, not with the picture.
std::string serializeFrame(const MappingFrameContext& f) {
    std::string s;
    appendRect(s, "surface", f.surfaceBounds);
    appendDouble(s, "dpr", f.surfaceDpr);
    appendInt(s, "activeTimeframeMs", f.activeTimeframeMs);
    appendInt(s, "viewportValid", f.viewportValid);
    appendInt(s, "viewportTimeStart", f.viewportTimeStart);
    appendInt(s, "viewportTimeEnd", f.viewportTimeEnd);
    appendDouble(s, "viewportMinPrice", f.viewportMinPrice);
    appendDouble(s, "viewportMaxPrice", f.viewportMaxPrice);
    appendDouble(s, "panX", f.viewportPanVisualOffset.x());
    appendDouble(s, "panY", f.viewportPanVisualOffset.y());
    appendInt(s, "dragging", f.viewportDragging);
    appendInt(s, "autoScroll", f.viewportAutoScrollEnabled);
    const auto& m = f.mapping;
    appendDouble(s, "m.viewStartMs", m.viewStartMs); appendDouble(s, "m.viewEndMs", m.viewEndMs);
    appendDouble(s, "m.viewMinPrice", m.viewMinPrice); appendDouble(s, "m.viewMaxPrice", m.viewMaxPrice);
    appendDouble(s, "m.dataStartMs", m.dataStartMs); appendDouble(s, "m.dataEndMs", m.dataEndMs);
    appendDouble(s, "m.actualDataStartMs", m.actualDataStartMs);
    appendDouble(s, "m.actualDataEndMs", m.actualDataEndMs);
    appendDouble(s, "m.dataMinPrice", m.dataMinPrice); appendDouble(s, "m.dataMaxPrice", m.dataMaxPrice);
    appendDouble(s, "m.appendMs", m.appendMs); appendDouble(s, "m.tickSize", m.tickSize);
    appendInt(s, "m.gridWidth", m.gridWidth); appendInt(s, "m.gridHeight", m.gridHeight);
    appendInt(s, "m.filledColumns", m.filledColumns);
    appendRect(s, "m.drawRect", m.drawRect); appendRect(s, "m.srcRect", m.srcRect);
    appendDouble(s, "m.cellW", m.cellW); appendDouble(s, "m.cellH", m.cellH);
    appendDouble(s, "m.dpr", m.dpr);
    appendInt(s, "m.rowPxDev", m.rowPxDev); appendInt(s, "m.colPxDev", m.colPxDev);
    appendDouble(s, "m.timeOffset", double(m.timeOffset));
    appendInt(s, "m.valid", m.valid); appendInt(s, "m.viewportColumns", m.viewportColumns);
    const auto& c = f.raster;
    appendInt(s, "r.valid", c.valid); appendInt(s, "r.rowPx", c.rowPx); appendInt(s, "r.colPx", c.colPx);
    appendDouble(s, "r.dpr", c.dpr); appendInt(s, "r.widthDev", c.widthDev); appendInt(s, "r.heightDev", c.heightDev);
    appendInt(s, "r.topRowIndex", c.topRowIndex); appendInt(s, "r.leftColIndex", c.leftColIndex);
    appendDouble(s, "r.tfMs", c.tfMs); appendDouble(s, "r.tick", c.tick);
    appendDouble(s, "r.drawnStartMs", c.drawnStartMs); appendDouble(s, "r.drawnEndMs", c.drawnEndMs);
    appendDouble(s, "r.drawnMinPrice", c.drawnMinPrice); appendDouble(s, "r.drawnMaxPrice", c.drawnMaxPrice);
    appendInt(s, "r.free", c.free);
    appendDouble(s, "r.rowPxF", c.rowPxF); appendDouble(s, "r.colPxF", c.colPxF);
    appendDouble(s, "r.topF", c.topF); appendDouble(s, "r.leftF", c.leftF);
    return s;
}

QByteArray pixels(const QImage& image) {
    const QImage rgba = image.convertToFormat(QImage::Format_RGBA8888);
    QByteArray bytes;
    bytes.reserve(rgba.width() * rgba.height() * 4);
    for (int y = 0; y < rgba.height(); ++y)
        bytes.append(reinterpret_cast<const char*>(rgba.constScanLine(y)), qsizetype(rgba.width()) * 4);
    return bytes;
}

QString hashOf(const QImage& image, const std::string& mapping) {
    QCryptographicHash h(QCryptographicHash::Sha256);
    h.addData(pixels(image));
    h.addData(QByteArrayView(mapping.data(), qsizetype(mapping.size())));
    return QString::fromLatin1(h.result().toHex());
}

void configureFixture(QTemporaryDir& dir) {
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.filePath("settings"));
    QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, dir.filePath("system-settings"));
    writeRecording(dir, 4 * 60);
    lab::LabData::setLocalSymbolsForTest({"BTC-USD"});
    lab::LabData::configure(dir.path().toStdString(), epoch + 4 * kHourMs);
}

// One chart on one fresh scene. All time is manual: the zoom clock is the test's.
struct Harness {
    lab::OffscreenQuick scene;
    UnifiedGridRenderer* ugr = nullptr;
    CandlestickOverlayItem* candles = nullptr;
    TradeBubbleOverlayItem* bubbles = nullptr;
    CandleSeriesBuffer buffer;
    std::unique_ptr<LiveOrderBook> book; // the ladder's replica (outlives the chart's feed timer)
    QString error;
    QImage image;
    qint64 clock = 1000;

    Harness() {
        if (!scene.create(QSize(640, 320), &error)) throw Failure("scene: " + error.toStdString());
        scene.window()->setColor(Qt::black);
        ugr = new UnifiedGridRenderer(scene.window()->contentItem());
        ugr->setSize(QSizeF(640, 320));
        ugr->setHeatmapService(&lab::LabData::instance().service());
        ugr->setActiveSymbol("BTC-USD");
        ugr->view()->setTimeframe(int(minute));
        setSettings(false, false);
        ugr->setZoomClockForTest([this] { return clock; });
        std::vector<CandleSeriesBuffer::CandleBar> bars;
        for (int i = -10; i < 70; ++i) { // a deterministic walk, 1m bars around the 40 min view
            const double open = 100150 + 45.0 * std::sin(i * 0.31) + 6.0 * (i % 5);
            const double close = open + ((i % 3 == 0) ? -22.0 - i % 7 : 18.0 + i % 11);
            const double high = std::max(open, close) + 9 + i % 13, low = std::min(open, close) - 8 - i % 9;
            const qint64 t = viewLo + i * minute;
            bars.push_back({t, t + minute, open, high, low, close, 1, true, 0, false});
        }
        buffer.applyHistory("BTC-USD", 60000, bars);
        candles = new CandlestickOverlayItem(scene.window()->contentItem());
        candles->setSize(ugr->size());
        candles->setMappingProvider(ugr);
        candles->setCandleBuffer(&buffer);
        candles->setSymbol("BTC-USD");
        candles->setTimeframeMs(60000);
        candles->setZ(chart::depth(chart::ChartDepth::Candles));
        auto* volume = new VolumeBarOverlayItem(ugr);
        volume->setSize(ugr->size());
        volume->setMappingProvider(ugr);
        volume->setCandleBuffer(&buffer);
        volume->setSymbol("BTC-USD");
        volume->setTimeframeMs(60000);
        QObject::connect(candles, &QQuickItem::visibleChanged, volume,
                         [volume, this] { volume->setVisible(candles->isVisible()); });
        // QQuickRenderControl::sync() does not emit afterSynchronizing (the window render loops do), so the
        // bubble node would never take the frame's data: deliver it between sync and render, as a loop would.
        QObject::connect(scene.window(), &QQuickWindow::beforeRendering, scene.window(), [this] {
            QMetaObject::invokeMethod(scene.window(), "afterSynchronizing", Qt::DirectConnection);
        }, Qt::DirectConnection);
    }
    void addBubbles() {
        bubbles = new TradeBubbleOverlayItem; // parented after construction, as QML does: the item connects on windowChanged
        bubbles->setParentItem(scene.window()->contentItem());
        bubbles->setSize(ugr->size());
        bubbles->setRenderer(ugr);
        bubbles->setZ(chart::depth(chart::ChartDepth::BubblesAbove));
    }
    ~Harness() {
        candles->setCandleBuffer(nullptr);
        candles->setMappingProvider(nullptr);
        if (bubbles) bubbles->setRenderer(nullptr);
        delete ugr; // the overlays are children of the window's content item: the scene frees them
        QString ignored;
        scene.renderFrame(&ignored);
    }
    void setSettings(bool labels, bool trades) {
        heatmap::HeatmapChartSettings s;
        s.palettePreset = "Fire";
        s.sensitivityMin = 0.001;
        s.sensitivityMax = 1;
        s.showLabels = labels;
        s.showTrades = trades;
        ugr->setHeatmapChartSettings(s);
    }
    heatmap::gpu::HeatmapGpuLayer& layer() const { return *ugr->gpuHeatmapLayer(); }
    // The book ladder on (with the wall radar): a deterministic book around $100,100 with a
    // bid and an ask wall on screen, a bin holding both sides, and an ask wall above the view.
    void ladder() {
        ugr->layers()->setLadderEnabled(true);
        ugr->layers()->setWallRadarEnabled(true);
        publishBook();
    }
    void publishBook() {
        book = std::make_unique<LiveOrderBook>("BTC-USD");
        book->initialize(99'000, 101'000, 0.01);
        std::vector<BookLevelUpdate> levels;
        for (int i = 0; i < 60; ++i) {
            levels.push_back({true, 100'099.0 - 4.0 * i, 0.4 + 0.1 * (i % 7)});
            levels.push_back({false, 100'100.5 + 4.0 * i, 0.3 + 0.1 * (i % 5)});
        }
        levels.push_back({true, 100'020.0, 9.0});  // a bid wall
        levels.push_back({false, 100'201.0, 8.0}); // an ask wall
        levels.push_back({false, 100'480.0, 12.0}); // a wall above the view: an edge pill
        book->applyUpdates(levels, std::chrono::system_clock::time_point(std::chrono::milliseconds(1)), nullptr);
        ugr->setLiveBook(*book);
    }
    void frame() {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        ugr->update();
        image = scene.renderFrame(&error);
        if (image.isNull()) throw Failure("render failed: " + error.toStdString());
    }
    // Settled: the tile node is not crossfading or holding (steady_clock fades make an
    // unsettled frame non-deterministic), and the picture is identical for 4 frames.
    // `tile` is false for scenes whose heatmap layer is off. `glide` keeps a held glide.
    void settle(const char* what, bool tile = true, bool glide = false, bool labels = false) {
        QElapsedTimer timer;
        timer.start();
        QByteArray previous;
        int streak = 0;
        while (timer.elapsed() < 30000) {
            frame();
            bool ok = true;
            if (tile) {
                const auto& st = layer().tileStats();
                ok = layer().settled() && !st.crossfading.load() && !st.holding.load();
            }
            if (ugr->tradeBubbleRenderFrame()->referencePending) ok = false;
            if (labels && (ugr->gpuLabelGlyphs().empty() || ugr->gpuLabelLayout().stats().labels == 0)) ok = false;
            if (!glide && ugr->zoomGliding()) { clock += 20; ok = false; }
            const QByteArray now = pixels(image);
            streak = ok && now == previous ? streak + 1 : 0;
            previous = now;
            if (streak >= 4) return;
        }
        throw Failure(std::string("did not settle: ") + what);
    }
    void view(int64_t lo, int64_t hi, double pmin, double pmax) { ugr->view()->setViewport(lo, hi, pmin, pmax); }
};

// The flow feeds publish on a 67 ms timer: let it run before the frame settles.
void waitForFlow(Harness& h) {
    Q_UNUSED(h);
    QElapsedTimer wait; wait.start();
    while (wait.elapsed() < 300) QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
}

struct Scene {
    const char* name;
    std::function<void(Harness&)> run;
};

// A live window [L, L + 2 min) of two sources, as the controller would publish it (the
// node fixtures' minutes; the lab fixture has no server, so no live edge of its own).
std::shared_ptr<const heatmap::LiveSnapshot> goldenLive(int64_t L) {
    auto out = std::make_shared<heatmap::LiveSnapshot>();
    out->version = out->serial = 1;
    out->symbol = "BTC-USD";
    out->tfMs = out->resolution.tfMs = minute;
    out->resolution.priceScale = 100;
    for (const auto* source : {&nodefx::kCoarse, &nodefx::kFine}) {
        heatmap::LiveSourceSnapshot live;
        live.source = *source;
        live.revision = 1;
        live.startMs = L;
        live.openEndMs = L + 2 * minute;
        live.columns = std::make_shared<const heatmap::SparseColumns>(nodefx::minuteColumns(*source, L, L + 2 * minute));
        live.gpu = std::make_shared<const heatmap::gpu::GpuSource>(heatmap::gpu::buildGpuSource(*live.columns));
        const auto summary = heatmap::summarizeResolution(*live.columns, live.source, minute, L, L + 2 * minute, 100);
        for (const auto& column : summary.columns)
            for (const auto& c : column.sources)
                if (c.commonUnits > 0) live.commonUnits = live.commonUnits ? std::lcm(live.commonUnits, c.commonUnits) : c.commonUnits;
        heatmap::mergeResolution(out->resolution, summary);
        out->sources.push_back(std::move(live));
    }
    std::sort(out->sources.begin(), out->sources.end(),
              [](const auto& a, const auto& b) { return a.commonUnits > b.commonUnits; });
    return out;
}

void rest(Harness& h) {
    h.view(viewLo, viewHi, 99'900, 100'300);
    h.ugr->view()->setAutoPriceScale(true);
    h.settle("rest");
}
void useViewport(Harness& h) { h.view(viewLo, viewHi, 99'900, 100'300); h.settle("viewport"); }

std::vector<Scene> scenes() {
    std::vector<Scene> s;
    s.push_back({"01.rest-auto-candles", rest});
    s.push_back({"02.manual-tick", [](Harness& h) {
        h.view(viewLo, viewHi, 99'900, 100'300);
        auto settings = heatmap::HeatmapChartSettings();
        settings.palettePreset = "Fire"; settings.sensitivityMin = 0.001; settings.sensitivityMax = 1;
        settings.showLabels = false;

        settings.manualTick = 500;
        h.ugr->setHeatmapChartSettings(settings, true);
        h.settle("manual tick");
    }});
    s.push_back({"03.mid-glide-65ms", [](Harness& h) {
        useViewport(h);
        h.ugr->view()->zoomClicks(1, 320, 160);
        h.clock += 65;
        h.settle("mid-glide", true, true);
        if (!h.ugr->zoomGliding()) throw Failure("scene 3 is not mid-glide at 65 ms");
    }});
    s.push_back({"04.drag-0.3px", [](Harness& h) {
        useViewport(h);
        h.ugr->view()->beginPanAt(320, 160);
        h.ugr->view()->updatePanAt(320.3, 160);
        h.settle("drag");
    }});
    s.push_back({"05.follow-live-step", [](Harness& h) {
        useViewport(h);
        h.ugr->view()->enableAutoScroll(true);
        h.ugr->followLiveForTest(epoch + 2 * kHourMs + 45 * minute);
        h.settle("follow live");
    }});
    s.push_back({"08.footprint", [](Harness& h) { // 64 px columns, grouped at the reference $10 camera tick
        h.view(viewLo, viewLo + 10 * minute, 100'000, 100'016);
        h.settle("footprint viewport");
        h.ugr->layers()->setFootprintEnabled(true);
        GoldenFlowSource source;
        h.ugr->agentPort().bindFlowSource(source);
        h.settle("footprint plain");
        const QByteArray plain = pixels(h.image);
        source.deliver(viewLo - minute, 12, 100'000, 16);
        QElapsedTimer wait; wait.start();
        while (wait.elapsed() < 300) QCoreApplication::processEvents(QEventLoop::AllEvents, 10); // the 67 ms feed timer
        h.settle("footprint");
        if (pixels(h.image) == plain) throw Failure("the footprint cells drew nothing");
    }});
    s.push_back({"13.footprint-strip", [](Harness& h) { // 16 px columns: below the Cells width, rows merged into bands
        useViewport(h);
        h.ugr->layers()->setFootprintEnabled(true);
        GoldenFlowSource source;
        h.ugr->agentPort().bindFlowSource(source);
        h.settle("strip plain");
        const QByteArray plain = pixels(h.image);
        source.deliver(viewLo - minute, 42, 99'950, 300);
        waitForFlow(h);
        h.settle("strip");
        if (h.ugr->footprintPresentation()->previous != chart::FootprintStage::Strip) throw Failure("scene 13 is not the Strip stage");
        if (pixels(h.image) == plain) throw Failure("the footprint strip drew nothing");
    }});
    s.push_back({"14.footprint-cells-bands", [](Harness& h) { // 64 px columns, sub-pixel rows: Cells with merged bands
        h.view(viewLo, viewLo + 10 * minute, 99'900, 100'300);
        h.settle("bands viewport");
        h.ugr->layers()->setFootprintEnabled(true);
        GoldenFlowSource source;
        h.ugr->agentPort().bindFlowSource(source);
        h.settle("bands plain");
        const QByteArray plain = pixels(h.image);
        source.deliver(viewLo - minute, 12, 99'950, 300);
        waitForFlow(h);
        h.settle("bands");
        if (h.ugr->footprintPresentation()->previous != chart::FootprintStage::Cells) throw Failure("scene 14 is not the Cells stage");
        if (pixels(h.image) == plain) throw Failure("the footprint bands drew nothing");
    }});
    s.push_back({"15.cvd-strip", [](Harness& h) { // price, fixed flow table, then CVD with its own gutter
        useViewport(h);
        chart::PaneLayout layout;
        layout.setPanes({{1, 0, 80, true, true}, {3, 55, 55, false, false}, {2, 80, 24, false, true}});
        const auto panes = layout.layout(320);
        h.ugr->setSize({584, panes[0].height});
        h.candles->setSize(h.ugr->size());
        for (auto* volume : h.ugr->findChildren<VolumeBarOverlayItem*>()) volume->setSize(h.ugr->size());
        for (int i = 1; i < 3; ++i) {
            auto* pane = new ChartPaneItem(h.scene.window()->contentItem());
            pane->setMappingProvider(h.ugr);
            pane->setKind(i == 1 ? ChartPaneItem::Footer : ChartPaneItem::Cvd);
            pane->setPosition({0, panes[size_t(i)].top});
            pane->setSize({640, panes[size_t(i)].height});
            pane->setGutterWidth(56);
        }
        h.ugr->layers()->setCvdReset("visible");
        h.ugr->layers()->setFooterMode("adaptive"); // fixed 55 px footer
        h.ugr->layers()->setFlowFooter(true);
        h.ugr->layers()->setCvdStripPx(80);
        GoldenFlowSource source;
        h.ugr->agentPort().bindFlowSource(source);
        h.settle("cvd plain");
        const QByteArray plain = pixels(h.image);
        source.deliver(viewLo - minute, 42, 99'950, 300);
        waitForFlow(h);
        h.settle("cvd");
        if (pixels(h.image) == plain) throw Failure("the CVD and footer panes drew nothing");
    }});
    s.push_back({"30.order-flow-panes", [](Harness& h) {
        // Native default composition. The fixed profile and Adaptive cases keep their 55 px table.
        auto* layers = h.ugr->layers();
        if (!layers->footerCells() || layers->rsiStripPx() != 0) throw Failure("unexpected pane defaults");
        h.ugr->setCandleBuffer(&h.buffer);
        layers->setFlowFooter(true);
        layers->setCvdStripPx(80);
        layers->setRsiStripPx(80);
        const auto layout = chart::PaneLayout::flowLayout(320, 80, true, 0, 80, chart::FlowFooterLayout::cellsHeight);
        const auto panes = layout.layout(320);
        if (panes.size() != 4 || panes[1].height != 72) throw Failure("the four panes must fit");
        h.ugr->setSize({584, panes.front().height});
        h.candles->setSize(h.ugr->size());
        for (auto* volume : h.ugr->findChildren<VolumeBarOverlayItem*>()) volume->setSize(h.ugr->size());
        size_t i = 1;
        for (auto kind : {ChartPaneItem::Footer, ChartPaneItem::Cvd, ChartPaneItem::Rsi}) {
            auto* pane = new ChartPaneItem(h.scene.window()->contentItem());
            pane->setMappingProvider(h.ugr);
            pane->setKind(kind);
            pane->setPosition({0, panes[i].top});
            pane->setSize({640, panes[i].height});
            pane->setGutterWidth(56);
            ++i;
        }
        h.view(viewLo + 12 * minute, viewLo + 20 * minute, 99'900, 100'300);
        GoldenFlowSource source;
        h.ugr->agentPort().bindFlowSource(source);
        h.settle("indicator panes without flow");
        const auto plain = pixels(h.image);
        source.deliver(viewLo - minute, 42, 99'950, 300);
        waitForFlow(h);
        h.settle("colored flow, CVD and RSI");
        const auto& rsi = h.ugr->paneRenderSource()->rsi->current();
        if (!rsi.samples || rsi.samples->size() < 15 || !std::isfinite(rsi.samples->back().value))
            throw Failure("RSI did not receive the closed candle history");
        if (pixels(h.image) == plain) throw Failure("colored footer and CVD drew nothing");
    }});
    s.push_back({"09.labels", [](Harness& h) {
        h.view(viewLo, viewLo + 10 * minute, 100'000, 100'016); // reference $10 cells: 64 px columns with room for labels
        h.setSettings(true, false);
        h.settle("labels", true, false, true);
    }});
    s.push_back({"10.trade-bubbles", [](Harness& h) {
        useViewport(h);
        h.setSettings(false, true);
        h.settle("bubbles plain");
        const QByteArray plain = pixels(h.image);
        for (int i = 0; i < 24; ++i) {
            Trade t{};
            t.product_id = "BTC-USD";
            t.price = 99'950 + 12.0 * ((i * 7) % 28);
            t.size = 0.2 + 0.35 * (i % 6);
            t.side = (i % 3) ? AggressorSide::Buy : AggressorSide::Sell;
            t.timestamp = std::chrono::system_clock::time_point(std::chrono::milliseconds(viewLo + 90'000 * i + 20'000));
            t.trade_id = std::to_string(1000 + i);
            h.ugr->addTrade(t);
        }
        // Items are added after the data: a bubble node that starts empty and is filled later is not
        // drawn on Qt 6.11.2 / Metal here (zero-vertex node, see the S0b hand-off).
        h.addBubbles();
        h.settle("bubbles");
        if (pixels(h.image) == plain) throw Failure("the trade bubbles drew nothing");
    }});
    s.push_back({"11.after-1m-to-15m", [](Harness& h) {
        useViewport(h);
        h.ugr->view()->setTimeframe(int(15 * minute));
        h.settle("15m");
    }});
    s.push_back({"12.rest-dpr2", [](Harness& h) {
        useViewport(h);
        if (!h.scene.setDevicePixelRatio(2.0, &h.error)) throw Failure("dpr 2: " + h.error.toStdString());
        emit h.scene.window()->screenChanged(h.scene.window()->screen());
        h.settle("dpr 2");
    }});
    // The book ladder (owner 2026-12-08): every bar ends at the price pane's right edge and
    // grows left, bids teal and asks gold, the both-sides bin split (ask above); the wall
    // radar's badges and edge pill right-aligned left of the ladder zone, inside the pane.
    s.push_back({"26.ladder-radar", [](Harness& h) {
        useViewport(h);
        const QImage plain = h.image;
        h.ladder();
        waitForFlow(h); // the feed's 67 ms timer
        h.settle("ladder");
        const int zone = int(std::lround((640 - chart::LayerVisibility::kLadderWidthPx) * h.image.devicePixelRatio()));
        int inZone = 0;
        for (int y = 0; y < h.image.height(); ++y)
            for (int x = zone; x < h.image.width(); ++x) inZone += h.image.pixel(x, y) != plain.pixel(x, y);
        if (!inZone) throw Failure("the ladder drew nothing in its zone");
    }});
    // The now column and its extension (owner 2026-12-08): the resting book drawn in the newest
    // live column, and with Extend on from the live edge to the
    // pane's right edge. Off: the future area is empty; on: only that area changes; with the
    // heatmap layer off nothing draws there. Hashed with the ladder on over it (the extension
    // sits with the heatmap, the ladder on top).
    s.push_back({"27.heatmap-extend", [](Harness& h) {
        const int64_t L = epoch + 4 * kHourMs, liveEnd = L + 2 * minute; // the recording ends at L
        h.view(L - 30 * minute, L + 10 * minute, 99'900, 100'300);
        h.layer().setDrawnLiveForTest(goldenLive(L));
        h.layer().setMarketClockForTest([=] { return liveEnd - 1; });
        h.publishBook();
        h.settle("extend off");
        const auto& st = h.layer().tileStats();
        if (st.liveEndMs.load() != liveEnd) throw Failure("scene 27 drew no live bin to " + std::to_string(liveEnd));
        if (st.extendFromMs.load() != 0) throw Failure("the extension drew while off");
        const QImage off = h.image;
        const auto cam = h.ugr->currentFrameContext().raster;
        const int edge = int(std::lround(cam.xDev(double(liveEnd))));
        if (edge <= 0 || edge + 8 >= off.width()) throw Failure("scene 27 has no future area");
        auto settings = h.ugr->gpuHeatmapLayer()->settings();
        settings.extendHeatmap = true;
        h.ugr->setHeatmapChartSettings(settings);
        h.settle("extend on");
        if (st.extendFromMs.load() != liveEnd) throw Failure("the extension did not draw from the live end");
        int right = 0;
        for (int y = 0; y < off.height(); ++y)
            for (int x = 0; x < off.width(); ++x) {
                const bool changed = h.image.pixel(x, y) != off.pixel(x, y);
                if (changed && x < edge) throw Failure("the extension changed a pixel left of the live edge");
                right += changed;
            }
        if (!right) throw Failure("the extension drew nothing right of the live edge");
        h.ugr->layers()->setLayerEnabled("heatmap", false);
        h.settle("extend with the heatmap off", false);
        for (int y = 0; y < off.height(); ++y)
            for (int x = edge; x < off.width(); ++x)
                if (h.image.pixel(x, y) != off.pixel(x, y)) throw Failure("the extension drew with the heatmap layer off");
        h.ugr->layers()->setLayerEnabled("heatmap", true);
        h.ladder();
        waitForFlow(h);
        h.settle("extend under the ladder");
    }});
    using Measure = profile_render::Measure;
    using Look = profile_render::Look;
    struct ProfileScene {
        const char* name; int days; double priceSpan; bool partial; Measure measure; Look look = Look::Blocks;
        bool split = false; // the day as its Asia, London and New York sessions
        int nakedBackHours = 0; // naked levels: the view starts this many hours before the fixture day
        profile_render::Naked naked = profile_render::Naked::Off;
    };
    // 16-20: the GPU blocks look. 21-23: the TPO look (squares, letters, levels, IB, title,
    // histogram split) over one and two sessions, and its compressed far-zoom rows. 24: the
    // trading-session split, close enough for the per-profile level labels; 25: the same with the
    // profiles reaching the pane top, so the titles hold to the pane top. 28-29: naked levels over
    // four drifting days: open, touched and unresolved lines with tags in blocks (all levels),
    // and the POC lines over squares.
    const ProfileScene profiles[]{
        {"16.profiles-normal", 1, 400, false, Measure::Time},
        {"17.profiles-subpixel", 1, 16000, false, Measure::Time},
        {"18.profiles-narrow", 12, 400, false, Measure::Time},
        {"19.profiles-partial", 3, 400, true, Measure::Time},
        {"20.profiles-volume", 1, 400, false, Measure::Volume},
        {"21.profiles-tpo-split", 1, 400, false, Measure::Time, Look::Tpo},
        {"22.profiles-tpo-sessions", 2, 400, true, Measure::Time, Look::Tpo},
        {"23.profiles-tpo-far", 8, 400, false, Measure::Time, Look::Tpo},
        {"24.profiles-tpo-session-split", 1, 800, false, Measure::Time, Look::Tpo, true},
        {"25.profiles-tpo-session-split-top", 1, 265, false, Measure::Time, Look::Tpo, true},
        {"28.profiles-naked-far", 6, 800, false, Measure::Time, Look::Blocks, false, 120, profile_render::Naked::All},
        {"29.profiles-naked-squares", 2, 800, false, Measure::Time, Look::Tpo, false, 36, profile_render::Naked::Poc}};
    for (const auto& profile : profiles) for (const int dpr : {1, 2}) {
        // Scene names must outlive the Scene list (the existing entries use literals).
        static std::list<std::string> names;
        names.push_back(std::string(profile.name) + (dpr == 2 ? "-dpr2" : "-dpr1"));
        s.push_back({names.back().c_str(), [profile, dpr](Harness& h) {
            h.ugr->layers()->setLayerEnabled("heatmap", false);
            h.candles->setVisible(false);
            // Reserve a real footer, CVD pane and axis gutter; the new layer must
            // change no pixel there, including the partial-session edge.
            h.ugr->setSize({584, 185});
            for (int kind = 0; kind < 2; ++kind) {
                auto* pane = new ChartPaneItem(h.scene.window()->contentItem());
                pane->setMappingProvider(h.ugr);
                pane->setKind(kind == 0 ? ChartPaneItem::Footer : ChartPaneItem::Cvd);
                pane->setPosition({0, kind == 0 ? 185. : 240.});
                pane->setSize({640, kind == 0 ? 55. : 80.}); pane->setGutterWidth(56);
            }
            h.ugr->layers()->setFooterMode("adaptive"); // fixed 55 px footer
            h.ugr->layers()->setCvdStripPx(80); h.ugr->layers()->setFlowFooter(true);
            h.ugr->layers()->setCvdReset("visible");
            GoldenFlowSource flow; h.ugr->agentPort().bindFlowSource(flow);
            h.ugr->view()->setTimeframe(int(profile.days > 1 ? kHourMs : 15 * minute));
            auto settings = heatmap::HeatmapChartSettings();
            settings.manualTick = profile.priceSpan > 1000 ? 100000 : 1000;
            h.ugr->setHeatmapChartSettings(settings, true);
            const auto start = profile.split ? profile_scene::Start + 6 * kHourMs
                                             : profile.nakedBackHours ? profile_scene::Start - profile.nakedBackHours * kHourMs
                                             : profile_scene::Start - (profile.partial ? profile_scene::Day : 0);
            h.view(start, profile.split ? profile_scene::Start + 22 * kHourMs : start + profile.days * profile_scene::Day,
                   99960, 99960 + profile.priceSpan);
            if (!h.scene.setDevicePixelRatio(dpr, &h.error)) throw Failure("profile DPR: " + h.error.toStdString());
            emit h.scene.window()->screenChanged(h.scene.window()->screen());
            flow.deliver(profile_scene::Start, 42, 100000, 16); waitForFlow(h);
            h.settle("profiles plain", false);
            const auto plain = h.image;
            const auto camera = h.ugr->currentFrameContext().raster;
            if (profile.days > 3 && camera.pxPerMs() * profile_scene::p::DefaultPeriodLen > 2)
                throw Failure("profile narrow scene still has column gaps");
            if (profile.priceSpan > 1000 && camera.pxPerPrice() * 10 >= 1)
                throw Failure("profile subpixel scene has full-pixel rows");
            auto* item = new GoldenProfileItem(h.ugr, *h.ugr, profile.partial, profile.measure, profile.look, profile.nakedBackHours != 0);
            item->setSize(h.ugr->size()); item->setZ(chart::depth(chart::ChartDepth::Profiles));
            if (profile.split) item->publish(profile_scene::sessionsSnapshot());
            if (profile.nakedBackHours) { item->presentation().naked = profile.naked; item->publish(profile_scene::nakedSnapshot()); }
            h.settle("profiles", false);
            if (pixels(plain) == pixels(h.image))
            {
                std::string info;
                for (const auto t : {profile_scene::Start - profile_scene::Day, profile_scene::Start, profile_scene::Start + profile_scene::Day}) {
                    const auto v = item->layer().tpo().sessionViewForTest(t);
                    info += v ? " built(cellW=" + std::to_string(v->cellW) + ",bars=" + std::to_string(v->histogramBars) + ",max=" + std::to_string(v->maxCount) + ")" : " none";
                }
                const auto cam = h.ugr->currentFrameContext().raster;
                info += " drawn=" + std::to_string(cam.drawnStartMs) + ".." + std::to_string(cam.drawnEndMs) + " dpr=" + std::to_string(cam.dpr);
                throw Failure(std::string("profile drew nothing; squares=") + (item->layer().squares() ? "yes" : "no") + info);
            }
            if (profile.look == Look::Tpo) {
                if (!item->atlasReady()) throw Failure("TPO golden atlas did not build");
                const bool far = profile.days > 3;
                if (!item->layer().squares()) throw Failure("TPO look fell back to blocks");
                if (!profile.split && !profile.nakedBackHours) {
                    const auto view = item->layer().tpo().sessionViewForTest(profile_scene::Start);
                    if (!view || view->histogramBars == 0) throw Failure("TPO split drew no histogram");
                    if (!far && !view->title) throw Failure("TPO day profile drew no title");
                }
                for (const auto t : {profile_scene::Start + 8 * kHourMs, profile_scene::Start + 14 * kHourMs + 30 * minute}) {
                    if (!profile.split) break;
                    const auto view = item->layer().tpo().sessionViewForTest(t);
                    if (!view || view->histogramBars == 0) throw Failure("trading session drew no histogram");
                    if (!view->title) throw Failure("trading session drew no title");
                    if (view->levelLabels == 0) throw Failure("trading session drew no level labels");
                    const QRectF pane(0, 0, 584, 185);
                    if (!pane.contains(view->titleRect)) throw Failure("trading session title leaves the pane");
                    for (int i = 0; i < view->levelLabels; ++i)
                        if (!pane.contains(view->labelRects[size_t(i)])) throw Failure("level label leaves the pane");
                }
                if (profile.split) {
                    // Recreated nodes (a scene graph reset) place each title again, same camera. The
                    // hashed frame stays the one before: a recreated atlas texture may shift a few
                    // glyph edge pixels at dpr 1, which is not what this checks.
                    const auto drawn = h.image;
                    item->recreateRoot();
                    h.settle("profiles after node recreation", false);
                    for (const auto t : {profile_scene::Start + 8 * kHourMs, profile_scene::Start + 14 * kHourMs + 30 * minute}) {
                        const auto view = item->layer().tpo().sessionViewForTest(t);
                        const auto* title = item->layer().tpo().sessionNodesForTest(t).title;
                        if (!view || !view->title || !title) throw Failure("recreated session has no title");
                        const QPointF at = title->matrix().map(QPointF(0, 0));
                        if (at != view->titleRect.topLeft()) throw Failure("recreated title node is not where it was placed");
                    }
                    h.image = drawn;
                }
            }
            if (profile.nakedBackHours) {
                const auto* levels = item->layer().levels();
                if (!levels) throw Failure("naked levels drew no node");
                std::set<sentinel::profile::LevelEnd> ends;
                int tags = 0;
                for (const auto& mark : levels->marks()) {
                    ends.insert(mark.end);
                    if (mark.tag.isEmpty()) continue;
                    ++tags;
                    if (!QRectF(0, 0, 584, 185).contains(mark.tag)) throw Failure("naked level tag leaves the pane");
                }
                // Far: all three ends; squares (from mid day -2): the touched and the open line.
                std::set<sentinel::profile::LevelEnd> want{sentinel::profile::LevelEnd::Touched, sentinel::profile::LevelEnd::Open};
                if (profile.naked == profile_render::Naked::All) want.insert(sentinel::profile::LevelEnd::Unresolved);
                if (ends != want || tags == 0) {
                    std::string got;
                    for (const auto& mark : levels->marks())
                        got += " " + mark.text + "/" + std::to_string(int(mark.level)) + "/" + std::to_string(int(mark.end)) +
                               (mark.tag.isEmpty() ? "" : "/tag");
                    throw Failure("naked levels: unexpected line ends or no tag:" + got);
                }
            }
            if (profile.priceSpan > 1000) {
                const auto data = profile_scene::result();
                const double tick = double(data.profile->data().grid.profileTick) / data.profile->data().grid.priceScale;
                const int y = int(std::floor(camera.yDev((double(data.time.valueArea->poc) + 0.5) * tick)));
                bool fullPoc = false;
                if (y >= 0 && y < 185 * dpr) for (int x = 0; x < 584 * dpr; ++x)
                    fullPoc |= h.image.pixelColor(x, y) == chart::ChartLookSettings::profilePoc() &&
                               h.image.pixel(x, y) != plain.pixel(x, y);
                if (!fullPoc) throw Failure("subpixel profile has no full-colour POC pixel");
            }
            if (profile.partial && profile.look == Look::Blocks) {
                const auto marked = h.image;
                item->publish(profile_scene::snapshot(true, true));
                h.settle("profiles same rows with complete coverage", false);
                const auto building = profile_scene::result(profile_scene::Start, profile_scene::Coverage::Building);
                const double edge = camera.xDev(building.lastDataMinuteEndMs);
                int edgePixels = 0;
                for (int y = 0; y < marked.height(); ++y) for (int x = 0; x < marked.width(); ++x) {
                    if (marked.pixel(x, y) == h.image.pixel(x, y)) continue;
                    if (x + 1 <= edge - 3 || x >= edge)
                        throw Failure("partial profiles dimmed the body or marked a hole/empty session");
                    ++edgePixels;
                }
                if (!edgePixels) throw Failure("building profile has no live right-edge mark");
                item->publish(profile_scene::snapshot(true));
                h.settle("profiles live marker restored", false);
            }
            for (int y = 0; y < h.image.height(); ++y) for (int x = 0; x < h.image.width(); ++x)
                if ((x >= 584 * dpr || y >= 185 * dpr) && h.image.pixel(x, y) != plain.pixel(x, y))
                    throw Failure("profile ink escaped the price pane");
        }});
    }
    return s;
}

QString outDir() {
    const QString dir = qEnvironmentVariable("SENTINEL_GOLDEN_OUT_DIR");
    if (!dir.isEmpty()) return dir;
    return QDir::cleanPath(QCoreApplication::applicationDirPath() + "/../../golden-out");
}
} // namespace

int main(int argc, char** argv) {
    bool bless = false;
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--bless") bless = true;
        else { std::fprintf(stderr, "unknown argument: %s\n", argv[i]); return 2; }
    }
    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")) qputenv("QT_QPA_PLATFORM", "offscreen");
    QGuiApplication app(argc, argv);
    DisplayTime::instance().setLocalZone(QTimeZone::utc());
    DisplayTime::instance().setZone("UTC"); // goldens never inherit the host's zone
    QString error;
    lab::selectQuickSceneGraph(&error);
    Q_INIT_RESOURCE(sentinel_ui_fonts);
    Q_INIT_RESOURCE(heatmap_shaders); // trade_bubble / msdf qsb: static lib resource
    try {
        std::printf("[sentinel] %s\n", lab::describeRhi().toStdString().c_str());
        const bool owner =
#ifdef Q_OS_MACOS
            true;
#else
            false;
#endif
        if (const QString why = lab::gpuUnavailableReason(); !why.isEmpty()) {
            if (owner) throw Failure("golden: no GPU on the Mac: " + why.toStdString());
            std::fprintf(stderr, "ChartGolden: SKIPPED (GPU case skipped: %s)\n", why.toStdString().c_str());
            return 77;
        }
        QTemporaryDir dir;
        if (!dir.isValid()) throw Failure("temporary fixture directory failed");
        configureFixture(dir);

        QString key;
        std::vector<std::pair<QString, QImage>> images;
        QJsonObject mine;
        {
            const auto list = scenes();
            for (const auto& sc : list) {
                Harness h;
                if (key.isEmpty()) {
                    const auto info = h.scene.rhi()->driverInfo();
                    key = QString::fromLatin1(h.scene.rhi()->backendName()) + ":" + QString::fromUtf8(info.deviceName);
                    std::printf("ChartGolden: device key '%s' (%s)\n", key.toStdString().c_str(),
                                lab::describeRhi().toStdString().c_str());
                }
                sc.run(h);
                // The picture and the mapping are read from the last settled frame.
                const auto hash = hashOf(h.image, serializeFrame(h.ugr->currentFrameContext()));
                mine[sc.name] = hash;
                images.emplace_back(QString::fromLatin1(sc.name), h.image);
                if (qEnvironmentVariableIsSet("SENTINEL_GOLDEN_DUMP_ALL")) { // look at every scene
                    QDir().mkpath(outDir());
                    h.image.save(outDir() + "/" + sc.name + ".png");
                }
                std::printf("ChartGolden: %s %s\n", sc.name, hash.toStdString().c_str());
            }
        }
        const bool required = owner && key == kRequiredKey;
        if (owner && !required)
            std::fprintf(stderr, "ChartGolden: WARNING this Mac is '%s', not '%s': baselines are checked when present\n",
                         key.toStdString().c_str(), kRequiredKey);

        QFile file(testpaths::qsource("tests/render/golden/frames.json"));
        QJsonObject keys;
        if (file.open(QIODevice::ReadOnly)) {
            keys = QJsonDocument::fromJson(file.readAll()).object().value("keys").toObject();
            file.close();
        } else if (!bless && required) {
            throw Failure("golden: required baseline missing for " + key.toStdString() + "/(manifest frames.json)");
        }
        if (bless) {
            keys[key] = mine;
            if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) throw Failure("cannot write frames.json");
            file.write(QJsonDocument(QJsonObject{{"version", 1}, {"keys", keys}}).toJson(QJsonDocument::Indented));
            std::puts("ChartGolden: blessed");
            return 0;
        }
        const QJsonObject expected = keys.value(key).toObject();
        int failures = 0;
        for (const auto& [name, image] : images) {
            const QString want = expected.value(name).toString();
            if (want.isEmpty()) {
                if (required || !keys.value(key).isUndefined()) {
                    std::fprintf(stderr, "golden: required baseline missing for %s/%s\n", key.toStdString().c_str(),
                                 name.toStdString().c_str());
                    ++failures;
                }
                continue;
            }
            if (want != mine.value(name).toString()) {
                QDir().mkpath(outDir());
                image.save(outDir() + "/" + name + ".png");
                std::fprintf(stderr, "golden: MISMATCH %s/%s expected %s actual %s (png in %s)\n", key.toStdString().c_str(),
                             name.toStdString().c_str(), want.toStdString().c_str(),
                             mine.value(name).toString().toStdString().c_str(), outDir().toStdString().c_str());
                ++failures;
            }
        }
        if (required || !expected.isEmpty())
            for (const QString& name : expected.keys())
                if (!mine.contains(name)) {
                    std::fprintf(stderr, "golden: scene in manifest not produced: %s\n", name.toStdString().c_str());
                    ++failures;
                }
        if (!owner && expected.isEmpty()) {
            std::fprintf(stderr, "ChartGolden: SKIPPED (no baseline for '%s' on this machine)\n", key.toStdString().c_str());
            return 77;
        }
        if (failures) return 1;
        std::puts("ChartGolden: PASS");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "ChartGolden: %s\n", e.what());
        return 1;
    }
}
