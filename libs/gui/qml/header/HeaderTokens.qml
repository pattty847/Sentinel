pragma Singleton
import QtQuick

// Header strip tokens (TOKENS.md). Amber marks every on layer; teal marks the current timeframe.
QtObject {
    readonly property color bg0: "#0F1114"           // plot background, and the 3 px gutter under the strip
    readonly property color bg1: "#0D0F12"           // the strip
    readonly property color bg2: "#111418"           // pop-ups
    readonly property color hover: "#262C34"
    readonly property color press: "#363E49"
    readonly property color line: "#1C2026"          // dividers inside the strip
    readonly property color stripEdge: "#5E6670"     // the 1 px line under the strip
    readonly property color popupLine: "#3A424C"     // pop-up border
    readonly property color menuHover: "#252B33"     // hovered pop-up row
    readonly property color text: "#E6EDF3"
    readonly property color text2: "#9AA5B1"
    readonly property color text3: "#8A94A0"
    readonly property color textOff: "#4A525B"
    readonly property color onLayerMark: "#C58A1E"   // on layer underlines
    readonly property color onChoiceMark: "#0E9EB4"  // the current timeframe's underline
    readonly property color markOff: "#2A2F36"       // the liquidity range's track outside the range (Heatmap menu)
    readonly property color accent: "#00AAFF"
    readonly property color warn: "#E6C07B"

    readonly property string family: "Roboto Mono"
    readonly property int symbolPx: 15
    readonly property int controlPx: 13
    readonly property int captionPx: 11

    readonly property int stripH: 40
    readonly property int controlH: 28
    readonly property int radius: 4
    readonly property int popupRadius: 6
    readonly property int padX: 10
    readonly property int segPadX: 8
    readonly property int gap: 2
    readonly property int gutter: 3        // plot background under the strip
    readonly property int markH: 2         // "on" underline
    readonly property int groupGap: 8
    readonly property int sidePad: 8
    readonly property int iconPx: 16
    readonly property int layerIconPx: 20          // layer buttons: the owner's SVGs in the 28 px control
    readonly property int hoverMs: 80
    readonly property real iconOffOpacity: 0.35    // a disabled layer or menu icon: its colours, dimmed

    // 16 x 16 stroke icons.
    readonly property var icons: ({
        "search": "M11.5 6.5 A5 5 0 1 1 1.5 6.5 A5 5 0 1 1 11.5 6.5 M10.2 10.2 L14.5 14.5",
        "chevron": "M4.5 6.5 L8.5 10.5 L12.5 6.5",
        "chevronUp": "M4.5 10.5 L8.5 6.5 L12.5 10.5",
        "layouts": "M1.5 2.5 H14.5 V13.5 H1.5 Z M1.5 6.5 H14.5 M6.5 6.5 V13.5",
        "camera": "M1.5 4.5 H4.5 L5.5 2.5 H10.5 L11.5 4.5 H14.5 V13.5 H1.5 Z M6.5 7.5 H9.5 V10.5 H6.5 Z",
        "fullscreen": "M2.5 6 V2.5 H6 M10 2.5 H13.5 V6 M13.5 10 V13.5 H10 M6 13.5 H2.5 V10",
        "gear": "M6.5 1 H9.5 L10 3 L11 3.5 L13 3 L14.5 5.5 L13 7 V9 L14.5 10.5 L13 13 L11 12.5 L10 13 L9.5 15 H6.5 L6 13 L5 12.5 L3 13 L1.5 10.5 L3 9 V7 L1.5 5.5 L3 3 L5 3.5 L6 3 Z M5.5 8 A2.5 2.5 0 1 0 10.5 8 A2.5 2.5 0 1 0 5.5 8",
        "settings": "M1.5 4.5 H14.5 M1.5 11.5 H14.5 M10.5 2.5 V6.5 M5.5 9.5 V13.5",
        // A horseshoe magnet, poles up; the bars are the pole tips.
        "magnet": "M2.5 2.5 V8 A5.5 5.5 0 0 0 13.5 8 V2.5 H10.5 V8 A2.5 2.5 0 0 1 5.5 8 V2.5 Z M2.5 5.5 H5.5 M10.5 5.5 H13.5",
        // A stock chart's candle hours (the session, alone or with the hours around it), and its
        // feed: a quote has arrived, none yet, or something to read.
        "hoursRegular": "M5.5 4.5 H10.5 V11.5 H5.5 Z",
        "hoursExtended": "M5.5 4.5 H10.5 V11.5 H5.5 Z M2.5 6.5 V9.5 M13.5 6.5 V9.5",
        "feedQuoted": "M3.5 8 A4.5 4.5 0 1 1 12.5 8 A4.5 4.5 0 1 1 3.5 8 M7 8 A1 1 0 1 1 9 8 A1 1 0 1 1 7 8",
        "feedWaiting": "M3.5 8 A4.5 4.5 0 1 1 12.5 8 A4.5 4.5 0 1 1 3.5 8",
        "feedWarn": "M8 2.5 L14 13.5 H2 Z M8 6.5 V9.5 M8 11.4 V11.6",
        "more": "M4.5 4.5 L8.5 8.5 L4.5 12.5 M8.5 4.5 L12.5 8.5 L8.5 12.5"
    })
}
