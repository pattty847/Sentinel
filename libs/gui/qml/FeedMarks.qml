import QtQuick
import "header"

// A stock chart's feed at a glance, beside the legend's title: one mark for the hours its
// candles cover and one for the feed, each with its own shape. `warning` is the short text
// the chart shows and `detail` everything the feed said, for a hover. A part this file does not
// know is shown as it came, so a new problem is never silent. Nothing here accepts input.
Item {
    id: root
    required property string status
    readonly property var reading: read(status)
    readonly property bool marked: reading.feed !== ""
    readonly property string warning: reading.warnings.join(" · ")
    readonly property string detail: reading.detail
    readonly property bool hovered: watch.hovered
    readonly property real mouseX: watch.point.position.x
    readonly property real mouseY: watch.point.position.y

    // Parts of a healthy Yahoo status (scripts/stocks/equity_feed.py): detail only.
    readonly property var quietParts: [
        /^(15m extended|Regular) snapshot$/, /^source /, /^checked /, /^Last /,
        /^\d{4}-\d\d-\d\d \d\d:\d\d UTC$/, /^Waiting for first quote$/, /^60d$/,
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
    // Any other feed's status (an execution notice, a loading line) is shown whole, without marks.
    function read(text) {
        const parts = text.split(" · ")
        if (parts[0] !== "Yahoo" || parts.length < 2)
            return { hours: "", feed: "", warnings: text ? [text] : [], detail: text }
        const warnings = parts.slice(1).map(shortened).filter(part => part !== "")
        const hours = parts.includes("60d") || parts.includes("15m extended snapshot") ? "Extended"
                    : parts.some(part => /^(Regular snapshot|limited history|available since 1970 or listing)$/.test(part))
                      ? "Regular" : ""
        const loading = warnings.length === 1 && warnings[0] === "Loading…"
        const quoted = parts.some(part => part.startsWith("Last "))
        return {
            hours: hours,
            feed: warnings.length > 0 && !loading ? "Warn" : quoted ? "Quoted" : "Waiting",
            warnings: warnings,
            detail: (hours ? hours + " hours candles\n" : "") + text
        }
    }

    width: marked ? marks.width : 0
    height: 18
    Accessible.role: Accessible.StaticText
    Accessible.name: detail
    Accessible.ignored: !marked

    Row {
        id: marks
        anchors.verticalCenter: parent.verticalCenter
        HIcon {
            objectName: "feedHoursMark"
            visible: root.reading.hours !== ""
            name: "hours" + root.reading.hours
            color: HeaderTokens.text2
        }
        HIcon {
            objectName: "feedStateMark"
            visible: root.marked
            name: "feed" + root.reading.feed
            color: root.reading.feed === "Warn" ? HeaderTokens.warn : HeaderTokens.text2
        }
    }
    HoverHandler { id: watch }
}
