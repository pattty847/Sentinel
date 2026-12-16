#include "QuickTabChain.hpp"
#include <QKeyEvent>
#include <QQuickItem>
#include <QQuickWindow>
#include <functional>

QuickTabChain::QuickTabChain(QQuickWindow *window, std::function<bool(bool)> leave)
    : QObject(window), m_window(window), m_leave(std::move(leave)) {
    if (window) window->installEventFilter(this);
}

QList<QQuickItem *> QuickTabChain::items(QQuickWindow *window) {
    QList<QQuickItem *> chain;
    if (!window) return chain;
    std::function<void(QQuickItem *)> visit = [&](QQuickItem *item) {
        if (!item->isVisible() || !item->isEnabled()) return;
        if (item->activeFocusOnTab()) chain << item;
        for (auto *child : item->childItems()) visit(child);
    };
    visit(window->contentItem());
    return chain;
}

bool QuickTabChain::eventFilter(QObject *watched, QEvent *event) {
    if (watched != m_window || event->type() != QEvent::KeyPress) return QObject::eventFilter(watched, event);
    auto *key = static_cast<QKeyEvent *>(event);
    if (key->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier)) return false;
    const bool backward = key->key() == Qt::Key_Backtab || (key->key() == Qt::Key_Tab && (key->modifiers() & Qt::ShiftModifier));
    if (!backward && key->key() != Qt::Key_Tab) return false;
    if (auto* active=m_window->activeFocusItem(); active && active->property("drawingDraftActive").toBool())
        return false;
    const auto chain = items(m_window);
    if (chain.isEmpty()) return false;
    // The control holding focus, or its nearest ancestor in the chain.
    int at = -1;
    for (auto *item = m_window->activeFocusItem(); item && at < 0; item = item->parentItem()) at = int(chain.indexOf(item));
    int next = at < 0 ? (backward ? int(chain.size()) - 1 : 0) : at + (backward ? -1 : 1);
    if (next < 0 || next >= chain.size()) {
        if (m_leave && m_leave(!backward)) return true;
        next = backward ? int(chain.size()) - 1 : 0;
    }
    chain[next]->forceActiveFocus(backward ? Qt::BacktabFocusReason : Qt::TabFocusReason);
    return true;
}
