/*
Sentinel — CandlestickOverlayItem
Role: GPU-batched candlestick overlay renderer (viewport-locked, no QML churn).
Threading: Update on GUI thread; rendering on render thread.
*/
#pragma once

#include <QQuickItem>
#include <QPointer>
#include <QColor>
#include <vector>
#include <memory>
#include <optional>
#include <cstdint>
#include <QtQml/qqmlregistration.h>
#include "TimeAxisMapping.hpp"
#include "ITimeAxisMappingProvider.hpp"
#include "../datasources/CandleSeriesBuffer.hpp"

namespace chart { class VolumeFeed; struct VolumeLink; }

struct CandleOverlayBar {
    qint64 timeStartMs = 0;
    qint64 timeEndMs = 0;
    double open = 0.0;
    double high = 0.0;
    double low = 0.0;
    double close = 0.0;
    double volume = 0.0;
};

class CandlestickOverlayItem : public QQuickItem {
    Q_OBJECT
    QML_ELEMENT

    Q_PROPERTY(QObject* candleBuffer READ candleBuffer WRITE setCandleBuffer NOTIFY candleBufferChanged)
    Q_PROPERTY(QObject* mappingProvider READ mappingProvider WRITE setMappingProvider NOTIFY mappingProviderChanged)
    Q_PROPERTY(QString symbol READ symbol WRITE setSymbol NOTIFY symbolChanged)
    Q_PROPERTY(qint64 timeframeMs READ timeframeMs WRITE setTimeframeMs NOTIFY timeframeMsChanged)
    // 0=Candle, 1=Hollow, 2=Line
    Q_PROPERTY(int candleStyle READ candleStyle WRITE setCandleStyle NOTIFY candleStyleChanged)
    Q_PROPERTY(QColor upColor READ upColor WRITE setUpColor NOTIFY appearanceChanged)
    Q_PROPERTY(QColor downColor READ downColor WRITE setDownColor NOTIFY appearanceChanged)
    Q_PROPERTY(QString wickColor READ wickColor WRITE setWickColor NOTIFY appearanceChanged)
    Q_PROPERTY(double bodyOpacity READ bodyOpacity WRITE setBodyOpacity NOTIFY appearanceChanged)
    Q_PROPERTY(int wickWidth READ wickWidth WRITE setWickWidth NOTIFY appearanceChanged)
    Q_PROPERTY(double bodyFraction READ bodyFraction WRITE setBodyFraction NOTIFY appearanceChanged)
    Q_PROPERTY(int maxBodyPx READ maxBodyPx WRITE setMaxBodyPx NOTIFY appearanceChanged)
    Q_PROPERTY(double volumeBandPercent READ volumeBandPercent WRITE setVolumeBandPercent NOTIFY appearanceChanged)
    Q_PROPERTY(double volumeOpacity READ volumeOpacity WRITE setVolumeOpacity NOTIFY appearanceChanged)

public:
    explicit CandlestickOverlayItem(QQuickItem* parent = nullptr);
    ~CandlestickOverlayItem() override;

