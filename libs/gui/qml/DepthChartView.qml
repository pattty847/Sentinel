import QtQuick 2.15
import QtQuick.Controls
import Sentinel 1.0
import Sentinel.Charts 1.0

// Overlay bindings must name the viewport properties they depend on explicitly;
// otherwise use the captured frame mapping in a scene-graph layer.
Rectangle {
    id: root
    color: uiTheme ? uiTheme.bg : "black"
    
    property string symbol: "BTC-USD"
    onSymbolChanged: {
        paneLayout.cancelResize()
        paneLayout.restore()
        chartHeader.cancelInterval()
        cvdPane.resetValueScale() // another market's volumes
    }
    // The plot's own width also follows the price column, which a divider drag can change. Only a
    // resized chart ends the drag.
    onWidthChanged: paneLayout.cancelResize()
    property bool stressTestMode: false
    property var chartModeController: null
    property bool gridModeEnabled: true
    property bool candlesEnabled: chartModeController ? chartModeController.candlesEnabled : true
    // The axis counts executions (tick candles): nothing drawn against time belongs here.
    // Either local view of the held BTC-USD lease: trade ID ticks or 1 BTC groups.
    readonly property bool liveTicks: symbol === "TICK:LIVE:BTC-USD" || symbol === "TICK:VOLUME:BTC-USD"
    // A pending, empty or revoked projection has no price scale. Retain
    // the canvas geometry for placement without exposing its seed bounds.
    readonly property bool priced: !liveTicks || (!!unifiedGridRenderer.candleBuffer
            && unifiedGridRenderer.candleBuffer.pricedTickStep === unifiedGridRenderer.view.timeframeMs)
    readonly property bool executionAxis: symbol.startsWith("TICK:")
    readonly property bool candlesOnly: executionAxis || symbol.startsWith("EQ:")
    property bool showCandles: candlesOnly || candlesEnabled
    readonly property int followLiveShortcutKey: Qt.Key_L
    readonly property int followLiveAliasKey: Qt.Key_A
    readonly property string followLiveShortcutLabel: String.fromCharCode(followLiveShortcutKey)
    readonly property string followLiveAliasLabel: String.fromCharCode(followLiveAliasKey)

    property real currentActiveTimeframe: 100
    // The price axis column: the width the renderer measured for its prices.
    readonly property real priceAxisColumnPx: unifiedGridRenderer.priceAxisWidthPx
    // The corner's P/L/M buttons can need more. They take it from the time row alone,
    // with a 3 px inset each side.
    readonly property real cornerOverlapPx: Math.max(0, axisCornerButtons.implicitWidth + 6 - priceAxisColumnPx)

    // Asset-specific volume ranges (BTC/ETH/DOGE differ by orders of magnitude)
    // TODO: Make dynamic
    property real maxVolumeRange: {
        if (symbol.includes("BTC")) return 10.0;
        if (symbol.includes("ETH")) return 500.0;
        if (symbol.includes("DOGE")) return 10000.0;
        return 1000.0;
    }
    
    property real lastTimeSpan: 0
    property int lastTimeframe: 0
    property bool showTimeGrid: false

    function clampChartX(x) {
        return Math.max(0, Math.min(unifiedGridRenderer.width, x))
    }

    function clampChartY(y) {
        return Math.max(0, Math.min(unifiedGridRenderer.height, y))
    }

    function mapPriceAxisPoint(source, x, y) {
        const p = source.mapToItem(unifiedGridRenderer, x, y)
        return Qt.point(Math.max(0, unifiedGridRenderer.width - 1), clampChartY(p.y))
    }

    function mapTimeAxisPoint(source, x, y) {
        const p = source.mapToItem(unifiedGridRenderer, x, y)
        return Qt.point(clampChartX(p.x), Math.max(0, unifiedGridRenderer.height - 1))
    }

    function chartYFromItem(item, x, y) {
        const p = item.mapToItem(unifiedGridRenderer, x, y)
        return clampChartY(p.y)
    }

    // The header strip above the chart; the chart area below keeps every rule it had
    // with the whole view, only shorter. Without a model the strip takes no height.
    property QtObject headerModel: null

    ChartHeader {
        id: chartHeader
        objectName: "chartHeader"
        width: parent.width
        z: 101
        model: root.headerModel
        drawingController: unifiedGridRenderer.view.drawings
        focusTarget: root
        gutterColor: root.color
    }

    Item {
        id: chartArea
        objectName: "chartArea"
        anchors.fill: parent
        anchors.topMargin: chartHeader.height

        // A passive sibling above the complete price scene, including foreground
        // drawings and guides. Neither the plot nor its event target moves.
        CandleReadout {
            id: candleReadout
            objectName: "candleReadout"
            z: 31
            plotWidth: unifiedGridRenderer.width
            leadPx: feedMarks.marked ? feedMarks.width + 4 : 0
            keyPx: layerReadout.visible ? layerReadout.width + layerReadout.pad : 0
            height: Math.min(implicitHeight, unifiedGridRenderer.height)
            visible: root.headerModel !== null
            color: Qt.rgba(root.color.r, root.color.g, root.color.b, 1)
            readout: unifiedGridRenderer.view.readout
            upColor: unifiedGridRenderer.candles.candleUpColor
            downColor: unifiedGridRenderer.candles.candleDownColor
        }
        FeedMarks {
            id: feedMarks
            objectName: "feedMarks"
            z: 32
            x: 6
            y: 2
            visible: candleReadout.visible
            status: root.candlesOnly && root.headerModel ? root.headerModel.equityStatus : ""
        }
        LayerReadout {
            id: layerReadout
            objectName: "layerReadout"
            z: 31
            model: root.headerModel
            plotWidth: unifiedGridRenderer.width
            x: plotWidth - width
            y: x < candleReadout.width + pad ? candleReadout.height : 0
            height: Math.min(implicitHeight, Math.max(0, unifiedGridRenderer.height - y))
            color: candleReadout.color
        }
        Binding {
            target: unifiedGridRenderer.view.readout
            property: "active"
            value: candleReadout.visible
        }
        Connections {
            target: dataSource
            ignoreUnknownSignals: true
            function onConnectionStatusChanged() { unifiedGridRenderer.view.readout.refresh() }
        }

        Text {
            id: feedText
            objectName: "equityFeedStatus"
            z: 29
            x: 8
            y: 5 + (candleReadout.visible ? candleReadout.maxHeight : 0)
            width: Math.max(0, parent.width - root.priceAxisColumnPx - 16)
            visible: root.candlesOnly && text.length > 0
            text: feedMarks.warning
            textFormat: Text.PlainText
            wrapMode: Text.Wrap
            color: "#AAB4C0"
            font.pixelSize: 12
            Rectangle {
                // Match the passive readout behind the text, especially
                // where a narrow two-line legend puts it near a high wick.
                visible: root.liveTicks || feedMarks.marked
                z: -1
                x: -4
                y: -1
                width: Math.min(parent.width, parent.contentWidth) + 8
                height: parent.height + 2
                color: candleReadout.color
            }
        }
        // The marks and texts over the chart never hover themselves: Qt gives hover to the front
        // item under the pointer and its parents only, even past a non-blocking HoverHandler, so
        // the plot or pane behind would lose it. Its own pointer tells what it is over instead.
        property Item cvdTitlePointer: null // the CVD pane's input area, while over the title
        property int cvdPosts: 0
        Connections {
            target: unifiedGridRenderer.layers
            enabled: chartArea.cvdTitlePointer !== null
            function onCvdSnapshotPosted() { ++chartArea.cvdPosts }
        }
        Item {
            id: feedPointer
            anchors.fill: unifiedGridRenderer
            readonly property real mouseX: plotHover.point.position.x
            readonly property real mouseY: plotHover.point.position.y
            readonly property bool over: feedMarks.marked && plotHover.hovered
                && mouseX >= feedMarks.x && mouseX < feedMarks.x + feedMarks.width
                && mouseY >= feedMarks.y && mouseY < feedMarks.y + feedMarks.height
        }
        ChartToolTip {
            objectName: "chartDetailToolTip"
            parent: root
            pointerItem: feedPointer.over ? feedPointer : chartArea.cvdTitlePointer
            visible: pointerItem !== null && text.length > 0
            text: {
                if (!pointerItem) return ""
                if (pointerItem === feedPointer) return feedMarks.detail
                // Read the coverage again as the pointer moves, or new data arrives under a still one.
                const _pointer = pointerItem.mouseX, _posts = chartArea.cvdPosts
                return cvdPane.coverageDetail()
            }
        }

        Column {
            anchors.centerIn: parent
            z: 30
            visible: root.candlesOnly && root.headerModel !== null && root.headerModel.waiting
            Image {
                anchors.horizontalCenter: parent.horizontalCenter
                width: 96
                height: status === Image.Ready ? 96 : 0
                asynchronous: true
                fillMode: Image.PreserveAspectFit
                source: parent.visible ? root.headerModel.loadingImage : ""
            }
            Text { text: "Loading candles…"; color: "#AAB4C0" }
        }

        // Keep the top edge free for status and profile titles. The compact
        // legend stays reachable when the indicator itself is hidden.
        Rectangle {
            id: volumeLegend
            objectName: "volumeLegend"
            readonly property bool barsVisible: unifiedGridRenderer.candles.showVolumeBars
            readonly property bool expanded: legendHover.hovered || activeFocus || hit.pressed
            readonly property bool inPane: volumePane.visible && volumePane.height >= 32
            readonly property int gearWidth: expanded && (barsVisible || unifiedGridRenderer.width >= 96) ? 22 : 0
            readonly property real labelRoom: unifiedGridRenderer.width - x - 14 - gearWidth - (inPane ? 76 : 0)
            readonly property var tip: visible && hit.containsMouse && !hit.pressed ? hit : null
            x: inPane ? 0 : 6
            y: inPane ? volumePane.y + 4 : paneLayout.priceHeight - height - 5
            z: 28
            width: Math.max(34, Math.ceil(volumeText.width) + 14) + gearWidth
            height: 24
            visible: !root.executionAxis && root.headerModel !== null && unifiedGridRenderer.width >= 68 && y >= 32
                     && (!paneLayout.maximized || inPane || unifiedGridRenderer.candles.volumePlacement === "overlay")
            activeFocusOnTab: true
            radius: HeaderTokens.radius
            color: hit.pressed ? HeaderTokens.press : expanded ? HeaderTokens.hover
                  : barsVisible ? "#bc0f1114" : HeaderTokens.bg2
            border.color: activeFocus ? HeaderTokens.accent : barsVisible ? "transparent" : HeaderTokens.stripEdge
            Accessible.role: Accessible.Button
            Accessible.name: "Volume settings"
            Accessible.description: hit.help
            Accessible.onPressAction: openSettings(true)
            function openSettings(keyboard) {
                if (keyboard) forceActiveFocus()
                else if (activeFocus) root.forceActiveFocus()
                root.headerModel.volumeSettingsRequested(keyboard ? volumeLegend : null)
            }
            Keys.onPressed: event => {
                if ([Qt.Key_Space, Qt.Key_Return, Qt.Key_Enter].includes(event.key)) {
                    event.accepted = true
                    if (!event.isAutoRepeat) openSettings(true)
                } else if (event.key === Qt.Key_Escape) {
                    event.accepted = true
                    root.forceActiveFocus()
                }
            }
            Text {
                id: volumeText
                objectName: "volumeLegendLabel"
                x: 7
                anchors.verticalCenter: parent.verticalCenter
                text: !volumeLegend.barsVisible ? "Vol off" : volumeLegend.inPane && unifiedGridRenderer.width >= 280
                    ? "Vol" + (volumePane.volumeUnit ? " · " + volumePane.volumeUnit : "")
                      + (volumePane.valueAutomatic ? "" : " · held") : "Vol"
                textFormat: Text.PlainText
                width: Math.min(implicitWidth, Math.max(24, volumeLegend.labelRoom))
                elide: Text.ElideRight
                font.family: HeaderTokens.family
                font.pixelSize: !volumeLegend.barsVisible && unifiedGridRenderer.width < 96 ? 11 : 12
                color: volumeLegend.barsVisible ? HeaderTokens.text : HeaderTokens.text3
            }
            HIcon {
                anchors.verticalCenter: parent.verticalCenter
                x: parent.width - 22
                visible: volumeLegend.gearWidth > 0
                name: "gear"
                color: HeaderTokens.text
            }
            HoverHandler { id: legendHover }
            MouseArea {
                id: hit
                readonly property string help: volumeLegend.barsVisible ? "Open Volume settings"
                    : "Volume is off. Open Volume settings to show bars."
                anchors.fill: parent
                hoverEnabled: true
                preventStealing: true
                cursorShape: Qt.PointingHandCursor
                onClicked: volumeLegend.openSettings(false)
            }
        }

        PaneLayoutQml {
            id: paneLayout
            objectName: "paneLayout"
            order: unifiedGridRenderer.layers.paneOrder
            availableWidth: unifiedGridRenderer.width
            availableHeight: chartArea.height - timeAxisChrome.height
            volumeHeight: !root.executionAxis && unifiedGridRenderer.candles.showVolumeBars && unifiedGridRenderer.candles.volumePlacement === "pane"
                          ? unifiedGridRenderer.candles.volumePanePx : 0
            cvdHeight: root.candlesOnly ? 0 : unifiedGridRenderer.layers.cvdStripPx
            rsiHeight: root.candlesOnly ? 0 : unifiedGridRenderer.layers.rsiStripPx
            footerEnabled: !root.candlesOnly && unifiedGridRenderer.layers.flowFooter
            footerCells: unifiedGridRenderer.layers.footerMode === "exact"
            onPatchRequested: patch => unifiedGridRenderer.layers.indicatorSettingsRequested(patch)
            onSettingsRequested: (pane, keyboard) => {
                if (pane === volumePane && root.headerModel) volumeLegend.openSettings(keyboard)
                else unifiedGridRenderer.layers.paneSettingsRequested(
                         pane === volumePane ? "Volume" : pane === cvdPane ? "CVD" : pane === rsiPane ? "RSI" : "Flow footer")
            }
        }

        ChartPaneItem {
            id: volumePane
            objectName: "volumePane"
            mappingProvider: unifiedGridRenderer
            settingsModel: unifiedGridRenderer.layers.paneModel
            symbol: root.liveTicks ? "" : root.symbol
            timeframeMs: unifiedGridRenderer.view.timeframeMs
            kind: ChartPaneItem.Volume
            y: paneLayout.volumeTop
            width: chartArea.width
            gutterWidth: root.priceAxisColumnPx
            height: paneLayout.actualVolumeHeight
            visible: height > 0 && width > 0
            z: 1
        }
        ChartPaneItem {
            id: cvdPane
            objectName: "cvdPane"
            mappingProvider: unifiedGridRenderer
            settingsModel: unifiedGridRenderer.layers.paneModel
            symbol: root.liveTicks ? "" : root.symbol
            kind: ChartPaneItem.Cvd
            y: paneLayout.cvdTop
            width: chartArea.width
            height: paneLayout.actualCvdHeight
            gutterWidth: root.priceAxisColumnPx
            visible: height > 0
            z: 1
            // Another reset rule is another zero: a held range would not apply to it.
            readonly property string resetRule: unifiedGridRenderer.layers.cvdReset
            onResetRuleChanged: resetValueScale()
        }
        ChartPaneItem {
            id: rsiPane
            objectName: "rsiPane"
            mappingProvider: unifiedGridRenderer
            settingsModel: unifiedGridRenderer.layers.paneModel
            symbol: root.liveTicks ? "" : root.symbol
            timeframeMs: unifiedGridRenderer.view.timeframeMs
            kind: ChartPaneItem.Rsi
            y: paneLayout.rsiTop
            width: chartArea.width
            height: paneLayout.actualRsiHeight
            gutterWidth: root.priceAxisColumnPx
            visible: height > 0
            z: 1
        }
        ChartPaneItem {
            id: flowFooterPane
            objectName: "flowFooterPane"
            mappingProvider: unifiedGridRenderer
            settingsModel: unifiedGridRenderer.layers.paneModel
            symbol: root.liveTicks ? "" : root.symbol
            kind: ChartPaneItem.Footer
            y: paneLayout.footerTop
            width: chartArea.width
            height: paneLayout.footerHeight
            visible: height > 0
            z: 1
        }
        component Tools: PaneActions {
            objectName: pane.objectName + "Actions"
            stack: paneLayout
            focusTarget: root
            plotWidth: unifiedGridRenderer.width
        }
        Tools { id: flowTools; pane: flowFooterPane; title: "Flow footer" }
        Tools { id: volumeTools; pane: volumePane; title: "Volume" }
        Tools { id: cvdTools; pane: cvdPane; title: "CVD" }
        Tools { id: rsiTools; pane: rsiPane; title: "RSI 14" }
        ChartToolTip {
            objectName: "paneActionToolTip"
            parent: root
            pointerItem: volumeLegend.tip || volumeTools.tip || cvdTools.tip || rsiTools.tip || flowTools.tip
            visible: pointerItem !== null
            text: pointerItem ? pointerItem.help : ""
        }
        // One row in the existing layout gap and one in the lower pane's padding.
        // These paint through the value axis without changing the drag targets.
        component PaneRule: Rectangle {
            required property Item pane
            y: pane.y - 1
            width: parent.width
            height: 2
            visible: pane.visible
            color: "#647180"
            z: 2
        }
        PaneRule { objectName: "volumeDivider"; pane: volumePane }
        PaneRule { objectName: "flowFooterDivider"; pane: flowFooterPane }
        PaneRule { objectName: "cvdDivider"; pane: cvdPane }
        PaneRule { objectName: "rsiDivider"; pane: rsiPane }
        PaneRule {
            objectName: "paneTimeDivider"
            pane: timeAxisChrome
            y: pane.y
            visible: flowFooterPane.visible || volumePane.visible || cvdPane.visible || rsiPane.visible
        }
        component PaneDivider: MouseArea {
            required property rect handle
            y: handle.y
            width: handle.width
            height: handle.height
            visible: width > 0 && height > 0
            z: 3
            cursorShape: Qt.SizeVerCursor
            acceptedButtons: Qt.LeftButton
            preventStealing: true
            function chartY(mouse) { return mapToItem(chartArea, mouse.x, mouse.y).y }
            onPressed: mouse => { mouse.accepted = paneLayout.beginResize(chartY(mouse), Window.window) }
            onPositionChanged: mouse => { if (pressed) paneLayout.resizeTo(chartY(mouse)) }
            onReleased: mouse => paneLayout.endResize(chartY(mouse))
            onCanceled: paneLayout.cancelResize()
        }
        PaneDivider {
            objectName: "volumeResizeHandle"
            handle: paneLayout.volumeHandle
        }
        PaneDivider {
            objectName: "cvdResizeHandle"
            handle: paneLayout.cvdHandle
        }
        PaneDivider {
            objectName: "rsiResizeHandle"
            handle: paneLayout.rsiHandle
        }
        // Indicator surfaces share the chart's time pan/zoom and fit commands.
        Repeater {
            model: [cvdPane, rsiPane, flowFooterPane, volumePane]
            Item {
                required property var modelData
                x: modelData.x
                y: modelData.y
                width: modelData.width
                height: modelData.height
                visible: modelData.visible
                z: 2
                MouseArea {
                    anchors.fill: parent
                    acceptedButtons: Qt.RightButton
                    enabled: modelData.settingsModel !== null
                    onClicked: mouse => paneLayout.openMenu(modelData, mapToGlobal(mouse.x, mouse.y), false)
                }
                MouseArea {
                    id: paneMouse
                    readonly property bool overTitle: modelData === cvdPane && containsMouse && !pressed
                                                      && mouseX < 150 && mouseY < 22
                    onOverTitleChanged: chartArea.cvdTitlePointer = overTitle ? paneMouse : null
                    anchors.fill: parent
                    acceptedButtons: Qt.LeftButton
                    preventStealing: true
                    // One time cursor for the whole chart: the renderer ignores it when the crosshair is off.
                    hoverEnabled: true
                    cursorShape: root.headerModel && root.headerModel.crosshair ? Qt.CrossCursor : Qt.ArrowCursor
                    onEntered: modelData.hoverAt(mouseX, mouseY)
                    onExited: modelData.hoverEnd()
                    onPressed: function(mouse) {
                        // As on the price plot, a press takes the keyboard back from an axis or a button.
                        if (!root.plotFocused) root.forceActiveFocus(Qt.MouseFocusReason)
                        unifiedGridRenderer.view.beginPanAt(mouse.x, 0)
                    }
                    onPositionChanged: function(mouse) {
                        modelData.hoverAt(mouse.x, mouse.y)
                        if (pressed) unifiedGridRenderer.view.updatePanAt(mouse.x, 0)
                    }
                    onReleased: unifiedGridRenderer.view.endPanAt()
                    onCanceled: unifiedGridRenderer.view.endPanAt()
                    onDoubleClicked: {
                        unifiedGridRenderer.view.endPanAt()
                        unifiedGridRenderer.view.fitPriceToData()
                    }
                }
                PinchHandler {
                    target: null
                    onScaleChanged: function(delta) {
                        if (active) unifiedGridRenderer.view.zoomTimePinch(delta, centroid.position.x)
                    }
                    onActiveChanged: if (!active) unifiedGridRenderer.view.endPinchGesture()
                }
                WheelHandler {
                    acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
                    target: null
                    onWheel: function(event) {
                        unifiedGridRenderer.view.zoomTimeWheel(event.angleDelta.y, event.pixelDelta.y,
                                                               event.phase, event.x)
                        event.accepted = true
                    }
                }
            }
        }
        // A pane's own value axis: the drag scales that pane only. Wheel and pinch fall through to time.
        component PaneValueGutter: MouseArea {
            id: valueGutter
            required property var pane
            x: unifiedGridRenderer.width
            y: pane.y
            width: root.priceAxisColumnPx
            height: pane.height
            visible: pane.visible
            z: 3
            acceptedButtons: Qt.LeftButton
            hoverEnabled: true
            preventStealing: true
            cursorShape: Qt.SizeVerCursor
            onPressed: mouse => pane.beginValueScale(mouse.y)
            onPositionChanged: mouse => { if (pressed) pane.scaleValueTo(mouse.y) }
            onReleased: pane.endValueScale()
            onCanceled: pane.endValueScale()
            onDoubleClicked: pane.resetValueScale()
            ChartToolTip {
                parent: root
                pointerItem: valueGutter
                visible: valueGutter.containsMouse && !valueGutter.pressed
                text: (valueGutter.pane === volumePane ? "Volume" + (volumePane.volumeUnit ? " · " + volumePane.volumeUnit : "")
                         : valueGutter.pane === cvdPane ? "Cumulative volume delta" : "RSI 14")
                    + (valueGutter.pane.valueAutomatic ? " · Auto · Drag to scale this pane"
                                                       : " · Held · Double-click for automatic scale")
            }
        }
        PaneValueGutter {
            objectName: "volumeValueGutter"
            pane: volumePane
        }
        PaneValueGutter {
            objectName: "cvdValueGutter"
            pane: cvdPane
        }
        PaneValueGutter {
            objectName: "rsiValueGutter"
            pane: rsiPane
        }
        Rectangle {
            objectName: "indicatorAxisChrome"
            anchors.right: parent.right
            y: paneLayout.priceHeight
            width: root.priceAxisColumnPx
            height: Math.max(0, timeAxisChrome.y - y)
            color: priceAxisChrome.color
        }
        ChartPaneItem {
            objectName: "timeAxisText"
            visible: root.priced
            mappingProvider: unifiedGridRenderer
            kind: ChartPaneItem.TimeAxis
            x: unifiedGridRenderer.x
            y: timeAxisChrome.y
            width: unifiedGridRenderer.width
            gutterWidth: root.cornerOverlapPx
            height: timeAxisChrome.height
            z: 1
        }

        Connections {
            target: unifiedGridRenderer.view
            function onViewportChanged() {}
            function onTimeframeChanged() {}
            function onPanVisualOffsetChanged() {}
        }

        Rectangle {
            id: heatmapBackground
            anchors.fill: parent
            anchors.rightMargin: root.priceAxisColumnPx
            anchors.bottomMargin: unifiedGridRenderer.timeAxisHeightPx
            color: root.color
            visible: true
            z: 0
        }

        // Keep the chart canvas visible for input even when heatmap is not primary.
        // Heatmap and footprint are layers; every frame still needs the shared mapping.
        UnifiedGridRenderer {
            id: unifiedGridRenderer
            objectName: "unifiedGridRenderer"
            readonly property bool drawingDraftActive: view.drawings.draftActive
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.top: parent.top
            anchors.rightMargin: priceAxisChrome.width
            height: paneLayout.priceHeight
            // The chart reaches the price axis; the book ladder draws over its right edge.
            visible: true
            opacity: root.priced ? 1 : 0
            priceAxisSource: root.priced ? priceAxisModel : null
            timeAxisSource: timeAxisModel
            candleBuffer: dataSource ? dataSource.candleBuffer : null
            z: 1

            view.onTimeframeChanged: {
                root.currentActiveTimeframe = unifiedGridRenderer.view.timeframeMs
                if (!root.liveTicks) console.log(" Timeframe changed to:", root.currentActiveTimeframe, "ms")
            }

            Component.onCompleted: {
                root.currentActiveTimeframe = unifiedGridRenderer.view.timeframeMs
            }

            onCandleBufferChanged: view.refreshHover()
            // Sees the pointer in either mode, also when the crosshair accepts the move.
            HoverHandler {
                id: plotHover
                enabled: feedMarks.marked
            }
            // The crosshair feeds the readout itself. In the arrow mode the item takes no hover.
            HoverHandler {
                enabled: root.headerModel !== null && !root.headerModel.crosshair
                onPointChanged: if (hovered) unifiedGridRenderer.view.arrowCursor(point.position.x, point.position.y, true)
                onHoveredChanged: unifiedGridRenderer.view.arrowCursor(point.position.x, point.position.y, hovered)
            }
        }

        Binding {
            target: unifiedGridRenderer.layers
            property: "candlesVisible"
            value: root.showCandles
        }

        Binding {
            target: unifiedGridRenderer.view.drawings
            property: "candleSymbol"
            value: !root.liveTicks && candleOverlay.visible && candleOverlay.candleStyle !== 2
                   && candleOverlay.candleBuffer && candleOverlay.candleBuffer === unifiedGridRenderer.candleBuffer
                   && candleOverlay.timeframeMs === unifiedGridRenderer.view.timeframeMs ? candleOverlay.symbol : ""
        }

        DrawingPicker {
            controller: unifiedGridRenderer.view.drawings
            z: 20
        }

        CandlestickOverlayItem {
            id: candleOverlay
            parent: unifiedGridRenderer
            anchors.fill: unifiedGridRenderer
            clip: true
            visible: root.showCandles
            mappingProvider: unifiedGridRenderer
            candleBuffer: dataSource ? dataSource.candleBuffer : null
            symbol: root.symbol
            timeframeMs: unifiedGridRenderer.view.timeframeMs
            candleStyle: root.liveTicks ? 0 : unifiedGridRenderer.candles.candleStyle
            upColor: unifiedGridRenderer.candles.candleUpColor
            downColor: unifiedGridRenderer.candles.candleDownColor
            wickColor: unifiedGridRenderer.candles.candleWickColor
            bodyOpacity: unifiedGridRenderer.candles.candleBodyOpacity
            wickWidth: unifiedGridRenderer.candles.candleWickWidth
            bodyFraction: unifiedGridRenderer.candles.candleBodyFraction
            maxBodyPx: unifiedGridRenderer.candles.candleMaxBodyPx
        }

        VolumeBarOverlayItem {
            objectName: "volumeBarOverlay"
            parent: unifiedGridRenderer
            anchors.fill: unifiedGridRenderer
            clip: true
            visible: !root.executionAxis && unifiedGridRenderer.candles.showVolumeBars && unifiedGridRenderer.candles.volumePlacement === "overlay"
            paneActive: unifiedGridRenderer.candles.volumePlacement === "pane" && volumePane.visible
            mappingProvider: unifiedGridRenderer
            candleBuffer: dataSource ? dataSource.candleBuffer : null
            symbol: root.symbol
            timeframeMs: unifiedGridRenderer.view.timeframeMs
            upColor: unifiedGridRenderer.candles.volumeUpColor
            downColor: unifiedGridRenderer.candles.volumeDownColor
            bodyFraction: unifiedGridRenderer.candles.volumeBodyFraction
            maxBodyPx: unifiedGridRenderer.candles.volumeMaxBodyPx
            volumeBandPercent: unifiedGridRenderer.candles.volumeBandPercent
            volumeOpacity: unifiedGridRenderer.candles.volumeOpacity
            volumeConnected: unifiedGridRenderer.candles.volumeConnected
        }

        TradeBubbleOverlayItem {
            objectName: "tradeBubbleOverlay"
            visible: !root.candlesOnly
            parent: unifiedGridRenderer
            anchors.fill: unifiedGridRenderer
            renderer: unifiedGridRenderer
            tradesAboveCandles: unifiedGridRenderer.candles.tradesAboveCandles
        }

        AlgoOverlayRenderer {
            id: algoOverlayRenderer
            objectName: "algoOverlayRenderer"
            visible: !root.candlesOnly
            symbol: root.liveTicks ? "" : root.symbol
            anchors.fill: unifiedGridRenderer
            clip: true
            mappingProvider: unifiedGridRenderer
            enabled: true
            z: 3
        }

        PaperTradeOverlayModel {
            id: paperTradeOverlayModel
            objectName: "paperTradeOverlayModel"
            symbol: root.liveTicks ? "" : root.symbol
            mappingProvider: unifiedGridRenderer
        }

        PaperTradeOverlayRenderer {
            id: paperTradeOverlayRenderer
            objectName: "paperTradeOverlayRenderer"
            visible: !root.candlesOnly
            anchors.fill: unifiedGridRenderer
            clip: true
            mappingProvider: unifiedGridRenderer
            overlayModel: paperTradeOverlayModel
            paperPositionStyle: unifiedGridRenderer.candles.paperPositionStyle
            enabled: true
            z: 4
        }

        Item {
            id: paperTradeOverlayLayer
            visible: !root.liveTicks
            anchors.fill: unifiedGridRenderer
            clip: true
            z: 5

            function formatQty(value) {
                return Number(value).toFixed(4)
            }

            function formatTagQty(value) {
                const numeric = Number(value)
                const fixed = Math.abs(numeric) >= 1e21
                              ? numeric.toLocaleString(Qt.locale("C"), 'f', 0).replace(/,/g, "")
                              : numeric.toFixed(12)
                return fixed.replace(/(\.\d*?)0+$/, "$1").replace(/\.$/, "")
            }

            function formatPrice(value) {
                // A scaled unit (PEPE x1M) shows 5.04 for 0.00000504, named by the axis tag.
                const factor = priceAxisModel.unitFactor
                if (factor > 1)
                    return (Number(value) * factor).toFixed(2) + " " + priceAxisModel.unitLabel.split(" ").pop()
                return "$" + Number(value).toFixed(2)
            }

            function formatPnl(value) {
                const numeric = Number(value)
                return (numeric >= 0 ? "+" : "") + "$" + numeric.toFixed(2)
            }

            function formatTagPnl(value) {
                const numeric = Number(value)
                return (numeric < 0 ? "-$" : "+$") + Math.abs(numeric).toFixed(2)
            }

            function formatPct(value) {
                const numeric = Number(value)
                return (numeric >= 0 ? "+" : "") + numeric.toFixed(2) + "%"
            }

            function percentBetween(entryPrice, targetPrice, isLong) {
                const entry = Number(entryPrice)
                const target = Number(targetPrice)
                if (entry <= 0 || target <= 0)
                    return 0
                const raw = ((target - entry) / entry) * 100.0
                return isLong ? raw : -raw
            }

            function priceToChartY(price) {
                const _mappingRevision = paperTradeOverlayRenderer.mappingRevision
                return paperTradeOverlayRenderer.screenYForPrice(Number(price))
            }

            Repeater {
                model: paperTradeOverlayModel.openOrders
                delegate: Item {
                    anchors.fill: parent
                    property real lineY: paperTradeOverlayLayer.priceToChartY(modelData.price)
                    visible: lineY >= 0 && lineY <= parent.height
                    onLineYChanged: paperTradeOverlayModel.logOrderOverlaySample(modelData.orderId, lineY, "line_y_changed")

                    Rectangle {
                        id: orderPill
                        x: Math.max(8, parent.width - width - 18)
                        y: Math.max(6, Math.min(parent.height - height - 6, lineY - height * 0.5))
                        radius: 4
                        color: "#0d1422"
                        border.width: 1
                        border.color: modelData.side === "BUY" ? "#4f8cff" : "#f59b5a"
                        height: 22
                        width: orderRow.implicitWidth + 16

                        Row {
                            id: orderRow
                            anchors.centerIn: parent
                            spacing: 6

                            Text {
                                text: modelData.side === "BUY" ? "Buy" : "Sell"
                                color: modelData.side === "BUY" ? "#8fb3ff" : "#ffc187"
                                font.pixelSize: 11
                                font.family: "Roboto Mono"
                            }
                            Text {
                                text: Number(modelData.qty).toFixed(4)
                                color: "#d9e2ff"
                                font.pixelSize: 11
                                font.family: "Roboto Mono"
                            }
                            Text {
                                text: "Limit"
                                color: "#97a7d8"
                                font.pixelSize: 11
                                font.family: "Roboto Mono"
                            }
                        }
                    }
                }
            }

            Repeater {
                model: Object.keys(paperTradeOverlayModel.activePosition).length ? 1 : 0
                delegate: Item {
                    id: positionOverlayItem
                    objectName: "positionOverlayItem"
                    anchors.fill: parent
                    readonly property var pos: paperTradeOverlayModel.activePosition
                    property real lineY: paperTradeOverlayLayer.priceToChartY(pos.entryPrice)
                    property real markY: paperTradeOverlayLayer.priceToChartY(pos.markPrice)
                    property bool isLong: pos.side === "LONG"
                    property color lineColor: isLong ? "#4f8cff" : "#f26d6d"
                    property color pnlColor: Number(pos.totalPnl) >= 0 ? "#5be39b" : "#ff8c82"
                    property bool compactTag: paperTradeOverlayRenderer.paperPositionStyle === "tag"
                    property real topY: Math.max(0, Math.min(lineY, markY))
                    property real bottomY: Math.min(parent.height, Math.max(lineY, markY))
                    property real bandHeight: Math.max(1, bottomY - topY)
                    property bool riskDragging: false
                    visible: riskDragging || (lineY >= 0 && lineY <= parent.height) || (markY >= 0 && markY <= parent.height)
                    onLineYChanged: paperTradeOverlayModel.logPositionOverlaySample(lineY, markY, "entry_line_y_changed")
                    onMarkYChanged: paperTradeOverlayModel.logPositionOverlaySample(lineY, markY, "mark_line_y_changed")

                    function dragPrice(mouseArea, mouseX, mouseY) {
                        const y = root.chartYFromItem(mouseArea, mouseX, mouseY)
                        paperTradeOverlayModel.updateRiskDrag(y)
                    }

                    function riskY(price) {
                        return paperTradeOverlayLayer.priceToChartY(price)
                    }

                    readonly property bool riskShowConfirm: paperTradeOverlayModel.riskConfirmVisible

                    Rectangle {
                        id: positionPill
                        objectName: "positionPill"
                        visible: !compactTag || (lineY >= 0 && lineY <= parent.height)
                        x: Math.max(8, parent.width - width - (compactTag ? 8 : 18))
                        y: Math.max(6, Math.min(parent.height - height - 6, lineY - height * 0.5))
                        radius: 4
                        color: "#101724"
                        border.width: 1
                        border.color: lineColor
                        height: 24
                        width: positionRow.implicitWidth + 18

                        Row {
                            id: positionRow
                            anchors.centerIn: parent
                            spacing: 8

                            Text {
                                objectName: "positionSideText"
                                text: compactTag
                                      ? (isLong ? "LONG " : "SHORT ") + paperTradeOverlayLayer.formatTagQty(pos.absQty)
                                      : (isLong ? "Long " : "Short ") + paperTradeOverlayLayer.formatQty(pos.absQty)
                                color: "#d9e2ff"
                                font.pixelSize: 11
                                font.family: "Roboto Mono"
                            }
                            Text {
                                text: compactTag
                                      ? "· " + paperTradeOverlayLayer.formatTagPnl(pos.openPnl)
                                      : paperTradeOverlayLayer.formatPnl(pos.openPnl) + " / " + paperTradeOverlayLayer.formatPct(pos.openPnlPct)
                                color: compactTag ? (Number(pos.openPnl) >= 0 ? "#5be39b" : "#ff8c82") : pnlColor
                                font.pixelSize: 11
                                font.family: "Roboto Mono"
                            }
                            Text {
                                visible: !compactTag
                                text: "@ " + paperTradeOverlayLayer.formatPrice(pos.entryPrice)
                                color: "#98a9db"
                                font.pixelSize: 11
                                font.family: "Roboto Mono"
                            }
                        }
                    }

                    Item {
                        id: positionActionRow
                        objectName: "positionActionRow"
                        visible: paperTradeOverlayModel.canShowRiskControls() && (!compactTag || positionPill.visible)
                        x: Math.max(8, positionPill.x - width - 10)
                        y: Math.max(6, Math.min(parent.height - height - 6, lineY - height * 0.5))

                        readonly property real _spacing: 6
                        width: positionOverlayItem.riskShowConfirm
                               ? (discardRect.width + _spacing + confirmRect.width)
                               : (tpLauncherRect.width + _spacing + slLauncherRect.width)
                        height: positionOverlayItem.riskShowConfirm ? 24 : 22

                        Rectangle {
                            id: discardRect
                            visible: positionOverlayItem.riskShowConfirm
                            x: 0
                            height: 24
                            width: discardText.implicitWidth + 16
                            radius: 4
                            color: "#1d2230"
                            border.width: 1
                            border.color: "#5a647c"

                            Text {
                                id: discardText
                                anchors.centerIn: parent
                                text: "Discard"
                                color: "#d7dff7"
                                font.pixelSize: 11
                                font.family: "Roboto Mono"
                            }

                            MouseArea {
                                anchors.fill: parent
                                onClicked: paperTradeOverlayModel.discardStagedRisk()
                            }
                        }

                        Rectangle {
                            id: confirmRect
                            visible: positionOverlayItem.riskShowConfirm
                            x: discardRect.width + positionActionRow._spacing
                            height: 24
                            width: confirmText.implicitWidth + 16
                            radius: 4
                            color: "#3b6cff"
                            border.width: 1
                            border.color: "#7da2ff"

                            Text {
                                id: confirmText
                                anchors.centerIn: parent
                                text: "Confirm"
                                color: "#ffffff"
                                font.pixelSize: 11
                                font.family: "Roboto Mono"
                            }

                            MouseArea {
                                anchors.fill: parent
                                onClicked: paperTradeOverlayModel.confirmStagedRisk()
                            }
                        }

                        Rectangle {
                            id: tpLauncherRect
                            visible: !positionOverlayItem.riskShowConfirm
                            x: 0
                            height: 22
                            width: tpLauncherText.implicitWidth + 14
                            radius: 4
                            color: "#0d1422"
                            border.width: 1
                            border.color: "#13c9a7"

                            Text {
                                id: tpLauncherText
                                anchors.centerIn: parent
                                text: "TP"
                                color: "#13c9a7"
                                font.pixelSize: 11
                                font.family: "Roboto Mono"
                            }
                        }

                        Rectangle {
                            id: slLauncherRect
                            visible: !positionOverlayItem.riskShowConfirm
                            x: tpLauncherRect.width + positionActionRow._spacing
                            height: 22
                            width: slLauncherText.implicitWidth + 14
                            radius: 4
                            color: "#0d1422"
                            border.width: 1
                            border.color: "#f0ab28"

                            Text {
                                id: slLauncherText
                                anchors.centerIn: parent
                                text: "SL"
                                color: "#f0ab28"
                                font.pixelSize: 11
                                font.family: "Roboto Mono"
                            }
                        }
                    }

                    Rectangle {
                        id: tpPillRect
                        visible: paperTradeOverlayModel.riskState.hasTakeProfit
                        x: Math.max(8, parent.width - width - 18)
                        y: Math.max(6, Math.min(parent.height - height - 6, riskY(paperTradeOverlayModel.riskState.takeProfitPrice) - height * 0.5))
                        height: 22
                        width: tpRow.implicitWidth + 16
                        radius: 4
                        color: "#0d1422"
                        border.width: 1
                        border.color: "#13c9a7"

                        Row {
                            id: tpRow
                            anchors.centerIn: parent
                            spacing: 8

                            Text {
                                text: "TP"
                                color: "#13c9a7"
                                font.pixelSize: 11
                                font.family: "Roboto Mono"
                            }
                            Text {
                                text: paperTradeOverlayLayer.formatPct(paperTradeOverlayLayer.percentBetween(pos.entryPrice, paperTradeOverlayModel.riskState.takeProfitPrice, isLong))
                                color: "#9df0dc"
                                font.pixelSize: 11
                                font.family: "Roboto Mono"
                            }
                        }
                    }

                    Rectangle {
                        id: slPillRect
                        visible: paperTradeOverlayModel.riskState.hasStopLoss
                        x: Math.max(8, parent.width - width - 18)
                        y: Math.max(6, Math.min(parent.height - height - 6, riskY(paperTradeOverlayModel.riskState.stopLossPrice) - height * 0.5))
                        height: 22
                        width: slRow.implicitWidth + 16
                        radius: 4
                        color: "#0d1422"
                        border.width: 1
                        border.color: "#f0ab28"

                        Row {
                            id: slRow
                            anchors.centerIn: parent
                            spacing: 8

                            Text {
                                text: "SL"
                                color: "#f0ab28"
                                font.pixelSize: 11
                                font.family: "Roboto Mono"
                            }
                            Text {
                                text: paperTradeOverlayLayer.formatPct(paperTradeOverlayLayer.percentBetween(pos.entryPrice, paperTradeOverlayModel.riskState.stopLossPrice, isLong))
                                color: "#ffd480"
                                font.pixelSize: 11
                                font.family: "Roboto Mono"
                            }
                        }
                    }

                    MouseArea {
                        id: riskDragCapture
                        anchors.fill: parent
                        z: 100
                        preventStealing: true

                        function hitTarget(mx, my) {
                            var targets = [
                                { item: tpLauncherRect, leg: "tp" },
                                { item: slLauncherRect, leg: "sl" },
                                { item: tpPillRect,     leg: "tp" },
                                { item: slPillRect,     leg: "sl" }
                            ]
                            for (var i = 0; i < targets.length; ++i) {
                                var t = targets[i]
                                if (!t.item.visible) continue
                                var p = t.item.mapToItem(positionOverlayItem, 0, 0)
                                if (mx >= p.x && mx <= p.x + t.item.width &&
                                    my >= p.y && my <= p.y + t.item.height)
                                    return t.leg
                            }
                            return ""
                        }

                        onPressed: function(mouse) {
                            var leg = hitTarget(mouse.x, mouse.y)
                            if (leg !== "" && paperTradeOverlayModel.beginRiskDrag(leg)) {
                                positionOverlayItem.riskDragging = true
                                positionOverlayItem.dragPrice(riskDragCapture, mouse.x, mouse.y)
                            } else {
                                mouse.accepted = false
                            }
                        }
                        onPositionChanged: function(mouse) {
                            if (pressed)
                                positionOverlayItem.dragPrice(riskDragCapture, mouse.x, mouse.y)
                        }
                        onReleased: function() {
                            positionOverlayItem.riskDragging = false
                            paperTradeOverlayModel.endRiskDrag()
                        }
                        onCanceled: function() {
                            positionOverlayItem.riskDragging = false
                            paperTradeOverlayModel.endRiskDrag()
                        }
                    }
                }
            }
        }

        Item {
            id: gridLines
            anchors.fill: unifiedGridRenderer
            clip: true
            visible: root.showTimeGrid
            z: 3
            enabled: false

            Repeater {
                id: gridRepeater
                model: root.showTimeGrid ? timeAxisModel : null

                Rectangle {
                    width: 1
                    height: parent.height
                    color: model.isMajorTick ? "#F0F0F0" : "#DCDCDC"
                    visible: root.showTimeGrid

                    // The time axis model maps through the raster camera (drag included).
                    x: model.position
                }
            }
        }

        Rectangle {
            id: priceAxisChrome
            objectName: "priceAxisChrome"
            anchors.right: parent.right
            anchors.top: parent.top
            height: paneLayout.priceHeight
            width: root.priceAxisColumnPx
            color: Qt.rgba(0.05, 0.05, 0.1, 0.85)
            Rectangle {
                objectName: "priceAxisDivider"
                anchors.left: parent.left
                anchors.top: parent.top
                anchors.bottom: parent.bottom
                width: 1
                color: "#2B3138"
            }
            clip: true
            z: 0
        }

        Item {
            id: priceAxis
            objectName: "priceAxisControl"
            anchors.fill: priceAxisChrome
            enabled: root.priced
            clip: true
            z: 5
            activeFocusOnTab: true
            Accessible.role: Accessible.Pane
            Accessible.name: "Price axis"
            Accessible.description: "Drag or scroll to zoom price. Up/Down zoom. Home fits visible prices. Right-click or Shift+F10 for price labels."
            function openMenu(x, y) {
                unifiedGridRenderer.layers.openPriceAxisMenu(mapToGlobal(x, y))
            }
            TapHandler {
                acceptedButtons: Qt.RightButton
                onTapped: point => priceAxis.openMenu(point.position.x, point.position.y)
            }
            // With price focus, handle Shift+F10 before the chart-wide QShortcut.
            Keys.onShortcutOverride: function(event) {
                if (event.key === Qt.Key_F10 && event.modifiers === Qt.ShiftModifier)
                    event.accepted = true
            }
            Keys.onPressed: function(event) {
                if (event.key === Qt.Key_Menu || (event.key === Qt.Key_F10 && (event.modifiers & Qt.ShiftModifier))) {
                    openMenu(width / 2, height / 2)
                    event.accepted = true
                } else if (event.key === Qt.Key_Up || event.key === Qt.Key_Down) {
                    unifiedGridRenderer.view.zoomPriceClicks(event.key === Qt.Key_Up ? 1 : -1,
                                                        unifiedGridRenderer.height / 2)
                    event.accepted = true
                } else if (event.key === Qt.Key_Home) {
                    unifiedGridRenderer.view.fitPriceToData()
                    event.accepted = true
                }
            }
            Rectangle {
                anchors.fill: parent
                color: "transparent"
                border.color: uiTheme ? uiTheme.accent : "#72b7e8"
                visible: priceAxis.activeFocus
            }

            PriceAxisModel {
                id: priceAxisModel
                target: unifiedGridRenderer
                // Only for what is shown: the unit tag, and the values of a Volume, CVD ("-81.7k") or RSI pane.
                minimumColumnWidth: Math.max(unitLabel !== "" ? Math.ceil(priceUnitTag.width) + 2 : 0,
                                             paneLayout.actualVolumeHeight > 0 || paneLayout.actualCvdHeight > 0
                                             || paneLayout.actualRsiHeight > 0 ? 56 : 0)
                tickSize: unifiedGridRenderer.view.heatmapTickSize
                symbol: root.symbol
            }

            // The scaled display unit of a tiny-priced symbol: "PEPE x1M" (5.04 = 0.00000504).
            Rectangle {
                id: priceUnitTag
                objectName: "priceUnitTag"
                visible: priceAxisModel.unitLabel !== ""
                anchors.bottom: parent.bottom
                anchors.horizontalCenter: parent.horizontalCenter
                anchors.bottomMargin: 4
                width: unitTagText.implicitWidth + 10
                height: unitTagText.implicitHeight + 4
                radius: 3
                color: Qt.rgba(0.95, 0.75, 0.2, 0.92)
                z: 2
                Text {
                    id: unitTagText
                    anchors.centerIn: parent
                    text: priceAxisModel.unitLabel
                    color: "#141414"
                    font.family: "Roboto Mono"
                    font.pixelSize: 12
                    font.bold: true
                }
            }

            MouseArea {
                id: priceAxisMouse
                anchors.fill: parent
                acceptedButtons: Qt.LeftButton
                hoverEnabled: true
                preventStealing: true
                cursorShape: Qt.SizeVerCursor

                property real lastY: 0

                onPressed: function(mouse) {
                    priceAxis.forceActiveFocus()
                    lastY = mouse.y
                }
                onPositionChanged: function(mouse) {
                    if (!pressed)
                        return
                    const p = root.mapPriceAxisPoint(priceAxis, mouse.x, mouse.y)
                    const deltaY = mouse.y - lastY
                    lastY = mouse.y
                    // Continuous while dragging; the release settles on a zoom rung.
                    unifiedGridRenderer.view.zoomPriceDrag(-deltaY * 24.0, p.y)
                }
                // Auto price scale on: fit the visible candles (live price when none).
                onDoubleClicked: unifiedGridRenderer.view.fitPriceToData()
                onReleased: unifiedGridRenderer.view.endZoomGesture()
                onCanceled: unifiedGridRenderer.view.endZoomGesture()
            }
            ChartToolTip {
                parent: root
                objectName: "priceAxisToolTip"
                pointerItem: priceAxisMouse
                // Leave the whole price column clear even when the pointer rests on it.
                width: Math.max(0, Math.min(360, priceAxis.x - 8))
                x: Math.max(0, priceAxis.x - width - 8)
                visible: priceAxisMouse.containsMouse && !priceAxisMouse.pressed && width >= 120
                text: "Price axis · drag/scroll to zoom · double-click or Home to fit · right-click for labels"
            }

            WheelHandler {
                acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
                target: null

                onWheel: function(event) {
                    const p = root.mapPriceAxisPoint(priceAxis, event.x, event.y)
                    unifiedGridRenderer.view.zoomPriceWheel(event.angleDelta.y, event.pixelDelta.y,
                                                       event.phase, p.y)
                    event.accepted = true
                }
            }
        }

        Rectangle {
            id: timeAxisChrome
            objectName: "timeAxisChrome"
            anchors.left: parent.left
            anchors.right: axisCorner.left
            anchors.bottom: parent.bottom  
            height: unifiedGridRenderer.timeAxisHeightPx
            color: Qt.rgba(0.05, 0.05, 0.1, 0.85)
            Rectangle {
                objectName: "timeAxisDivider"
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.top: parent.top
                height: 1
                color: "#2B3138"
            }
            clip: true
            z: 0
        }

        Item {
            id: timeAxis
            objectName: "timeAxisControl"
            anchors.fill: timeAxisChrome
            enabled: true
            clip: true
            z: 5
            activeFocusOnTab: true
            Accessible.role: Accessible.Pane
            Accessible.name: "Time axis"
            Accessible.description: "Drag or scroll to zoom time. Left/Right zoom; Home resets the live view."
            Keys.onPressed: function(event) {
                if (event.key === Qt.Key_Right || event.key === Qt.Key_Left) {
                    unifiedGridRenderer.view.zoomTimeClicks(event.key === Qt.Key_Right ? 1 : -1,
                                                       unifiedGridRenderer.width / 2)
                    event.accepted = true
                } else if (event.key === Qt.Key_Home) {
                    unifiedGridRenderer.view.resetView()
                    event.accepted = true
                }
            }
            Rectangle {
                anchors.fill: parent
                color: "transparent"
                border.color: uiTheme ? uiTheme.accent : "#72b7e8"
                visible: timeAxis.activeFocus
            }

            TimeAxisModel {
                id: timeAxisModel
                target: unifiedGridRenderer
                coveredRightPx: root.cornerOverlapPx
            }

            MouseArea {
                id: timeAxisMouse
                anchors.fill: parent
                acceptedButtons: Qt.LeftButton
                hoverEnabled: true
                preventStealing: true
                cursorShape: Qt.SizeHorCursor

                property real lastX: 0

                onPressed: function(mouse) {
                    timeAxis.forceActiveFocus()
                    lastX = mouse.x
                }
                onPositionChanged: function(mouse) {
                    if (!pressed)
                        return
                    const p = root.mapTimeAxisPoint(timeAxis, mouse.x, mouse.y)
                    const deltaX = mouse.x - lastX
                    lastX = mouse.x
                    // Continuous while dragging; the release settles on a zoom rung.
                    unifiedGridRenderer.view.zoomTimeDrag(deltaX * 24.0, p.x)
                }
                // The default view: initial span at the live edge, follow-live, auto price scale.
                onDoubleClicked: unifiedGridRenderer.view.resetView()
                onReleased: unifiedGridRenderer.view.endZoomGesture()
                onCanceled: unifiedGridRenderer.view.endZoomGesture()
            }
            ChartToolTip {
                parent: root
                pointerItem: timeAxisMouse
                visible: timeAxisMouse.containsMouse
                text: (unifiedGridRenderer.view.skipsWeekends ? "New York dates · weekends skipped" : "Time axis")
                      + " · drag/scroll to zoom; double-click or Home to reset live view"
            }

            WheelHandler {
                acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
                target: null

                onWheel: function(event) {
                    const p = root.mapTimeAxisPoint(timeAxis, event.x, event.y)
                    unifiedGridRenderer.view.zoomTimeWheel(event.angleDelta.y, event.pixelDelta.y,
                                                      event.phase, p.x)
                    event.accepted = true
                }
            }
        }

        Rectangle {
            id: axisCorner
            objectName: "axisCorner"
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            width: root.priceAxisColumnPx + root.cornerOverlapPx
            height: unifiedGridRenderer.timeAxisHeightPx
            color: Qt.rgba(0.05, 0.05, 0.1, 0.85)
            border.color: Qt.rgba(1, 1, 1, 0.3)
            border.width: 1
            z: 0
        }

        // Price scale and live-time follow are independent viewport controls. A
        // price-axis drag turns P off; panning away from the right edge turns L off.
        // Lock to mid (M) replaces P (either turns the other off); a price-axis zoom,
        // a keyboard price pan or a price fit turns it off.
        Row {
            id: axisCornerButtons
            objectName: "axisCornerButtons"
            anchors.centerIn: axisCorner
            spacing: 3
            z: 6

            Rectangle {
                id: autoPriceScaleButton
                objectName: "autoPriceScaleButton"
                width: Math.min(21, axisCorner.height - 6)
                height: width
                radius: 3
                activeFocusOnTab: true
                color: unifiedGridRenderer.view.autoPriceScale ? "#2962ff" : "transparent"
                border.width: 1
                border.color: activeFocus || autoPriceScaleMouse.containsMouse ? "#9cc8ff" : "#5a6370"
                Accessible.role: Accessible.Button
                Accessible.checkable: true
                Accessible.checked: unifiedGridRenderer.view.autoPriceScale
                Accessible.name: "Auto price scale"
                Accessible.description: "Fit price to visible candles. Press P to toggle. Independent of follow live time."
                Accessible.onPressAction: unifiedGridRenderer.view.autoPriceScale = !unifiedGridRenderer.view.autoPriceScale
                Text {
                    anchors.centerIn: parent
                    text: "P"
                    font.pixelSize: 11
                    font.bold: true
                    color: unifiedGridRenderer.view.autoPriceScale ? "#ffffff" : "#9aa4b2"
                }
                MouseArea {
                    id: autoPriceScaleMouse
                    anchors.fill: parent
                    hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    onClicked: {
                        autoPriceScaleButton.forceActiveFocus()
                        unifiedGridRenderer.view.autoPriceScale = !unifiedGridRenderer.view.autoPriceScale
                    }
                }
                ChartToolTip {
                    parent: root
                    pointerItem: autoPriceScaleMouse
                    visible: autoPriceScaleMouse.containsMouse
                    text: "P · Auto price scale: fit visible candles"
                }
                Keys.onPressed: function(event) {
                    if (event.key === Qt.Key_Space || event.key === Qt.Key_Return || event.key === Qt.Key_Enter) {
                        unifiedGridRenderer.view.autoPriceScale = !unifiedGridRenderer.view.autoPriceScale
                        event.accepted = true
                    }
                }
            }
            Rectangle {
                id: followLiveButton
                objectName: "followLiveButton"
                width: Math.min(21, axisCorner.height - 6)
                height: width
                radius: 3
                activeFocusOnTab: true
                color: unifiedGridRenderer.view.autoScrollEnabled ? "#2962ff" : "transparent"
                border.width: 1
                border.color: activeFocus || followLiveMouse.containsMouse ? "#9cc8ff" : "#5a6370"
                Accessible.role: Accessible.Button
                Accessible.checkable: true
                Accessible.checked: unifiedGridRenderer.view.autoScrollEnabled
                Accessible.name: "Follow live time"
                Accessible.description: "Keep the newest time at the right edge. Press " + root.followLiveShortcutLabel + " (or " + root.followLiveAliasLabel + ") to toggle. Independent of auto price scale."
                Accessible.onPressAction: unifiedGridRenderer.view.enableAutoScroll(!unifiedGridRenderer.view.autoScrollEnabled)
                Text {
                    anchors.centerIn: parent
                    text: "L"
                    font.pixelSize: 11
                    font.bold: true
                    color: unifiedGridRenderer.view.autoScrollEnabled ? "#ffffff" : "#9aa4b2"
                }
                MouseArea {
                    id: followLiveMouse
                    anchors.fill: parent
                    hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    onClicked: {
                        followLiveButton.forceActiveFocus()
                        unifiedGridRenderer.view.enableAutoScroll(!unifiedGridRenderer.view.autoScrollEnabled)
                    }
                }
                ChartToolTip {
                    objectName: "followLiveToolTip"
                    parent: root
                    pointerItem: followLiveMouse
                    visible: followLiveMouse.containsMouse
                    text: root.followLiveShortcutLabel + " · Follow live time: keep newest data in view"
                }
                Keys.onPressed: function(event) {
                    if (event.key === Qt.Key_Space || event.key === Qt.Key_Return || event.key === Qt.Key_Enter) {
                        unifiedGridRenderer.view.enableAutoScroll(!unifiedGridRenderer.view.autoScrollEnabled)
                        event.accepted = true
                    }
                }
            }
            Rectangle {
                id: lockToMidButton
                objectName: "lockToMidButton"
                enabled: !root.liveTicks
                opacity: enabled ? 1 : 0.4
                width: Math.min(21, axisCorner.height - 6)
                height: width
                radius: 3
                activeFocusOnTab: true
                color: unifiedGridRenderer.view.lockToMid ? "#2962ff" : "transparent"
                border.width: 1
                border.color: activeFocus || lockToMidMouse.containsMouse ? "#9cc8ff" : "#5a6370"
                Accessible.role: Accessible.Button
                Accessible.checkable: true
                Accessible.checked: unifiedGridRenderer.view.lockToMid
                Accessible.name: "Lock to mid"
                Accessible.description: "Keep the book mid centred. Press M to toggle. Replaces auto price scale; a price-axis zoom turns it off."
                Accessible.onPressAction: if (enabled) unifiedGridRenderer.view.lockToMid = !unifiedGridRenderer.view.lockToMid
                Text {
                    anchors.centerIn: parent
                    text: "M"
                    font.pixelSize: 11
                    font.bold: true
                    color: unifiedGridRenderer.view.lockToMid ? "#ffffff" : "#9aa4b2"
                }
                MouseArea {
                    id: lockToMidMouse
                    anchors.fill: parent
                    hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    onClicked: {
                        lockToMidButton.forceActiveFocus()
                        unifiedGridRenderer.view.lockToMid = !unifiedGridRenderer.view.lockToMid
                    }
                }
                ChartToolTip {
                    parent: root
                    pointerItem: lockToMidMouse
                    visible: lockToMidMouse.containsMouse
                    text: "M · Lock to mid: keep the book mid centred"
                }
                Keys.onPressed: function(event) {
                    if (event.key === Qt.Key_Space || event.key === Qt.Key_Return || event.key === Qt.Key_Enter) {
                        unifiedGridRenderer.view.lockToMid = !unifiedGridRenderer.view.lockToMid
                        event.accepted = true
                    }
                }
            }
        }

        Rectangle {
            id: fpsOverlay
            anchors.left: parent.left
            anchors.top: parent.top
            anchors.leftMargin: 8
            anchors.topMargin: 6
            color: Qt.rgba(0, 0, 0, 0.45)
            radius: 4
            z: 10
            visible: unifiedGridRenderer.debug.showGpuStatsOverlay
            width: Math.max(fpsText.implicitWidth, debugText.implicitWidth) + 12
            height: fpsText.implicitHeight + debugText.implicitHeight + 10

            Text {
                id: fpsText
                anchors.top: parent.top
                anchors.topMargin: 4
                anchors.horizontalCenter: parent.horizontalCenter
                color: "#9ef6ff"
                font.pixelSize: 12
                text: "Frame: -- | idle"
            }

            Text {
                id: debugText
                anchors.top: fpsText.bottom
                anchors.topMargin: 2
                anchors.horizontalCenter: parent.horizontalCenter
                color: "#d5f7ff"
                font.pixelSize: 10
                text: ""
            }

            Timer {
                interval: 250
                repeat: true
                running: fpsOverlay.visible
                onTriggered: {
                    fpsText.text = unifiedGridRenderer.debug.getPerformanceStats();
                    var t0 = unifiedGridRenderer.view.getVisibleTimeStart();
                    var t1 = unifiedGridRenderer.view.getVisibleTimeEnd();
                    var p0 = unifiedGridRenderer.view.getMinPrice();
                    var p1 = unifiedGridRenderer.view.getMaxPrice();
                    var pan = unifiedGridRenderer.view.getPanVisualOffset();
                    debugText.text =
                        "Time: " + t0 + "→" + t1 +
                        "  Price: " + p0.toFixed(2) + "→" + p1.toFixed(2) +
                        "  Pan: (" + pan.x.toFixed(1) + "," + pan.y.toFixed(1) + ")";
                }
            }
        }

        Rectangle {
            id: gpuStatsOverlay
            anchors.left: parent.left
            anchors.top: fpsOverlay.bottom
            anchors.leftMargin: 8
            anchors.topMargin: 4
            color: Qt.rgba(0, 0, 0, 0.45)
            radius: 4
            z: 10
            visible: unifiedGridRenderer.debug.showGpuStatsOverlay
            width: gpuStatsColumn.implicitWidth + 12
            height: gpuStatsColumn.implicitHeight + 10

            Column {
                id: gpuStatsColumn
                anchors.centerIn: parent
                spacing: 2

                Text {
                    color: "#FFD700"
                    font.pixelSize: 11
                    font.bold: true
                    text: "📊 Resource Usage"
                }

                Text {
                    id: msdfAtlasText
                    color: "#9ef6ff"
                    font.pixelSize: 10
                    text: "Glyph atlas: N/A"
                }
            }

            Timer {
                interval: 250
                repeat: true
                running: gpuStatsOverlay.visible
                onTriggered: {
                    msdfAtlasText.text = unifiedGridRenderer.debug.getMsdfAtlasMemory();
                }
            }
        }

        Rectangle {
            id: dataPipelineOverlay
            anchors.left: parent.left
            anchors.top: viewportMathOverlay.visible
                         ? viewportMathOverlay.bottom
                         : (gpuStatsOverlay.visible ? gpuStatsOverlay.bottom : parent.top)
            anchors.leftMargin: 8
            anchors.topMargin: 4
            color: Qt.rgba(0, 0, 0, 0.45)
            radius: 4
            z: 10
            visible: unifiedGridRenderer.debug.showDataPipelineOverlay
            width: dataPipelineText.implicitWidth + 12
            height: dataPipelineText.implicitHeight + 10

            Text {
                id: dataPipelineText
                anchors.centerIn: parent
                color: "#9ef6ff"
                font.pixelSize: 10
                font.family: "monospace"
                text: ""
            }

            Timer {
                interval: 250
                repeat: true
                running: dataPipelineOverlay.visible
                onTriggered: {
                    dataPipelineText.text = unifiedGridRenderer.debug.getDataPipelineDebug();
                }
            }
        }

        Rectangle {
            id: viewportMathOverlay
            anchors.left: parent.left
            anchors.top: gpuStatsOverlay.visible ? gpuStatsOverlay.bottom : parent.top
            anchors.leftMargin: 8
            anchors.topMargin: 4
            color: Qt.rgba(0, 0, 0, 0.45)
            radius: 4
            z: 10
            visible: unifiedGridRenderer.debug.showViewportMathOverlay
            width: viewportMathText.implicitWidth + 12
            height: viewportMathText.implicitHeight + 10

            Text {
                id: viewportMathText
                anchors.centerIn: parent
                color: "#9ef6ff"
                font.pixelSize: 10
                font.family: "monospace"
                text: ""
            }

            Timer {
                interval: 250
                repeat: true
                running: viewportMathOverlay.visible
                onTriggered: {
                    viewportMathText.text = unifiedGridRenderer.debug.getViewportMathDebug();
                }
            }
        }
    }

    // A plot press returns the keyboard from a tabbed control or axis. While
    // editing, a press anywhere below the strip dismisses the entry.
    Item {
        anchors.top: chartArea.top
        width: editing ? chartArea.width : unifiedGridRenderer.width
        height: editing ? chartArea.height : unifiedGridRenderer.height
        z: 100
        readonly property bool editing: chartHeader.intervalOpen || (root.headerModel !== null && root.headerModel.searchOpen)
        enabled: root.headerModel !== null && !root.activeFocus && !unifiedGridRenderer.activeFocus
        PointHandler { onActiveChanged: if (active) root.forceActiveFocus(Qt.MouseFocusReason) }
    }

    ChartToolTip {
        objectName: "headerToolTip"
        parent: root
        pointerItem: chartHeader.tipPointer
        text: chartHeader.tipItem ? chartHeader.tipItem.tip : ""
        visible: chartHeader.tipItem !== null && text.length > 0
    }

    focus: true
    readonly property bool plotFocused: activeFocus || unifiedGridRenderer.activeFocus
    // The release of a held key goes to whatever has the keyboard next.
    onPlotFocusedChanged: if (!plotFocused) unifiedGridRenderer.view.stopKeyboardPan()
    // A take-profit or stop-loss drag reads its price from the plot's scale and leaves focus
    // here, so the view keys must not move the plot under it.
    readonly property bool riskDragActive: paperTradeOverlayModel.riskState.draggingLeg !== ""
    onRiskDragActiveChanged: if (riskDragActive) unifiedGridRenderer.view.stopKeyboardPan()
    Keys.onReleased: event => {
        event.accepted = unifiedGridRenderer.view.releaseViewKey(event.key, event.isAutoRepeat)
    }
    Keys.onPressed: function(event) {
        if (chartHeader.intervalOpen || (headerModel && headerModel.searchOpen)) return

        // Chart commands normally require the plot. Header buttons can also
        // start search or hand focus back after a menu closes.
        // Some layouts produce "/" with Shift+7. Only the translated character
        // counts when available. A shifted question mark is not a search command.
        const plain = !(event.modifiers & ~Qt.KeypadModifier)
        if (plain && event.key === Qt.Key_Escape && !event.isAutoRepeat && chartHeader.strip.buttonHasFocus()
            && headerModel && headerModel.acceptsChartKeys() && !unifiedGridRenderer.view.drawings.ownsInput()) {
            chartHeader.returnFocus()
            event.accepted = true
            return
        }
        if (plain && event.key === Qt.Key_Escape && paneLayout.maximized
            && (root.activeFocus || unifiedGridRenderer.activeFocus) && !unifiedGridRenderer.view.drawings.ownsInput()) {
            paneLayout.restore()
            event.accepted = true
            return
        }
        const slash = !(event.modifiers & ~(Qt.KeypadModifier | Qt.ShiftModifier))
                      && (event.text === "/" || (plain && !event.text && event.key === Qt.Key_Slash))
        const digit = plain && event.key >= Qt.Key_0 && event.key <= Qt.Key_9
        if ((slash || digit || (plain && event.key === Qt.Key_F12)) && !event.isAutoRepeat
            && (root.activeFocus || unifiedGridRenderer.activeFocus || (slash && chartHeader.strip.buttonHasFocus()))
            && headerModel && headerModel.acceptsChartKeys()
            && !unifiedGridRenderer.view.drawings.ownsInput()) {
            if (slash) headerModel.openSearch()
            else if (event.key === Qt.Key_F12) headerModel.showShortcuts()
            else if (headerModel.chartAttached && (!root.executionAxis || root.liveTicks))
                chartHeader.beginInterval(String(event.key - Qt.Key_0))
            else return
            event.accepted = true
            return
        }

        if (!riskDragActive && unifiedGridRenderer.view.pressViewKey(event.key, event.modifiers, event.isAutoRepeat)) {
            event.accepted = true
            return
        }

        switch(event.key) {
            case Qt.Key_R: unifiedGridRenderer.view.resetZoom(); event.accepted = true; break;
            case root.followLiveShortcutKey:
            case root.followLiveAliasKey:
                // Shift+A pans. Releasing Shift first leaves a repeating plain A, which is no new press.
                if (event.key === root.followLiveAliasKey && (event.isAutoRepeat || (event.modifiers & Qt.ShiftModifier))) break;
                unifiedGridRenderer.view.enableAutoScroll(!unifiedGridRenderer.view.autoScrollEnabled); event.accepted = true; break;
            case Qt.Key_P: unifiedGridRenderer.view.autoPriceScale = !unifiedGridRenderer.view.autoPriceScale; event.accepted = true; break;
            case Qt.Key_M: if (!root.liveTicks) unifiedGridRenderer.view.lockToMid = !unifiedGridRenderer.view.lockToMid; event.accepted = true; break;
            case Qt.Key_Plus:
            case Qt.Key_Equal: unifiedGridRenderer.view.zoomIn(); event.accepted = true; break;
            case Qt.Key_Minus:
            case Qt.Key_Underscore: unifiedGridRenderer.view.zoomOut(); event.accepted = true; break;
            // An axis that counts executions keeps its fixed 10% steps.
            case Qt.Key_Left: if (root.executionAxis) { unifiedGridRenderer.view.panLeft(); event.accepted = true; } break;
            case Qt.Key_Right: if (root.executionAxis) { unifiedGridRenderer.view.panRight(); event.accepted = true; } break;
            case Qt.Key_Up: if (root.executionAxis) { unifiedGridRenderer.view.panUp(); event.accepted = true; } break;
            case Qt.Key_Down: if (root.executionAxis) { unifiedGridRenderer.view.panDown(); event.accepted = true; } break;
            case Qt.Key_G: 
                if (event.modifiers & Qt.ControlModifier) {
                    root.showTimeGrid = !root.showTimeGrid;
                    console.log("🔬 Grid lines:", root.showTimeGrid ? "ENABLED" : "DISABLED");
                    event.accepted = true;
                }
                break;
        }
    }
} 
