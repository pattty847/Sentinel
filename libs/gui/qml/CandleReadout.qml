import QtQuick
import "header"

// Measure against the plot, not against this rectangle. Only the ink and
// its padding occlude the chart. Nothing here accepts pointer events.
Rectangle {
    id: root
    property QtObject readout: null
    property color upColor: HeaderTokens.text
    property color downColor: HeaderTokens.text
    required property real plotWidth
    property real leadPx: 0 // room before the title for the feed's marks
    property real keyPx: 0 // the layer key at the top right with its gap; 0 without one
    readonly property real usable: Math.max(0, plotWidth - 2 * HeaderTokens.sidePad - leadPx)
    readonly property int maxPx: 12
    readonly property int minPx: 9
    readonly property bool coverage: !!readout && readout.hasBar && readout.note.length > 0
    readonly property bool narrow: plotWidth < (coverage ? 850 : 580)
    // Beside the key, the values take a second row when one row would reach it and two do not.
    // The key drops below only where even two rows are too wide.
    readonly property bool besideKey: {
        const r = readout
        if (!r || !r.hasBar || keyPx <= 0) return false
        const room = plotWidth - keyPx
        const lower = r.prices.length + (coverage ? part(r.volume) : 0)
        const upper = r.line.length - part(r.prices) - (coverage ? part(r.volume) : 0) - part(r.detail)
        return needs(r.line.length) > room && needs(Math.max(upper, lower, r.detail.length)) <= room
    }
    readonly property bool twoRows: (narrow || besideKey) && !!readout && readout.hasBar
    // A 1 BTC group's two exchange times take a row of their own when narrow.
    readonly property bool threeRows: twoRows && readout.detail.length > 0
    readonly property int rowH: 18
    readonly property string sep: " · "
    readonly property int maxHeight: (narrow || besideKey ? (threeRows ? 3 : 2) : 1) * rowH + 4
    width: Math.min(plotWidth, Math.ceil(Math.max(first.contentWidth, twoRows ? second.contentWidth : 0,
                                                  threeRows ? third.contentWidth : 0)) + 2 * HeaderTokens.sidePad + leadPx)
    implicitHeight: (threeRows ? 3 : twoRows ? 2 : 1) * rowH + 4
    clip: true
    Accessible.role: Accessible.StaticText
    Accessible.name: readout ? readout.line : ""

    TextMetrics { id: cell; font.family: HeaderTokens.family; font.pixelSize: 100; text: "0" }
    function part(s) { return s ? s.length + sep.length : 0 }
    // The width `chars` take at full size, with a few px for glyph rounding.
    function needs(chars) {
        return Math.ceil(chars * cell.advanceWidth * maxPx / 100) + 2 * HeaderTokens.sidePad + leadPx + 4
    }
    function esc(s) { return s.replace(/&/g, "&amp;").replace(/</g, "&lt;") }
    function changeText() {
        const r = readout
        if (!r.change) return ""
        const c = r.direction > 0 ? upColor : r.direction < 0 ? downColor : HeaderTokens.text
        return sep + "<font color=\"" + c + "\">" + esc(r.change) + "</font>"
    }
    function tail(s) { return s ? sep + esc(s) : "" }

    component Row1: Text {
        property int chars: 0
        x: HeaderTokens.sidePad + root.leadPx
        width: root.usable
        height: root.rowH
        verticalAlignment: Text.AlignVCenter
        textFormat: Text.StyledText
        // Styled text can take hover from the plot even without links. Give both rows an empty hit area.
        containmentMask: Item {}
        // Match the chart header's native glyphs as the legend changes with hover.
        renderType: Text.NativeRendering
        elide: Text.ElideRight
        color: HeaderTokens.text
        font.family: HeaderTokens.family
        font.pixelSize: Math.max(root.minPx, Math.min(root.maxPx,
            Math.floor(100 * width / (Math.max(1, chars) * cell.advanceWidth))))
    }
    readonly property bool splitDetails: twoRows && coverage
    Row1 {
        id: first
        objectName: "candleReadoutFirst"
        y: 2
        readonly property var r: root.readout
        chars: !r ? 0 : !root.twoRows ? r.line.length
             : r.line.length - r.prices.length - 3 - (root.splitDetails ? r.volume.length + 3 : 0)
               - (root.threeRows ? r.detail.length + 3 : 0)
        text: !r ? "" : root.esc(r.title) + (root.twoRows ? "" : root.tail(r.prices))
                        + root.changeText() + root.tail(r.note) + (root.splitDetails ? "" : root.tail(r.volume))
                        + (root.threeRows ? "" : root.tail(r.detail))
    }
    Row1 {
        id: second
        objectName: "candleReadoutSecond"
        y: 2 + root.rowH
        visible: root.twoRows
        readonly property var r: root.readout
        chars: r ? r.prices.length + (root.splitDetails ? r.volume.length + 3 : 0) : 0
        text: r ? root.esc(r.prices) + (root.splitDetails ? root.tail(r.volume) : "") : ""
    }
    Row1 {
        id: third
        objectName: "candleReadoutThird"
        y: 2 + 2 * root.rowH
        visible: root.threeRows
        readonly property var r: root.readout
        chars: r ? r.detail.length : 0
        text: r ? root.esc(r.detail) : ""
    }
}
