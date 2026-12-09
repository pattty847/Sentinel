#include "ProfileLevelNode.hpp"
#include "render/ChartTextAtlas.hpp"
#include "render/ChartTextNode.hpp"
#include "render/TpoOverlayDraw.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace profile_render {
namespace p = sentinel::profile;
namespace {
// Tag text size and chip padding (px); the gap kept to the pane edge; dash and gap of an
// unresolved line (px); alpha of a touched line and of an unresolved tag.
constexpr double kTagFontPx = 11.0, kTagPadPx = 3.0, kEdgePx = 2.0;
constexpr double kDashPx = 6.0, kDashGapPx = 4.0;
constexpr double kTouchedAlpha = 0.5, kUnresolvedTagAlpha = 0.6;
constexpr int kMaxDashes = 4096; // bounds geometry for any pane width

const char* levelTag(tpo::Level level) {
    return level == tpo::Level::Poc ? "nPOC" : level == tpo::Level::Vah ? "nVAH" : "nVAL";
}
// The POC in the profile's own POC colour (the blocks' and the squares' POC row); VAH and VAL
// in the TPO style's level-line colours.
tpo::Rgba levelColor(const Presentation& look, tpo::Level level, double alpha) {
    tpo::Rgba rgba;
    if (level == tpo::Level::Poc && look.colors[2].isValid()) {
        const auto& c = look.colors[2];
        rgba = {uint8_t(c.red()), uint8_t(c.green()), uint8_t(c.blue()), uint8_t(c.alpha())};
    } else {
        auto element = tpo::levelElement(look.tpoLook, level);
        element.opacity = 1.0;
        rgba = tpo::elementColor(element);
    }
    rgba.a = uint8_t(std::lround(rgba.a * alpha));
    return rgba;
}
// Ink bounds of a run at `scale`, relative to its pen origin.
QRectF inkBounds(const ChartTextAtlas& atlas, const std::string& text, double scale, double& advance) {
    QRectF bounds;
    advance = 0;
    for (const char c : text) {
        const auto& g = atlas.glyph(QChar(c));
        if (c != ' ')
            bounds = bounds.united(QRectF(advance + g.bounds.left() * scale, g.bounds.top() * scale,
                                          g.bounds.width() * scale, g.bounds.height() * scale));
        advance += g.advance * scale;
    }
    return bounds;
}
} // namespace

std::string levelPrice(int64_t price2, const p::Grid& grid) {
    // The tick's decimals, one more for a row centre between two of them. 128-bit
    // intermediates: twice the price times 10^decimals can pass INT64_MAX (PEPE's 9 decimals)
    // while the printed value itself fits.
    int decimals = 0;
    for (int64_t step = grid.profileTick; decimals < 9 && step % grid.priceScale != 0; step *= 10) ++decimals;
    __int128 scale = 1;
    for (int i = 0; i < decimals; ++i) scale *= 10;
    const bool negative = price2 < 0;
    const __int128 twice = negative ? -__int128(price2) : __int128(price2);
    if ((twice * scale) % (2 * __int128(grid.priceScale)) != 0) { ++decimals; scale *= 10; }
    // Exact: twice * 10^decimals / (2 * priceScale) is whole by construction.
    const __int128 value = twice * scale / (2 * __int128(grid.priceScale));
    const auto digits = [](__int128 v) {
        std::string out;
        do { out.insert(out.begin(), char('0' + int(v % 10))); v /= 10; } while (v > 0);
        return out;
    };
    auto whole = digits(value / scale);
    for (auto i = int(whole.size()) - 3; i > 0; i -= 3) whole.insert(size_t(i), ",");
    std::string out = negative ? "-" + whole : whole;
    if (decimals) {
        const auto fraction = digits(value % scale);
        out += "." + std::string(size_t(decimals) - fraction.size(), '0') + fraction;
    }
    return out;
}

