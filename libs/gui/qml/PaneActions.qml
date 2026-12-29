import QtQuick
import Sentinel.Charts

// One Tab stop per pane. The menu stays at the same pointer position as
// the extra actions unfold, with no change to the plot or its axis.
Item {
    id: tools
    required property ChartPaneItem pane
    required property PaneLayoutQml stack
    required property Item focusTarget
    required property real plotWidth
    required property string title
    readonly property bool table: pane.kind === ChartPaneItem.Footer
    readonly property bool enlarged: stack.maximized === pane.paneId
    readonly property bool expanded: activeFocus || hover.hovered
    readonly property var tip: settings.tip || sizeButton.tip || menuButton.tip
    readonly property string menuTip: table ? title + " options · S opens settings"
        : title + " options · S for settings, M to " + (enlarged ? "restore" : "maximize")
          + "\n↑/↓ move, Shift+↑/↓ resize, +/− scale, Home resets"

    x: (table ? parent.width : plotWidth) - width - 4
    y: pane.y + 4
    height: Math.max(0, Math.min(22, pane.height - 8))
    width: menuButton.width + (sizeButton.visible ? sizeButton.width + 1 : 0)
           + (settings.visible ? settings.width + 1 : 0)
    z: 5
    visible: pane.visible && pane.settingsModel !== null && height >= 16 && plotWidth >= 112
    activeFocusOnTab: true
    Accessible.role: Accessible.Button
    Accessible.name: title + " pane options"
    Accessible.description: menuTip
    Accessible.onPressAction: openMenu(true)
    onVisibleChanged: if (!visible && activeFocus) focusTarget.forceActiveFocus()

    function openMenu(keyboard) {
        if (keyboard) forceActiveFocus()
        stack.openMenu(pane, mapToGlobal(0, height), keyboard)
    }
    function keyAction(key, shift) {
        if (key === Qt.Key_Escape) {
            if (enlarged) stack.restore()
            else focusTarget.forceActiveFocus()
        } else if ([Qt.Key_Return, Qt.Key_Enter, Qt.Key_Space, Qt.Key_Menu, Qt.Key_F10].includes(key)) {
            openMenu(true)
        } else if (key === Qt.Key_S) {
            stack.settingsRequested(pane, true)
        } else if (table) {
            return false
        } else if (key === Qt.Key_M) {
            stack.toggleMaximized(pane.paneId)
        } else if (key === Qt.Key_Up || key === Qt.Key_Down) {
            if (shift) stack.resizeBy(pane.paneId, key === Qt.Key_Up ? 8 : -8)
            else stack.movePane(pane.paneId, key === Qt.Key_Up ? -1 : 1)
        } else if ([Qt.Key_Plus, Qt.Key_Equal, Qt.Key_Minus, Qt.Key_Underscore].includes(key)) {
            pane.stepValueScale(key === Qt.Key_Plus || key === Qt.Key_Equal)
        } else if (key === Qt.Key_Home) {
            pane.resetValueScale()
        } else return false
        return true
    }
    Keys.onPressed: event => {
        if (event.modifiers & ~(Qt.ShiftModifier | Qt.KeypadModifier)) return
        if (event.isAutoRepeat && [Qt.Key_M, Qt.Key_S, Qt.Key_Space, Qt.Key_Enter, Qt.Key_Return].includes(event.key))
            event.accepted = true
        else event.accepted = keyAction(event.key, event.modifiers & Qt.ShiftModifier)
    }
    HoverHandler { id: hover }
    component Action: Rectangle {
        id: button
        required property string icon
        required property string label
        property bool highlighted: false
        readonly property var tip: input.containsMouse && !input.pressed ? input : null
        signal triggered(bool keyboard)
        width: 23
        height: tools.height
        radius: HeaderTokens.radius
        color: input.pressed ? HeaderTokens.press : input.containsMouse ? HeaderTokens.hover
              : tools.expanded || highlighted ? HeaderTokens.bg2 : "transparent"
        Accessible.role: Accessible.Button
        Accessible.name: label
        Accessible.onPressAction: triggered(true)
        HIcon {
            anchors.centerIn: parent
            name: button.icon
            color: button.highlighted ? HeaderTokens.accent
                  : input.containsMouse || tools.activeFocus ? HeaderTokens.text : HeaderTokens.text2
        }
        MouseArea {
            id: input
            readonly property string help: button.label
            anchors.fill: parent
            hoverEnabled: true
            cursorShape: Qt.PointingHandCursor
            preventStealing: true
            acceptedButtons: Qt.LeftButton | Qt.RightButton
            onClicked: mouse => {
                if (mouse.button === Qt.RightButton) tools.openMenu(false)
                else button.triggered(false)
            }
        }
    }
    Action {
        id: settings
        objectName: tools.pane.objectName + "Gear"
        visible: tools.expanded
        icon: "gear"
        label: tools.title + " settings"
        onTriggered: keyboard => tools.stack.settingsRequested(tools.pane, keyboard)
    }
    Action {
        id: sizeButton
        x: menuButton.x - width - 1
        objectName: tools.pane.objectName + "Maximize"
        visible: !tools.table && (tools.enlarged || tools.expanded)
        icon: tools.enlarged ? "layouts" : "fullscreen"
        highlighted: tools.enlarged
        label: tools.enlarged ? "Restore panes" : "Maximize " + tools.title
        onTriggered: tools.stack.toggleMaximized(tools.pane.paneId)
    }
    Action {
        id: menuButton
        x: tools.width - width
        objectName: tools.pane.objectName + "Menu"
        icon: "chevron"
        label: tools.menuTip
        border.color: tools.activeFocus ? HeaderTokens.accent : "transparent"
        onTriggered: keyboard => tools.openMenu(keyboard)
    }
}
