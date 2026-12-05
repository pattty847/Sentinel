import QtQuick
import ".."

// Offscreen lab: renders header scenes over a real heatmap capture and saves PNGs.
//   QT_QPA_PLATFORM=offscreen HEADER_LAB_BACKDROP=<chart png> HEADER_LAB_OUT=<dir> qml HeaderLab.qml
Item {
    id: lab
    width: 1920; height: 2500
    readonly property string backdrop: "file://" + Qt.application.arguments[Qt.application.arguments.length - 2]
    readonly property string outDir: Qt.application.arguments[Qt.application.arguments.length - 1]
    FontLoader { source: "../../../../../resources/fonts/RobotoMono/RobotoMono-Regular.ttf" }
    FontLoader { source: "../../../../../resources/fonts/RobotoMono/RobotoMono-Medium.ttf" }

    component Scene: Item {
        id: scene
        property alias strip: strip
        property int chartH: 260
        property int cropY: 64          // the capture's own toolbar ends here
        width: 1920; height: strip.height + HeaderTokens.gutter + chartH
        clip: true
        Image { y: strip.height + HeaderTokens.gutter - scene.cropY; source: lab.backdrop; smooth: false }
        Rectangle { width: parent.width; height: strip.height + HeaderTokens.gutter; color: HeaderTokens.bg0 } // strip + gutter, as ChartHeader
        HeaderStrip { id: strip; width: parent.width; venue: "COINBASE"; liqText: "<0.0001 – 9.41 BTC"
                     liqSlotText: "00000000 – 00000000 BTC" } // the slot the app reserves
    }
    readonly property var found: [
        { symbol: "SOL-USD", name: "Solana", venue: "COINBASE" },
        { symbol: "SOL-USDT", name: "Solana / Tether", venue: "COINBASE" },
        { symbol: "SOL-BTC", name: "Solana / Bitcoin", venue: "COINBASE" }]

    Column {
        y: 300   // clear of the offscreen pointer at the origin
        Scene { id: full; chartH: 954 }
        Scene { id: narrow; width: 1146 }
        Scene { id: tight; width: 900; chartH: 120 }
        Scene { id: search; width: 1146; strip.searchOpen: true; strip.searchText: "SOL"; strip.searchResults: lab.found
                strip.labForce: ({ caret: "on" }) }
        Scene { id: tpoScene; width: 1500; chartH: 120; strip.heatmap: false; strip.tpo: true; strip.timeframeMs: 1800000
                strip.timeframes: [60000, 300000, 900000, 1800000, 3600000, 14400000, 86400000] }
        Scene { id: primary; width: 1500; chartH: 120; strip.footprint: true; strip.primaryField: 1 }
        Scene { id: states; width: 1500; chartH: 120; strip.footprint: true; strip.candles: false; strip.tickManual: true; strip.tickText: "$2.5"
                strip.labForce: ({ symbol: "hover", tpo: "hover", tf300000: "pressed", tf3600000: "focus", heatmap: "hover", camera: "hover", gear: "pressed" }) }
        Scene { id: off; width: 1500; chartH: 120; strip.chartAttached: false; strip.heatmap: false; strip.candles: false }
    }
    function shoot(list) {
        if (!list.length) { Qt.quit(); return }
        const [item, name] = list[0]
        item.grabToImage(r => { console.log(name, r.saveToFile(lab.outDir + "/" + name + ".png")); shoot(list.slice(1)) })
    }
    Timer {
        interval: 500; running: true
        onTriggered: lab.shoot([[full, "1-full-1920"], [narrow, "2-docked-1146"], [tight, "3-tight-900"], [search, "4-search-open"],
                                [tpoScene, "5-tpo-mode"], [primary, "6-footprint-primary"], [states, "7-states"],
                                [off, "8-disabled"]])
    }
}
