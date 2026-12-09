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
    readonly property alias strip: strip
    readonly property alias tipItem: strip.tipItem
    readonly property alias tipPointer: strip.tipPointer
    visible: model !== null
    property color gutterColor: HeaderTokens.bg0
    height: visible ? strip.height + HeaderTokens.gutter : 0

    function returnFocus() { if (focusTarget) focusTarget.forceActiveFocus() }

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
        searchOpen: m ? m.searchOpen : false
        timeframes: m ? m.timeframes : []
        unavailableTimeframes: m ? m.unavailableTimeframes : []
        timeframeMs: m ? m.timeframeMs : 0
        candles: m ? m.candles : false
        heatmap: m ? m.heatmap : false
        heatmapExtend: m ? m.heatmapExtend : false
        footprint: m ? m.footprint : false
        profiles: m ? m.profiles : false
        profileMeasure: m ? m.profileMeasure : "Time"
        profileSquares: m ? m.profileSquares : "15m"
        profileSession: m ? m.profileSession : "Day"
        profileNaked: m ? m.profileNaked : "Off"
        chartAttached: m ? m.chartAttached : false
        tickAvailable: m ? m.tickAvailable : false
        tickText: m ? m.tickText : ""
        tickWarning: m ? m.tickWarning : ""
        tickTip: m ? m.tickToolTip : ""
        candleStyle: m ? m.candleStyle : ""
        styleTip: m ? m.candleStyleToolTip : ""
        liqLow: m ? m.liqLow : 0
        liqHigh: m ? m.liqHigh : 1
        liqText: m ? m.liqText : ""
        liqSlotText: m ? m.liqSlotText : ""
        fitFrozen: m ? m.liquidityDragging : false
        liqTip: m ? m.liqToolTip : ""
        liqTextTip: m ? m.liqTextToolTip : ""
        fullscreen: m ? m.fullscreen : false
        fullscreenTip: m ? m.fullscreenToolTip : ""

        onSearchRequested: m.openSearch()
        onSearchSubmitted: (text) => { m.submitSearch(text); header.returnFocus() }
        onSearchCancelled: { if (m.searchOpen) { m.closeSearch(); header.returnFocus() } }
        onTimeframeSelected: (ms) => m.selectTimeframe(ms)
        onTimeframeMenuRequested: (anchor) => m.openMenu("timeframes", anchor)
        onCandlesToggled: (on) => m.toggleLayer("candles", on)
        onHeatmapToggled: (on) => m.toggleLayer("heatmap", on)
        onHeatmapExtendToggled: (on) => m.toggleLayer("heatmapExtend", on)
        onFootprintToggled: (on) => m.toggleLayer("footprint", on)
        onProfilesToggled: (on) => m.toggleLayer("profiles", on)
        onProfileMeasureMenuRequested: (anchor) => m.openMenu("profileMeasure", anchor)
        onProfileSquaresMenuRequested: (anchor) => m.openMenu("profileSquares", anchor)
        onProfileSessionMenuRequested: (anchor) => m.openMenu("profileSession", anchor)
        onProfileNakedMenuRequested: (anchor) => m.openMenu("profileNaked", anchor)
        onTickMenuRequested: (anchor) => m.openMenu("tick", anchor)
        onCandleStyleMenuRequested: (anchor) => m.openMenu("candleStyle", anchor)
        onLiquidityPressed: (handle, position) => m.liquidityPress(handle, position)
        onLiquidityMoved: (position) => m.liquidityMove(position)
        onLiquidityReleased: (position) => m.liquidityRelease(position)
        onLiquidityCancelled: m.liquidityCancel()
        onLiquidityStepped: (handle, direction, big) => m.liquidityStep(handle, direction, big)
        onOverflowRequested: (anchor) => m.openMenu("overflow", anchor)
        onLayoutsRequested: (anchor) => m.openMenu("layouts", anchor)
        onScreenshotRequested: m.requestScreenshot()
        onFullscreenToggled: m.toggleFullscreen()
        onSettingsRequested: (anchor) => m.openMenu("chart", anchor)

        // The fit reports what it moved behind ">>" so the overflow menu lists it.
        readonly property bool styleHidden: !showStyle
        readonly property bool specificHidden: specificOn && !showSpecific
        onStyleHiddenChanged: if (m) m.setOverflow(styleHidden, specificHidden)
        onSpecificHiddenChanged: if (m) m.setOverflow(styleHidden, specificHidden)
        onMChanged: if (m) m.setOverflow(styleHidden, specificHidden)

        Connections {
            target: header.model
            function onSearchFocusRequested() { strip.beginSearch(header.model.symbol) }
            function onSymbolChanged() { if (header.model.searchOpen) strip.setFieldText(header.model.symbol) }
        }
    }
}
