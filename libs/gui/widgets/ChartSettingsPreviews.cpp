#include "ChartSettingsPreviews.hpp"
#include "chart/core/ChartNumberFormat.hpp"
#include "chart/core/FlowInk.hpp"
#include "chart/shell/ChartLookSettings.hpp"
#include "render/CandlePixelGeometry.hpp"
#include "render/heatmap/HeatmapPalette.hpp"
#include "render/heatmap/HeatmapSettingsModel.hpp"
#include "themes/ThemePalette.hpp"
#include <QComboBox>
#include <QPainter>
#include <QWidget>
#include <algorithm>
#include <array>

namespace chartsettings {
namespace {
using Settings = heatmap::HeatmapChartSettings;
using Look = chart::ChartLookSettings;

class Example : public QWidget {
public:
    Example(heatmap::HeatmapSettingsModel *model, QWidget *parent, int height)
        : QWidget(parent), model_(model) {
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        setMinimumWidth(240);
        setFixedHeight(height);
        if (model_) connect(model_, &heatmap::HeatmapSettingsModel::changed, this, [this] { update(); });
    }

protected:
    heatmap::HeatmapSettingsModel *model_;
};

struct Bar { double open, high, low, close; };
// Values as percentages of the height, measured from the bottom.
constexpr Bar bars[] = {{21, 38, 12, 34}, {34, 46, 29, 42}, {42, 49, 24, 31}, {31, 61, 26, 54},
                        {54, 75, 42, 67}, {67, 72, 45, 49}, {49, 56, 32, 37}, {37, 65, 31, 61},
                        {61, 79, 52, 72}, {72, 87, 65, 82}, {82, 90, 60, 65}, {65, 69, 43, 51},
                        {51, 73, 47, 67}, {67, 88, 55, 79}, {79, 87, 62, 70}};

class CandlePreview final : public Example {
public:
    CandlePreview(heatmap::HeatmapSettingsModel *model, QComboBox *style, QWidget *parent)
        : Example(model, parent, 108), style_(style) {
        setObjectName("candlePreview");
        setAccessibleName("Candle preview");
        setAccessibleDescription("Sample prices with the selected style, colours, widths and opacity.");
        connect(style, &QComboBox::currentIndexChanged, this, [this] { update(); });
    }

private:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.fillRect(rect(), Look::chartBackground());
        if (!model_) return;
        for (int i : {1, 2, 3}) p.fillRect(0, height() * i / 4, width(), 1, theme::divider());
        const auto &s = model_->settings();
        const QColor up(QString::fromStdString(s.candleUpColor)), down(QString::fromStdString(s.candleDownColor));
        const QColor wick(QString::fromStdString(s.candleWickColor));
        const auto y = [this](double value) { return height() * (1 - value / 100); };
        const int style = style_->currentIndex();
        const double step = (width() - 16.) / std::size(bars);
        const double dpr = devicePixelRatioF();
        for (size_t i = 0; i < std::size(bars); ++i) {
            const auto &bar = bars[i];
            const bool rising = bar.close >= bar.open;
            QColor body = rising ? up : down;
            body.setAlpha(candle_pixels::bodyAlpha(s.candleBodyOpacity));
            const double left = 8 + step * i;
            if (style == 2) {
                if (i + 1 == std::size(bars)) break;
                p.setRenderHint(QPainter::Antialiasing);
                p.setPen(QPen(body, 1.5));
                p.drawLine(QPointF(left + step / 2, y(bar.close)), QPointF(left + step * 1.5, y(bars[i + 1].close)));
                continue;
            }
            const auto box = candle_pixels::body(left, left + step, y(bar.open), y(bar.close), dpr, true, true,
                                                 s.candleBodyFraction, s.candleMaxBodyPx);
            const auto stem = candle_pixels::stroke((box.x.lo + box.x.hi) / 2, s.candleWickWidth, dpr);
            p.fillRect(QRectF(stem.lo, y(bar.high), stem.hi - stem.lo, y(bar.low) - y(bar.high)),
                       wick.isValid() ? wick : rising ? up : down);
            const QRectF bounds(box.x.lo, box.y.lo, box.x.hi - box.x.lo, box.y.hi - box.y.lo);
            if (style == 1 && rising) {
                const double line = std::clamp(bounds.width() * .12, 1., 3.);
                p.setPen(QPen(body, line));
                p.drawRect(bounds.adjusted(line / 2, line / 2, -line / 2, -line / 2));
            } else {
                p.fillRect(bounds, body);
            }
        }
        if (style == 2 && s.candleBodyOpacity == 0) {
            p.setPen(theme::text2());
            p.drawText(rect(), Qt::AlignCenter, "Line hidden at 0% opacity");
        }
    }
    QComboBox *style_;
};

constexpr std::array<std::array<double, 2>, 6> volumes{{
    {.03, .10}, {.19, .46}, {.36, .82}, {.74, .39}, {.42, .18}, {.13, .02}
}};
constexpr double maxSide = .82;

chart::FlowRgb rgb(const QColor &c) { return {uint8_t(c.red()), uint8_t(c.green()), uint8_t(c.blue())}; }

void drawSide(QPainter &p, const QRect &cell, const Settings &s, bool bid, double volume, double price) {
    const auto tier = chart::flowTier(volume, price, maxSide, s.footprintDustNotional);
    QColor colour = bid ? Look::footprintSellAggr() : Look::footprintBuyAggr();
    const int length = s.footprintFill == "brightness" ? cell.width() : qRound(cell.width() * volume / maxSide);
    double alpha = chart::flowFillAlpha(volume, maxSide);
    if (s.footprintFill == "length") alpha = .5;
    if (s.footprintFill == "both") alpha = chart::kFlowMinFillAlpha + (.5 - chart::kFlowMinFillAlpha) * volume / maxSide;
    colour.setAlphaF(float(alpha));
    p.fillRect(bid ? cell.right() - length + 1 : cell.left(), cell.top(), length, cell.height(), colour);
    if (!s.footprintNumbers || tier == chart::FlowTier::Dust) return;
    const bool light = chart::flowInkIsLight(rgb(colour), alpha, rgb(Look::chartBackground()),
                                             rgb(Look::footprintText()), rgb(Look::footprintInkDark()));
    auto ink = light ? Look::footprintText() : Look::footprintInkDark();
    ink.setAlphaF(float(chart::flowTextAlpha(tier)));
    p.setPen(ink);
    char amount[24];
    chart::formatChartNumber(volume, amount);
    p.drawText(cell, Qt::AlignCenter, QString::fromLatin1(amount));
}

class FootprintPreview final : public Example {
public:
    FootprintPreview(heatmap::HeatmapSettingsModel *model, QWidget *parent)
        : Example(model, parent, 154) {
        setObjectName("footprintPreview");
        setAccessibleName("Footprint preview");
        setAccessibleDescription("BTC-USD example with sell volume at the bid on the left and buy volume at the ask on the right.");
    }
private:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.fillRect(rect(), Look::chartBackground());
        if (!model_) return;
        const auto &s = model_->settings();
        QFont text(font());
        text.setPixelSize(12);
        p.setFont(text);
        const int gutter = s.footprintCandle == "spine" ? 6 : 18;
        const int left = gutter + 22;
        const int half = (width() - left - 78) / 2;
        const int mid = left + half;
        const int row = 19;
        constexpr int top = 29;
        const QRect bid(left, 4, half, 20), ask(mid + 1, 4, half, 20), price(mid + half + 5, 4, 66, 20);
        p.setPen(theme::text2());
        p.drawText(bid, Qt::AlignCenter, "Bid");
        p.drawText(ask, Qt::AlignCenter, "Ask");
        p.drawText(price, Qt::AlignCenter, "BTC-USD");
        p.fillRect(mid, top, 1, row * int(volumes.size()), theme::popupLine());
        const QColor up(QString::fromStdString(s.candleUpColor));
        const QColor wick(QString::fromStdString(s.candleWickColor));
        p.fillRect(11 + gutter / 2, top + 4, 2, 6 * row - 8, wick.isValid() ? wick : up);
        p.fillRect(12, top + row + 6, gutter, 3 * row + 6, up);
        for (int i = 0; i < int(volumes.size()); ++i) {
            const auto &amounts = volumes[size_t(i)];
            const int value = 98550 - i * 10;
            const int y = top + i * row;
            drawSide(p, {left, y, half, row}, s, true, amounts[0], value);
            drawSide(p, {mid + 1, y, half, row}, s, false, amounts[1], value);
            p.setPen(theme::text3());
            p.drawText(QRect(price.x(), y, price.width(), row), Qt::AlignCenter, QString::number(value));
        }
    }
};
} // namespace

