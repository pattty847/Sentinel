import QtQuick
import "header"

// A stock chart's feed at a glance, beside the legend's title: a dot for its quote stream, named
// LIVE or OFFLINE only when that is known, and a triangle when its candles have a problem. The
// two are independent: loaded candles say nothing about the stream. With candles on the chart the
// triangle stands for the problem and `detail` names it on hover. Without them `warning` is the
// text the chart shows instead. A part this file does not know is passed on as it came, so a new
// problem is never silent. Nothing here accepts input.
Item {
    id: root
    required property string status
    readonly property var reading: read(status)
    readonly property bool marked: reading.stock
    readonly property string warning: marked && loaded ? "" : reading.warnings.join(" · ")
    readonly property string detail: caution && loaded ? reading.warnings.join("\n") : ""
    readonly property bool caution: marked && !reading.loading && reading.warnings.length > 0

    // Candles are on the chart once a status names their snapshot. A feed that ends says nothing
    // about them, and they stay.
    property bool loaded: false
    function track() { if (!reading.ended) loaded = reading.snapshot }
    onReadingChanged: track()
    Component.onCompleted: track()

    // The status names a quote's own time to the minute. LIVE ends this long after that minute
    // began, so the quote is between one and two minutes old by then.
    property int freshMs: 120000
    readonly property int aheadMs: 60000 // as far ahead of this clock as the feed accepts a quote
    property int expiries: 0
    readonly property bool live: {
        const _expiries = expiries // silence ends LIVE too, without a new status
        const age = Date.now() - reading.quotedAt
        return reading.quotedAt > 0 && age >= -aheadMs && age < freshMs
    }
    readonly property string stream: reading.offline ? "OFFLINE" : live ? "LIVE" : ""
    Timer {
        running: root.live
        repeat: true
        interval: {
            const _expiries = root.expiries
            return Math.max(1000, root.reading.quotedAt + root.freshMs - Date.now() + 50)
        }
        onTriggered: ++root.expiries
    }

    // Parts of a healthy Yahoo status (scripts/stocks/equity_feed.py) and of its quote stream.
    readonly property var quietParts: [
        /^(15m extended|Regular) snapshot$/, /^source /, /^checked /, /^Last /,
        /^\d{4}-\d\d-\d\d \d\d:\d\d UTC$/, /^Waiting for first quote$/, /^Quotes offline$/, /^60d$/,
        /^close and volume may differ from daily$/, /^extended volume may be missing or zero$/,
        /^available since 1970 or listing$/
    ]
    readonly property var shortParts: ({
        "Cached snapshot": "Cached",
        "gaps / unknown hours": "Gaps or unknown hours",
        "limited history": "Limited history",
        "stale / refresh failed": "Stale, refresh failed"
    })

    function shortened(part) {
        if (quietParts.some(quiet => quiet.test(part))) return ""
        const late = /^Waiting for Yahoo’s (.+) candle\./.exec(part)
        return late ? late[1] + " candle missing" : shortParts[part] || part
    }
    // The last quote's minute (epoch ms), from "Last 32.8 · 2027-01-01 22:05 UTC"; 0 without a
    // valid one. The history's source and check times have the same form and never count.
    function quoteTime(parts) {
        const at = parts.findIndex(part => part.startsWith("Last "))
        if (at < 0 || !(Number(parts[at].slice(5)) > 0)) return 0
        const t = /^(\d{4})-(\d\d)-(\d\d) (\d\d):(\d\d) UTC$/.exec(parts[at + 1] || "")
        return t ? Date.UTC(+t[1], t[2] - 1, +t[3], +t[4], +t[5]) : 0
    }
    // Any other feed's status (an execution notice, a loading line) is shown whole, without marks.
    function read(text) {
        const parts = text.split(" · ")
        const ended = /^Equity feed (stopped|needs)/.test(text)
        const stock = ended || (parts[0] === "Yahoo" && parts.length > 1)
        const warnings = !stock || ended ? (text ? [text] : [])
                       : parts.slice(1).map(shortened).filter(part => part !== "")
        return {
            stock: stock,
            ended: ended,
            snapshot: stock && parts.some(part => / snapshot$/.test(part)),
            offline: ended || (stock && parts.includes("Quotes offline")),
            quotedAt: stock && !ended ? quoteTime(parts) : 0,
            loading: warnings.length === 1 && warnings[0] === "Loading…",
            warnings: warnings
        }
    }

    width: marked ? marks.width : 0
    height: 18
    Accessible.role: Accessible.StaticText
    Accessible.name: (stream === "LIVE" ? "Quotes live" : stream === "OFFLINE" ? "Quotes offline"
                      : "No recent quote") + (reading.warnings.length ? ". " + reading.warnings.join(". ") : "")
    Accessible.ignored: !marked

    Row {
        id: marks
        anchors.verticalCenter: parent.verticalCenter
        spacing: 4
        Rectangle {
            objectName: "feedDot"
            anchors.verticalCenter: parent.verticalCenter
            visible: root.marked
            width: 6
            height: 6
            radius: 3
            color: root.stream === "LIVE" ? HeaderTokens.live
                 : root.stream === "OFFLINE" ? HeaderTokens.warn : HeaderTokens.text3
        }
        Text {
            objectName: "feedStream"
            anchors.verticalCenter: parent.verticalCenter
            visible: text !== ""
            text: root.stream
            textFormat: Text.PlainText
            containmentMask: Item {}
            renderType: Text.NativeRendering
            color: HeaderTokens.text2
            font.family: HeaderTokens.family
            font.pixelSize: HeaderTokens.captionPx
        }
        HIcon {
            objectName: "feedCaution"
            anchors.verticalCenter: parent.verticalCenter
            visible: root.caution
            name: "feedWarn"
            color: HeaderTokens.warn
        }
    }
}
