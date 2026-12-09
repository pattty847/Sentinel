import QtQuick
import Sentinel.Charts
import "."

// One control for the whole strip: text button, icon button, toggle, drop-down.
Item {
    id: root
    property string text
    property string dimText          // dim prefix inside the button ("Auto" before "$5")
    property string caption          // dim micro label left of the button
    property string icon
    // A layer button: the owner's SVG (resources/icons/header/<color|mono>/<layerIcon>.svg),
    // drawn instead of text (TOKENS.md, Layer icons). `iconStyle` picks how on and off look.
    property string layerIcon
    property string iconStyle: "colorWhenOn"   // "colorWhenOn", "monoAmber" or "allColor"
    property string tag              // dim micro label inside the button, after the text
    property string warnText         // a warning mark after the text ("!"), warn ink
    property string tip              // tooltip text (shown by the strip's owner)
    property string accessibleName
    property bool flat: false        // a single choice (timeframe): "on" is the teal mark
    property bool value: false       // the text is a value: primary ink at rest
    property bool chevron: false
    property bool checked: false
    property bool strong: false      // symbol style
    property bool segment: false     // tighter padding (timeframes, layers)
    property string forceState       // lab only: "hover", "pressed", "focus"
    signal clicked()

    readonly property bool hovered: enabled && (mouse.containsMouse || forceState === "hover")
    readonly property bool pressed: enabled && (mouse.pressed || forceState === "pressed")
    // Hover and press fill a layer, timeframe or icon but never change its ink, so hover
    // never looks like "on"; a value's chevron still brightens.
    readonly property bool keepsInk: segment || (!text && !dimText)
    readonly property bool lit: checked || ((hovered || pressed) && !keepsInk)
    readonly property color ink: !enabled ? HeaderTokens.textOff
                               : checked && segment && !flat ? HeaderTokens.onLayer
                               : lit || value || strong ? HeaderTokens.text : HeaderTokens.text2
    // The 2 px underline: amber for an on layer, teal for the current timeframe.
    readonly property string mark: !enabled || !checked || !segment ? "" : flat ? "choice" : "layer"
    // Layer icons: colour while on (colorWhenOn), always (allColor) or never (monoAmber);
    // a mono icon takes the ink (grey off, amber on, dim disabled). Disabled is always mono.
    readonly property bool iconColor: layerIcon.length > 0 && enabled
                                      && (iconStyle === "allColor" || (iconStyle === "colorWhenOn" && checked))
    readonly property string iconSource: layerIcon.length === 0 ? ""
        : ":/header-icons/" + (iconColor ? "color" : "mono") + "/" + layerIcon + ".svg"
    readonly property real iconOpacity: iconColor && !checked ? HeaderTokens.layerIconOffOpacity : 1
    readonly property int padX: layerIcon.length > 0 ? (HeaderTokens.controlH - HeaderTokens.layerIconPx) / 2
                              : !text && !dimText ? (HeaderTokens.controlH - HeaderTokens.iconPx) / 2
                                                  : segment ? HeaderTokens.segPadX : HeaderTokens.padX

    // The nearest ancestor that shows tooltips (HeaderStrip.showTip).
    function tipHost() {
        for (let p = root.parent; p; p = p.parent)
            if (p.showTip !== undefined) return p
        return null
    }

    implicitHeight: HeaderTokens.controlH
    implicitWidth: (cap.visible ? HeaderTokens.segPadX + Math.ceil(cap.implicitWidth) + HeaderTokens.captionGap - padX : 0) + face.width
    width: implicitWidth
    height: implicitHeight
    activeFocusOnTab: true
    Keys.onSpacePressed: clicked()
    Keys.onReturnPressed: clicked()
    Keys.onEnterPressed: clicked()
    Accessible.role: Accessible.Button
    Accessible.name: root.accessibleName || root.text || root.tip
    Accessible.description: root.tip
    Accessible.checkable: root.checked
    Accessible.checked: root.checked
    Accessible.onPressAction: if (root.enabled) root.clicked()

    Text {
        id: cap
        visible: root.caption.length > 0
        text: root.caption
        x: HeaderTokens.segPadX
        anchors.verticalCenter: parent.verticalCenter
        anchors.verticalCenterOffset: 1   // shares the 13 px baseline
        color: root.enabled ? HeaderTokens.text3 : HeaderTokens.textOff
        font.family: HeaderTokens.family
        font.pixelSize: HeaderTokens.captionPx
        font.capitalization: Font.AllUppercase
        font.letterSpacing: HeaderTokens.captionSpacing
        renderType: Text.NativeRendering
    }
    Rectangle {
        id: face
        objectName: "face"
        anchors.right: parent.right
        width: Math.ceil(content.implicitWidth) + 2 * root.padX
        height: parent.height
        radius: HeaderTokens.radius
        color: root.pressed ? HeaderTokens.press : root.hovered ? HeaderTokens.hover : "transparent"
        Behavior on color { ColorAnimation { duration: HeaderTokens.hoverMs } }

        Rectangle { // "on": an underline on the strip's bottom edge, under the text
            objectName: "mark"
            visible: root.mark.length > 0
            x: root.padX
            width: parent.width - 2 * root.padX
            y: parent.height + (HeaderTokens.stripH - HeaderTokens.controlH) / 2 - height
            height: HeaderTokens.markH
            color: root.mark === "layer" ? HeaderTokens.onLayerMark : HeaderTokens.onChoiceMark
        }

        Rectangle { // keyboard focus ring
            anchors.fill: parent
            radius: parent.radius
            color: "transparent"
            border.width: 1
            border.color: HeaderTokens.accent
            visible: root.activeFocus || root.forceState === "focus"
        }
        Row {
            id: content
            x: root.padX
            y: Math.round((parent.height - height) / 2)
            height: 20
            spacing: 6
            HeaderSvgIcon {
                objectName: "layerIcon"
                visible: root.layerIcon.length > 0
                width: HeaderTokens.layerIconPx; height: HeaderTokens.layerIconPx
                source: root.iconSource
                tinted: !root.iconColor
                tint: root.ink
                opacity: root.iconOpacity
            }
            HIcon {
                visible: root.icon.length > 0
                name: root.icon
                color: root.icon === "more" && root.enabled ? HeaderTokens.text
                     : root.strong && !root.lit ? HeaderTokens.text2 : root.ink
                y: 2
            }
            Text {
                visible: root.dimText.length > 0
                text: root.dimText
                color: root.enabled ? HeaderTokens.text3 : HeaderTokens.textOff
                font.family: HeaderTokens.family
                font.pixelSize: HeaderTokens.controlPx
                renderType: Text.NativeRendering
                width: Math.ceil(implicitWidth)
                anchors.verticalCenter: parent.verticalCenter
            }
            Text {
                visible: root.text.length > 0
                text: root.text
                color: root.ink
                font.family: HeaderTokens.family
                font.pixelSize: root.strong ? HeaderTokens.symbolPx : HeaderTokens.controlPx
                font.weight: root.strong || root.checked ? Font.Medium : Font.Normal
                renderType: Text.NativeRendering
                width: Math.ceil(implicitWidth)
                anchors.verticalCenter: parent.verticalCenter
                anchors.verticalCenterOffset: root.strong ? -1 : 0
            }
            Text {
                visible: root.warnText.length > 0
                text: root.warnText
                color: root.enabled ? HeaderTokens.warn : HeaderTokens.textOff
                font.family: HeaderTokens.family
                font.pixelSize: HeaderTokens.controlPx
                font.weight: Font.Medium
                renderType: Text.NativeRendering
                width: Math.ceil(implicitWidth)
                anchors.verticalCenter: parent.verticalCenter
            }
            Text {
                visible: root.tag.length > 0
                text: root.tag
                color: root.enabled ? HeaderTokens.text3 : HeaderTokens.textOff
                font.family: HeaderTokens.family
                font.pixelSize: HeaderTokens.captionPx
                renderType: Text.NativeRendering
                width: Math.ceil(implicitWidth)
                anchors.verticalCenter: parent.verticalCenter
                anchors.verticalCenterOffset: 1
            }
            HIcon { // 9 x 5 chevron on whole pixels
                visible: root.chevron
                name: "chevron"
                width: 9; height: 20
                transform: Translate { x: -4; y: 2 }
                color: !root.enabled ? HeaderTokens.textOff : root.lit ? HeaderTokens.text : HeaderTokens.text3
            }
        }
        // A click does not take keyboard focus from the chart; Tab does.
        MouseArea {
            id: mouse
            anchors.fill: parent
            hoverEnabled: true
            onClicked: root.clicked()
            onContainsMouseChanged: {
                const host = root.tipHost()
                if (!host) return
                if (containsMouse) host.showTip(root, mouse)
                else host.hideTip(root)
            }
        }
    }
}
