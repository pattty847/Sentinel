// TpoOverlayRenderer: each profile's title block and its POC/VAH/VAL labels (render thread).
// Built with the session layout; placed inside the price pane every frame without rebuilding
// unless the set of labels that fit changes.
#include "TpoOverlayRenderer.hpp"
#include "TpoOverlayDraw.hpp"

#include "ChartTextAtlas.hpp"
#include "ChartTextNode.hpp"

#include <QSGNode>
#include <cstring>
#include <limits>

using namespace tpo_draw;

namespace {
// Title block: text size, padding and the gap to the profile's top or the POC row (px).
constexpr double kTitleFontPx = 12.0;
constexpr double kTitlePadPx = 5.0;
constexpr double kTitleGapPx = 6.0;
// Level labels left of the session start: text size, chip padding and the gap kept to the
// initial-balance bar (px). Shown only when the chip fits the previous session's end gap.
constexpr double kLabelFontPx = 11.0;
constexpr double kLabelPadPx = 3.0;
constexpr double kLabelGapPx = 3.0;
enum { TitleText, ToneText, LabelLight, LabelDark };

void putText(const TpoOverlayRenderer& renderer, std::vector<ChartGlyphInstance>& out, const ChartTextAtlas& atlas,
             const std::string& text, double x, double centreY, double scale,
             void (TpoOverlayRenderer::*append)(std::vector<ChartGlyphInstance>&, const ChartTextAtlas&, char,
                                                float, float, float) const) {
    for (const char c : text) {
        const double advance = atlas.glyph(QChar(c)).advance * scale;
        (renderer.*append)(out, atlas, c, static_cast<float>(x + advance * 0.5), static_cast<float>(centreY),
                           static_cast<float>(scale));
        x += advance;
    }
}
} // namespace

std::optional<double> TpoOverlayRenderer::titleTop(double natural, double h, double paneTop, double paneBottom,
                                                   double pocTop, double pocBottom) {
    if (!(paneBottom - paneTop >= h)) return std::nullopt;
    if (natural >= paneTop && natural + h <= paneBottom) return natural;
    const bool atTop = natural < paneTop;
    double y = atTop ? paneTop : paneBottom - h;
    if (y < pocBottom && y + h > pocTop) {
        // Stuck to an edge over the POC row: the other side of the row, when the pane holds it.
        const double other = atTop ? pocBottom + kTitleGapPx : pocTop - kTitleGapPx - h;
        if (other >= paneTop && other + h <= paneBottom) y = other;
    }
    return y;
}

