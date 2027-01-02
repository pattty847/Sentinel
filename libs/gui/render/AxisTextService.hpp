#pragma once

#include <QObject>
#include <QPointer>
#include <QMetaObject>
#include <mutex>
#include <vector>

#include "AxisLayout.hpp"
#include "TimeAxisText.hpp"
#include <memory>
#include "ChartTextAtlas.hpp"
#include "ChartTextRenderer.hpp"
#include "models/AxisModel.hpp"
class PriceAxisModel;
class QQuickWindow;
class QScreen;

class AxisTextService : public QObject {
    Q_OBJECT

public:
    struct AxisTickSnapshot {
        double position = 0.0;
        QString label;
        bool isMajorTick = false;
    };

    struct AxisLayoutSnapshot {
        float axisLabelPx = static_cast<float>(AxisLayout::kAutoAxisLabelBasePx);
        float axisScale = 1.0f;
        int priceAxisWidthPx = AxisLayout::kPriceAxisEmptyWidthPx;
        int timeAxisHeightPx = 30;
    };

    explicit AxisTextService(const ChartTextAtlas& atlas, QObject* parent = nullptr,
                             std::shared_ptr<TimeAxisText> timeText = std::make_shared<TimeAxisText>());
    static QColor textColor();

    void setPriceAxisSource(QObject* source);
    void setTimeAxisSource(QObject* source);

    void setAxisLabelPxOverride(int px);
    // A new width resizes the plot, which can ask again before layoutChanged returns. That
    // request runs afterwards, so a layout is never announced inside another.
    void refreshAxisLayout();
    void bindAxisLayoutWindow(QQuickWindow* window);

    /// Called on the render thread between beginFrame/endFrame.
    void submitAxisText(ChartTextRenderer& renderer,
                        const ChartTextAtlas& atlas,
                        qreal canvasWidth,
                        qreal canvasHeight,
                        qreal priceGutter = 0.0, // price labels start this far right of the canvas
                        const QRectF& reserved = {}); // price labels that touch it are left out

    int renderPriceAxisWidth() const;

    QObject* priceAxisSource() const { return m_priceAxisSource; }
    QObject* timeAxisSource() const { return m_timeAxisSource; }
    double effectiveAxisLabelPx() const { return m_effectiveAxisLabelPx; }
    int priceAxisWidthPx() const { return m_priceAxisWidthPx; }
    int timeAxisHeightPx() const { return m_timeAxisHeightPx; }

    AxisModel* priceAxisModel() const { return m_priceAxisSource; }
    AxisModel* timeAxisModel() const { return m_timeAxisSource; }
    // The price source when it is the chart's own axis; null once QML has destroyed it.
    PriceAxisModel* priceColumn() const;

signals:
    void axisSourcesChanged();
    void layoutChanged();
    void needsUpdate();

private:
    void updateAxisLayout();
    void syncAxisTicks(AxisModel* currentModel,
                       std::vector<QMetaObject::Connection>& connections,
                       std::vector<AxisTickSnapshot>& storage,
                       AxisModel*& target,
                       QObject* source);
    void refreshAxisTickSnapshot(AxisModel* model,
                                 std::vector<AxisTickSnapshot>& storage);

    std::shared_ptr<TimeAxisText> m_timeText;
    const ChartTextAtlas& m_atlas;

    AxisModel* m_priceAxisSource = nullptr;
    QPointer<PriceAxisModel> m_priceColumn;
    AxisModel* m_timeAxisSource = nullptr;
    std::vector<QMetaObject::Connection> m_priceAxisConnections;
    std::vector<QMetaObject::Connection> m_timeAxisConnections;
    mutable std::mutex m_axisSnapshotMutex;
    std::vector<AxisTickSnapshot> m_priceAxisTicks;
    std::vector<AxisTickSnapshot> m_timeAxisTicks;
    mutable std::mutex m_axisLayoutMutex;
    AxisLayoutSnapshot m_axisLayoutSnapshot;
    double m_effectiveAxisLabelPx = AxisLayout::kAutoAxisLabelBasePx;
    int m_priceAxisWidthPx = AxisLayout::kPriceAxisEmptyWidthPx;
    int m_minimumPriceWidth = 0;
    int m_timeAxisHeightPx = 30;
    int m_axisLabelPxOverride = 0;
    bool m_refreshing = false, m_refreshAgain = false;
    QPointer<QScreen> m_axisLayoutWindowScreen;
    QMetaObject::Connection m_axisLayoutWindowConnection;
    QMetaObject::Connection m_axisLayoutScreenConnection;
};