std::vector<LevelMark> layoutLevels(const ProfileSnapshot& snapshot, const Presentation& look, const LevelFrame& frame,
                                    const std::function<double(const std::string&)>& tagWidth) {
    std::vector<LevelMark> out;
    const auto& camera = *frame.camera;
    if (look.naked == Naked::Off || !camera.valid || !(camera.dpr > 0) || frame.pane.isEmpty()) return out;
    const auto x = [&](double t) { return frame.surface.left() + camera.xDev(t) / camera.dpr; };
    const auto y = [&](double price) {
        return std::round((frame.surface.top() + camera.yDev(price) / camera.dpr) * camera.dpr) / camera.dpr;
    };
    const double chipH = std::round(kTagFontPx * 1.35);
    std::vector<QRectF> placed;
    // Newest profile first, so the levels nearest the live edge keep their tags.
    for (auto it = snapshot.profiles.rbegin(); it != snapshot.profiles.rend(); ++it) {
        if (!it->profile) continue;
        const auto& d = it->profile->data();
        const auto& naked = look.measure == Measure::Time ? it->nakedTime : it->nakedVolume;
        const std::array<std::pair<tpo::Level, const std::optional<p::LevelRun>*>, 3> runs{{
            {tpo::Level::Poc, &naked.poc}, {tpo::Level::Vah, &naked.vah}, {tpo::Level::Val, &naked.val}}};
        for (const auto& [level, run] : runs) {
            if (!*run || (level != tpo::Level::Poc && look.naked != Naked::All)) continue;
            const auto& r = **run;
            // The one price the engine scanned (POC row centre, VAH top edge, VAL bottom edge):
            // the line's height and the tag's number.
            const double price = double(r.price2) / (2.0 * double(d.grid.priceScale));
            LevelMark mark{d.spec.t1, level, r.end, x(double(r.fromMs)),
                           r.end == p::LevelEnd::Open ? frame.pane.right() : x(double(r.toMs)), y(price), {}, {}};
            mark.x0 = std::max(mark.x0, frame.pane.left());
            mark.x1 = std::min(mark.x1, frame.pane.right());
            if (!(mark.x1 > mark.x0) || mark.y < frame.pane.top() || mark.y > frame.pane.bottom()) continue;
            if (r.end != p::LevelEnd::Touched) {
                mark.text = std::string(levelTag(level)) + " " + levelPrice(r.price2, d.grid);
                const double w = std::round(tagWidth(mark.text) + 2 * kTagPadPx);
                const double right = r.end == p::LevelEnd::Open ? frame.pane.right() - frame.rightInsetPx - kEdgePx : mark.x1;
                const QRectF tag(right - w, mark.y - chipH * 0.5, w, chipH);
                const bool fits = tag.left() >= mark.x0 && frame.pane.contains(tag) &&
                    std::none_of(placed.begin(), placed.end(), [&](const QRectF& o) { return o.intersects(tag); });
                if (fits) { mark.tag = tag; placed.push_back(tag); }
            }
            out.push_back(std::move(mark));
        }
    }
    return out;
}

ProfileLevelNode::ProfileLevelNode() {
    lines_ = tpo_draw::colorNode();
    light_ = new ChartTextNode();
    dark_ = new ChartTextNode();
    appendChildNode(lines_);
    appendChildNode(light_);
    appendChildNode(dark_);
}

void ProfileLevelNode::update(const ProfileSnapshotPtr& snapshot, const Presentation& look, const LevelFrame& frame,
                              QQuickWindow* window, const ChartTextAtlas& atlas, bool atlasReady) {
    const bool text = atlasReady && atlas.isBuilt() && atlas.fontPx() > 0 && window;
    const auto& c = *frame.camera;
    const Key key{snapshot.get(), look.naked, look.measure, look.tpoLook, look.colors, c.colPxF, c.tfMs, c.leftF, c.rowPxF, c.tick,
                  c.topF, c.dpr, frame.surface, frame.pane, frame.rightInsetPx, text};
    if (built_ && key == key_) return;
    key_ = key; built_ = true;
    snapshot_ = snapshot; // keeps the keyed snapshot's address unique while it is cached
    if (text) {
        for (auto* node : {light_, dark_}) { node->setAtlas(atlas.image(), window); node->setPxRange(atlas.pxRange()); }
    }
    rebuild(look, frame, atlas, text);
}

