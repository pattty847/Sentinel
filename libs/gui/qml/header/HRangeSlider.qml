import QtQuick
import "."

// Two-handle liquidity range: values are 0..1 positions on the track.
Item {
    id: root
    property real low: 0
    property real high: 1
    signal edited(real low, real high)
    width: 130
    height: HeaderTokens.controlH
    Rectangle { id: track; anchors.verticalCenter: parent.verticalCenter; x: 6; width: parent.width - 12; height: 2; radius: 1; color: HeaderTokens.line }
    Rectangle {
        anchors.verticalCenter: parent.verticalCenter
        x: Math.round(track.x + root.low * track.width)
        width: Math.round((root.high - root.low) * track.width)
        height: 2
        color: root.enabled ? HeaderTokens.text3 : HeaderTokens.textOff
    }
    Repeater {
        model: 2
        Rectangle {
            required property int index
            readonly property real v: index === 0 ? root.low : root.high
            x: Math.round(track.x + v * track.width - width / 2)
            anchors.verticalCenter: parent.verticalCenter
            width: 12; height: 12; radius: 6
            color: drag.containsMouse || drag.pressed ? HeaderTokens.text : HeaderTokens.text2
            border.width: 1
            border.color: HeaderTokens.bg1
            MouseArea {
                id: drag
                anchors.fill: parent
                anchors.margins: -6
                hoverEnabled: true
                onPositionChanged: (m) => {
                    if (!pressed) return
                    const p = Math.max(0, Math.min(1, (mapToItem(root, m.x, 0).x - track.x) / track.width))
                    if (parent.index === 0) root.edited(Math.min(p, root.high), root.high)
                    else root.edited(root.low, Math.max(p, root.low))
                }
            }
        }
    }
}
