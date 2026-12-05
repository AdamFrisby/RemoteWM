import QtQuick

// Compact host status for the tray: host colour, name, a load meter (1-minute load per CPU) and a memory meter.
// The chip's width depends only on the name, so ticking statistics never move its neighbours.
PanelButton {
    id: chip
    property var host: null
    property bool compact: false
    readonly property bool online: !!host && !!host.online
    readonly property color hostColor: host && host.hostColor ? host.hostColor : Theme.idle
    width: Math.ceil(inner.implicitWidth) + 16
    accessibleName: host ? (host.endpointName || "") + (online
                             ? ": load " + PanelFormat.load(host.load1) + " on " + PanelFormat.cpus(host.cpus) + ", " + PanelFormat.freeMemory(host.memAvailable)
                             : ": offline") : ""
    Row {
        id: inner
        anchors.centerIn: parent
        spacing: 6
        Rectangle {
            width: 9; height: 9; radius: 2
            anchors.verticalCenter: parent.verticalCenter
            color: chip.online ? chip.hostColor : "transparent"
            border.width: chip.online ? 0 : 2; border.color: chip.hostColor
            opacity: chip.online ? 1 : 0.7
        }
        Text {
            visible: !chip.compact
            anchors.verticalCenter: parent.verticalCenter
            text: chip.host ? (chip.host.endpointName || "") : ""
            width: Math.min(implicitWidth, 92); elide: Text.ElideRight
            color: chip.online ? Theme.text : Theme.textFaint
            font.family: Theme.sans; font.pixelSize: Theme.fSm
        }
        Column {
            anchors.verticalCenter: parent.verticalCenter
            spacing: 3
            LoadMeter { width: 24; height: 3; active: chip.online; value: PanelLogic.loadRatio(chip.host) }
            LoadMeter { width: 24; height: 3; active: chip.online; value: PanelLogic.memUsedRatio(chip.host); warnAt: 0.85 }
        }
    }
}
