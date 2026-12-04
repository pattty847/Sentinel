import QtQuick
import QtQuick.Shapes
import QtQuick.Window
import "."

Shape {
    id: root
    property string name
    property color color: HeaderTokens.text2
    property real stroke: Screen.devicePixelRatio > 1 ? 1.5 : 1   // 1 px lands on the grid at 1x
    width: HeaderTokens.iconPx
    height: HeaderTokens.iconPx
    preferredRendererType: Shape.CurveRenderer
    ShapePath {
        strokeColor: root.color
        strokeWidth: root.stroke
        fillColor: "transparent"
        capStyle: ShapePath.RoundCap
        joinStyle: ShapePath.RoundJoin
        PathSvg { path: HeaderTokens.icons[root.name] || "" }
    }
}
