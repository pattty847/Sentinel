#include "HeaderSvgIcon.hpp"
#include "themes/HeaderMenuStyle.hpp"
#include <QFile>
#include <QGuiApplication>
#include <QHash>
#include <QPixmap>
#include <QScreen>
#include <QPainter>
#include <QQuickWindow>
#include <QSGImageNode>
#include <QSGTexture>
#include <QSvgRenderer>
#include <algorithm>
#include <cmath>
#include <memory>
#include <utility>

static void initHeaderIconsOnce() { Q_INIT_RESOURCE(sentinel_header_icons); }

void initHeaderIconResources() {
    static const bool done = (initHeaderIconsOnce(), true);
    (void)done;
}

namespace {
// One parsed renderer per SVG file (GUI thread only: polish runs there).
QSvgRenderer *rendererFor(const QString &source) {
    static QHash<QString, std::shared_ptr<QSvgRenderer>> cache;
    auto it = cache.find(source);
    if (it == cache.end()) it = cache.insert(source, std::make_shared<QSvgRenderer>(source));
    return it.value()->isValid() ? it.value().get() : nullptr;
}
} // namespace

namespace {
QString &headerIconRoot() {
    static QString root = QStringLiteral(":/header-icons/color");
    return root;
}
} // namespace

QString headerIconPath(const QString &name) { return QStringLiteral("%1/%2.svg").arg(headerIconRoot(), name); }

void setHeaderIconRootForTests(const QString &root) {
    headerIconRoot() = root.isEmpty() ? QStringLiteral(":/header-icons/color") : root;
}

QIcon headerMenuIcon(const QString &name) {
    initHeaderIconResources();
    const QString source = headerIconPath(name);
    if (!QFile::exists(source)) return {};
    QList<qreal> ratios{1.0, 2.0};
    for (const QScreen *screen : QGuiApplication::screens())
        if (!ratios.contains(screen->devicePixelRatio())) ratios << screen->devicePixelRatio();
    QIcon icon;
    for (const auto &[mode, opacity] : {std::pair{QIcon::Normal, 1.0}, std::pair{QIcon::Active, 1.0},
                                        std::pair{QIcon::Selected, 1.0},
                                        std::pair{QIcon::Disabled, headertokens::iconOffOpacity}})
        for (const qreal dpr : ratios) {
            const int px = int(std::lround(headertokens::menuIconPx * dpr));
            QImage image = HeaderSvgIcon::rasterize(source, {px, px}, opacity);
            if (image.isNull()) continue;
            image.setDevicePixelRatio(dpr);
            icon.addPixmap(QPixmap::fromImage(image), mode);
        }
    return icon;
}

HeaderSvgIcon::HeaderSvgIcon(QQuickItem *parent) : QQuickItem(parent) {
    initHeaderIconResources();
    setFlag(ItemHasContents, true);
}

void HeaderSvgIcon::setSource(const QString &source) {
    if (source_ == source) return;
    source_ = source;
    emit sourceChanged();
    polish();
}

QImage HeaderSvgIcon::rasterize(const QString &source, QSize pixels, qreal opacity) {
    QSvgRenderer *renderer = source.isEmpty() || pixels.isEmpty() ? nullptr : rendererFor(source);
    if (!renderer) return {};
    QImage image(pixels, QImage::Format_ARGB32_Premultiplied);
    image.fill(Qt::transparent);
    QPainter painter(&image);
    painter.setRenderHint(QPainter::Antialiasing);
    renderer->render(&painter, QRectF(QPointF(0, 0), QSizeF(pixels)));
    if (opacity < 1.0) { // scales every pixel (premultiplied): the colours stay, dimmed
        painter.setCompositionMode(QPainter::CompositionMode_DestinationIn);
        painter.fillRect(image.rect(), QColor(0, 0, 0, int(std::lround(std::clamp(opacity, 0.0, 1.0) * 255))));
    }
    return image;
}

void HeaderSvgIcon::updatePolish() {
    const qreal dpr = window() ? window()->effectiveDevicePixelRatio() : 1.0;
    const QSize pixels(int(std::lround(width() * dpr)), int(std::lround(height() * dpr)));
    QImage next = rasterize(source_, pixels);
    next.setDevicePixelRatio(dpr);
    const bool sizeChanged = next.size() != image_.size();
    image_ = std::move(next);
    imageDirty_ = true;
    if (sizeChanged) emit rasterSizeChanged();
    update();
}

QSGNode *HeaderSvgIcon::updatePaintNode(QSGNode *old, UpdatePaintNodeData *) {
    if (image_.isNull() || !window()) {
        delete old;
        return nullptr;
    }
    auto *node = static_cast<QSGImageNode *>(old);
    if (!node) {
        node = window()->createImageNode();
        node->setOwnsTexture(true);
        imageDirty_ = true;
    }
    if (imageDirty_) {
        node->setTexture(window()->createTextureFromImage(image_)); // owns: the old one is deleted
        imageDirty_ = false;
    }
    node->setRect(QRectF(0, 0, width(), height()));
    node->setFiltering(QSGTexture::Linear);
    return node;
}

void HeaderSvgIcon::geometryChange(const QRectF &newGeometry, const QRectF &oldGeometry) {
    QQuickItem::geometryChange(newGeometry, oldGeometry);
    if (newGeometry.size() != oldGeometry.size()) polish();
}

void HeaderSvgIcon::itemChange(ItemChange change, const ItemChangeData &value) {
    QQuickItem::itemChange(change, value);
    if (change == ItemDevicePixelRatioHasChanged || change == ItemSceneChange) polish();
}
