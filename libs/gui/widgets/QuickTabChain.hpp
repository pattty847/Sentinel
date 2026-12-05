#pragma once
// Tab and Backtab across a Qt Quick scene's controls, whatever the platform's tab
// focus setting. On macOS with System Settings > Keyboard > Keyboard navigation off,
// Qt's tab focus behaviour is "text controls only": Qt Quick then skips every item
// that is not a text input, so Tab never reaches a button of the chart header. This
// chain walks every visible, enabled item with activeFocusOnTab, in item-tree order
// (Qt's own focus-chain order), and at either end hands focus to `leave` (the widget
// focus chain around an embedded view) or wraps when there is none. GUI thread.
#include <QList>
#include <QObject>
#include <QPointer>
#include <functional>

class QQuickItem;
class QQuickWindow;

class QuickTabChain final : public QObject {
    Q_OBJECT
public:
    // leave(forward) returns true when focus left the scene.
    explicit QuickTabChain(QQuickWindow *window, std::function<bool(bool forward)> leave = {});
    // The scene's tab chain now.
    static QList<QQuickItem *> items(QQuickWindow *window);

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    QPointer<QQuickWindow> m_window;
    std::function<bool(bool)> m_leave;
};
