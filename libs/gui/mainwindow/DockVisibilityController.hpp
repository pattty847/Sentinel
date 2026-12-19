#pragma once

#include <QJsonObject>
#include <QMainWindow>
#include <QMap>
#include <QMetaObject>
#include <QString>
#include <QVector>
#include <optional>

class QDockWidget;

// GUI-thread controller for the Agent API's dock visibility, independent of saved layouts.
class DockVisibilityController {
public:
    explicit DockVisibilityController(QMainWindow* window) : m_window(window) {}
    ~DockVisibilityController();
    void add(const QString& id, QDockWidget* dock);
    QJsonObject snapshot() const;
    QJsonObject apply(const QJsonObject& changes, const QString& focus, bool persist);
    void maskBook(bool masked);
    bool bookMasked() const { return m_bookMasked; }
    void restore(); // call after the startup layout has been installed
    void restoreBeforeSessionSave(); // exclude owner-mode transient API changes from _last_session

private:
    void save() const;
    QMainWindow* m_window;
    QMap<QString, QDockWidget*> m_docks;
    QVector<QMetaObject::Connection> m_connections;
    std::optional<QJsonObject> m_unpersistedBaseline;
    QJsonObject m_apiState;
    bool m_bookMasked = false;
    bool m_bookShown = false;
    bool m_bookRaised = false;
    QSize m_bookSize;
    bool m_applying = false;
};
