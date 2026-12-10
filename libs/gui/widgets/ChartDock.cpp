#include "ChartDock.hpp"
#include "HeaderStripModel.hpp"
#include "QuickTabChain.hpp"
#include "../mainwindow/QmlSceneController.h"
#include <QQuickView>
#include <QSurfaceFormat>
#include <QSGRendererInterface>
#include <QQuickWindow>
#include <QQuickItem>
#include <QVBoxLayout>
#include <QShortcut>
#include <QKeyEvent>
#include <QFocusEvent>
#include <QApplication>

ChartDock::ChartDock(QWidget* parent)
    : DockablePanel("ChartDock", "BTC-USD · Market chart", parent)
{
    buildUi();
}

QSize ChartDock::minimumSizeHint() const {
    return QSize(480, 300);
}

void ChartDock::onSymbolChanged(const QString &symbol) {
    setWindowTitle(QStringLiteral("%1 · Market chart").arg(symbol));
    if (m_header) m_header->setBaseAssetSymbol(symbol);
}

void ChartDock::buildUi() {
    QVBoxLayout* mainLayout = new QVBoxLayout(m_contentWidget);
    mainLayout->setContentsMargins(0, 0, 0, 0);
    mainLayout->setSpacing(0);

    m_header = new HeaderStripModel(this);
    // Shift+F10: every chart control in one keyboard menu (chart-scoped).
    auto *controlsShortcut = new QShortcut(QKeySequence(Qt::SHIFT | Qt::Key_F10), m_contentWidget);
    controlsShortcut->setObjectName("chartControlsShortcut");
    controlsShortcut->setContext(Qt::WidgetWithChildrenShortcut);
    connect(controlsShortcut, &QShortcut::activated, m_header, &HeaderStripModel::showControlsMenu);

    const QByteArray backend = qgetenv("QSG_RHI_BACKEND").toLower();
    if (backend == "opengl") {
        QSurfaceFormat format = QSurfaceFormat::defaultFormat();
        format.setRenderableType(QSurfaceFormat::OpenGL);
        QSurfaceFormat::setDefaultFormat(format);
    }

    // This engine exists before StockChartDock loads the first chart QML.
    registerSentinelChartsTypes();
    m_qquickView = new QQuickView;
    m_qquickView->setPersistentSceneGraph(true);
    m_qquickView->setResizeMode(QQuickView::SizeRootObjectToView);
    m_qquickView->setColor(Qt::black);

    m_qmlContainer = QWidget::createWindowContainer(m_qquickView, m_contentWidget);
    m_qmlContainer->setFocusPolicy(Qt::StrongFocus);
    m_qmlContainer->installEventFilter(this);
    // Leaving the scene: the container's own widget Tab moves focus on. When no other
    // widget takes it (a floated dock), focus stays here and the scene's chain wraps.
    new QuickTabChain(m_qquickView, [this](bool forward) {
        QKeyEvent leave(QEvent::KeyPress, forward ? Qt::Key_Tab : Qt::Key_Backtab, Qt::NoModifier);
        QCoreApplication::sendEvent(m_qmlContainer, &leave);
        auto* focused = QApplication::focusWidget();
        return focused && focused != m_qmlContainer;
    });
    mainLayout->addWidget(m_qmlContainer, 1);

    connect(this, &QDockWidget::visibilityChanged, this, [this](bool visible) {
        if (m_qmlContainer) {
            m_qmlContainer->setVisible(visible);
        }
        if (m_qquickView) {
            m_qquickView->setVisible(visible);
        }
    });

    m_contentWidget->setLayout(mainLayout);
}

// The container widget takes Tab focus like any widget, but the embedded window's
// items are not in the widget focus chain. Entering by Tab (Backtab) focuses the
// scene's first (last) tab item and activates the window; the scene's own chain
// (QuickTabChain) hands focus back to the widgets after (before) the chart.
bool ChartDock::eventFilter(QObject* watched, QEvent* event) {
    if (watched == m_qmlContainer && event->type() == QEvent::FocusIn) {
        const auto reason = static_cast<QFocusEvent*>(event)->reason();
        const auto chain = QuickTabChain::items(m_qquickView);
        if ((reason == Qt::TabFocusReason || reason == Qt::BacktabFocusReason) && !chain.isEmpty()) {
            m_qquickView->requestActivate();
            (reason == Qt::TabFocusReason ? chain.first() : chain.last())->forceActiveFocus(reason);
        }
    }
    return DockablePanel::eventFilter(watched, event);
}

QObject* ChartDock::rootObject() const {
    if (m_qquickView) {
        return m_qquickView->rootObject();
    }
    return nullptr;
}
