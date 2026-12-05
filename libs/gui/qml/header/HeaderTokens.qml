pragma Singleton
import QtQuick

// Header strip tokens (TOKENS.md). Colours mirror libs/gui/themes/ThemePalette.hpp.
QtObject {
    readonly property color bg0: "#0F1114"
    readonly property color bg1: "#1B1F24"
    readonly property color bg2: "#20252B"
    readonly property color hover: "#2B323B"
    readonly property color press: "#434C59"
    readonly property color line: "#2B3138"
    readonly property color text: "#E6EDF3"
    readonly property color text2: "#B6C2CF"
    readonly property color text3: "#93A1AF"
    readonly property color textOff: "#6E7580"
    readonly property color sel: "#2A4A6A"
    readonly property color selLine: "#3A6A9A"
    readonly property color selHover: "#356088"
    readonly property color selLineHover: "#4A80B8"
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
    readonly property int captionGap: 6
    readonly property int groupGap: 8
    readonly property int sidePad: 8
    readonly property int iconPx: 16
    readonly property int hoverMs: 80

    // 16 x 16 stroke icons.
    readonly property var icons: ({
        "search": "M11.5 6.5 A5 5 0 1 1 1.5 6.5 A5 5 0 1 1 11.5 6.5 M10.2 10.2 L14.5 14.5",
        "chevron": "M4.5 6.5 L8.5 10.5 L12.5 6.5",
        "layouts": "M1.5 2.5 H14.5 V13.5 H1.5 Z M1.5 6.5 H14.5 M6.5 6.5 V13.5",
        "camera": "M1.5 4.5 H4.5 L5.5 2.5 H10.5 L11.5 4.5 H14.5 V13.5 H1.5 Z M6.5 7.5 H9.5 V10.5 H6.5 Z",
        "fullscreen": "M2.5 6 V2.5 H6 M10 2.5 H13.5 V6 M13.5 10 V13.5 H10 M6 13.5 H2.5 V10",
        "settings": "M1.5 4.5 H14.5 M1.5 11.5 H14.5 M10.5 2.5 V6.5 M5.5 9.5 V13.5",
        "more": "M4.5 4.5 L8.5 8.5 L4.5 12.5 M8.5 4.5 L12.5 8.5 L8.5 12.5"
    })
}
