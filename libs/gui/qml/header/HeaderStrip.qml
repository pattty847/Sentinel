import QtQuick
import "."

// The in-window strip above the chart. State comes in as properties; user intent
// goes out as signals (the names follow TopToolbar's). Order and overflow: TOKENS.md.
Item {
    id: root
    property string symbol: "BTC-USD"
    property string venue: ""
    property var timeframes: [100, 1000, 60000, 300000, 900000, 3600000, 14400000, 86400000]
    property real timeframeMs: 60000
    property bool candles: true
    property bool heatmap: true
    property bool footprint: false
    property bool tpo: false
    property bool volumeProfile: false
    property bool tickManual: false
    property string tickText: "$5"
    property string tickWarning: ""
    property string candleStyle: "Candle"
    property real liqLow: 0
    property real liqHigh: 1
    property string liqText: ""
    property string tpoSession: "New York"
    property string tpoLayout: "Split"
    property bool chartAttached: true
    property bool fullscreen: false
    // Symbol search (open: the symbol button becomes a field with results under it).
    property bool searchOpen: false
    property string searchText: ""
    property var searchResults: []   // [{symbol, name, venue}]
    property int searchIndex: 0
    property var labForce: ({})      // lab only: control name -> forced state

    signal searchRequested()
    signal symbolChosen(string symbol)
    signal timeframeSelected(real timeframeMs)
    signal timeframeMenuRequested()
    signal candlesToggled(bool on)
    signal heatmapToggled(bool on)
    signal footprintToggled(bool on)
    signal tpoToggled(bool on)
    signal volumeProfileToggled(bool on)
    signal tickMenuRequested()
    signal candleStyleMenuRequested()
    signal liquidityRangeEdited(real low, real high)
    signal tpoSessionMenuRequested()
    signal tpoLayoutMenuRequested()
    signal overflowRequested()
    signal layoutsRequested()
    signal screenshotRequested()
    signal fullscreenToggled()
    signal settingsRequested()

    function timeframeLabel(ms) {
        if (ms < 1000) return ms + "ms"
        if (ms < 60000) return ms / 1000 + "s"
        if (ms < 3600000) return ms / 60000 + "m"
        if (ms < 86400000) return ms / 3600000 + "h"
        return ms / 86400000 + "D"
    }

    readonly property bool tickLayerOn: heatmap || footprint
    readonly property bool specificOn: heatmap || tpo || volumeProfile
    // Fit (TOKENS.md): timeframes collapse first, then candle style, then the mode-specific group leave.
    readonly property real avail: width - 2 * HeaderTokens.sidePad - actions.width - 2 * HeaderTokens.groupGap
    readonly property real needBase: symbolSlot.width + div.width * 3 + layers.width + tfOne.width + tickBtn.width
    readonly property real wTf: tfAll.width - tfOne.width
    readonly property real wTfSome: tfSome.width - tfOne.width
    readonly property var tfFavourites: timeframes.filter(ms => ms === timeframeMs || [60000, 300000, 900000, 3600000].indexOf(ms) >= 0)
    readonly property real wStyle: div.width + styleBtn.width
    readonly property real wSpecific: specificOn ? div.width + specific.width : 0
    // Timeframes shorten before anything moves behind ">>".
    readonly property real wExtras: wStyle + wSpecific
    readonly property bool fitsAll: needBase + wTf + wExtras <= avail
    readonly property bool fitsSome: needBase + wTfSome + wExtras <= avail
    readonly property bool noOverflow: fitsAll || fitsSome || needBase + wExtras <= avail
    readonly property real spare: avail - needBase - moreBtn.width - HeaderTokens.gap
    readonly property bool showTfAll: fitsAll
    readonly property bool showSpecific: specificOn && (noOverflow || wSpecific <= spare)
    readonly property bool showStyle: noOverflow || wStyle <= spare - (showSpecific ? wSpecific : 0)
    readonly property bool showTfSome: !fitsAll && (fitsSome || (!noOverflow
        && wTfSome <= spare - (showSpecific ? wSpecific : 0) - (showStyle ? wStyle : 0)))

    implicitHeight: HeaderTokens.stripH + 1
    height: implicitHeight

    Rectangle { anchors.fill: parent; color: HeaderTokens.bg1 }
    Rectangle { anchors.bottom: parent.bottom; width: parent.width; height: 1; color: HeaderTokens.line }
    HDivider { id: div; visible: false }

    Row {
        id: left
        x: HeaderTokens.sidePad
        y: (HeaderTokens.stripH - HeaderTokens.controlH) / 2
        spacing: 0

        Item { // symbol: a button at rest, a field while searching
            id: symbolSlot
            width: root.searchOpen ? 248 : symbolBtn.width   // the row makes room while searching
            height: HeaderTokens.controlH
            HButton {
                id: symbolBtn
                visible: !root.searchOpen
                icon: "search"; text: root.symbol; strong: true; tag: root.venue
                forceState: root.labForce.symbol || ""
                onClicked: root.searchRequested()
            }
            Rectangle {
                visible: root.searchOpen
                width: parent.width; height: parent.height
                radius: HeaderTokens.radius
                color: HeaderTokens.bg0
                border.width: 1; border.color: HeaderTokens.accent
                HIcon { id: fieldIcon; name: "search"; x: HeaderTokens.padX; y: 6 }
                Text {
                    id: typed
                    x: HeaderTokens.padX + HeaderTokens.iconPx + 6; anchors.verticalCenter: parent.verticalCenter; anchors.verticalCenterOffset: -1
                    text: root.searchText.length ? root.searchText : "Search symbol"
                    color: root.searchText.length ? HeaderTokens.text : HeaderTokens.text3
                    font.family: HeaderTokens.family; font.pixelSize: HeaderTokens.symbolPx
                    font.weight: root.searchText.length ? Font.Medium : Font.Normal
                    renderType: Text.NativeRendering
                }
                Rectangle { visible: root.searchText.length > 0; x: typed.x + typed.width + 1; anchors.verticalCenter: parent.verticalCenter; width: 1; height: 16; color: HeaderTokens.accent }
            }
        }
        HDivider {}
        Row {
            id: layers
            spacing: HeaderTokens.gap
            enabled: root.chartAttached
            HButton { segment: true; text: "Candles"; checked: root.candles; forceState: root.labForce.candles || ""; onClicked: root.candlesToggled(!root.candles) }
            HButton { segment: true; text: "Heatmap"; checked: root.heatmap; forceState: root.labForce.heatmap || ""; onClicked: root.heatmapToggled(!root.heatmap) }
            HButton { segment: true; text: "Footprint"; checked: root.footprint; forceState: root.labForce.footprint || ""; onClicked: root.footprintToggled(!root.footprint) }
            HButton { segment: true; text: "TPO"; checked: root.tpo; forceState: root.labForce.tpo || ""; onClicked: root.tpoToggled(!root.tpo) }
            HButton { segment: true; text: "VP"; checked: root.volumeProfile; forceState: root.labForce.vp || ""; onClicked: root.volumeProfileToggled(!root.volumeProfile) }
        }
        HDivider {}
        component TfRow: Row {
            property alias model: rep.model
            property bool more: false
            spacing: HeaderTokens.gap
            enabled: root.chartAttached
            Repeater {
                id: rep
                HButton {
                    required property var modelData
                    segment: true; flat: true
                    text: root.timeframeLabel(modelData)
                    checked: modelData === root.timeframeMs
                    forceState: root.labForce["tf" + modelData] || ""
                    onClicked: root.timeframeSelected(modelData)
                }
            }
            HButton { visible: parent.more; chevron: true; segment: true; onClicked: root.timeframeMenuRequested() }
        }
        TfRow { id: tfAll; visible: root.showTfAll; model: root.timeframes }
        TfRow { id: tfSome; visible: root.showTfSome; model: root.tfFavourites; more: true }
        HButton {
            id: tfOne
            visible: !root.showTfAll && !root.showTfSome
            enabled: root.chartAttached
            text: root.timeframeLabel(root.timeframeMs); chevron: true; value: true
            onClicked: root.timeframeMenuRequested()
        }
        HDivider {}
        HButton {
            id: tickBtn
            caption: "Tick"
            text: root.tickText + (root.tickWarning.length ? " !" : "")
            tag: root.tickManual ? "" : "AUTO"
            chevron: true; value: true
            enabled: root.chartAttached && root.tickLayerOn
            forceState: root.labForce.tick || ""
            onClicked: root.tickMenuRequested()
        }
        HDivider { visible: root.showStyle }
        HButton {
            id: styleBtn
            visible: root.showStyle
            text: root.candleStyle; chevron: true; value: true
            enabled: root.chartAttached && root.candles
            forceState: root.labForce.style || ""
            onClicked: root.candleStyleMenuRequested()
        }
        HDivider { visible: root.showSpecific }
        Row {
            id: specific
            visible: root.showSpecific
            spacing: HeaderTokens.groupGap
            Row {
                visible: root.heatmap
                spacing: HeaderTokens.captionGap
                Item { width: HeaderTokens.segPadX - HeaderTokens.captionGap; height: 1 }
                Text {
                    text: "Liq"; anchors.verticalCenter: parent.verticalCenter; anchors.verticalCenterOffset: 1
                    color: HeaderTokens.text3
                    font.family: HeaderTokens.family; font.pixelSize: HeaderTokens.captionPx; renderType: Text.NativeRendering
                }
                HRangeSlider { low: root.liqLow; high: root.liqHigh; onEdited: (lo, hi) => root.liquidityRangeEdited(lo, hi) }
                Text {
                    text: root.liqText; anchors.verticalCenter: parent.verticalCenter
                    color: HeaderTokens.text
                    font.family: HeaderTokens.family; font.pixelSize: HeaderTokens.controlPx; renderType: Text.NativeRendering
                }
            }
            HButton { visible: root.tpo || root.volumeProfile; caption: "Session"; text: root.tpoSession; chevron: true; value: true; onClicked: root.tpoSessionMenuRequested() }
            HButton { visible: root.tpo; caption: "Layout"; text: root.tpoLayout; chevron: true; value: true; onClicked: root.tpoLayoutMenuRequested() }
        }
        Item { width: HeaderTokens.gap; height: 1; visible: !root.noOverflow }
        HButton { id: moreBtn; visible: !root.noOverflow; icon: "more"; forceState: root.labForce.more || ""; onClicked: root.overflowRequested() }
    }

    Row {
        id: actions
        anchors.right: parent.right
        anchors.rightMargin: HeaderTokens.sidePad
        y: left.y
        spacing: HeaderTokens.gap
        HButton { icon: "layouts"; forceState: root.labForce.layouts || ""; onClicked: root.layoutsRequested() }
        HButton { icon: "camera"; enabled: root.chartAttached; forceState: root.labForce.camera || ""; onClicked: root.screenshotRequested() }
        HButton { icon: "fullscreen"; checked: root.fullscreen; onClicked: root.fullscreenToggled() }
        HButton { icon: "settings"; forceState: root.labForce.gear || ""; onClicked: root.settingsRequested() }
    }

    Rectangle { // search results, over the chart
        visible: root.searchOpen && root.searchResults.length > 0
        x: HeaderTokens.sidePad
        y: HeaderTokens.stripH + 1
        width: 340
        height: results.height + 8
        radius: HeaderTokens.popupRadius
        color: HeaderTokens.bg2
        border.width: 1; border.color: HeaderTokens.line
        Column {
            id: results
            x: 4; y: 4; width: parent.width - 8
            Repeater {
                model: root.searchResults
                Rectangle {
                    required property var modelData
                    required property int index
                    width: results.width; height: 30
                    radius: HeaderTokens.radius
                    color: index === root.searchIndex ? HeaderTokens.sel : "transparent"
                    border.width: index === root.searchIndex ? 1 : 0
                    border.color: HeaderTokens.selLine
                    Text {
                        x: 8; anchors.verticalCenter: parent.verticalCenter; text: modelData.symbol
                        color: HeaderTokens.text
                        font.family: HeaderTokens.family; font.pixelSize: HeaderTokens.controlPx; font.weight: Font.Medium
                        renderType: Text.NativeRendering
                    }
                    Text {
                        x: 104; anchors.verticalCenter: parent.verticalCenter; text: modelData.name
                        color: HeaderTokens.text2
                        font.family: HeaderTokens.family; font.pixelSize: HeaderTokens.controlPx; renderType: Text.NativeRendering
                    }
                    Text {
                        anchors.right: parent.right; anchors.rightMargin: 8; anchors.verticalCenter: parent.verticalCenter
                        text: modelData.venue
                        color: index === root.searchIndex ? HeaderTokens.text2 : HeaderTokens.text3
                        font.family: HeaderTokens.family; font.pixelSize: HeaderTokens.captionPx; renderType: Text.NativeRendering
                    }
                    MouseArea { anchors.fill: parent; onClicked: root.symbolChosen(modelData.symbol) }
                }
            }
        }
    }
}
