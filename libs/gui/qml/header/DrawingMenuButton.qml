pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic as Basic
import "."

HButton {
    id: button
    required property var controller
    readonly property var tools: controller ? controller.tools : ({})
    readonly property bool hiddenMarks: !!tools.hidden
    readonly property bool armed: !!tools.armed

    objectName: "headerDrawings"
    text: armed ? "Level" : "Drawings"
    warnText: armed ? "Click price" : hiddenMarks ? "Hidden" : ""
    segment: true
    checked: armed || menu.visible
    chevron: true
    accessibleName: text + (warnText ? " " + warnText : "")
    tip: !enabled ? "No chart attached"
         : menu.visible ? ""
         : armed ? "Click the price plot once to place a level. Esc cancels."
         : hiddenMarks ? "Drawings hidden across symbols. Shift + drag measures without placing."
         : controller && controller.draftActive ? "Shift + drag off the selected drawing accepts it and places a range."
         : "Hold still to sketch. Shift + drag places a date and price range."

    onClicked: menu.open()
    onVisibleChanged: if (!visible) menu.close()
    onEnabledChanged: if (!enabled) menu.close()
    onToolsChanged: if (menu.visible && menu.openedFor !== tools.symbol) menu.close()

    component Entry: Basic.MenuItem {
        id: entry
        required property string command
        objectName: "drawingMenu-" + command
        implicitHeight: 32
        leftPadding: HeaderTokens.padX
        rightPadding: HeaderTokens.padX
        contentItem: Text {
            text: entry.text
            textFormat: Text.PlainText
            elide: Text.ElideRight
            font.family: HeaderTokens.family
            font.pixelSize: HeaderTokens.controlPx
            renderType: Text.NativeRendering
            verticalAlignment: Text.AlignVCenter
            color: !entry.enabled ? HeaderTokens.text3
                   : entry.command === "clear" ? HeaderTokens.warn : HeaderTokens.text
        }
        background: Rectangle {
            radius: HeaderTokens.radius
            color: entry.down ? HeaderTokens.press : entry.highlighted ? HeaderTokens.menuHover : "transparent"
        }
        onTriggered: {
            menu.close()
            button.controller.invoke(command)
        }
    }

    Basic.Menu {
        id: menu
        property string openedFor
        onAboutToShow: openedFor = button.tools.symbol || ""
        x: button.width - width
        y: button.height + (HeaderTokens.stripH - button.height) / 2 + 1
        width: 272
        margins: 5
        padding: 5
        modal: true
        dim: false
        background: Rectangle {
            color: HeaderTokens.bg2
            border.color: HeaderTokens.popupLine
            radius: HeaderTokens.popupRadius
        }
        Entry {
            command: "level"
            text: "Price level"
            enabled: !button.hiddenMarks
        }
        Entry {
            command: "visibility"
            text: button.hiddenMarks ? "Show on all symbols" : "Hide on all symbols"
        }
        Basic.MenuSeparator { contentItem: Rectangle { implicitHeight: 1; color: HeaderTokens.popupLine } }
        Entry {
            command: "undo"
            text: button.controller && button.controller.draftActive ? "Undo pending edit" : "Undo"
            enabled: !!button.tools.undo
        }
        Entry { command: "redo"; text: "Redo"; enabled: !!button.tools.redo }
        Basic.MenuSeparator { contentItem: Rectangle { implicitHeight: 1; color: HeaderTokens.popupLine } }
        Entry {
            command: "clear"
            text: "Clear unlocked (" + (button.tools.unlocked || 0) + ") · " + (button.tools.symbol || "")
            enabled: !button.hiddenMarks && !!button.tools.unlocked
        }
    }
}