    QObject* candleBuffer() const;
    void setCandleBuffer(QObject* buffer);
    QObject* mappingProvider() const;
    void setMappingProvider(QObject* provider);
    QString symbol() const { return m_symbol; }
    void setSymbol(const QString& symbol);
    qint64 timeframeMs() const { return m_timeframeMs; }
    void setTimeframeMs(qint64 ms);
    int candleStyle() const { return m_candleStyle; }
    void setCandleStyle(int style);
    QColor upColor() const { return m_upColor; }
    QColor downColor() const { return m_downColor; }
    QString wickColor() const { return m_wickColor; }
    double bodyOpacity() const { return m_bodyOpacity; }
    int wickWidth() const { return m_wickWidth; }
    double bodyFraction() const { return m_bodyFraction; }
    int maxBodyPx() const { return m_maxBodyPx; }
    void setUpColor(const QColor& value);
    void setDownColor(const QColor& value);
    void setWickColor(const QString& value);
    void setBodyOpacity(double value);
    void setWickWidth(int value);
    void setBodyFraction(double value);
    void setMaxBodyPx(int value);
    double volumeBandPercent() const { return m_volumeBandPercent; }
    double volumeOpacity() const { return m_volumeOpacity; }
    bool volumeConnected() const { return m_volumeConnected; }
    void setVolumeConnected(bool);
    void setVolumeBandPercent(double);
    void setVolumeOpacity(double);

signals:
    void candleBufferChanged();
    void mappingProviderChanged();
    void symbolChanged();
    void timeframeMsChanged();
    void candleStyleChanged();
    void appearanceChanged();

protected:
    CandlestickOverlayItem(QQuickItem* parent, bool volumeOnly);
    bool paneActive() const;
    void setPaneActive(bool);
    QSGNode* updatePaintNode(QSGNode* oldNode, UpdatePaintNodeData*) override;
    void updatePolish() override;
    void itemChange(ItemChange, const ItemChangeData&) override;
    void geometryChange(const QRectF& newGeometry, const QRectF& oldGeometry) override;

private slots:
    void onPanVisualOffsetChanged();

private:
    void connectCandleSignals();
    void disconnectCandleSignals();
    void markGeometryDirty();
    void invalidateSelection();
    void bindVolume(QQuickWindow*, std::shared_ptr<PaneRenderSource>);

    QPointer<CandleSeriesBuffer> m_candleBuffer;
    QPointer<QObject> m_mappingProviderObject;
    ITimeAxisMappingProvider* m_mappingProvider = nullptr;
    QMetaObject::Connection m_mappingViewportConn;
    QMetaObject::Connection m_mappingAnchorConn;
    QMetaObject::Connection m_mappingPanConn;
    QMetaObject::Connection m_mappingTimeframeConn;
    QMetaObject::Connection m_mappingDestroyConn;
    QMetaObject::Connection m_footprintConn;
    QMetaObject::Connection m_candleDirtyConn;

    QSizeF m_lastSize;
    bool m_geometryDirty = true;
    TimeAxisMapping m_lastMapping;

    QString m_symbol;
    qint64 m_timeframeMs = 1000;
    int m_candleStyle = 0; // 0=Candle, 1=Hollow, 2=Line
    QColor m_upColor{"#2EBD85"}, m_downColor{"#F6465D"};
    QString m_wickColor = "auto";
    QColor m_customWickColor;
    double m_bodyOpacity = 1;
    int m_wickWidth = 1;
    double m_bodyFraction = 0.85;
    int m_maxBodyPx = 71;
    std::unique_ptr<chart::VolumeFeed> m_volumeFeed;
    std::shared_ptr<chart::VolumeLink> m_volumeLink;
    QMetaObject::Connection m_volumeSync, m_bufferDestroyConn, m_volumeSymbolConn;
    std::optional<QString> m_volumeChartSymbol;
    double m_volumeBandPercent = 22, m_volumeOpacity = 0.45;
    bool m_volumeConnected = false;
    std::vector<CandleOverlayBar> m_visibleCandles;
    std::vector<CandleOverlayBar> m_filteredCandles;
    std::vector<CandleOverlayBar> m_continuousCandles;
    std::vector<CandleOverlayBar> m_pixelCandles;
    std::vector<CandleSeriesBuffer::CandleBar> m_bufferSlice;
    struct ClosePoint { float cx, cy; uchar r, g, b, a; };
    std::vector<ClosePoint> m_closePoints;
};

// Shares the candle bindings. Volume selection runs in GUI polish.
class VolumeBarOverlayItem : public CandlestickOverlayItem {
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(bool paneActive READ paneActive WRITE setPaneActive NOTIFY appearanceChanged)
    Q_PROPERTY(bool volumeConnected READ volumeConnected WRITE setVolumeConnected NOTIFY appearanceChanged)
public:
    explicit VolumeBarOverlayItem(QQuickItem* parent = nullptr) : CandlestickOverlayItem(parent, true) {}
};
