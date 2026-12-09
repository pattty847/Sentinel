import QtQuick
import QtQuick.Window
import "."

// The in-window strip above the chart. State comes in as properties; user intent
// goes out as signals. A signal that opens a menu names the control it opens under.
// Order and overflow: TOKENS.md.
Item {
    id: root
    property string symbol: "BTC-USD"
    property string venue: ""
    property var timeframes: [100, 1000, 60000, 300000, 900000, 3600000, 14400000, 86400000]
    property var unavailableTimeframes: []   // listed, disabled: the server does not serve them
    property real timeframeMs: 60000
    property bool candles: true
    property bool heatmap: true
    property bool heatmapExtend: false      // the heatmap's newest column drawn to the price axis
    property bool footprint: false
    property bool profiles: false
    property string profileMeasure: "Time"
    property string profileSquares: "15m"
    property string profileSession: "Day"
    property string profileNaked: "Off"
    property bool tickAvailable: true
    property string tickText: "$5"
    property string tickWarning: ""
    property string candleStyle: "Candle"
    property real liqLow: 0
    property real liqHigh: 1
    property string liqText: ""
    property string liqSlotText: ""        // the widest text the range can show: its fixed slot
    property bool fitFrozen: false         // a slider drag holds the fit where it is
    property bool chartAttached: true
    property bool fullscreen: false
    // Tooltips the owner supplies (live state); fixed ones are written below.
    property string symbolTip
    property string tickTip
    property string styleTip
    property string liqTip
    property string liqTextTip
    property string fullscreenTip
    // Symbol search (open: the symbol button becomes a field with results under it).
    property bool searchOpen: false
    property string searchText: ""
    property var searchResults: []   // [{symbol, name, venue}]
    property int searchIndex: 0
    property var labForce: ({})      // lab only: control name -> forced state
    // The control whose tooltip shows now, and the mouse area it follows.
    property Item tipItem: null
    property Item tipPointer: null

    signal searchRequested()
    signal searchSubmitted(string text)
    signal searchCancelled()
    signal symbolChosen(string symbol)
    signal timeframeSelected(real timeframeMs)
    signal timeframeMenuRequested(Item anchor)
    signal candlesToggled(bool on)
    signal heatmapToggled(bool on)
    signal heatmapExtendToggled(bool on)
    signal footprintToggled(bool on)
    signal profilesToggled(bool on)
    signal profileMeasureMenuRequested(Item anchor)
    signal profileSquaresMenuRequested(Item anchor)
    signal profileSessionMenuRequested(Item anchor)
    signal profileNakedMenuRequested(Item anchor)
    signal tickMenuRequested(Item anchor)
    signal candleStyleMenuRequested(Item anchor)
    signal liquidityPressed(int handle, real position)
    signal liquidityMoved(real position)
    signal liquidityReleased(real position)
    signal liquidityCancelled()
    signal liquidityStepped(int handle, int direction, bool big)
    signal overflowRequested(Item anchor)
    signal layoutsRequested(Item anchor)
    signal screenshotRequested()
    signal fullscreenToggled()
    signal settingsRequested(Item anchor)

    function timeframeLabel(ms) {
        if (ms < 1000) return ms + "ms"
        if (ms < 60000) return ms / 1000 + "s"
        if (ms < 3600000) return ms / 60000 + "m"
        if (ms < 86400000) return ms / 3600000 + "h"
        return ms / 86400000 + "D"
    }
    function showTip(item, pointer) { tipItem = item; tipPointer = pointer }
    function hideTip(item) { if (tipItem === item) { tipItem = null; tipPointer = null } }
    // The search field: focused, holding the text, all of it selected.
    function setFieldText(text) { field.text = text }
    function beginSearch(text) {
        field.text = text
        field.selectAll()
        field.forceActiveFocus()
    }
    readonly property bool tickLayerOn: heatmap || footprint
    readonly property bool specificOn: heatmap
    // Fit (TOKENS.md): timeframes collapse first, then candle style, then the mode-specific group leave.
    readonly property real avail: width - 2 * HeaderTokens.sidePad - actions.width - 2 * HeaderTokens.groupGap
    // A hidden group measures 0 (its children are not visible), so the fit measures the
    // always-shown copies in `rulers`; otherwise the fit flips back and forth at some widths.
    readonly property real needBase: symbolSlot.width + div.width * 3 + layers.width + rulerTfOne.width + tickBtn.width
    readonly property real wTf: rulerTfAll.width - rulerTfOne.width
    readonly property real wTfSome: rulerTfSome.width - rulerTfOne.width
    readonly property var tfFavourites: timeframes.filter(ms => ms === timeframeMs || [60000, 300000, 900000, 3600000].indexOf(ms) >= 0)
    readonly property real wStyle: div.width + rulerStyle.width
    readonly property real wSpecific: specificOn ? div.width + rulerSpecific.width : 0
    // Timeframes shorten before anything moves behind ">>".
    readonly property real wExtras: wStyle + wSpecific
    readonly property bool fitsAll: needBase + wTf + wExtras <= avail
    readonly property bool fitsSome: needBase + wTfSome + wExtras <= avail
    readonly property bool noOverflowLive: fitsAll || fitsSome || needBase + wExtras <= avail
    readonly property real spare: avail - needBase - rulerMore.width - HeaderTokens.gap
    // Below the width of the fixed controls they scroll, and ">>" stays pinned at the
    // scroll edge so what left for it is always one click away.
    readonly property bool morePinnedLive: !noOverflowLive && needBase + rulerMore.width + HeaderTokens.gap > avail
    readonly property bool showSpecificLive: specificOn && (noOverflowLive || wSpecific <= spare)
    readonly property bool showStyleLive: noOverflowLive || wStyle <= spare - (showSpecificLive ? wSpecific : 0)
    readonly property bool showTfSomeLive: !fitsAll && (fitsSome || (!noOverflowLive
        && wTfSome <= spare - (showSpecificLive ? wSpecific : 0) - (showStyleLive ? wStyle : 0)))
    // The fit the strip shows: the live one, held while a slider drag is in progress so
    // nothing moves under the pointer.
    property bool noOverflow: noOverflowLive
    property bool morePinned: morePinnedLive
    property bool showTfAll: fitsAll
    property bool showSpecific: showSpecificLive
    property bool showStyle: showStyleLive
    property bool showTfSome: showTfSomeLive
    Binding on noOverflow { value: root.noOverflowLive; when: !root.fitFrozen; restoreMode: Binding.RestoreNone }
    Binding on morePinned { value: root.morePinnedLive; when: !root.fitFrozen; restoreMode: Binding.RestoreNone }
    Binding on showTfAll { value: root.fitsAll; when: !root.fitFrozen; restoreMode: Binding.RestoreNone }
    Binding on showSpecific { value: root.showSpecificLive; when: !root.fitFrozen; restoreMode: Binding.RestoreNone }
    Binding on showStyle { value: root.showStyleLive; when: !root.fitFrozen; restoreMode: Binding.RestoreNone }
    Binding on showTfSome { value: root.showTfSomeLive; when: !root.fitFrozen; restoreMode: Binding.RestoreNone }

    implicitHeight: HeaderTokens.stripH + 1
    height: implicitHeight

    Rectangle { anchors.fill: parent; color: HeaderTokens.bg1 }
    Rectangle { anchors.bottom: parent.bottom; width: parent.width; height: 1; color: HeaderTokens.stripEdge }
    HDivider { id: div; visible: false }
    // The controls scroll when even the fixed ones do not fit; the actions keep
    // 2 x groupGap (16 px) clear of them (TOKENS.md).
    Flickable {
        id: controls
        objectName: "headerControls"
        x: HeaderTokens.sidePad
        width: Math.max(0, root.avail - (root.morePinned ? rulerMore.width + HeaderTokens.gap : 0))
        height: HeaderTokens.stripH
        contentWidth: left.width
        contentHeight: height
        clip: true
        interactive: contentWidth > width
        flickableDirection: Flickable.HorizontalFlick
        boundsBehavior: Flickable.StopAtBounds
        // Tab can land on a control the clip hides: scroll it into view.
        readonly property Item focusedControl: Window.activeFocusItem
        onFocusedControlChanged: reveal(focusedControl)
        function reveal(item) {
            for (let p = item; p; p = p.parent) {
                if (p !== left) continue
                const x = item.mapToItem(left, 0, 0).x
                const room = Math.max(0, contentWidth - width)
                if (x < contentX) contentX = Math.max(0, x)
                else if (x + item.width > contentX + width) contentX = Math.min(room, x + item.width - width)
                return
            }
        }
        Row {
            id: left
            y: (HeaderTokens.stripH - HeaderTokens.controlH) / 2
            spacing: 0

            Item { // symbol: a button at rest, a field while searching
                id: symbolSlot
                width: root.searchOpen ? 248 : symbolBtn.width   // the row makes room while searching
                height: HeaderTokens.controlH
                HButton {
                    id: symbolBtn
                    objectName: "headerSymbol"
                    visible: !root.searchOpen
                    icon: "search"; text: root.symbol; strong: true; tag: root.venue
                    tip: root.symbolTip
                    accessibleName: "Chart symbol"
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
                    TextInput {
                        id: field
                        objectName: "headerSymbolField"
                        x: HeaderTokens.padX + HeaderTokens.iconPx + 6
                        width: parent.width - x - HeaderTokens.padX
                        anchors.verticalCenter: parent.verticalCenter; anchors.verticalCenterOffset: -1
                        clip: true
                        color: HeaderTokens.text
                        selectionColor: HeaderTokens.press
                        selectedTextColor: HeaderTokens.text
                        font.family: HeaderTokens.family; font.pixelSize: HeaderTokens.symbolPx; font.weight: Font.Medium
                        renderType: Text.NativeRendering
                        cursorDelegate: Item {}   // the caret is drawn below (accent, TOKENS.md)
                        activeFocusOnTab: root.searchOpen
                        Accessible.role: Accessible.EditableText
                        Accessible.name: "Chart symbol"
                        Component.onCompleted: text = root.searchText
                        Keys.onReturnPressed: root.searchSubmitted(text)
                        Keys.onEnterPressed: root.searchSubmitted(text)
                        Keys.onEscapePressed: root.searchCancelled()
                        onActiveFocusChanged: if (!activeFocus && root.searchOpen) root.searchCancelled()
                    }
                    Connections {
                        target: root
                        function onSearchTextChanged() { field.text = root.searchText }
                    }
                    Text {
                        visible: field.text.length === 0
                        x: field.x; anchors.verticalCenter: parent.verticalCenter; anchors.verticalCenterOffset: -1
                        text: "Search symbol"
                        color: HeaderTokens.text3
                        font.family: HeaderTokens.family; font.pixelSize: HeaderTokens.symbolPx
                        renderType: Text.NativeRendering
                    }
                    Rectangle { // the caret
                        id: caret
                        property bool blink: true
                        visible: field.text.length > 0 && (field.activeFocus ? blink : root.labForce.caret === "on")
                        x: field.x + field.cursorRectangle.x + 1; anchors.verticalCenter: parent.verticalCenter
                        width: 1; height: 16; color: HeaderTokens.accent
                        Timer {
                            interval: 530; repeat: true; running: field.activeFocus
                            onRunningChanged: caret.blink = true
                            onTriggered: caret.blink = !caret.blink
                        }
                        Connections {
                            target: field
                            function onCursorPositionChanged() { caret.blink = true }
                        }
                    }
                }
            }
            HDivider {}
            Row {
                id: layers
                spacing: HeaderTokens.gap
                enabled: root.chartAttached
                HButton { objectName: "headerCandles"; segment: true; text: "Candles"; tip: "Candles"; checked: root.candles; forceState: root.labForce.candles || ""; onClicked: root.candlesToggled(!root.candles) }
                HButton { objectName: "headerHeatmap"; segment: true; text: "Heatmap"; tip: "Heatmap"; checked: root.heatmap; forceState: root.labForce.heatmap || ""; onClicked: root.heatmapToggled(!root.heatmap) }
                HButton { // always shown (a mode switch moves no slot); live only with the heatmap
                    objectName: "headerHeatmapExtend"
                    enabled: root.heatmap
                    segment: true; text: "Extend"; checked: root.heatmapExtend
                    tip: "Extend the heatmap: draw the newest book column forward from the live edge to the price axis"
                    accessibleName: "Extend heatmap"
                    forceState: root.labForce.heatmapExtend || ""
                    onClicked: root.heatmapExtendToggled(!root.heatmapExtend)
                }
                HButton { objectName: "headerFootprint"; segment: true; text: "Footprint"; tip: "Footprint"; checked: root.footprint; forceState: root.labForce.footprint || ""; onClicked: root.footprintToggled(!root.footprint) }
                HButton { objectName: "headerProfiles"; segment: true; text: "MP"; tip: "Market profile from the trade feed (TPO and volume)"; checked: root.profiles; forceState: root.labForce.profiles || ""; onClicked: root.profilesToggled(!root.profiles) }
                HButton {
                    objectName: "headerProfileMeasure"
                    visible: root.profiles
                    caption: "Measure"; text: root.profileMeasure; chevron: true; value: true
                    tip: "Profile measure: Time (TPO) or Volume"; accessibleName: "Profile measure"
                    onClicked: root.profileMeasureMenuRequested(this)
                }
                HButton {
                    objectName: "headerProfileSquares"
                    visible: root.profiles
                    caption: "Squares"; text: root.profileSquares; chevron: true; value: true
                    tip: "TPO square width: 15 or 30 minutes"; accessibleName: "Profile squares"
                    onClicked: root.profileSquaresMenuRequested(this)
                }
                HButton {
                    objectName: "headerProfileSession"
                    visible: root.profiles
                    caption: "Session"; text: root.profileSession; chevron: true; value: true
                    tip: "Profile session: a day, a week from Monday or a month in the chart time zone"; accessibleName: "Profile session"
                    onClicked: root.profileSessionMenuRequested(this)
                }
                HButton {
                    objectName: "headerProfileNaked"
                    visible: root.profiles
                    // No caption: the strip has no room for one beside every timeframe at 1920 px.
                    text: root.profileNaked === "Off" ? "Naked" : "n" + root.profileNaked; chevron: true; value: true
                    tip: "Naked levels: each profile's POC (or POC, VAH, VAL) carried right until price trades there again"
                    accessibleName: "Profile naked levels"
                    onClicked: root.profileNakedMenuRequested(this)
                }
            }
            HDivider {}
            component TfRow: Row {
                property alias model: rep.model
                property bool more: false
                property bool named: true
                spacing: HeaderTokens.gap
                enabled: root.chartAttached
                Repeater {
                    id: rep
                    HButton {
                        required property var modelData
                        readonly property bool served: root.unavailableTimeframes.indexOf(modelData) < 0
                        objectName: parent && parent.named ? "headerTimeframe" + modelData : ""
                        segment: true; flat: true
                        enabled: served
                        text: root.timeframeLabel(modelData)
                        tip: served ? "" : "Not built yet: larger timeframes will be rolled up from 1m"
                        checked: modelData === root.timeframeMs
                        forceState: root.labForce["tf" + modelData] || ""
                        onClicked: root.timeframeSelected(modelData)
                    }
                }
                HButton {
                    objectName: parent.named ? "headerTimeframeMenu" : ""
                    visible: parent.more; chevron: true; segment: true
                    accessibleName: "Chart timeframe"
                    onClicked: root.timeframeMenuRequested(this)
                }
            }
            TfRow { id: tfAll; visible: root.showTfAll; model: root.timeframes }
            TfRow { id: tfSome; visible: root.showTfSome; model: root.tfFavourites; more: true }
            HButton {
                id: tfOne
                objectName: "headerTimeframeMenu"
                visible: !root.showTfAll && !root.showTfSome
                enabled: root.chartAttached
                accessibleName: "Chart timeframe"
                text: root.timeframeLabel(root.timeframeMs); chevron: true; value: true
                onClicked: root.timeframeMenuRequested(this)
            }
            HDivider {}
            HButton {
                id: tickBtn
                objectName: "headerTick"
                caption: "Tick"
                text: root.tickText
                warnText: root.tickWarning.length ? "!" : ""
                tip: root.tickTip
                accessibleName: "Heatmap tick"
                chevron: true; value: true
                enabled: root.chartAttached && root.tickLayerOn && root.tickAvailable
                forceState: root.labForce.tick || ""
                onClicked: root.tickMenuRequested(this)
            }
            HDivider { visible: root.showStyle }
            HButton {
                id: styleBtn
                objectName: "headerCandleStyle"
                visible: root.showStyle
                caption: "Bars"
                text: root.candleStyle; chevron: true; value: true
                tip: root.styleTip
                accessibleName: "Candle style"
                enabled: root.chartAttached && root.candles
                forceState: root.labForce.style || ""
                onClicked: root.candleStyleMenuRequested(this)
            }
            HDivider { visible: root.showSpecific }
            Row {
                id: specific
                visible: root.showSpecific
                enabled: root.chartAttached
                spacing: HeaderTokens.groupGap
                Row {
                    visible: root.heatmap
                    spacing: HeaderTokens.captionGap
                    Text {
                        leftPadding: HeaderTokens.segPadX
                        text: "Liq"; anchors.verticalCenter: parent.verticalCenter; anchors.verticalCenterOffset: 1
                        color: HeaderTokens.text3
                        font.family: HeaderTokens.family; font.pixelSize: HeaderTokens.captionPx; renderType: Text.NativeRendering
                        font.capitalization: Font.AllUppercase; font.letterSpacing: HeaderTokens.captionSpacing
                    }
                    HRangeSlider {
                        objectName: "headerLiquidityRange"
                        low: root.liqLow; high: root.liqHigh; tip: root.liqTip
                        onPressedAt: (handle, position) => root.liquidityPressed(handle, position)
                        onMovedTo: (position) => root.liquidityMoved(position)
                        onReleasedAt: (position) => root.liquidityReleased(position)
                        onDragCancelled: root.liquidityCancelled()
                        onStepped: (handle, direction, big) => root.liquidityStepped(handle, direction, big)
                    }
                    Text {
                        id: liqLabel
                        objectName: "headerLiquidityText"
                        property string tip: root.liqTextTip
                        text: root.liqText; anchors.verticalCenter: parent.verticalCenter
                        // A fixed slot: the value's text never changes the strip's width.
                        width: Math.max(Math.ceil(implicitWidth), Math.ceil(slotMetrics.advanceWidth))
                        TextMetrics { id: slotMetrics; font: liqLabel.font; text: root.liqSlotText }
                        color: HeaderTokens.text
                        font.family: HeaderTokens.family; font.pixelSize: HeaderTokens.controlPx; renderType: Text.NativeRendering
                        MouseArea {
                            id: liqHover
                            anchors.fill: parent
                            hoverEnabled: true
                            acceptedButtons: Qt.NoButton
                            onContainsMouseChanged: containsMouse ? root.showTip(liqLabel, liqHover) : root.hideTip(liqLabel)
                        }
                    }
                }
            }
            Item { width: HeaderTokens.gap; height: 1; visible: !root.noOverflow && !root.morePinned }
            HButton {
                id: moreBtn
                objectName: "headerMore"
                visible: !root.noOverflow && !root.morePinned; icon: "more"
                enabled: root.chartAttached
                tip: "More chart controls"; accessibleName: "Hidden chart controls"
                forceState: root.labForce.more || ""
                onClicked: root.overflowRequested(this)
            }
        }
    }

    HButton {
        objectName: "headerMore"
        x: controls.x + controls.width + HeaderTokens.gap
        y: (HeaderTokens.stripH - HeaderTokens.controlH) / 2
        visible: root.morePinned; icon: "more"
        enabled: root.chartAttached
        tip: "More chart controls"; accessibleName: "Hidden chart controls"
        onClicked: root.overflowRequested(this)
    }

    Row {
        id: actions
        anchors.right: parent.right
        anchors.rightMargin: HeaderTokens.sidePad
        y: left.y
        spacing: HeaderTokens.gap
        HButton { objectName: "headerLayouts"; icon: "layouts"; tip: "Save, restore or reset a workspace layout"; accessibleName: "Layouts"; forceState: root.labForce.layouts || ""; onClicked: root.layoutsRequested(this) }
        HButton { objectName: "headerScreenshot"; icon: "camera"; tip: "Save chart screenshot"; accessibleName: "Screenshot"; enabled: root.chartAttached; forceState: root.labForce.camera || ""; onClicked: root.screenshotRequested() }
        HButton { objectName: "headerFullscreen"; icon: "fullscreen"; tip: root.fullscreenTip; accessibleName: "Fullscreen"; checked: root.fullscreen; onClicked: root.fullscreenToggled() }
        HButton { objectName: "headerSettings"; icon: "settings"; tip: "Chart settings and appearance"; accessibleName: "Chart settings and appearance"; forceState: root.labForce.gear || ""; onClicked: root.settingsRequested(this) }
    }

    Item { // the fit's rulers: the hideable groups as they would show, never drawn
        id: rulers
        y: -1000
        opacity: 0
        enabled: false
        TfRow { id: rulerTfAll; model: root.timeframes; named: false }
        TfRow { id: rulerTfSome; model: root.tfFavourites; more: true; named: false }
        HButton { id: rulerTfOne; text: root.timeframeLabel(root.timeframeMs); chevron: true; value: true }
        HButton { id: rulerStyle; caption: "Bars"; text: root.candleStyle; chevron: true; value: true }
        HButton { id: rulerMore; icon: "more" }
        Row {
            id: rulerSpecific
            spacing: HeaderTokens.groupGap
            Row {
                visible: root.heatmap
                spacing: HeaderTokens.captionGap
                Text { leftPadding: HeaderTokens.segPadX; text: "Liq"; font.family: HeaderTokens.family; font.pixelSize: HeaderTokens.captionPx; renderType: Text.NativeRendering; font.capitalization: Font.AllUppercase; font.letterSpacing: HeaderTokens.captionSpacing }
                Item { width: 130; height: 1 }
                Item { width: liqLabel.width; height: 1 }
            }
        }
    }

    Rectangle { // search results, over the chart
        visible: root.searchOpen && root.searchResults.length > 0
        x: HeaderTokens.sidePad
        y: HeaderTokens.stripH + 1
        width: 340
        height: results.height + 8
        radius: HeaderTokens.popupRadius
        color: HeaderTokens.bg2
        border.width: 1; border.color: HeaderTokens.popupLine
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
                    color: index === root.searchIndex ? HeaderTokens.menuHover : "transparent"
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
