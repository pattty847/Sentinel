import QtQuick
import "header"

// A passive key to the *drawn* grid. All interaction, including a drag or
// hover starting on the text, belongs to the price plot underneath.
Rectangle {
    id: key
    required property QtObject model
    required property real plotWidth
    readonly property bool depth: !!model && model.heatmap
    readonly property bool rows: !!model && model.footprint && model.footprintStatus.length > 0
    readonly property bool samples: depth && model.showDepthScale
    readonly property real sampleW: samples ? sides.implicitWidth + 10 : 0
    readonly property real pad: HeaderTokens.sidePad
    readonly property real rowH: 18
    visible: !!model && model.chartAttached && !model.equity && (depth || rows)
    // HorizontalFit changes the rendered text as space runs out. Measure at
    // the unscaled caption size so that fitting cannot feed back into width.
    component Measure: TextMetrics {
        font.family: HeaderTokens.family
        font.pixelSize: HeaderTokens.captionPx
        renderType: Text.NativeRendering
    }
    Measure { id: scaleSize; text: scale.text }
    Measure { id: intervalSize; text: interval.text }
    width: Math.min(plotWidth, 2 * pad + Math.ceil(Math.max(
            depth ? sampleW + scaleSize.advanceWidth : 0, rows ? intervalSize.advanceWidth : 0)))
    implicitHeight: 4 + ((depth ? 1 : 0) + (rows ? 1 : 0)) * rowH
    clip: true
    Accessible.role: Accessible.StaticText
    Accessible.name: (samples ? "Bid, Ask. " : "") + scale.text + " " + interval.text

    component Caption: Text {
        height: key.rowH
        verticalAlignment: Text.AlignVCenter
        horizontalAlignment: Text.AlignRight
        textFormat: Text.PlainText
        containmentMask: Item {}
        renderType: Text.NativeRendering
        color: HeaderTokens.text
        font.family: HeaderTokens.family
        font.pixelSize: HeaderTokens.captionPx
        minimumPixelSize: 9
        fontSizeMode: Text.HorizontalFit
        elide: Text.ElideRight
    }

    Row {
        id: sides
        visible: key.samples
        x: key.pad
        y: 2
        spacing: 4
        Rectangle { width: 8; height: 8; y: 5; color: key.samples ? key.model.bidTint : "transparent" }
        Caption { text: "Bid " }
        Rectangle { width: 8; height: 8; y: 5; color: key.samples ? key.model.askTint : "transparent" }
        Caption { text: "Ask" }
    }
    Caption {
        id: scale
        objectName: "liquidityStatus"
        visible: key.depth
        x: key.pad + key.sampleW
        y: 2
        width: Math.max(0, key.width - 2 * key.pad - key.sampleW)
        text: key.depth ? key.model.liquidityStatus : ""
    }
    Caption {
        id: interval
        objectName: "footprintStatus"
        visible: key.rows
        x: key.pad
        y: 2 + (key.depth ? key.rowH : 0)
        width: Math.max(0, key.width - 2 * key.pad)
        text: key.rows ? key.model.footprintStatus : ""
    }
}
