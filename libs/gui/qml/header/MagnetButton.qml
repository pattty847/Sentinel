pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls.Basic as Basic
import QtQuick.Window
import "."

// The candle magnet: one split control. The horseshoe switches it, the chevron picks its strength.
// The reaches written here name CandleMagnet.hpp's kWeakReachPx and kStrongReachPx.
Row {
    id: root
    required property var controller
    readonly property var tools: controller ? controller.tools : ({})
    readonly property bool on: !!tools.magnet
    readonly property bool strong: !!tools.magnetStrong
    readonly property string strength: strong ? "Strong" : "Weak"
    readonly property string weakReach: "9.5 px"
    readonly property string strongReach: "14 px"
    readonly property string reach: strong ? strongReach : weakReach

    spacing: 0
    onVisibleChanged: if (!visible) menu.close()
    onEnabledChanged: if (!enabled) menu.close()

    HButton {
        objectName: "headerMagnet"
        icon: "magnet"
        segment: true
        checked: root.on
        accessibleName: checked ? "Candle magnet, on" : "Candle magnet, off"
        tip: !enabled ? "No chart attached"
             : !checked ? "Magnet: snap drawing and Shift + drag points to a candle's high, low, open or close. "
                          + root.strength + ", within " + root.reach + "."
             : root.tools.magnetPaused ? "Magnet on, " + root.strength + ". It pauses on candles drawn beside footprint cells."
             : !root.tools.magnetCandles ? "Magnet on, " + root.strength + ". It needs Candle or Hollow candles on the chart."
             : "Magnet on, " + root.strength + ": points within " + root.reach
               + " of a candle's price snap to it. Click to turn off."
        onClicked: root.controller.invoke("magnet")
    }

    HButton {
        id: chevronButton
        objectName: "headerMagnetMenu"
        chevron: true
        segment: true
        open: menu.visible
        accessibleName: "Candle magnet strength, " + root.strength
        tip: !enabled ? "No chart attached"
             : menu.visible ? ""
             : "Magnet strength: " + root.strength + ", within " + root.reach + "."
               + (root.on ? "" : " A choice turns the magnet on.")
        // Unless Tab already took the keyboard to another control.
        function giveFocusTo(item) {
            const now = Window.activeFocusItem
            if (item && !(now && now.visible && now !== Window.contentItem)) item.focus = true
        }
        onClicked: {
            menu.returnTo = Window.activeFocusItem
            menu.byKeyboard = activeFocus
            root.controller.strengthMenu(true)   // an armed level stays armed
            menu.open()
        }

        Basic.Menu {
            id: menu
            property Item returnTo: null       // the plot after a click, this chevron after a key
            property bool byKeyboard: false
            objectName: "magnetMenu"
            x: chevronButton.width - width
            y: chevronButton.height + (HeaderTokens.stripH - chevronButton.height) / 2 + 1
            width: 168
            margins: 5
            padding: 5
            modal: true
            dim: false
            background: Rectangle {
                color: HeaderTokens.bg2
                border.color: HeaderTokens.popupLine
                radius: HeaderTokens.popupRadius
            }
            onAboutToShow: currentIndex = -1
            onOpened: {
                if (!byKeyboard) return
                const index = root.strong ? 1 : 0
                itemAt(index).forceActiveFocus(Qt.TabFocusReason)
                currentIndex = index
            }
            // Tab, or another window, took the keyboard.
            onActiveFocusChanged: if (opened && !activeFocus) Qt.callLater(close)
            onClosed: {
                chevronButton.giveFocusTo(returnTo)
                returnTo = null
                if (root.controller) root.controller.strengthMenu(false)
            }

            Entry { text: "Weak"; reach: root.weakReach; command: "magnetWeak"; current: !root.strong }
            Entry { text: "Strong"; reach: root.strongReach; command: "magnetStrong"; current: root.strong }
        }
    }

    // One of two: the header menus' radio dot (TOKENS.md, Menus). The dot follows the chart's state.
    component Entry: Basic.MenuItem {
        id: entry
        required property string command
        required property string reach
        required property bool current
        objectName: command
        implicitHeight: 32
        leftPadding: 30
        rightPadding: HeaderTokens.padX
        checkable: true
        autoExclusive: true
        checked: current
        // Opened by a key, the menu may appear under a pointer at rest: its hover would take the
        // keyboard's row. A click still picks.
        hoverEnabled: !menu.byKeyboard
        Accessible.name: text + ", within " + reach
        // The key that opened the menu may still be held: its repeats choose nothing.
        Keys.onPressed: event => {
            event.accepted = event.isAutoRepeat && [Qt.Key_Space, Qt.Key_Return, Qt.Key_Enter].includes(event.key)
        }
        indicator: Rectangle {
            x: HeaderTokens.padX
            y: (entry.height - height) / 2
            width: 12; height: 12; radius: 6
            color: "transparent"
            border.width: 1
            border.color: entry.current ? HeaderTokens.text : HeaderTokens.text3
            Rectangle {
                objectName: "dot"
                x: 3; y: 3
                width: 6; height: 6; radius: 3
                color: HeaderTokens.text
                visible: entry.current
            }
        }
        contentItem: Text {
            text: entry.text
            textFormat: Text.PlainText
            font.family: HeaderTokens.family
            font.pixelSize: HeaderTokens.controlPx
            renderType: Text.NativeRendering
            verticalAlignment: Text.AlignVCenter
            color: HeaderTokens.text
            Text {
                anchors.right: parent.right
                height: parent.height
                text: entry.reach
                textFormat: Text.PlainText
                font: parent.font
                renderType: Text.NativeRendering
                verticalAlignment: Text.AlignVCenter
                color: HeaderTokens.text2
            }
        }
        background: Rectangle {
            radius: HeaderTokens.radius
            color: entry.down ? HeaderTokens.press : entry.highlighted ? HeaderTokens.menuHover : "transparent"
            border.width: entry.visualFocus ? 1 : 0
            border.color: HeaderTokens.accent
        }
        onTriggered: {
            menu.close()
            root.controller.invoke(command)
        }
    }
}
