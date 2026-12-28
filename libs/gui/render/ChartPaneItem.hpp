#pragma once
#include <QQuickItem>
#include <QPointer>
#include <QtQml/qqmlregistration.h>
#include <memory>
#include <cstdint>

namespace chart { class PaneValueAxis; class CvdLayer; class FlowFooterLayer; class RsiLayer; }
namespace chart_panes {
struct Link;
// Render-thread diagnostic for a retained pane root (no GUI object access).
uint64_t drawCount(const QSGNode*);
const chart::CvdLayer* cvdLayer(const QSGNode*); // null for another kind
const chart::RsiLayer* rsiLayer(const QSGNode*); // likewise
const chart::FlowFooterLayer* footerLayer(const QSGNode*);
}
// One retained scene-graph item per indicator/time-axis pane. Provider binding is
// GUI-only; the render callback captures a plain link, never the item or provider.
class ChartPaneItem : public QQuickItem {
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(QObject* mappingProvider READ mappingProvider WRITE setMappingProvider NOTIFY mappingProviderChanged)
    Q_PROPERTY(Kind kind READ kind WRITE setKind NOTIFY kindChanged)
    Q_PROPERTY(double gutterWidth READ gutterWidth WRITE setGutterWidth NOTIFY gutterWidthChanged)
    Q_PROPERTY(bool valueAutomatic READ valueAutomatic NOTIFY valueAutomaticChanged)
public:
    enum Kind { Cvd, Footer, TimeAxis, Volume, Rsi };
    Q_ENUM(Kind)
    explicit ChartPaneItem(QQuickItem* parent = nullptr);
    ~ChartPaneItem() override;
    QObject* mappingProvider() const { return provider_; }
    void setMappingProvider(QObject*);
    Kind kind() const { return kind_; }
    void setKind(Kind);
    double gutterWidth() const { return gutter_; }
    void setGutterWidth(double);
    // The pane's own value range (PaneValueAxis), item-local y. Never the price or time camera.
    bool valueAutomatic() const;
    Q_INVOKABLE void beginValueScale(double y);
    Q_INVOKABLE void scaleValueTo(double y);
    Q_INVOKABLE void endValueScale();
    Q_INVOKABLE void resetValueScale();
    // The chart's shared time cursor under this pane's pointer, item-local px.
    Q_INVOKABLE void hoverAt(double x, double y);
    Q_INVOKABLE void hoverEnd();
    const chart::PaneValueAxis& valueAxis() const { return *axis_; }
signals:
    void mappingProviderChanged();
    void kindChanged();
    void gutterWidthChanged();
    void valueAutomaticChanged();
protected:
    QSGNode* updatePaintNode(QSGNode*, UpdatePaintNodeData*) override;
private:
    void connectWindow();
    QPointer<QObject> provider_;
    std::shared_ptr<chart_panes::Link> link_;
    std::shared_ptr<chart::PaneValueAxis> axis_; // outlives a window or provider change
    QMetaObject::Connection sync_, destroyed_;
    Kind kind_ = Cvd;
    double gutter_ = 0;
};
