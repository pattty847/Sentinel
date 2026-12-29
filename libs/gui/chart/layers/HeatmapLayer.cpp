#include "chart/layers/HeatmapLayer.hpp"
#include "chart/layers/RenderSequence.hpp"
#include "chart/core/ChartFrame.hpp"
#include "chart/core/ChartViewController.hpp"
#include "render/heatmap/HeatmapGpuLayer.hpp"
#include "render/ChartTextRenderer.hpp"
#include "SentinelLogging.hpp"
#include "marketdata/model/TradeData.h"
#include <QSGOpacityNode>
#include <QSGSimpleRectNode>
#include <QQuickWindow>

namespace chart {
HeatmapLayer::HeatmapLayer() = default;
HeatmapLayer::~HeatmapLayer() = default;
void HeatmapLayer::initialize() {
    gpu = std::make_unique<heatmap::gpu::HeatmapGpuLayer>();
    gpu->setNowBook([this] { return nowBook.take(); }, [this] { return nowBook.held(); });
    QObject::connect(gpu.get(), &heatmap::gpu::HeatmapGpuLayer::frameRequested, gpu.get(),
                     [this] { if (queueUpdate) queueUpdate(); });
    tileStats_ = gpu->tileStatsPtr();
}
void HeatmapLayer::onRootRebuilt() {
    gate_ = nullptr;
    tile_ = nullptr;
    noticeCards_ = {};
    prepared_ = false;
    m_gpuLabelsIncomplete.store(false);
    m_gpuLabelSignature.store(0);
    m_heatmapLabelGlyphs.clear();
    if (gpu) gpu->retireFrame();
}
QSGNode* HeatmapLayer::createContainer() {
    gate_ = new QSGOpacityNode();
    gate_->setOpacity(0);
    return gate_;
}
void HeatmapLayer::updateNodes(const ChartFrame& sync, LayerNodeContext&) {
    if (!gpu) return;
    const auto& frame = sync.context;
    const auto& cam = frame.raster;
    heatmap::gpu::HeatmapTileNode::Frame tileFrame;
    std::optional<heatmap::gpu::ViewWindow> binView;
    if (sync.binView) binView = heatmap::gpu::ViewWindow{sync.binView->timeLo, sync.binView->timeHi,
                                                      sync.binView->priceLo, sync.binView->priceHi};
    const heatmap::gpu::ViewWindow view{cam.drawnStartMs, cam.drawnEndMs, cam.drawnMinPrice, cam.drawnMaxPrice};
    // Source suspension releases residency. A transient drawn/bin rejection only
    // closes the gate: destroying an admitted source's tile would trigger GPU-loss builds.
    if (!gpu->admitFrame(frame.surfaceBounds, view, binView)) {
        if (tile_ && gpu->densitySuspended()) {
            gate_->removeChildNode(tile_);
            delete tile_;
            tile_ = nullptr;
            gpu->retireFrame();
        }
        if (gate_->opacity() != 0) {
            gate_->setOpacity(0);
            gpu->retireFrame(bool(tile_));
        }
        prepared_ = false;
        m_heatmapLabelGlyphs.clear();
        m_gpuLabelSerial = 0;
        m_gpuLabelSignature.store(0);
        m_gpuLabelsIncomplete.store(false);
        return;
    }
    prepared_ = prepareHeatmap(sync.drawHeatmap, cam.valid,
        [&](auto& target) {
            if (!gpu->prepareFrame(target, frame.surfaceBounds, view, sync.coverageGamma, binView)) return false;
            market_ = target.market;
            return true;
        }, *gate_, [&](auto&& target) {
            if (!tile_) {
                tile_ = new heatmap::gpu::HeatmapTileNode(tileStats_);
                gate_->prependChildNode(tile_); // under the notice cards
            }
            tile_->setFrame(std::move(target));
        }, tileFrame);
}
void HeatmapLayer::afterRendering() {
    finishHeatmapFrame(tileStats_, m_gpuLabelsIncomplete,
        [this] { if (prepared_ && tile_ && queueUpdate) queueUpdate(); },
        [this] { if (prepared_ && tile_ && queueLabelCheck) queueLabelCheck(); });
}
ChartTextRule HeatmapLayer::textRule() const { return gpu ? chart::textRule(gpu->settings()) : ChartTextRule{}; }
bool HeatmapLayer::labelsChangedSinceDraw() const {
    return gpu && gpu->labelSignature() != m_gpuLabelSignature.load();
}

bool HeatmapLayer::canLabelBook(const std::optional<OpenBucket>& bucket,
                                const chart_raster::RasterCamera& cam, double tick) const {
    if (cam.rowPxF < textRule().minCellHeight() * cam.dpr - 1) return false;
    return bucket && bucket->confirmed && bucket->inView && bucket->tfMs == gpu->tfMs() &&
           tileStats_->drawnTickUnits.load() == gpu->tickUnits() && !tileStats_->crossfading.load() &&
           !tileStats_->holding.load() && tick > 0;
}

bool HeatmapLayer::bookLabelsMatch(const LabelWindow& window,
                                   const std::shared_ptr<const heatmap::LabelCells>& history,
                                   const std::shared_ptr<const heatmap::gpu::NowBook>& book) const {
    if (!bookLabels_ || history_ != history || book_ != book || bookBucket_ != window.column) return false;
    const auto& grid = bookLabels_->grid;
    return grid.tfMs == window.tfMs && grid.tick == window.tick &&
           (history || (grid.firstBin == window.bottom && grid.rows == window.top - window.bottom));
}

// Keep the live column separate so a new book does not copy or re-shape
// the worker's entire history. Both publications remain immutable.
std::shared_ptr<const heatmap::LabelCells> HeatmapLayer::bookLabels(
    const std::shared_ptr<const heatmap::LabelCells>& history, const chart_raster::RasterCamera& cam) {
    const auto bucket = openBucket(cam);
    const double tick = gpu->tickPrice();
    if (!canLabelBook(bucket, cam, tick)) return {};
    const auto book = nowBook.take(); // same copy as prepareFrame, GUI still blocked
    if (!book->available() || book->symbol != gpu->symbol()) return {};
    const auto column = bucket->fromMs / bucket->tfMs;
    const double bottom = std::max(0.0, std::floor(cam.drawnMinPrice / tick));
    const double top = std::ceil(cam.drawnMaxPrice / tick);
    if (!(top > bottom && top < 0x1p52 && top - bottom <= heatmap::gpu::HeatmapGpuLayer::kMaxLabelCells))
        return {};
    if (history && (column < history->grid.firstBucket ||
        column >= history->grid.firstBucket + history->grid.columns)) return {};
    const size_t x = history ? size_t(column - history->grid.firstBucket) : 0;
    if (!history) m_gpuLabelColumns.resize(1);
    m_gpuLabelColumns[x] = 1;
    if (bookLabelsMatch({column, bucket->tfMs, tick, bottom, top}, history, book)) return bookLabels_;

    auto result = std::make_shared<heatmap::LabelCells>();
    auto& grid = result->grid;
    if (history) {
        grid = history->grid;
        result->key = history->key;
        result->key.firstBucket = column;
        result->key.columns = 1;
    } else {
        grid.firstBin = int64_t(bottom);
        grid.rows = uint32_t(top - bottom);
        grid.tick = tick;
        grid.tfMs = bucket->tfMs;
        result->key.tickUnits = grid.tickUnits = gpu->tickUnits();
        result->key.priceScale = grid.priceScale = gpu->priceScale();
        result->key.asset = book->symbol.substr(0, book->symbol.find('-'));
    }
    grid.firstBucket = column;
    grid.columns = 1;
    result->cells.resize(grid.rows);
    fillBookColumn(*result, *book, tick);
    book_ = book;
    history_ = history;
    bookBucket_ = column;
    return bookLabels_ = result;
}

void HeatmapLayer::fillBookColumn(heatmap::LabelCells& result,
                                  const heatmap::gpu::NowBook& book, double tick) {
    const auto& grid = result.grid;
    heatmap::gpu::binNowColumn(book, tick, grid.firstBin, grid.rows, gpu->displayScale(), sums_, words_);
    for (uint32_t y = 0; y < grid.rows; ++y) {
        auto& cell = result.cells[y];
        cell = {};
        cell.word = words_[y];
        if (heatmap::tiles::cellState(cell.word) != heatmap::tiles::kCellValid || !(cell.word & 0x7fff)) continue;
        const auto row = grid.rows - 1 - y;
        cell.value = std::max(sums_[row][0], sums_[row][1]);
        heatmap::formatLabelCell(cell, (grid.firstBin + row + 0.5) * tick);
    }
}

void HeatmapLayer::submitLabels(const ChartFrame& snapshot, LayerNodeContext& context, std::span<const QRectF> cards, std::span<const QRectF> candles) {
    const auto& frame = snapshot.context;
    const bool prepared = prepared_;
    submitNowNotice(snapshot, context);
    if (m_heatmapLabelGlyphs.capacity() < heatmap::gpu::HeatmapLabelLayout::kMaxGlyphs)
        m_heatmapLabelGlyphs.reserve(heatmap::gpu::HeatmapLabelLayout::kMaxGlyphs);
    const bool showLabels = prepared && context.atlasReady && context.window && gpu->settings().showLabels;
    const auto labels = showLabels ? gpu->labelsForFrame() : nullptr;
    m_gpuLabelSerial = labels ? labels->key.serial : 0;
    // Keep the asynchronous history signature independent of per-frame book changes.
    m_gpuLabelColumns.clear();
    const size_t matched = labels ? gpu->matchLabelColumns(*labels, m_gpuLabelColumns) : 0;
    m_gpuLabelSignature.store(heatmap::gpu::HeatmapGpuLayer::labelSignature(labels.get(), m_gpuLabelColumns, matched));
    const auto book = showLabels ? bookLabels(labels, frame.raster) : nullptr;
    const auto& cells = labels ? labels : book;
    if (!cells) {
        m_heatmapLabelGlyphs.clear();
        m_gpuLabelsIncomplete.store(prepared && gpu->labelsPending());
        return;
    }
    const auto& settings = gpu->settings();
    heatmap::gpu::LabelStyle style;
    if (labels) style.book = book;
    style.occlusion = cards;
    style.candles = candles;
    style.usd = settings.labelCurrency != "asset";
    style.currencySymbol = settings.labelCurrencySymbol;
    style.rule = chart::textRule(settings);
    style.window = {gpu->drawStyle().codeFloor, gpu->drawStyle().codeRange};
    style.tick = gpu->drawStyle().tick;
    style.palette = gpu->palette();
    style.opacity = gpu->drawStyle().opacity;
    style.zoomTransition = frame.raster.colPxF != snapshot.rest.colPxF || frame.raster.rowPxF != snapshot.rest.rowPxF;
    m_gpuLabels.layout(cells, context.atlas, frame.mapping, frame.surfaceDpr, style,
                       m_heatmapLabelGlyphs, &m_gpuLabelColumns);
    const auto& st = m_gpuLabels.stats();
    m_gpuLabelsIncomplete.store(st.unmatched > 0 || (!labels && gpu->labelsPending()));
    sLog_Probe("heatmap.labels.layout", "serial=" << m_gpuLabelSerial << " labels=" << st.labels
               << " glyphs=" << st.glyphs << " sizePx=" << st.sizePx << " form=" << st.form << " wanted=" << st.wanted << " hidden=" << st.hidden
               << " dropped=" << st.droppedBudget << " unmatched=" << st.unmatched << " matchedColumns=" << matched);
    context.text.submitGlyphs(m_heatmapLabelGlyphs, ChartTextRenderer::Priority::Low);
}

bool HeatmapLayer::publishBook(const LiveOrderBook& book) {
    const bool changed = nowBook.publish(book);
    if (changed && gpu && heatmap::gpu::bookOnly(gpu->tfMs())) gpu->scheduleBoundary(); // the book itself drives it
    return changed;
}
bool HeatmapLayer::noteTrade(const Trade& trade) {
    using namespace std::chrono;
    return gpu && gpu->noteMarketTime(duration_cast<milliseconds>(trade.timestamp.time_since_epoch()).count());
}

// The bucket the book is drawn in, or would be once something dated confirms it.
std::optional<HeatmapLayer::OpenBucket> HeatmapLayer::openBucket(const chart_raster::RasterCamera& cam) const {
    const int64_t tf = tileStats_ ? tileStats_->drawnTfMs.load() : 0;
    if (tf <= 0) return std::nullopt;
    OpenBucket out{0, tf, false, heatmap::gpu::bookOnly(tf)};
    if (out.bookOnly) {
        const auto place = market_.placeOpen(tf);
        out.confirmed = place.confirmed;
        out.fromMs = place.confirmed ? place.bookMs : recording::floorDiv(market_.nowMs, tf) * tf;
    } else {
        // The average's forming bucket is the last drawn frame's; the time is this frame's.
        const int64_t end = tileStats_->liveEndMs.load();
        if (!end) return std::nullopt;
        const auto place = market_.place(end - tf, tf);
        out.confirmed = place.confirmed;
        out.fromMs = place.confirmed ? place.bookMs : end - tf;
    }
    out.inView = double(out.fromMs) < cam.drawnEndMs && double(out.fromMs + tf) > cam.drawnStartMs;
    return out;
}

void HeatmapLayer::submitNowNotice(const ChartFrame& snapshot, LayerNodeContext& context) {
    for (auto* card : noticeCards_)
        if (card && !card->rect().isEmpty()) card->setRect({});
    const auto& cam = snapshot.context.raster;
    if (!prepared_ || !context.atlasReady || !(context.atlas.fontPx() > 0) || !(cam.dpr > 0) || !(cam.tick > 0)) return;
    const auto bucket = openBucket(cam);
    if (!bucket) return;
    noticeGlyphs_.clear();
    if (bucket->inView) addBookNotices(bucket->confirmed, snapshot, context);
    if (bucket->bookOnly) addHistoryNotice(*bucket, snapshot, context);
    if (!noticeGlyphs_.empty()) context.text.submitGlyphs(noticeGlyphs_, ChartTextRenderer::Priority::High);
}

// A card ending at `right`, above or below the price position y, moved to stay inside the pane.
void HeatmapLayer::addNotice(const Notice& notice, const ChartFrame& snapshot, LayerNodeContext& context) {
    const QRectF& pane = snapshot.context.surfaceBounds;
    ChartTextRun run;
    run.text = notice.text;
    run.anchor = {notice.right, 0};
    run.hAlign = ChartTextRun::HorizontalAlign::Right;
    run.vAlign = ChartTextRun::VerticalAlign::Top;
    run.color = QColor(143, 163, 184);
    run.scale = 12.0f / context.atlas.fontPx();
    run.pixelSnap = true;
    QRectF box;
    if (!ChartTextLayout::measureRunRect(context.atlas, run, box)) return;
    box = box.adjusted(-4, -3, 4, 3).toAlignedRect();
    double top = std::clamp(std::round(notice.above ? notice.y - box.height() : notice.y), pane.top(),
                            std::max(pane.top(), pane.bottom() - box.height()));
    const double measuredTop = box.top();
    box.moveTop(top);
    if (notice.card == kHistoryCard) {
        if (box.left() < pane.left()) return;
        for (size_t i = 0; i < kHistoryCard; ++i) // under a card about the book, never over it
            if (const auto* other = noticeCards_[i]; other && other->rect().intersects(box)) box.moveTop(top = other->rect().bottom() + 2);
    }
    run.anchor.ry() += top - measuredTop;
    auto& back = noticeCards_[notice.card];
    if (!back) gate_->appendChildNode(back = new QSGSimpleRectNode(box, QColor(23, 33, 47)));
    else back->setRect(box);
    ChartTextLayout::appendRun(context.atlas, run, noticeGlyphs_);
}

void HeatmapLayer::addBookNotices(bool confirmed, const ChartFrame& snapshot, LayerNodeContext& context) {
    const auto& cam = snapshot.context.raster;
    const QRectF& pane = snapshot.context.surfaceBounds;
    const auto say = [&](size_t card, const QString& text, double y, bool above) {
        addNotice({card, text, pane.right() - 6, y, above}, snapshot, context);
    };
    const auto book = nowBook.take();
    const auto known = heatmap::gpu::nowBins(*book, cam.tick);
    const double lo = double(known.lo) * cam.tick, hi = double(known.end) * cam.tick;
    if (known.end <= known.lo) {
        say(0, QStringLiteral("Live book unavailable"), pane.top() + 2, false);
    } else if (!confirmed) {
        say(0, QStringLiteral("Live book awaiting candle"), pane.top() + 2, false);
    } else if (hi <= cam.drawnMinPrice || lo >= cam.drawnMaxPrice) {
        say(0, QStringLiteral("Live book unknown at these prices"), pane.top() + 2, false);
    } else {
        const auto y = [&](double price) { return pane.top() + cam.yDev(price) / cam.dpr; };
        const auto price = [](double value) { return QString::number(value, 'f', value < 100 ? 4 : 0); };
        if (hi < cam.drawnMaxPrice) say(0, QStringLiteral("Live book unknown above ") + price(hi), y(hi), true);
        if (lo > cam.drawnMinPrice) say(1, QStringLiteral("Live book unknown below ") + price(lo), y(lo), false);
    }
}

// Below 1m the pane left of the open bucket is blank because nothing is recorded, not because the book was empty.
void HeatmapLayer::addHistoryNotice(const OpenBucket& bucket, const ChartFrame& snapshot, LayerNodeContext& context) {
    const auto& cam = snapshot.context.raster;
    const QRectF& pane = snapshot.context.surfaceBounds;
    const double end = bucket.inView ? pane.left() + cam.xDev(double(bucket.fromMs)) / cam.dpr : pane.right();
    addNotice({kHistoryCard, QStringLiteral("No depth history below 1m"), std::floor(std::min(pane.right(), end)) - 10,
               pane.top() + 2, false}, snapshot, context);
}

void HeatmapLayer::bindView(ChartViewController& view) {
    QObject::connect(gpu.get(), &heatmap::gpu::HeatmapGpuLayer::openBucketMoved, &view.commands(),
                     &ViewCommands::onOpenBucketMoved, Qt::DirectConnection);
}
} // namespace chart