QWidget *candlePreview(heatmap::HeatmapSettingsModel *model, QComboBox *style, QWidget *parent) {
    return new CandlePreview(model, style, parent);
}

QWidget *footprintPreview(heatmap::HeatmapSettingsModel *model, QWidget *parent) {
    return new FootprintPreview(model, parent);
}

PalettePreview::PalettePreview(heatmap::HeatmapSettingsModel *model, QWidget *parent)
    : QWidget(parent), model_(model) {
    setObjectName("palettePreview");
    setAccessibleName("Heatmap preview");
    setToolTip("Bid and ask colours from low to high liquidity, including opacity and tone mapping.");
    setAccessibleDescription(toolTip());
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    setMinimumWidth(240);
    setFixedHeight(std::max(100, fontMetrics().height() * 3 + 44));
    if (model) connect(model, &heatmap::HeatmapSettingsModel::changed, this, [this] { update(); });
}

void PalettePreview::setTone(float gamma, float contrast, float floor) {
    gamma_ = gamma;
    contrast_ = contrast;
    floor_ = floor;
    update();
}

void PalettePreview::paintEvent(QPaintEvent *) {
    QPainter p(this);
    p.fillRect(rect(), Look::chartBackground());
    if (!model_) return;
    namespace gpu = heatmap::gpu;
    const auto &s = model_->settings();
    const gpu::HeatmapPalette palette{gpu::paletteTexels(gpu::gradientsFor(s)), {gamma_, contrast_, floor_}};
    const int left = fontMetrics().horizontalAdvance("Ask") + 20;
    const int w = width() - left - 10;
    const int top = fontMetrics().height() + 12;
    const int h = (height() - top - 12) / 2;
    p.setPen(theme::text2());
    const QRect axis(left, 5, w, top - 10);
    p.drawText(axis, Qt::AlignLeft | Qt::AlignVCenter, "Low");
    p.drawText(axis, Qt::AlignRight | Qt::AlignVCenter, "High");
    // The CPU reference of the GPU shader expects nonzero recording codes.
    // A synthetic code window traverses the whole range independently of the symbol.
    constexpr int samples = 512;
    QImage ramp(samples, 1, QImage::Format_ARGB32_Premultiplied);
    for (int side = 0; side < 2; ++side) {
        const int y = top + side * (h + 4);
        p.drawText(QRect(0, y, left - 10, h), Qt::AlignRight | Qt::AlignVCenter, side ? "Ask" : "Bid");
        for (int x = 0; x < samples; ++x) {
            const uint16_t code = uint16_t((x + 1) | (side ? 0x8000 : 0));
            const auto c = gpu::legacyRecordingColor(code, {1, samples - 1}, palette, float(s.opacity));
            ramp.setPixel(x, 0, qRgba(qRound(c[0] * 255), qRound(c[1] * 255),
                                      qRound(c[2] * 255), qRound(c[3] * 255)));
        }
        p.drawImage(QRect(left, y, w, h), ramp);
    }
    if (s.opacity == 0)
        p.drawText(QRect(left, top, w, height() - top), Qt::AlignCenter, "Hidden at zero opacity");
}
} // namespace chartsettings
