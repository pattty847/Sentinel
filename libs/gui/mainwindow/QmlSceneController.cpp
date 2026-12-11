#include "QmlSceneController.h"
#include "../UnifiedGridRenderer.h"
#include "../ChartModeController.h"
#include "../themes/ThemeBridge.hpp"
#include "../../core/SentinelLogging.hpp"
#include <QQmlContext>
#include <QSettings>
#include <QDir>
#include <QFile>
#include <QMessageBox>
#include <QWidget>
#include <QQmlEngine>
#include <QCoreApplication>
#include <QVariant>
#include <mutex>

QmlSceneController::QmlSceneController(QQuickView* qquickView) 
    : m_qquickView(qquickView) {
}

void qml_register_types_Sentinel_Charts();

void registerSentinelChartsTypes() {
    static std::once_flag registration;
    std::call_once(registration, qml_register_types_Sentinel_Charts);
}

static void addSentinelChartsImportPath(QQmlEngine* engine) {
    if (!engine) return;

    engine->addImportPath("qrc:/qt/qml");

    const QString appDir = QCoreApplication::applicationDirPath();
    const QString candidate = QDir(appDir).absoluteFilePath("../../libs/gui");
    if (QFile::exists(QDir(candidate).filePath("qmldir"))) {
        engine->addImportPath(candidate);
    }
}

// Set symbol and chartModeController on the QML root as well as the context:
// root properties shadow context properties with the same names.
void QmlSceneController::loadQmlSource() {
    QSettings config("config.ini", QSettings::IniFormat);
    QString qmlPath;
#ifdef SENTINEL_SOURCE_DIR
    qmlPath = config.value("qml/path",
                           QString("%1/libs/gui/qml/DepthChartView.qml").arg(QString::fromUtf8(SENTINEL_SOURCE_DIR))).toString();
#else
    qmlPath = config.value("qml/path",
                           QString("%1/libs/gui/qml/DepthChartView.qml").arg(QDir::currentPath())).toString();
#endif
    
    const QString qmlEnv = qEnvironmentVariable("SENTINEL_QML_PATH");
    if (!qmlEnv.isEmpty()) qmlPath = qmlEnv;

    addSentinelChartsImportPath(m_qquickView->engine());
    
    if (QFile::exists(qmlPath)) {
        m_qquickView->setSource(QUrl::fromLocalFile(qmlPath));
    } else {
        m_qquickView->setSource(QUrl("qrc:/Sentinel/Charts/DepthChartView.qml"));
    }
    sLog_App("QML source: url=" << m_qquickView->source().toString()
             << " localPathTried=" << qmlPath << " status=" << static_cast<int>(m_qquickView->status()));

    if (m_qquickView->status() == QQuickView::Error) {
        sLog_Error("QML failed to load: url=" << m_qquickView->source().toString()
                   << " errors=" << m_qquickView->errors());
    }

    applyChartModeControllerToRoot();
    applyHeaderModelToRoot();
    applySymbolToRoot();
}

void QmlSceneController::verifyGpuAcceleration() {
    if (m_qquickView->status() != QQuickView::Ready) return;

    auto* rhi = m_qquickView->rendererInterface();
    if (!rhi || rhi->graphicsApi() == QSGRendererInterface::Null) {
        sLog_Error("No GPU acceleration available: rendererInterface=" << (rhi != nullptr));
    } else {
        sLog_App("QML scene graphics: api=" << static_cast<int>(rhi->graphicsApi()));
    }
}

void QmlSceneController::setChartModeController(ChartModeController* controller) {
    if (!m_qquickView || !controller) return;
    m_chartModeController = controller;
    
    QQmlContext* context = m_qquickView->rootContext();
    context->setContextProperty("chartModeController", controller);
    applyChartModeControllerToRoot();
}

void QmlSceneController::setHeaderModel(QObject* model) {
    m_headerModel = model;
    applyHeaderModelToRoot();
}

void QmlSceneController::applyHeaderModelToRoot() {
    if (!m_qquickView || !m_headerModel || !m_qquickView->rootObject()) return;
    m_qquickView->rootObject()->setProperty("headerModel", QVariant::fromValue(m_headerModel));
}

void QmlSceneController::setThemeBridge(ThemeBridge* bridge) {
    if (!m_qquickView || !bridge) return;
    QQmlContext* context = m_qquickView->rootContext();
    context->setContextProperty("uiTheme", bridge);
}

void QmlSceneController::setDataSource(QObject* source) {
    if (!m_qquickView || !source) return;
    QQmlContext* context = m_qquickView->rootContext();
    context->setContextProperty("dataSource", source);
}

void QmlSceneController::updateSymbolInContext(const QString& symbol) {
    m_symbol = symbol;
    if (m_qquickView) {
        m_qquickView->rootContext()->setContextProperty("symbol", symbol);
    }
    applySymbolToRoot();
}

// DepthChartView's own `symbol` property (the candle overlay and the paper-trade model
// bind to it) shadows the context property of the same name: set it on the root.
void QmlSceneController::applySymbolToRoot() {
    if (m_symbol.isEmpty() || !m_qquickView || !m_qquickView->rootObject()) return;
    m_qquickView->rootObject()->setProperty("symbol", m_symbol);
}

UnifiedGridRenderer* QmlSceneController::getUnifiedGridRenderer() const {
    return m_qquickView->rootObject() 
        ? m_qquickView->rootObject()->findChild<UnifiedGridRenderer*>("unifiedGridRenderer") 
        : nullptr;
}

bool QmlSceneController::isValid() const {
    return m_qquickView && m_qquickView->status() == QQuickView::Ready;
}

void QmlSceneController::applyChartModeControllerToRoot() {
    if (!m_qquickView || !m_chartModeController || !m_qquickView->rootObject()) {
        return;
    }
    m_qquickView->rootObject()->setProperty("chartModeController",
                                            QVariant::fromValue(static_cast<QObject*>(m_chartModeController)));
}

QString QmlSceneController::graphicsApiName(QSGRendererInterface::GraphicsApi api) const {
    switch (api) {
        case QSGRendererInterface::OpenGL: return "OpenGL";
        case QSGRendererInterface::Direct3D11: return "Direct3D 11";
        case QSGRendererInterface::Vulkan: return "Vulkan";
        case QSGRendererInterface::Metal: return "Metal";
        default: return "Unknown";
    }
}

