/*
Sentinel — QmlSceneController
Role: Manages QML scene loading, GPU verification, and context properties.
Inputs/Outputs: Takes QQuickView, loads QML source, sets context properties, verifies GPU.
Threading: Runs on main GUI thread.
Performance: Setup-only, not on hot path.
Integration: Called from MainWindowGPU during UI setup.
Observability: Logs QML load status and GPU acceleration via sLog_App/sLog_Error.
Related: MainWindowGpu.cpp, UnifiedGridRenderer.h, ChartModeController.h.
*/
#pragma once

#include <QQuickView>
#include <QSGRendererInterface>
#include <QString>

// GUI-thread startup: register the complete module before creating any chart QML
// engine, including an empty view whose scene will be loaded later. Safe to repeat.
void registerSentinelChartsTypes();

// Forward declarations
class ChartModeController;
class ThemeBridge;
class UnifiedGridRenderer;

class QmlSceneController {
public:
    explicit QmlSceneController(QQuickView* qquickView);
    
    void loadQmlSource();
    void verifyGpuAcceleration();
    void setChartModeController(ChartModeController* controller);
    // The header strip's model (DepthChartView.headerModel); the strip hides without one.
    void setHeaderModel(QObject* model);
    void setThemeBridge(ThemeBridge* bridge);
    void setDataSource(QObject* source);
    void updateSymbolInContext(const QString& symbol);
    
    UnifiedGridRenderer* getUnifiedGridRenderer() const;
    bool isValid() const;
    
private:
    void applyChartModeControllerToRoot();
    void applyHeaderModelToRoot();
    void applySymbolToRoot();
    QString graphicsApiName(QSGRendererInterface::GraphicsApi api) const;
    
    QQuickView* m_qquickView = nullptr;
    ChartModeController* m_chartModeController = nullptr;
    QObject* m_headerModel = nullptr;
    QString m_symbol; // the active symbol (empty until the first switch)
};