void ProfileLevelNode::rebuild(const Presentation& look, const LevelFrame& frame, const ChartTextAtlas& atlas, bool text) {
    const double scale = text ? kTagFontPx / atlas.fontPx() : 0.0;
    double advance = 0;
    marks_ = snapshot_ ? layoutLevels(*snapshot_, look, frame, [&](const std::string& s) {
        return text ? inkBounds(atlas, s, scale, advance).width() : 1e9; // no text: no tags
    }) : std::vector<LevelMark>{};
    const double dpr = frame.camera->dpr > 0 ? frame.camera->dpr : 1.0;
    const double thick = std::max(1.0, std::round(dpr)) / dpr;
    int quads = 0;
    for (const auto& m : marks_) {
        quads += m.end == p::LevelEnd::Unresolved
            ? std::min(kMaxDashes, int(std::ceil((m.x1 - m.x0) / (kDashPx + kDashGapPx)))) : 1;
        quads += m.tag.isEmpty() ? 0 : 1;
    }
    auto* geometry = lines_->geometry();
    if (geometry->vertexCount() != quads * 6) geometry->allocate(quads * 6);
    auto* v = geometry->vertexDataAsColoredPoint2D();
    lightGlyphs_.clear(); darkGlyphs_.clear();
    const auto quad = [&](double x0, double y0, double x1, double y1, const tpo::Rgba& color) {
        tpo_draw::writeQuad(v, float(x0), float(y0), float(x1), float(y1), color);
        v += 6;
    };
    for (const auto& m : marks_) {
        const double alpha = m.end == p::LevelEnd::Touched ? kTouchedAlpha : 1.0;
        const auto color = levelColor(look, m.level, alpha);
        if (m.end == p::LevelEnd::Unresolved) {
            int dashes = 0;
            for (double x = m.x0; x < m.x1 && dashes < kMaxDashes; x += kDashPx + kDashGapPx, ++dashes)
                quad(x, m.y, std::min(x + kDashPx, m.x1), m.y + thick, color);
        } else quad(m.x0, m.y, m.x1, m.y + thick, color);
        if (m.tag.isEmpty()) continue;
        const auto chip = levelColor(look, m.level, m.end == p::LevelEnd::Unresolved ? kUnresolvedTagAlpha : 1.0);
        quad(m.tag.left(), m.tag.top(), m.tag.right(), m.tag.bottom(), chip);
        const auto ink = inkBounds(atlas, m.text, scale, advance);
        auto& glyphs = tpo::prefersDarkText(chip) ? darkGlyphs_ : lightGlyphs_;
        double pen = std::round(m.tag.left() + kTagPadPx - ink.left());
        const double top = std::round((m.tag.top() + (m.tag.height() - ink.height()) * 0.5 - ink.top()) * dpr) / dpr;
        for (const char ch : m.text) {
            const auto& g = atlas.glyph(QChar(ch));
            if (ch != ' ' && !g.uv.isNull())
                glyphs.push_back({QRectF(pen + g.bounds.left() * scale, top + g.bounds.top() * scale,
                                         g.bounds.width() * scale, g.bounds.height() * scale), g.uv, {}, {}});
            pen += g.advance * scale;
        }
    }
    lines_->markDirty(QSGNode::DirtyGeometry);
    light_->updateGeometry(lightGlyphs_);
    dark_->updateGeometry(darkGlyphs_);
    light_->setColor(tpo_draw::qcolor(look.tpoLook.tags.color, 1.0));
    dark_->setColor(tpo_draw::kDarkText);
}
} // namespace profile_render
