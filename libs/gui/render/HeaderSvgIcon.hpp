#pragma once
// A header SVG icon (resources/icons/header/color: the owner's set, always in its own
// colours) drawn at device pixel size: the SVG is rasterised on the GUI thread (polish) into
// an image of the item's size times the window's device pixel ratio, so the texture maps 1:1
// onto device pixels at 1x and 2x (no bitmap scaling). The image is rebuilt only when the
// source, size or device pixel ratio changes; nothing runs per frame. A disabled control dims
// it with the item's opacity (HeaderTokens.iconOffOpacity).
#include <QIcon>
#include <QImage>
#include <QQuickItem>
#include <QSize>
#include <QString>
#include <QtQml/qqmlregistration.h>

// Registers the icon resources (:/header-icons, a static library's resource): every user
// calls it before loading one (idempotent).
void initHeaderIconResources();

// The resource path of a header icon: ":/header-icons/color/<name>.svg".
QString headerIconPath(const QString &name);

// Tests only: the folder headerIconPath reads instead of ":/header-icons/color" (an empty
// string restores it), so a test's icons never sit on the production paths.
void setHeaderIconRootForTests(const QString &root);

// A menu entry's icon: the header SVG (headerIconPath) in its own colours, dimmed to
// headertokens::iconOffOpacity while disabled, rasterised at 1x, 2x and every screen's device
// pixel ratio so no pixmap is scaled. A null icon when the resource does not exist, so an
// entry can take an icon the moment its SVG is added (Tick, Palette: TOKENS.md).
QIcon headerMenuIcon(const QString &name);

class HeaderSvgIcon : public QQuickItem {
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(QString source READ source WRITE setSource NOTIFY sourceChanged)
    // The pixel size of the image last rasterised (tests: device pixels, not logical).
    Q_PROPERTY(QSize rasterSize READ rasterSize NOTIFY rasterSizeChanged)
public:
    explicit HeaderSvgIcon(QQuickItem *parent = nullptr);
    QString source() const { return source_; }
    void setSource(const QString &source);
    QSize rasterSize() const { return image_.size(); }
    // The icon at `pixels` (an SVG resource path such as ":/header-icons/color/candles.svg"),
    // painted at `opacity`. Null for a missing or invalid SVG.
    static QImage rasterize(const QString &source, QSize pixels, qreal opacity = 1.0);
signals:
    void sourceChanged();
    void rasterSizeChanged();
protected:
    void updatePolish() override;
    QSGNode *updatePaintNode(QSGNode *, UpdatePaintNodeData *) override;
    void geometryChange(const QRectF &newGeometry, const QRectF &oldGeometry) override;
    void itemChange(ItemChange change, const ItemChangeData &value) override;
private:
    QString source_;
    QImage image_;
    bool imageDirty_ = false;   // image_ changed since the last upload
};
