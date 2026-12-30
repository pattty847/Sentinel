import QtQuick
import "."

// The chart's header strip bound to its C++ model (HeaderStripModel). Without a model
// the strip is hidden and takes no height. The owner shows tipItem's tooltip.
// Under the strip's edge a 3 px gutter of plot background keeps heatmap cells off the
// edge, so the strip's amber layer and teal timeframe underlines never read as data.
Item {
    id: header
    property QtObject model: null
    property Item focusTarget: null           // keyboard focus returns here after a search
    property alias drawingController: strip.drawingController
    readonly property alias strip: strip
    readonly property alias tipItem: strip.tipItem
    readonly property alias tipPointer: strip.tipPointer
    visible: model !== null
    property color gutterColor: HeaderTokens.bg0
    height: visible ? strip.height + HeaderTokens.gutter : 0

    function returnFocus() { if (focusTarget) focusTarget.forceActiveFocus() }
    readonly property alias intervalOpen: interval.visible
    function beginInterval(digit) { interval.begin(digit) }
    function cancelInterval() { if (interval.visible) returnFocus() }

    IntervalEntry {
        id: interval
        strip: strip
        anchors.horizontalCenter: parent.horizontalCenter
        y: header.height + 8
        z: 1
        onFinished: header.returnFocus()
    }

    onModelChanged: if (model) model.setStrip(strip)

    Rectangle {
        objectName: "headerGutter"
        y: strip.height
        width: header.width
        height: HeaderTokens.gutter
        color: header.gutterColor
    }

    HeaderStrip {
        id: strip
        objectName: "headerStrip"
        width: header.width
        visible: header.model !== null
        readonly property QtObject m: header.model
        symbol: m ? m.symbol : ""
        symbolTip: m ? m.symbolToolTip : ""
        candlesOnly: m ? m.equity : false
        searchResults: m ? m.matches : []
        onSearchEdited: text => m.lookup(text)
        onSymbolChosen: symbol => { m.submitSearch(symbol); header.returnFocus() }
        searchOpen: m ? m.searchOpen : false
        timeframes: m ? m.timeframes : []
        unavailableTimeframes: m ? m.unavailableTimeframes : ({})
        timeframeMs: m ? m.timeframeMs : 0
        liveInterval: m ? m.liveInterval : ""
        candles: m ? m.candles : false
        heatmap: m ? m.heatmap : false
        footprint: m ? m.footprint : false
        profiles: m ? m.profiles : false
        candlesIcon: m ? m.candlesIcon : "candles"
        tickWarning: m ? m.tickWarning : ""
        openMenu: m ? m.openMenuName : ""
        chartAttached: m ? m.chartAttached : false
        candlesMenuTip: m ? m.candlesMenuTip : ""
        heatmapMenuTip: m ? m.heatmapMenuTip : ""
        footprintMenuTip: m ? m.footprintMenuTip : ""
        profileTip: m ? m.profileTip : ""
        fullscreen: m ? m.fullscreen : false
        crosshair: m ? m.crosshair : true
        fullscreenTip: m ? m.fullscreenToolTip : ""

        onSearchRequested: m.openSearch()
        onSearchSubmitted: (text) => { m.submitSearch(text); if (!m.searchOpen) header.returnFocus() }
        onSearchCancelled: { if (m.searchOpen) { m.closeSearch(); header.returnFocus() } }
        onTimeframeSelected: (ms) => m.selectTimeframe(ms)
        onLiveIntervalSelected: (token) => m.selectLiveInterval(token)
        onTimeframeMenuRequested: (anchor) => m.openMenu("timeframes", anchor)
        onCandlesToggled: (on) => m.toggleLayer("candles", on)
        onHeatmapToggled: (on) => m.toggleLayer("heatmap", on)
        onFootprintToggled: (on) => m.toggleLayer("footprint", on)
        onProfilesToggled: (on) => m.toggleLayer("profiles", on)
        onPointerSelected: (crosshair) => m.selectPointer(crosshair)
        onLayerMenuRequested: (layer, anchor) => m.openMenu(layer, anchor)
        onLayoutsRequested: (anchor) => m.openMenu("layouts", anchor)
        onScreenshotRequested: m.requestScreenshot()
        onFullscreenToggled: m.toggleFullscreen()
        onSettingsRequested: (anchor) => m.openMenu("chart", anchor)

        Connections {
            target: header.model
            function onSearchFocusRequested() { strip.beginSearch(header.model.symbol) }
            function onSymbolChanged() { if (header.model.searchOpen) strip.setFieldText(header.model.symbol) }
        }
    }
}
