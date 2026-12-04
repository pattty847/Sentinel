import QtQuick
import "."

Item {
    width: 2 * HeaderTokens.groupGap + 1
    height: HeaderTokens.controlH
    Rectangle { anchors.centerIn: parent; width: 1; height: 16; color: HeaderTokens.line }
}
