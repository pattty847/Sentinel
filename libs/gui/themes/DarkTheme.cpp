#include "DarkTheme.hpp"
#include "ThemePalette.hpp"

// Shell surfaces, lines and states come from ThemePalette as @tokens (theme::themed).
QString DarkTheme::stylesheet() const {
    return theme::themed(R"(
        /* Dark Theme for Sentinel Trading Terminal */

        /* Scroll areas show the shell surface, not the platform's grey */
        QScrollArea, QScrollArea > QWidget#qt_scrollarea_viewport, QScrollArea > QWidget > QWidget {
            background-color: @surface;
        }

        /* Tables and Data Views */
        QHeaderView::section {
            background-color: @raised;
            color: #E8E8E8;
            padding: 4px;
            border: none;
            border-bottom: 1px solid @divider;
        }

        QTableWidget {
            background-color: @surface;
            color: #C0C0C0;
            gridline-color: @divider;
            border: 1px solid @divider;
        }

        QTableView {
            background-color: @surface;
            color: #C0C0C0;
            gridline-color: @divider;
            border: 1px solid @divider;
            selection-background-color: @sel;
            selection-color: #FFFFFF;
        }

        QTreeView {
            background-color: @surface;
            color: #C0C0C0;
            border: 1px solid @divider;
            selection-background-color: @sel;
            selection-color: #FFFFFF;
            alternate-background-color: @raised;
        }

        QTableWidget::item {
            padding: 4px;
        }

        QTableWidget::item:selected {
            background-color: @sel;
            color: #FFFFFF;
        }

        /* Line Edits */
        QLineEdit {
            background-color: @raised;
            color: #E8E8E8;
            border: 1px solid @line;
            border-radius: 3px;
            padding: 4px 8px;
        }

        QLineEdit:focus {
            border: 1px solid @accent;
            background-color: @raised;
        }

        /* Push Buttons */
        QPushButton {
            background-color: @raised;
            color: #E8E8E8;
            border: 1px solid @popupLine;
            border-radius: 3px;
            padding: 6px 12px;
        }

        QPushButton:hover {
            background-color: @hover;
            border-color: @popupLine;
        }

        QPushButton:pressed {
            background-color: @press;
        }

        QPushButton:disabled {
            background-color: @surface;
            color: #666;
            border-color: @divider;
        }

        /* Combo Boxes */
        QComboBox {
            background-color: @raised;
            color: #E8E8E8;
            border: 1px solid @line;
            border-radius: 3px;
            padding: 4px 24px 4px 8px;
        }

        QComboBox:hover {
            border-color: @popupLine;
        }

        QComboBox:focus {
            border-color: @accent;
        }

        QComboBox::drop-down {
            border: none;
            background-color: transparent;
            width: 16px;
        }

        QComboBox::down-arrow {
            image: url(:/svg/chevron_down.svg);
            width: 8px;
            height: 8px;
        }

        QComboBox QAbstractItemView {
            background-color: @raised;
            color: #E8E8E8;
            selection-background-color: @menuHover;
            selection-color: #FFFFFF;
            border: 1px solid @popupLine;
        }

        /* Text Edits */
        QTextEdit {
            background-color: @surface;
            color: #E0E0E0;
            border: 1px solid @divider;
        }

        QTextEdit:focus {
            border-color: @accent;
        }

        /* Labels */
        QLabel {
            color: #E8E8E8;
        }

        /* Menu Bar */
        QMenuBar {
            background-color: @surface;
            color: #E8E8E8;
            border-bottom: 1px solid @divider;
        }

        QMenuBar::item {
            background-color: transparent;
            padding: 4px 8px;
        }

        QMenuBar::item:selected {
            background-color: @hover;
        }

        QMenuBar::item:pressed {
            background-color: @press;
        }

        /* Menus */
        QMenu {
            background-color: @raised;
            color: #E8E8E8;
            border: 1px solid @popupLine;
        }

        QMenu::item {
            padding: 6px 24px 6px 24px;
        }

        QMenu::item:selected {
            background-color: @menuHover;
            color: #FFFFFF;
        }

        QMenu::indicator, QMenu::icon {
            subcontrol-origin: padding;
            subcontrol-position: center left;
            left: 6px;
        }
        QMenu::icon { width: 14px; height: 14px; }

        QMenu::indicator {
            width: 12px;
            height: 12px;
            border: 1px solid @text3;
            border-radius: 2px;
            background: transparent;
        }
        QMenu::indicator:checked {
            background: @sel;
            border-color: @selLine;
            image: url(:/svg/menu_check.svg);
        }
        QMenu::indicator:disabled { border-color: @textOff; }

        QMenu::right-arrow {
            image: url(:/svg/menu_chevron.svg);
            width: 6px;
            height: 8px;
        }

        QMenu::separator {
            height: 1px;
            background-color: @popupLine;
            margin: 4px 8px;
        }

        /* Toolbars */
        QToolBar {
            background-color: @surface;
            border-bottom: 1px solid @divider;
            spacing: 6px;
            padding: 6px;
        }

        QToolButton {
            background-color: transparent;
            border: 1px solid transparent;
            padding: 4px;
            border-radius: 4px;
        }

        QToolButton:hover {
            background-color: @hover;
            border-color: @popupLine;
        }

        QToolButton:pressed {
            background-color: @press;
        }

        QToolBar QToolButton:checked {
            background-color: @sel;
            border: 1px solid @selLine;
        }

        QToolBar QToolButton:checked:hover {
            background-color: #355A80;
            border-color: #5E86B0;
        }

        /* Order book toggles: the on state is visible (selection colours) */
        QToolButton#domPulse:checked, QToolButton#domLean:checked, QToolButton#domCumulative:checked {
            background-color: @sel;
            border-color: @selLine;
            color: #FFFFFF;
        }

        /* Scroll Bars */
        QScrollBar:vertical {
            background-color: @surface;
            width: 12px;
            border: none;
        }

        QScrollBar::handle:vertical {
            background-color: @hover;
            min-height: 20px;
            border-radius: 6px;
        }

        QScrollBar::handle:vertical:hover {
            background-color: @press;
        }

        QScrollBar:horizontal {
            background-color: @surface;
            height: 12px;
            border: none;
        }

        QScrollBar::handle:horizontal {
            background-color: @hover;
            min-width: 20px;
            border-radius: 6px;
        }

        QScrollBar::handle:horizontal:hover {
            background-color: @press;
        }

        QScrollBar::add-line, QScrollBar::sub-line {
            border: none;
            background: none;
        }

        /* Dock Widgets */
        QMainWindow {
            background-color: @surface;
        }

        QDockWidget {
            color: #E8E8E8;
            titlebar-close-icon: none;
            titlebar-normal-icon: none;
        }

        QDockWidget::widget {
            background-color: @surface;
            border: 1px solid @divider;
        }

        QDockWidget QWidget {
            background-color: @surface;
        }

        QMainWindow::separator, QSplitter::handle {
            width: 5px;
            height: 5px;
        }
        QMainWindow::separator:vertical, QSplitter::handle:horizontal {
            background: qlineargradient(x1:0, y1:0, x2:1, y2:0,
                stop:0 @surface, stop:0.399 @surface, stop:0.4 @divider,
                stop:0.6 @divider, stop:0.601 @surface, stop:1 @surface);
        }
        QMainWindow::separator:horizontal, QSplitter::handle:vertical {
            background: qlineargradient(x1:0, y1:0, x2:0, y2:1,
                stop:0 @surface, stop:0.399 @surface, stop:0.4 @divider,
                stop:0.6 @divider, stop:0.601 @surface, stop:1 @surface);
        }
        QMainWindow::separator:hover, QMainWindow::separator:pressed,
        QSplitter::handle:hover, QSplitter::handle:pressed {
            background: rgba(0, 170, 255, 102);
        }

        QDockWidget::title {
            background-color: @surface;
            padding: 4px;
            border-bottom: 1px solid @divider;
        }

        /* Tabs */
        QTabWidget::pane {
            background-color: @surface;
            border: 1px solid @divider;
        }

        QTabBar::tab {
            background-color: @raised;
            color: #C0C0C0;
            padding: 6px 12px;
            border: 1px solid @divider;
            border-bottom: none;
        }

        QTabBar::tab:selected {
            background-color: @surface;
            color: #E8E8E8;
            border-bottom: 1px solid @surface;
        }

        QTabBar::tab:hover {
            background-color: @hover;
        }

        /* Group Boxes */
        QGroupBox {
            color: #E8E8E8;
            border: 1px solid @divider;
            border-radius: 4px;
            margin-top: 8px;
            padding-top: 8px;
        }

        QGroupBox::title {
            subcontrol-origin: margin;
            subcontrol-position: top left;
            padding: 0 4px;
            background-color: @surface;
        }

        /* Sliders */
        QSlider::groove:horizontal {
            background-color: @hover;
            height: 4px;
            border-radius: 2px;
        }

        QSlider::handle:horizontal {
            background-color: #00AAFF;
            width: 12px;
            height: 12px;
            margin: -4px 0;
            border-radius: 6px;
        }

        QSlider::handle:horizontal:hover {
            background-color: #0088CC;
        }

        /* Checkboxes and Radio Buttons */
        QCheckBox {
            color: #E8E8E8;
        }

        QCheckBox::indicator {
            width: 16px;
            height: 16px;
            border: 1px solid @popupLine;
            background-color: @raised;
            border-radius: 3px;
        }

        QCheckBox::indicator:checked {
            background-color: #00AAFF;
            border-color: #00AAFF;
        }

        QRadioButton {
            color: #E8E8E8;
        }

        QRadioButton::indicator {
            width: 16px;
            height: 16px;
            border: 1px solid @popupLine;
            border-radius: 8px;
            background-color: @raised;
        }

        QRadioButton::indicator:checked {
            background-color: #00AAFF;
            border-color: #00AAFF;
        }

        /* Tooltips */
        QToolTip {
            background-color: @raised;
            color: @text2;
            border: 1px solid @popupLine;
            padding: 4px 6px;
            font-size: 11px;
        }
    )");
}
