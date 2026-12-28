import QtQuick
import "."

// Transient chart command. Nothing is selected until the model accepts Return.
Rectangle {
    id: entry
    required property Item strip
    signal finished()
    property string error: ""
    visible: false
    width: Math.min(400, parent.width - 16)
    height: hint.y + hint.height + 12
    color: HeaderTokens.bg2
    border.color: HeaderTokens.popupLine
    radius: HeaderTokens.popupRadius

    // Text input owns clicks on the text. Keep the rest of this prompt from
    // starting a drawing or a pan on the chart underneath.
    MouseArea {
        anchors.fill: parent
        acceptedButtons: Qt.AllButtons
        onWheel: event => event.accepted = true
    }

    function begin(digit) {
        error = ""
        field.text = digit
        field.cursorPosition = field.length
        visible = true
        field.forceActiveFocus(Qt.ShortcutFocusReason)
    }
    function confirm() {
        error = strip.m.submitTimeframe(field.text)
        if (error.length === 0) finished()
        else field.selectAll()
    }

    Text {
        id: heading
        x: 14
        y: 12
        text: "Timeframe"
        font.family: HeaderTokens.family
        font.pixelSize: HeaderTokens.controlPx
        font.weight: Font.Medium
        color: HeaderTokens.text
    }
    Text {
        anchors.right: parent.right
        anchors.rightMargin: 14
        anchors.baseline: heading.baseline
        text: "Enter to apply  ·  Esc to cancel"
        font.family: HeaderTokens.family
        font.pixelSize: HeaderTokens.captionPx
        color: HeaderTokens.text2
    }
    Rectangle {
        id: input
        x: 14
        y: heading.y + heading.height + 8
        width: parent.width - 28
        height: 32
        radius: HeaderTokens.radius
        color: HeaderTokens.bg0
        border.color: entry.error ? HeaderTokens.warn : HeaderTokens.accent
        TextInput {
            id: field
            objectName: "intervalField"
            x: 10
            width: parent.width - 20
            anchors.verticalCenter: parent.verticalCenter
            clip: true
            font.family: HeaderTokens.family
            font.pixelSize: HeaderTokens.symbolPx
            color: HeaderTokens.text
            selectionColor: HeaderTokens.press
            selectedTextColor: HeaderTokens.text
            Accessible.name: "Timeframe"
            Accessible.description: hint.text
            activeFocusOnTab: false
            onTextEdited: entry.error = ""
            onActiveFocusChanged: {
                if (activeFocus || !entry.visible) return
                entry.visible = false
                // On window deactivation Qt retains this item's logical focus.
                // Return it only if no other chart control took it.
                if (focus) entry.finished()
            }
            Keys.onPressed: event => {
                if (event.modifiers & ~Qt.KeypadModifier) return
                if (event.key === Qt.Key_Return || event.key === Qt.Key_Enter) {
                    event.accepted = true
                    if (!event.isAutoRepeat) entry.confirm()
                } else if (event.key === Qt.Key_Escape) {
                    event.accepted = true
                    entry.finished()
                }
            }
        }
    }
    Text {
        id: hint
        x: 14
        y: input.y + input.height + 8
        width: parent.width - 28
        wrapMode: Text.Wrap
        font.family: HeaderTokens.family
        font.pixelSize: 12
        color: entry.error ? HeaderTokens.warn : HeaderTokens.text2
        text: !entry.visible ? "" : (entry.error || "Numbers alone are minutes.") + "\n"
              + entry.strip.timeframes.filter(ms => !entry.strip.unavailableTimeframes[ms])
                     .map(ms => entry.strip.timeframeLabel(ms)).join("  ")
    }
}
