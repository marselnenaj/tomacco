import QtQuick
import QtQuick.Controls
import "."

ScrollBar {
    id: control
    padding: Theme.gapXxs
    minimumSize: 0.05
    implicitWidth: Theme.gapSm
    implicitHeight: Theme.gapSm
    hoverEnabled: true
    contentItem: Rectangle {
        implicitWidth: Theme.gapXs; implicitHeight: Theme.gapXs
        radius: Theme.radiusSmall
        color: control.pressed ? Theme.text : control.hovered ? Theme.muted : Theme.faint
        opacity: control.size < 1 ? (control.active || control.hovered ? 0.72 : 0.22) : 0
        Behavior on opacity { NumberAnimation { duration: Theme.motionFast } }
    }
    background: Item {}
}
