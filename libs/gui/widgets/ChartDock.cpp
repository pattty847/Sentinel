#include "ChartDock.hpp"
#include "HeaderStripModel.hpp"
#include <QQuickView>
#include <QSurfaceFormat>
#include <QSGRendererInterface>
#include <QQuickWindow>
#include <QQuickItem>
#include <QVBoxLayout>
#include <QShortcut>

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
    // Chart-scoped access also works when the full strip fits and » is hidden.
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

    m_qquickView = new QQuickView;
    m_qquickView->setPersistentSceneGraph(true);
    m_qquickView->setResizeMode(QQuickView::SizeRootObjectToView);
    m_qquickView->setColor(Qt::black);

    m_qmlContainer = QWidget::createWindowContainer(m_qquickView, m_contentWidget);
    m_qmlContainer->setFocusPolicy(Qt::StrongFocus);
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

QObject* ChartDock::rootObject() const {
    if (m_qquickView) {
        return m_qquickView->rootObject();
    }
    return nullptr;
}
