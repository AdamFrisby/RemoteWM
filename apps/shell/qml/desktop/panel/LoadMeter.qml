import QtQuick

// Thin horizontal meter. value is a ratio; above 1.0 the bar is full and turns to the danger tone (overload).
Rectangle {
    id: meter
    property real value: 0
    property real warnAt: 0.75
    property color tone: Theme.idle
    property bool active: true           // false: host offline, no fill
    readonly property real shown: active ? Math.max(0, Math.min(1, value)) : 0
    readonly property color fillColor: value >= 1.0 ? Theme.danger : value >= warnAt ? Theme.warn : tone
    implicitWidth: 48; implicitHeight: 4
    radius: height / 2
    color: Theme.surface3
    Accessible.role: Accessible.ProgressBar
    Accessible.name: Math.round(value * 100) + " percent"
    Rectangle {
        height: parent.height
        // Whole pixels only, with a visible stub for any non-zero value: no shimmer as the value ticks.
        width: meter.shown <= 0 ? 0 : Math.max(parent.height, Math.round(parent.width * meter.shown))
        radius: parent.radius
        color: meter.fillColor
        Behavior on width { NumberAnimation { duration: Theme.animMed; easing.type: Easing.OutCubic } }
        Behavior on color { ColorAnimation { duration: Theme.animMed } }
    }
}