void TpoOverlayRenderer::rebuildAnnotations(Session& session, const LayoutKey& key, const ChartTextAtlas& atlas,
                                            int64_t topAbs, double basePx) {
    const SessionInput& in = *session.input;
    const tpo::ProfileRows& profile = session.profile;
    const tpo::StyleModel& look = key.look;
    const auto snap = [&key](double logical) { return std::round(logical * key.dpr) / key.dpr; };
    auto& glyphs = session.annotationGlyphs;
    for (auto& g : glyphs) g.clear();
    session.title = false;
    session.labelCount = 0;
    session.labelMask = ~0u; // placement redraws the labels that fit
    QSGGeometry* background = session.titleBackground->geometry();
    if (background->vertexCount() != 6) background->allocate(6);
    std::memset(static_cast<void*>(background->vertexDataAsColoredPoint2D()), 0, sizeof(QSGGeometry::ColoredPoint2D) * 6);
    const int rows = profile.rows();
    const double periodPx = key.sessionPx * static_cast<double>(session.periodMs) /
                            static_cast<double>(std::max<int64_t>(1, session.endMs - session.startMs));
    const int group = profile.group();
    const auto rowTop = [&](int row) {
        return static_cast<double>(topAbs - (profile.minGroup() + row + 1) * group) * basePx;
    };
    if (key.annotate && rows > 0 && atlas.fontPx() > 0) {
        // Title block in its own origin; hidden when wider than the session minus its end gap.
        const double scale = kTitleFontPx / atlas.fontPx();
        const auto width = [&](const std::string& text) {
            double w = 0.0;
            for (const char c : text) w += atlas.glyph(QChar(c)).advance * scale;
            return w;
        };
        double labelW = 0.0, valueW = 0.0;
        for (const auto& line : in.title.lines) {
            labelW = std::max(labelW, width(line.label));
            valueW = std::max(valueW, width(line.value));
        }
        const double boxW = std::ceil(std::max(width(in.title.name), labelW + width(" ") + valueW) + 2 * kTitlePadPx);
        const double lineH = std::round(kTitleFontPx * 1.3);
        const size_t lineCount = in.title.lines.size() + (in.title.name.empty() ? 0 : 1);
        const double boxH = lineH * static_cast<double>(lineCount) + kTitlePadPx;
        if (lineCount > 0 && boxW <= key.sessionPx - kSplitEndGapSquares * periodPx) {
            tpo::Rgba bg = tpo::kChartBackground;
            bg.a = 225;
            writeQuad(background->vertexDataAsColoredPoint2D(), 0.0f, 0.0f, static_cast<float>(boxW),
                      static_cast<float>(boxH), bg);
            double centreY = kTitlePadPx * 0.5 + lineH * 0.5;
            const auto put = [&](int text, const std::string& value, double x) {
                putText(*this, glyphs[size_t(text)], atlas, value, x, centreY, scale, &TpoOverlayRenderer::appendGlyph);
            };
            if (!in.title.name.empty()) { put(TitleText, in.title.name, kTitlePadPx); centreY += lineH; }
            for (const auto& line : in.title.lines) {
                put(TitleText, line.label, kTitlePadPx);
                put(line.tone != 0 ? ToneText : TitleText, line.value, boxW - kTitlePadPx - width(line.value));
                centreY += lineH;
            }
            session.title = true;
            session.titleH = boxH;
            session.titleW = boxW;
            session.titleNatural = snap(rowTop(rows - 1) - kTitleGapPx) - boxH;
            const tpo::ValueArea& va = profile.valueArea();
            const double none = std::numeric_limits<double>::quiet_NaN(); // nothing to keep clear
            session.pocTop = va.valid() ? rowTop(va.poc) : none;
            session.pocBottom = va.valid() ? rowTop(va.poc) + key.cellH : none;
        }

        // Label candidates: POC, VAH, VAL at the left end of their lines, right of the previous
        // session's histogram (its end gap) and left of the initial-balance bar.
        const double labelScale = kLabelFontPx / atlas.fontPx();
        session.labelW = std::round(3 * atlas.glyph(QChar('A')).advance * labelScale + 2 * kLabelPadPx);
        session.labelH = std::round(kLabelFontPx * 1.35);
        const double minPx = 1.0 / key.dpr;
        const double ibW = std::clamp(key.cellW * 0.25, std::max(minPx, 2.0), 4.0) + minPx;
        session.labelRight = snap(-ibW - kLabelGapPx);
        if (session.labelW + ibW + 2 * kLabelGapPx <= kSplitEndGapSquares * periodPx) {
            const tpo::LevelLines lines = tpo::levelLines(profile, look);
            for (int i = 0; i < lines.count && session.labelCount < 3; ++i) {
                const auto& line = lines.lines[static_cast<size_t>(i)];
                if (line.level != tpo::Level::Poc && line.level != tpo::Level::Vah && line.level != tpo::Level::Val) continue;
                session.labelLevel[size_t(session.labelCount)] = line.level;
                session.labelY[size_t(session.labelCount++)] = (static_cast<double>(topAbs) - line.ticks) * basePx;
            }
        }
    }
    session.titleBackground->markDirty(QSGNode::DirtyGeometry);
    const tpo::Rgba tone = std::any_of(in.title.lines.begin(), in.title.lines.end(),
        [](const TitleLine& line) { return line.tone < 0; }) ? key.sellColor : key.buyColor;
    session.annotationText[TitleText]->updateGeometry(glyphs[TitleText]);
    session.annotationText[TitleText]->setColor(qcolor(look.letters.color, 0.9));
    session.annotationText[ToneText]->updateGeometry(glyphs[ToneText]);
    session.annotationText[ToneText]->setColor(qcolor(tone, 1.0));
    session.annotationText[LabelLight]->setColor(qcolor(look.tags.color, 1.0));
    session.annotationText[LabelDark]->setColor(kDarkText);
}

