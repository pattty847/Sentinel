#pragma once

#include <QObject>
#include <QPointer>
#include <QList>

class QDockWidget;
class QMainWindow;
class QMenu;
class QTabBar;

// Dock tab bars belong to QMainWindow. Match their public tab titles against the
// named docks in each tabified group; never depend on Qt's private tab data.
class DockFloatActions final : public QObject {
public:
    DockFloatActions(QMainWindow* window, QMenu* viewMenu);
    ~DockFloatActions() override;

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    QList<QDockWidget*> docks() const;
    QList<QDockWidget*> groupForTab(QTabBar* bar, int index) const;
    void populateViewMenu();
    void addDockAction(QMenu* menu, QDockWidget* dock, bool includeName, bool includeId = false);

    QMainWindow* m_window;
    QMenu* m_floatMenu;
};
