#include "ShortcutBinder.h"
#include "../widgets/ChartDock.hpp"
#include "../widgets/SecFilingDock.hpp"
#include "themes/ThemePalette.hpp"
#include <QDialog>
#include <QDialogButtonBox>
#include <QGridLayout>
#include <QLabel>
#include <QScreen>
#include <QScrollArea>
#include <QVBoxLayout>
#include <QShortcut>
#include <QKeySequence>
#include <QMainWindow>
#include <QObject>

ShortcutBinder::ShortcutBinder(QWidget* parent) : m_parent(parent) {
}

void ShortcutBinder::bindShortcuts(const Callbacks& callbacks, const DockWidgets& docks) {
    QShortcut* saveShortcut = new QShortcut(QKeySequence::Save, m_parent);
    QObject::connect(saveShortcut, &QShortcut::activated, [callbacks]() {
        if (callbacks.saveLayout) {
            callbacks.saveLayout();
        }
    });
    
    QShortcut* loadShortcut = new QShortcut(QKeySequence("Ctrl+L"), m_parent);
    QObject::connect(loadShortcut, &QShortcut::activated, [callbacks]() {
        if (callbacks.restoreLayout) {
            callbacks.restoreLayout();
        }
    });
    
    QShortcut* resetShortcut = new QShortcut(QKeySequence("Ctrl+R"), m_parent);
    QObject::connect(resetShortcut, &QShortcut::activated, [callbacks]() {
        if (callbacks.resetLayout) {
            callbacks.resetLayout();
        }
    });
    
    QShortcut* f1Shortcut = new QShortcut(QKeySequence("F1"), m_parent);
    QObject::connect(f1Shortcut, &QShortcut::activated, [docks]() {
        if (docks.heatmapDock) {
            docks.heatmapDock->setVisible(!docks.heatmapDock->isVisible());
        }
    });
    
    QShortcut* f2Shortcut = new QShortcut(QKeySequence("F2"), m_parent);
    QObject::connect(f2Shortcut, &QShortcut::activated, []() {
    });
    
    QShortcut* f3Shortcut = new QShortcut(QKeySequence("F3"), m_parent);
    QObject::connect(f3Shortcut, &QShortcut::activated, [docks]() {
        if (docks.secDock) {
            docks.secDock->setVisible(!docks.secDock->isVisible());
        }
    });
    
    QShortcut* f11Shortcut = new QShortcut(QKeySequence("F11"), m_parent);
    QObject::connect(f11Shortcut, &QShortcut::activated, [this]() {
        QMainWindow* mainWindow = qobject_cast<QMainWindow*>(m_parent);
        if (mainWindow) {
            if (mainWindow->isFullScreen()) {
                mainWindow->showMaximized();
            } else {
                mainWindow->showFullScreen();
            }
        }
    });
}

void ShortcutBinder::showReference(QWidget* parent) {
    auto* dialog = new QDialog(parent);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setWindowTitle("Keyboard Shortcuts");
    auto* layout = new QVBoxLayout(dialog);
    auto* scroll = new QScrollArea(dialog);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidgetResizable(true);
    scroll->setFocusPolicy(Qt::StrongFocus);
    auto* body = new QWidget;
    auto* grid = new QGridLayout(body);
    grid->setHorizontalSpacing(24);
    grid->setVerticalSpacing(1);
    grid->setContentsMargins(8, 2, 8, 2);
    int row = 0;
    auto section = [&](const QString& name) {
        auto* heading = new QLabel(name);
        heading->setStyleSheet(theme::themed("color: @accent; font-weight: bold; padding-top: 6px"));
        grid->addWidget(heading, row++, 0, 1, 2);
    };
    auto command = [&](const QString& action, const QString& keys) {
        auto* label = new QLabel(keys);
        label->setAccessibleName(action + ", " + keys);
        label->setStyleSheet(theme::themed("color: @text2"));
        grid->addWidget(new QLabel(action), row, 0);
        grid->addWidget(label, row++, 1, Qt::AlignRight);
    };
    const auto native = [](const QKeySequence& key) { return key.toString(QKeySequence::NativeText); };
    section("Chart body");
    command("Quick Search", "/");
    command("Select search result", "↑ ↓");
    command("Timeframe", "0–9  ·  15 = 15m");
    command("Confirm / cancel entry", "Enter / Esc");
    command("Keyboard Shortcuts", "F12");
    command("Fit recent candles", "F");
    command("Reset zoom", "R");
    command("Toggle follow live", "L or A");
    command("Toggle auto price scale", "P");
    command("Toggle lock to mid", "M");
    command("Zoom in / out", "+ or =  /  − or _");
    command("Pan (hold to keep moving)", "Arrows or Shift+WASD");
    command("Toggle time grid", native(Qt::CTRL | Qt::Key_G));
    section("Chart controls");
    command("All chart controls", native(Qt::SHIFT | Qt::Key_F10));
    command("Move between controls", "Tab / Shift+Tab");
    command("Activate button", "Space or Enter");
    command("Navigate control and layer menus", "Arrows or WASD");
    command("Zoom focused price / time axis", "↑ ↓  /  ← →");
    command("Fit price / reset live on focused axis", "Home");
    section("Liquidity slider");
    command("Lower / upper / switch handle", "Home / End / Space");
    command("Adjust / large step", "← →  /  Shift+← → or PgUp PgDn");
    section("Focused drawing");
    command("Cycle tools", "Tab / Shift+Tab");
    command("Accept / cancel", "Enter / Esc");
    command("Remove", "Delete or Backspace");
    command("Undo / redo", native(QKeySequence::Undo) + " / " + native(QKeySequence::Redo));
    section("Window");
    command("Save layout", native(QKeySequence::Save));
    command("Restore / reset layout", native(Qt::CTRL | Qt::Key_L) + " / " + native(Qt::CTRL | Qt::Key_R));
    command("Toggle side panel", native(Qt::CTRL | Qt::Key_Backslash));
    command("Toggle chart / SEC viewer", "F1 / F3");
    command("Toggle fullscreen", "F11");
    grid->setRowStretch(row, 1);
    scroll->setWidget(body);
    scroll->setAccessibleName("Keyboard shortcuts by focus");
    layout->addWidget(scroll);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close);
    QObject::connect(buttons, &QDialogButtonBox::rejected, dialog, &QDialog::reject);
    layout->addWidget(buttons);
    const auto size = body->sizeHint() + QSize(56, 80);
    dialog->resize(size.boundedTo(dialog->screen()->availableSize() - QSize(40, 48)));
    scroll->setFocus();
    dialog->open();
}
