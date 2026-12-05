#pragma once

#include "DockablePanel.hpp"
#include <QQuickView>

class HeaderStripModel;

/**
 * Dockable widget wrapping the QML heatmap chart. The header strip (symbol search,
 * layers, timeframe, tick, chart menus) is drawn in the chart's own scene; its model
 * lives here. Ensures threaded render loop for optimal GPU performance.
 */
class ChartDock : public DockablePanel {
    Q_OBJECT

public:
    explicit ChartDock(QWidget* parent = nullptr);
    void buildUi() override;
    QSize minimumSizeHint() const override;
    void onSymbolChanged(const QString &symbol) override;

    QWidget* qmlContainer() const { return m_qmlContainer; }
    QQuickView* qquickView() const { return m_qquickView; }
    QObject* rootObject() const;
    HeaderStripModel* header() const { return m_header; }

protected:
    // Tab between the widget focus chain and the chart scene's own (the header strip,
    // then the chart's controls): QWidget::createWindowContainer hands neither way.
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    QQuickView* m_qquickView = nullptr;
    QWidget* m_qmlContainer = nullptr;
    HeaderStripModel* m_header = nullptr;
};
