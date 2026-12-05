import QtQuick
import "."

// Two-handle liquidity range: values are 0..1 positions on the track. The owner maps
// positions to values; a press on the track takes the nearer handle (handle -1).
Item {
    id: root
    property real low: 0
    property real high: 1
    property string tip
    property int focusedHandle: 0   // the handle the keyboard moves (0 low, 1 high)
    signal pressedAt(int handle, real position)
    signal movedTo(real position)
    signal releasedAt(real position)
    signal dragCancelled()   // Qt took the grab away (the slider hid mid-drag)
    signal stepped(int handle, int direction, bool big)
    width: 130
    height: HeaderTokens.controlH
    activeFocusOnTab: true
    Accessible.role: Accessible.Slider
    Accessible.name: "Liquidity range, base-asset size per heatmap cell"
    Accessible.description: root.tip

    function positionAt(item, x) {
        return Math.max(0, Math.min(1, (item.mapToItem(root, x, 0).x - track.x) / track.width))
    }
    function tipHost() {
        for (let p = root.parent; p; p = p.parent)
            if (p.showTip !== undefined) return p
        return null
    }
    function noteHover(area) {
        const host = tipHost()
        if (!host) return
        if (area.containsMouse) host.showTip(root, area)
        else host.hideTip(root)
    }

    Keys.onPressed: (event) => {
        if (event.key === Qt.Key_Home || event.key === Qt.Key_End || event.key === Qt.Key_Space) {
            root.focusedHandle = event.key === Qt.Key_Home ? 0 : event.key === Qt.Key_End ? 1 : 1 - root.focusedHandle
            event.accepted = true
            return
        }
        const up = event.key === Qt.Key_Right || event.key === Qt.Key_Up || event.key === Qt.Key_PageUp
        const down = event.key === Qt.Key_Left || event.key === Qt.Key_Down || event.key === Qt.Key_PageDown
        if (!up && !down) return
        const big = (event.modifiers & Qt.ShiftModifier) || event.key === Qt.Key_PageUp || event.key === Qt.Key_PageDown
        root.stepped(root.focusedHandle, up ? 1 : -1, big)
        event.accepted = true
    }

    Rectangle { id: track; anchors.verticalCenter: parent.verticalCenter; x: 6; width: parent.width - 12; height: 2; radius: 1; color: HeaderTokens.markOff }
    Rectangle {
        anchors.verticalCenter: parent.verticalCenter
        x: Math.round(track.x + root.low * track.width)
        width: Math.round((root.high - root.low) * track.width)
        height: 2
        color: root.enabled ? HeaderTokens.onLayerMark : HeaderTokens.textOff
    }
    MouseArea { // the track: the nearer handle jumps to the press
        anchors.fill: parent
        hoverEnabled: true
        onContainsMouseChanged: root.noteHover(this)
        onPressed: (m) => root.pressedAt(-1, root.positionAt(this, m.x))
        onPositionChanged: (m) => { if (pressed) root.movedTo(root.positionAt(this, m.x)) }
        onReleased: (m) => root.releasedAt(root.positionAt(this, m.x))
        onCanceled: root.dragCancelled()
    }
    Repeater {
        model: 2
        Rectangle {
            required property int index
            readonly property real v: index === 0 ? root.low : root.high
            x: Math.round(track.x + v * track.width - width / 2)
            anchors.verticalCenter: parent.verticalCenter
            width: 12; height: 12; radius: 6
            color: drag.containsMouse || drag.pressed || (root.activeFocus && root.focusedHandle === index)
                   ? HeaderTokens.text : HeaderTokens.text2
            border.width: 1
            border.color: HeaderTokens.bg1
            MouseArea {
                id: drag
                anchors.fill: parent
                anchors.margins: -6
                hoverEnabled: true
                onContainsMouseChanged: root.noteHover(this)
                onPressed: (m) => {
                    root.focusedHandle = parent.index
                    root.pressedAt(parent.index, root.positionAt(this, m.x))
                }
                onPositionChanged: (m) => { if (pressed) root.movedTo(root.positionAt(this, m.x)) }
                onReleased: (m) => root.releasedAt(root.positionAt(this, m.x))
                onCanceled: root.dragCancelled()
            }
        }
    }
    Rectangle { // keyboard focus ring
        anchors.fill: parent
        radius: HeaderTokens.radius
        color: "transparent"
        border.width: 1
        border.color: HeaderTokens.accent
        visible: root.activeFocus
    }
}
