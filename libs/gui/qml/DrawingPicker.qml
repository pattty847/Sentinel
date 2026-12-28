pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls

Rectangle {
    id: picker
    objectName: "drawingPicker"
    required property var controller
    readonly property var dataState: controller.state
    readonly property var colors: ["#ffc46a","#8ac4ff","#66e2ba","#ff8578","#c4a4ff","#eef3fa"]
    readonly property var names: ["Line","Rectangle","Ellipse","Retracement","Extension","Freehand","Long","Short","Anchored VWAP","Fixed profile","Price level","Date and price range"]
    readonly property var choices: dataState.options || []
    readonly property bool paged: choices.length > 6
    property int page: 0
    readonly property var visibleChoices: paged ? choices.slice(page*5,page*5+5) : choices
    onDataStateChanged: {
        const options = dataState.options || []
        page = options.length > 6 && options.indexOf(dataState.tool) >= 5 ? 1 : 0
    }
    width: 300
    height: 136
    radius: 9
    color: "#0c1016"
    border.color: "#36404c"
    visible: !!dataState.open && controller.panel.width > 0
    x: controller.panel.x
    y: controller.panel.y
    transformOrigin: Item.TopLeft
    scale: Math.min(1,controller.panel.width/300,controller.panel.height/136)
    HoverHandler {
        id: pointer
        onHoveredChanged: picker.controller.hover(hovered)
    }
    MouseArea {
        anchors.fill: parent
        acceptedButtons: Qt.AllButtons
        preventStealing: true
        onWheel: event => event.accepted = true
    }

    component DrawingButton: Rectangle {
        id: action
        required property string label
        required property string command
        required property string icon
        property int value: -1
        property bool active: false
        property color tint: "#a9bfcc"
        width: 30
        height: 32
        radius: 5
        opacity: enabled ? 1 : 0.45
        color: active ? "#1e2b38" : hit.containsMouse ? "#25333f" : "transparent"
        objectName: "drawing-" + command + (value < 0 ? "" : "-" + value)
        Accessible.name: label
        Accessible.role: Accessible.Button
        Accessible.onPressAction: {
            if (enabled && command==="page") picker.page = 1-picker.page
            else if (enabled) picker.controller.invoke(command,value)
        }
        ToolTip.visible: hit.containsMouse && !hit.dismissed && !noticeTimer.running
        ToolTip.text: label
        ToolTip.delay: 500
        Canvas {
            anchors.centerIn: parent
            width: 22
            height: 22
            property color pen: action.active ? "#f0f6fc" : action.tint
            onPenChanged: requestPaint()
            property string glyph: action.icon
            onGlyphChanged: requestPaint()
            onPaint: {
                const ctx=getContext("2d")
                ctx.clearRect(0,0,22,22)
                ctx.strokeStyle=pen
                ctx.lineWidth=1.6
                ctx.lineJoin="round"
                ctx.lineCap="round"
                ctx.beginPath()
                function line(a,b,c,d) { ctx.moveTo(a,b); ctx.lineTo(c,d) }
                switch (glyph) {
                case "Anchored VWAP":
                    line(3,3,3,19); ctx.moveTo(3,16); ctx.bezierCurveTo(9,3,12,14,19,6); break
                case "Fixed profile":
                    line(3,3,3,19); line(3,5,10,5); line(3,9,18,9); line(3,13,14,13); line(3,17,8,17); break
                case "Long": case "Short":
                    if (glyph==="Short") { ctx.translate(0,22); ctx.scale(1,-1) }
                    line(3,13,19,13); line(11,19,11,3); line(6,8,11,3); line(11,3,16,8)
                    line(5,19,17,19); break
                case "page": line(4,11,18,11); line(13,6,18,11); line(18,11,13,16); break
                case "Price level": line(2,11,20,11); break
                case "Date and price range": ctx.rect(3,5,16,12); line(7,14,15,8); line(11,8,15,8); line(15,8,15,12); break
                case "Line": line(3,18,19,4); break
                case "Rectangle": ctx.rect(3,5,16,12); break
                case "Ellipse": ctx.ellipse(2,5,18,12); break
                case "Retracement": case "Extension":
                    for (let i=0; i<4; ++i) line(3,5+4*i,19-2*i,5+4*i)
                    if (glyph==="Extension") line(3,3,3,19)
                    break
                case "Freehand":
                    ctx.moveTo(2,16); ctx.bezierCurveTo(16,-11,4,34,20,5); break
                case "accept": line(4,12,9,17); line(9,17,19,5); break
                case "cancel": line(5,5,17,17); line(17,5,5,17); break
                case "remove": line(4,6,18,6); line(9,3,13,3); ctx.rect(6,6,10,13); break
                case "weight": line(3,6,19,6); ctx.stroke(); ctx.beginPath(); ctx.lineWidth=3.5; line(3,15,19,15); break
                case "dash": line(3,7,19,7); for (let j=3;j<19;j+=6) line(j,15,j+3,15); break
                case "magnet":
                    ctx.moveTo(4,4); ctx.lineTo(4,12); ctx.arc(11,12,7,Math.PI,0,true)
                    ctx.lineTo(18,4); ctx.lineTo(14,4); ctx.lineTo(14,12)
                    ctx.arc(11,12,3,0,Math.PI); ctx.lineTo(8,4); ctx.closePath()
                    line(4,8,8,8); line(14,8,18,8); break
                case "lock": ctx.rect(5,10,12,9); ctx.moveTo(7,10); ctx.arc(11,8,4,Math.PI,2*Math.PI); if (action.active) ctx.lineTo(15,10); break
                case "favorite":
                    for (let k=0;k<10;k++) {
                        const angle=k*Math.PI/5-Math.PI/2, r=k%2 ? 4.5 : 9
                        ctx.lineTo(11+Math.cos(angle)*r,11+Math.sin(angle)*r)
                    }
                    ctx.closePath()
                    if (action.active) { ctx.fillStyle="#ffc46a"; ctx.fill() }
                    break
                }
                ctx.stroke()
            }
        }
        MouseArea {
            id: hit
            anchors.fill: parent
            hoverEnabled: true
            preventStealing: true
            cursorShape: Qt.PointingHandCursor
            property bool dismissed: false
            onExited: dismissed = false
            onClicked: {
                dismissed = true
                if (action.command==="page") picker.page = 1-picker.page
                else picker.controller.invoke(action.command,action.value)
            }
        }
    }

    Item {
        x: 6; y: 6; width: 194; height: 32
        Repeater {
            model: picker.visibleChoices
            DrawingButton {
                required property int modelData
                required property int index
                x: index*width
                width: picker.paged ? 32 : Math.min(42,194/Math.max(1,picker.choices.length))
                tint: modelData===6 ? "#19c49a" : modelData===7 ? "#ff8578" : "#a9bfcc"
                label: picker.names[modelData]
                command: "choose"
                value: modelData
                icon: label
                active: picker.dataState.tool===modelData
                enabled: !picker.dataState.locked
            }
        }
        DrawingButton {
            x: 160
            visible: picker.paged
            label: picker.page ? "Previous tools" : "More tools"
            command: "page"; icon: command
            rotation: picker.page ? 180 : 0
        }
    }
    Rectangle { x: 201; y: 11; width: 1; height: 22; color: "#283441" }
    Row {
        x: 204; y: 6
        DrawingButton { label: "Delete drawing"; command: "remove"; icon: command; tint: "#ff8578"; enabled: !picker.dataState.locked }
        DrawingButton { label: "Accept drawing"; command: "accept"; icon: command; tint: "#19c49a" }
        DrawingButton { label: "Cancel drawing"; command: "cancel"; icon: command }
    }
    Rectangle { x: 1; y: 45; width: 298; height: 1; color: "#252d38" }
    Item {
        x: 11; y: 46; width: 278; height: 42
        visible: !noticeTimer.running && (!!picker.dataState.level || !!picker.dataState.range)
        Text {
            objectName: "drawingSummary"
            width: parent.width - (lockedLabel.visible ? lockedLabel.width + 10 : 0)
            height: parent.height
            text: picker.dataState.range || "Price level  " + (picker.dataState.level || "")
            font.pixelSize: picker.dataState.range ? 12 : 14; fontSizeMode: Text.HorizontalFit; minimumPixelSize: 10
            color: "#edf3f8"; verticalAlignment: Text.AlignVCenter
            elide: picker.dataState.range ? Text.ElideNone : Text.ElideMiddle
            clip: true
        }
        Text {
            id: lockedLabel
            anchors.right: parent.right
            anchors.verticalCenter: parent.verticalCenter
            visible: !!picker.dataState.locked
            text: "Locked"
            color: "#a9bfcc"; font.pixelSize: 13
        }
    }
    Row {
        visible: !noticeTimer.running && !picker.dataState.position && !picker.dataState.study
                 && !picker.dataState.level && !picker.dataState.range
        x: 10; y: 48; height: 37
        Repeater {
            model: ["MOVE", "CHANGE", "SPAN"]
            Item {
                required property int index
                required property string modelData
                width: 94; height: 37
                Text { color: "#90a8b9"; font.pixelSize: 10; text: parent.modelData }
                Text {
                    y: 15; width: 90
                    text: [picker.dataState.move,picker.dataState.percent,picker.dataState.span][parent.index] || ""
                    color: "#edf3f8"; font.pixelSize: 12; font.family: "Menlo"
                    fontSizeMode: Text.HorizontalFit; minimumPixelSize: 9
                }
            }
        }
    }
    Column {
        x: 10; y: 49; spacing: 2
        visible: !noticeTimer.running && !!picker.dataState.study
        Text {
            text: picker.names[picker.dataState.tool] + "  ·  " + (picker.dataState.interval || "")
            color: "#90a8b9"; font.pixelSize: 10
        }
        Text {
            text: picker.dataState.result || ""
            width: 278; font.pixelSize: 13; color: "#edf3f8"
            fontSizeMode: Text.HorizontalFit; minimumPixelSize: 9
        }
    }
    Grid {
        visible: !noticeTimer.running && !!picker.dataState.position
        x: 9; y: 47; columns: 3
        Repeater {
            model: ["entry","target","stop","risk","ratio","span"]
            Row {
                required property string modelData
                width: 94; height: 20; spacing: 3
                Text {
                    id: level
                    text: parent.modelData==="ratio" ? "R:R" : parent.modelData.toUpperCase()
                    font.pixelSize: 9; color: "#90a8b9"; height: 20
                    verticalAlignment: Text.AlignVCenter
                }
                Text {
                    width: 89-level.width; height: 20
                    text: picker.dataState[parent.modelData] || ""
                    font.pixelSize: 11; fontSizeMode: Text.HorizontalFit; minimumPixelSize: 8
                    verticalAlignment: Text.AlignVCenter
                    color: parent.modelData==="target" ? "#66e2ba" : parent.modelData==="stop" ? "#ff8578" : "#edf3f8"
                }
            }
        }
    }
    Connections {
        target: picker.controller
        function onDraftReplaced() { noticeTimer.stop() }
        function onMagnetResult(message: string) {
            notice.text = message
            noticeTimer.restart()
        }
    }
    Timer { id: noticeTimer; interval: 2200 }
    onVisibleChanged: if (!visible) noticeTimer.stop()
    Text {
        id: notice
        objectName: "drawingMagnetNotice"
        visible: noticeTimer.running
        x: 8; y: 46; width: 284; height: 43
        horizontalAlignment: Text.AlignHCenter
        verticalAlignment: Text.AlignVCenter
        font.pixelSize: 12; fontSizeMode: Text.HorizontalFit; minimumPixelSize: 10
        color: "#edf3f8"
        Accessible.role: Accessible.StaticText
        Accessible.name: text
    }
    Rectangle { x: 1; y: 89; width: 298; height: 1; color: "#252d38" }
    Row {
        x: 8; y: 95
        Repeater {
            model: picker.colors
            DrawingButton {
                id: swatch
                required property int index
                required property string modelData
                width: 22
                icon: ""
                command: "color"
                value: index
                label: ["Amber","Blue","Green","Coral","Purple","White"][index]
                enabled: !picker.dataState.locked
                Rectangle {
                    anchors.centerIn: parent
                    width: 20; height: 20; radius: 10
                    color: "transparent"
                    border.color: picker.dataState.color===parent.index ? "#ffffff" : "transparent"
                    Rectangle { anchors.centerIn: parent; width: 14; height: 14; radius: 7; color: swatch.modelData }
                }
            }
        }
    }
    Rectangle { x: 141; y: 102; width: 1; height: 18; color: "#283441" }
    Row {
        x: 143; y: 95
        DrawingButton { label: "Thick stroke"; command: "weight"; icon: command; active: !!picker.dataState.heavy; enabled: !picker.dataState.locked }
        DrawingButton { label: "Dashed stroke"; command: "dash"; icon: command; active: !!picker.dataState.dashed; enabled: !picker.dataState.locked }
        DrawingButton {
            command: "magnet"; icon: command
            active: !!picker.dataState.magnet
            enabled: !picker.dataState.locked && picker.dataState.tool !== 5 && !picker.dataState.level && !picker.dataState.range && !picker.dataState.position && !picker.dataState.study
            label: active ? "Turn off candle magnet" : "Snap to visible candle prices within 10 pixels"
        }
        DrawingButton { label: "Favorite tool"; command: "favorite"; icon: command; active: !!(picker.dataState.favorites & (1<<picker.dataState.tool)) }
        DrawingButton { label: picker.dataState.locked ? "Unlock" : "Lock"; command: "lock"; icon: command; active: !!picker.dataState.locked }
    }
    Rectangle {
        visible: picker.controller.remaining>=0
        x: 8; y: 130; height: 3; radius: 1.5
        width: 284*Math.max(0,picker.controller.remaining)
        color: picker.colors[picker.dataState.color || 0]
    }
}
