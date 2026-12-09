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
#include <QVariant>
#include <QtQml/qqmlregistration.h>

class QComboBox;

// Registers the icon resources (:/header-icons, a static library's resource): every user
// calls it before loading one (idempotent).
void initHeaderIconResources();

// The owner's icon folder: ":/header-icons/color" (fixed; a test passes its own folder to the
// functions below instead).
QString headerIconRoot();

// The resource path of a header icon: "<root>/<name>.svg".
QString headerIconPath(const QString &name, const QString &root = headerIconRoot());

// A menu entry's icon: the header SVG (headerIconPath) in its own colours, dimmed to
// headertokens::iconOffOpacity while disabled, rasterised at 1x, 2x and every screen's device
// pixel ratio so no pixmap is scaled. A null icon when the resource does not exist, so an
// entry can take an icon the moment its SVG is added (Tick, Palette: TOKENS.md).
QIcon headerMenuIcon(const QString &name, const QString &root = headerIconRoot());

// A choice that has an icon in the owner's set shows the icon, not its name (owner
// 2026-12-09): appends `name` to `combo` as an icon-only item (headerMenuIcon(icon, root), at
// menuIconPx, empty display text) with `name` as its tooltip and accessible text, or as a plain
// text item while the SVG does not exist, so an icon added later is taken with no code change.
// While the current item is icon-only the combo announces that item's name (the closed combo
// shows no text a screen reader could read): as its accessible name, or as its accessible
// description when the caller named the combo (that name is not overwritten). It follows
// currentIndexChanged, so set the index without a QSignalBlocker on the combo.
// Limit: the helper tells its own name or description from the caller's by text alone. A caller
// that names or describes the combo must not use one of its choice names: a text equal to the
// one the helper last set is taken as the helper's own and replaced or cleared on the next
// selection (test AnIconChoiceComboTakesACallerNameEqualToAChoiceAsItsOwn).
void addIconChoice(QComboBox *combo, const QString &name, const QString &icon, const QVariant &data = {},
                   const QString &root = headerIconRoot());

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
