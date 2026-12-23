#pragma once
#include <QQuickItem>
#include <QPointer>
#include <QtQml/qqmlregistration.h>
#include <memory>
#include <cstdint>

namespace chart_panes {
struct Link;
// Render-thread diagnostic for a retained pane root (no GUI object access).
uint64_t drawCount(const QSGNode*);
}
// One retained scene-graph item per indicator/time-axis pane. Provider binding is
// GUI-only; the render callback captures a plain link, never the item or provider.
class ChartPaneItem : public QQuickItem {
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(QObject* mappingProvider READ mappingProvider WRITE setMappingProvider NOTIFY mappingProviderChanged)
    Q_PROPERTY(Kind kind READ kind WRITE setKind NOTIFY kindChanged)
    Q_PROPERTY(double gutterWidth READ gutterWidth WRITE setGutterWidth NOTIFY gutterWidthChanged)
public:
    enum Kind { Cvd, Footer, TimeAxis, Volume };
    Q_ENUM(Kind)
    explicit ChartPaneItem(QQuickItem* parent = nullptr);
    ~ChartPaneItem() override;
    QObject* mappingProvider() const { return provider_; }
    void setMappingProvider(QObject*);
    Kind kind() const { return kind_; }
    void setKind(Kind);
    double gutterWidth() const { return gutter_; }
    void setGutterWidth(double);
signals:
    void mappingProviderChanged();
    void kindChanged();
    void gutterWidthChanged();
protected:
    QSGNode* updatePaintNode(QSGNode*, UpdatePaintNodeData*) override;
private:
    void connectWindow();
    QPointer<QObject> provider_;
    std::shared_ptr<chart_panes::Link> link_;
    QMetaObject::Connection sync_, destroyed_;
    Kind kind_ = Cvd;
    double gutter_ = 0;
};
