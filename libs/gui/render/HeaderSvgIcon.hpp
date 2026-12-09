#pragma once
// A header SVG icon (resources/icons/header) drawn at device pixel size: the SVG is
// rasterised on the GUI thread (polish) into an image of the item's size times the
// window's device pixel ratio, so the texture maps 1:1 onto device pixels at 1x and 2x
// (no bitmap scaling). With `tinted` on, `tint` recolours every painted pixel and keeps
// its alpha (the mono set ships white); off draws the SVG's own colours. The image is
// rebuilt only when the source, tint, size or device pixel ratio changes; nothing runs
// per frame.
#include <QColor>
#include <QIcon>
#include <QImage>
#include <QQuickItem>
#include <QSize>
#include <QString>
#include <QtQml/qqmlregistration.h>

// Registers the icon resources (:/header-icons, a static library's resource): every user
// calls it before loading one (idempotent).
void initHeaderIconResources();

// A menu entry's icon: the header SVG's mono variant (":/header-icons/mono/<name>.svg")
// tinted to the menu's text colour (text3 while disabled; headertokens), rasterised at 1x, 2x
// and every screen's device pixel ratio so no pixmap is scaled.
QIcon headerMenuIcon(const QString &name);

class HeaderSvgIcon : public QQuickItem {
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(QString source READ source WRITE setSource NOTIFY sourceChanged)
    Q_PROPERTY(QColor tint READ tint WRITE setTint NOTIFY tintChanged)
    Q_PROPERTY(bool tinted READ tinted WRITE setTinted NOTIFY tintChanged)
    // The pixel size of the image last rasterised (tests: device pixels, not logical).
    Q_PROPERTY(QSize rasterSize READ rasterSize NOTIFY rasterSizeChanged)
public:
    explicit HeaderSvgIcon(QQuickItem *parent = nullptr);
    QString source() const { return source_; }
    void setSource(const QString &source);
    QColor tint() const { return tint_; }
    void setTint(const QColor &tint);
    bool tinted() const { return tinted_; }
    void setTinted(bool tinted);
    QSize rasterSize() const { return image_.size(); }
    // The icon at `pixels` (an SVG resource path such as ":/header-icons/mono/candles.svg"),
    // tinted when `tint` is valid (an invalid QColor keeps the SVG's colours). Null for a
    // missing or invalid SVG.
    static QImage rasterize(const QString &source, QSize pixels, const QColor &tint);
signals:
    void sourceChanged();
    void tintChanged();
    void rasterSizeChanged();
protected:
    void updatePolish() override;
    QSGNode *updatePaintNode(QSGNode *, UpdatePaintNodeData *) override;
    void geometryChange(const QRectF &newGeometry, const QRectF &oldGeometry) override;
    void itemChange(ItemChange change, const ItemChangeData &value) override;
private:
    QString source_;
    QColor tint_;
    bool tinted_ = false;
    QImage image_;
    bool imageDirty_ = false;   // image_ changed since the last upload
};