void TpoOverlayRenderer::rebuildLabels(Session& session, const ChartTextAtlas& atlas) {
    const tpo::StyleModel& look = session.built.look;
    QSGGeometry* geometry = session.labels->geometry();
    if (geometry->vertexCount() != 3 * 6) geometry->allocate(3 * 6);
    auto* v = geometry->vertexDataAsColoredPoint2D();
    std::memset(static_cast<void*>(v), 0, sizeof(QSGGeometry::ColoredPoint2D) * 3 * 6);
    auto& light = session.annotationGlyphs[LabelLight];
    auto& dark = session.annotationGlyphs[LabelDark];
    light.clear(); dark.clear();
    session.levelLabels = 0;
    const double scale = atlas.fontPx() > 0 ? kLabelFontPx / atlas.fontPx() : 0.0;
    const double dpr = session.built.dpr > 0 ? session.built.dpr : 1.0;
    for (int i = 0; i < session.labelCount; ++i) {
        if (!(session.labelMask & (1u << i))) continue;
        const tpo::Level level = session.labelLevel[size_t(i)];
        const double top = std::round((session.labelY[size_t(i)] - session.labelH * 0.5) * dpr) / dpr;
        tpo::Element style = tpo::levelElement(look, level);
        style.opacity = look.tags.opacity;
        const tpo::Rgba chip = tpo::elementColor(style);
        const double left = session.labelRight - session.labelW;
        writeQuad(v + 6 * session.levelLabels, static_cast<float>(left), static_cast<float>(top),
                  static_cast<float>(session.labelRight), static_cast<float>(top + session.labelH), chip);
        putText(*this, tpo::prefersDarkText(chip) ? dark : light, atlas, tpo::levelName(level), left + kLabelPadPx,
                top + session.labelH * 0.5, scale, &TpoOverlayRenderer::appendGlyph);
        ++session.levelLabels;
    }
    session.labels->markDirty(QSGNode::DirtyGeometry);
    session.annotationText[LabelLight]->updateGeometry(light);
    session.annotationText[LabelDark]->updateGeometry(dark);
}

void TpoOverlayRenderer::placeAnnotations(Session& session, const ChartTextAtlas& atlas, double tx, double ty,
                                          const QRectF& pane) {
    // Labels: only chips that fit the pane fully, with the right-edge tags' overlap rule.
    std::array<double, 5> ys{};
    for (int i = 0; i < session.labelCount; ++i) ys[size_t(i)] = ty + session.labelY[size_t(i)];
    const unsigned mask = tpo::placeTags(ys, session.labelCount, session.labelH, pane.top(), pane.bottom());
    if (mask != session.labelMask) { session.labelMask = mask; rebuildLabels(session, atlas); }
    int drawn = 0;
    session.labelRects = {};
    for (int i = 0; i < session.labelCount; ++i)
        if (mask & (1u << i))
            session.labelRects[size_t(drawn++)] = QRectF(tx + session.labelRight - session.labelW,
                                                          ys[size_t(i)] - session.labelH * 0.5, session.labelW, session.labelH);

    // Title: above its profile when there is room, else held inside the pane (titleTop).
    const double dpr = session.built.dpr > 0 ? session.built.dpr : 1.0;
    const auto top = session.title
        ? titleTop(ty + session.titleNatural, session.titleH, pane.top(), pane.bottom(),
                   ty + session.pocTop, ty + session.pocBottom)
        : std::nullopt;
    const double alpha = top ? 1.0 : 0.0;
    const double y = top ? std::round(*top * dpr) / dpr : session.titleTy;
    if (alpha != session.titleAlpha) { session.titleOpacity->setOpacity(alpha); session.titleAlpha = alpha; }
    if (top && (tx != session.titleTx || y != session.titleTy)) {
        setTransform(session.titleTransform, tx, y);
        session.titleTx = tx; session.titleTy = y;
    }
    session.titleRect = top ? QRectF(tx, y, session.titleW, session.titleH) : QRectF();
}
