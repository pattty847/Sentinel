import QtQuick
import QtQuick.Window
import "."

// The in-window strip above the chart. State comes in as properties; user intent
// goes out as signals. A signal that opens a menu names the control it opens under.
// Order and fit: TOKENS.md.
Item {
    id: root
    property string symbol: "BTC-USD"
    readonly property bool executionAxis: symbol.startsWith("TICK:")   // intervals count executions
    property bool candlesOnly: executionAxis || symbol.startsWith("EQ:")
    property string liveInterval: ""
    readonly property bool liveChoices: timeframes.some(choice => typeof choice === "string")
    readonly property var selectedInterval: liveInterval || timeframeMs
    property string venue: executionAxis ? "REPLAY" : candlesOnly && !liveInterval ? "OHLC" : ""
    property var timeframes: [100, 1000, 60000, 300000, 900000, 3600000, 14400000, 86400000]
    property var unavailableTimeframes: ({}) // interval in ms to disabled reason
    property real timeframeMs: 60000
    property bool candles: true
    property bool heatmap: true
    property bool footprint: false
    property bool profiles: false
    property string candlesIcon: "candles"   // the Candles icon shows the candle style
    property string tickWarning: ""          // the veiled tick: a warn mark on the Heatmap chevron
    property string openMenu: ""             // the menu showing under a control: a layer, "timeframes", "layouts" or "chart"
    // A dismissed popup returns focus to its opener. Leave editors and other
    // chart controls out of the header's Escape and search shortcuts.
    function buttonHasFocus() {
        const item = Window.activeFocusItem
        if (!(item instanceof HButton)) return false
        for (let p = item.parent; p; p = p.parent)
            if (p === root) return true
        return false
    }
    property bool chartAttached: true
    property var drawingController: null
    property bool fullscreen: false
    property bool crosshair: true            // the pointer mode: crosshair, or the regular arrow
    // Tooltips the owner supplies (live state); fixed ones are written below.
    property string symbolTip
    property string candlesMenuTip
    property string heatmapMenuTip
    property string footprintMenuTip
    property string profileTip
    property string fullscreenTip
    // Symbol search (open: the symbol button becomes a field with results under it).
    property bool searchOpen: false
    property string searchText: ""
    property var searchResults: []   // [{symbol, name, venue}]
    property int searchIndex: -1
    signal searchEdited(string text)
    function moveMatch(delta) {
        let n = searchResults.length
        if (n && !searchResults[n-1].symbol) --n
        if (n) searchIndex = (searchIndex < 0 ? (delta > 0 ? 0 : n-1) : (searchIndex + delta + n) % n)
    }
    function confirm(text) {
        if (searchIndex >= 0 && searchIndex < searchResults.length && searchResults[searchIndex].symbol)
            symbolChosen(searchResults[searchIndex].symbol)
        else searchSubmitted(text)
    }
    property var labForce: ({})      // lab only: control name -> forced state
    // The control whose tooltip shows now, and the mouse area it follows.
    property Item tipItem: null
    property Item tipPointer: null

    signal searchRequested()
    signal searchSubmitted(string text)
    signal searchCancelled()
    signal symbolChosen(string symbol)
    signal timeframeSelected(real timeframeMs)
    signal liveIntervalSelected(string token)
    signal timeframeMenuRequested(Item anchor)
    signal candlesToggled(bool on)
    signal heatmapToggled(bool on)
    signal footprintToggled(bool on)
    signal profilesToggled(bool on)
    signal pointerSelected(bool crosshair)   // the pointer toggle: true the crosshair, false the arrow
    // A layer chevron: "candles", "heatmap", "footprint" or "profile" (MP), under `anchor`.
    signal layerMenuRequested(string layer, Item anchor)
    signal layoutsRequested(Item anchor)
    signal screenshotRequested()
    signal fullscreenToggled()
    signal settingsRequested(Item anchor)

    function timeframeLabel(ms) {
        if (typeof ms === "string") return ms
        if (executionAxis) return ms / 1000 + "T"   // ExecutionAxis::kUnitsPerExecution
        if (ms === 604800000) return "1W"
        if (ms === 2592000000) return "1M"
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
        searchIndex = -1
        field.selectAll()
        field.forceActiveFocus()
    }
    // Fit (TOKENS.md): only the timeframes shorten (all, the favourites, one drop-down);
    // nothing else ever leaves the strip. Below the fixed controls' width they scroll.
    readonly property real avail: width - 2 * HeaderTokens.sidePad - actions.width - 2 * HeaderTokens.groupGap
    // A hidden row measures 0 (its children are not visible), so the fit measures the
    // always-shown copies in `rulers`; otherwise the fit flips back and forth at some widths.
    readonly property real needBase: symbolSlot.width + div.width * 2 + pointerSlot.width + layers.width + rulerTfOne.width
    readonly property var tfFavourites: timeframes.filter(ms => ms === selectedInterval || [60000, 300000, 900000, 3600000].indexOf(ms) >= 0)
    readonly property bool compactBtc: liveChoices && needBase > avail
    readonly property bool showTfAll: needBase + rulerTfAll.width - rulerTfOne.width <= avail
    readonly property bool showTfSome: !showTfAll && needBase + rulerTfSome.width - rulerTfOne.width <= avail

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
        width: Math.max(0, root.avail)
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
        onWidthChanged: if (root.compactBtc) contentX = 0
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
                    icon: "search"; text: root.symbol.slice(root.symbol.indexOf(":") + 1); strong: true; tag: root.venue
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
                        // Hidden controls already leave the tab chain. Qt rejects
                        // clearing this flag while the closing field still has focus.
                        activeFocusOnTab: true
                        Accessible.role: Accessible.EditableText
                        Accessible.name: "Chart symbol"
                        Component.onCompleted: text = root.searchText
                        onTextEdited: { root.searchIndex = -1; root.searchEdited(text) }
                        Keys.onDownPressed: root.moveMatch(1)
                        Keys.onUpPressed: root.moveMatch(-1)
                        Keys.onReturnPressed: root.confirm(text)
                        Keys.onEnterPressed: root.confirm(text)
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
                        text: "Ticker or pair · AAPL, BTC-USD"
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
            // Keep the active interval next to the product if it would be
            // beyond the scroll clip. The same menu still serves every choice.
            component CompactTimeframe: HButton {
                objectName: visible ? "headerTimeframeMenu" : ""
                enabled: root.chartAttached
                accessibleName: "Chart timeframe"
                text: root.timeframeLabel(root.selectedInterval); chevron: true; value: true
                open: root.openMenu === "timeframes"
                onClicked: root.timeframeMenuRequested(this)
            }
            CompactTimeframe { visible: root.compactBtc }
            // The pointer (the chart setting Crosshair): one toggle left of the layers. Its icon
            // is the active mode; each click switches to the other one.
            Item {
                id: pointerSlot
                width: pointerToggle.width + HeaderTokens.gap   // the layers' own spacing
                height: HeaderTokens.controlH
                HButton {
                    id: pointerToggle
                    objectName: "headerPointer"
                    segment: true
                    enabled: root.chartAttached
                    layerIcon: root.crosshair ? "crosshair" : "arrow"
                    tip: root.crosshair ? "Crosshair pointer: click for the regular arrow"
                                        : "Arrow pointer: click for the crosshair"
                    accessibleName: root.crosshair ? "Pointer: crosshair, activate for the arrow"
                                                   : "Pointer: arrow, activate for the crosshair"
                    forceState: root.labForce.pointer || ""
                    onClicked: root.pointerSelected(!root.crosshair)
                }
            }
            // Each layer: its icon (the owner's SVG; click toggles the layer) and a text-free
            // chevron right after it that opens the layer's options, live while the layer is off.
            // The old words are the tooltips and accessible names.
            component LayerMenu: HButton {
                required property string which
                chevron: true; segment: true
                open: root.openMenu === which
                onClicked: root.layerMenuRequested(which, this)
            }
            Row {
                id: layers
                spacing: HeaderTokens.gap
                enabled: root.chartAttached
                HButton { objectName: "headerCandles"; segment: true; layerIcon: root.liveInterval ? "candles" : root.candlesIcon; tip: "Candles"; accessibleName: "Candles"; enabled: !root.candlesOnly; checked: root.candlesOnly || root.candles; forceState: root.labForce.candles || ""; onClicked: root.candlesToggled(!root.candles) }
                LayerMenu { objectName: "headerCandlesMenu"; enabled: !root.liveInterval; which: "candles"; tip: root.candlesMenuTip; accessibleName: "Candle options"; forceState: root.labForce.candlesMenu || "" }
                HButton { objectName: "headerHeatmap"; enabled: !root.candlesOnly; segment: true; layerIcon: "heatmap"; tip: "Heatmap"; accessibleName: "Heatmap"; checked: !root.candlesOnly && root.heatmap; forceState: root.labForce.heatmap || ""; onClicked: root.heatmapToggled(!root.heatmap) }
                LayerMenu { objectName: "headerHeatmapMenu"; enabled: !root.candlesOnly; which: "heatmap"; tip: root.heatmapMenuTip; accessibleName: "Heatmap options"; warnMark: root.tickWarning.length > 0; forceState: root.labForce.heatmapMenu || "" }
                HButton { objectName: "headerFootprint"; enabled: !root.candlesOnly; segment: true; layerIcon: "footprint"; tip: "Footprint"; accessibleName: "Footprint"; checked: !root.candlesOnly && root.footprint; forceState: root.labForce.footprint || ""; onClicked: root.footprintToggled(!root.footprint) }
                LayerMenu { objectName: "headerFootprintMenu"; enabled: !root.candlesOnly; which: "footprint"; tip: root.footprintMenuTip; accessibleName: "Footprint options"; forceState: root.labForce.footprintMenu || "" }
                HButton { objectName: "headerProfiles"; enabled: !root.candlesOnly; segment: true; layerIcon: "mp"; tip: "Market profile from the trade feed (TPO and volume)"; accessibleName: "MP"; checked: !root.candlesOnly && root.profiles; forceState: root.labForce.profiles || ""; onClicked: root.profilesToggled(!root.profiles) }
                LayerMenu { objectName: "headerProfileMenu"; enabled: !root.candlesOnly; which: "profile"; tip: root.profileTip; accessibleName: "Market profile options"; forceState: root.labForce.profileMenu || "" }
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
                        objectName: parent && parent.named ? "headerTimeframe" + modelData : ""
                        segment: true; flat: true
                        enabled: tip.length === 0
                        text: root.timeframeLabel(modelData)
                        tip: root.unavailableTimeframes[modelData] || ""
                        checked: modelData === root.selectedInterval
                        forceState: root.labForce["tf" + modelData] || ""
                        onClicked: {
                            if (typeof modelData === "string") root.liveIntervalSelected(modelData)
                            else root.timeframeSelected(modelData)
                        }
                    }
                }
                HButton {
                    objectName: visible && parent.named ? "headerTimeframeMenu" : ""
                    visible: parent.more; chevron: true; segment: true
                    open: root.openMenu === "timeframes"
                    accessibleName: "Chart timeframe"
                    onClicked: root.timeframeMenuRequested(this)
                }
            }
            TfRow { id: tfAll; visible: root.showTfAll; model: root.timeframes; more: root.liveChoices }
            TfRow { id: tfSome; visible: root.showTfSome; model: root.tfFavourites; more: true }
            CompactTimeframe { visible: !root.showTfAll && !root.showTfSome && !root.compactBtc }
        }
    }

    Row {
        id: actions
        anchors.right: parent.right
        anchors.rightMargin: HeaderTokens.sidePad
        y: left.y
        spacing: HeaderTokens.gap
        DrawingMenuButton {
            controller: root.drawingController
            visible: !!controller && !root.executionAxis && !root.liveInterval
            enabled: root.chartAttached && !!tools.symbol
        }
        HButton {
            readonly property var tools: root.drawingController ? root.drawingController.tools : ({})
            objectName: "headerMagnet"
            icon: "magnet"
            segment: true
            checked: !!tools.magnet
            visible: !!root.drawingController && !root.executionAxis && !root.liveInterval
            enabled: root.chartAttached && !!tools.symbol
            accessibleName: checked ? "Candle magnet, on" : "Candle magnet, off"
            tip: !enabled ? "No chart attached"
                 : !checked ? "Magnet: snap drawing and Shift + drag points to a candle's high, low, open or close"
                 : tools.magnetPaused ? "Magnet on. It pauses on candles drawn beside footprint cells."
                 : !tools.magnetCandles ? "Magnet on. It needs Candle or Hollow candles on the chart."
                 : "Magnet on: points within 10 px of a candle's price snap to it. Click to turn off."
            onClicked: root.drawingController.invoke("magnet")
        }
        HButton { objectName: "headerLayouts"; icon: "layouts"; open: root.openMenu === "layouts"; tip: "Save, restore or reset a workspace layout"; accessibleName: "Layouts"; forceState: root.labForce.layouts || ""; onClicked: root.layoutsRequested(this) }
        HButton { objectName: "headerScreenshot"; icon: "camera"; tip: "Save chart PNG and copy the image"; accessibleName: "Screenshot"; enabled: root.chartAttached; forceState: root.labForce.camera || ""; onClicked: root.screenshotRequested() }
        HButton { objectName: "headerFullscreen"; icon: "fullscreen"; tip: root.fullscreenTip; accessibleName: "Fullscreen"; checked: root.fullscreen; onClicked: root.fullscreenToggled() }
        HButton { objectName: "headerSettings"; icon: "settings"; open: root.openMenu === "chart"; tip: "Chart menu: settings, order flow, overlays and layouts"; accessibleName: "Chart menu"; forceState: root.labForce.gear || ""; onClicked: root.settingsRequested(this) }
    }

    Item { // the fit's rulers: the timeframe rows as they would show, never drawn
        id: rulers
        y: -1000
        opacity: 0
        enabled: false
        TfRow { id: rulerTfAll; model: root.timeframes; more: root.liveChoices; named: false }
        TfRow { id: rulerTfSome; model: root.tfFavourites; more: true; named: false }
        HButton { id: rulerTfOne; text: root.timeframeLabel(root.selectedInterval); chevron: true; value: true }
    }

    Rectangle { // search results, over the chart
        visible: root.searchOpen && root.searchResults.length > 0
        x: HeaderTokens.sidePad
        y: HeaderTokens.stripH + 1
        width: Math.min(440, root.width - x)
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
                    objectName: "searchResult-" + modelData.symbol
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
                        x: 104; width: parent.width - 210; elide: Text.ElideRight; anchors.verticalCenter: parent.verticalCenter; text: modelData.name
                        color: HeaderTokens.text2
                        font.family: HeaderTokens.family; font.pixelSize: HeaderTokens.controlPx; renderType: Text.NativeRendering
                    }
                    Text {
                        anchors.right: parent.right; anchors.rightMargin: 8; anchors.verticalCenter: parent.verticalCenter
                        text: modelData.venue
                        color: index === root.searchIndex ? HeaderTokens.text2 : HeaderTokens.text3
                        font.family: HeaderTokens.family; font.pixelSize: HeaderTokens.captionPx; renderType: Text.NativeRendering
                    }
                    MouseArea { anchors.fill: parent; enabled: !!modelData.symbol; onClicked: root.symbolChosen(modelData.symbol) }
                }
            }
        }
    }
}
