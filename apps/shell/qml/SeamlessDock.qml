import QtQuick

// What the main shell window shows while remote application windows are presented as local windows:
// a per-host index of those windows, so nothing remote is ever unattributed.
Rectangle {
    id: dock
    color: Theme.bg
    visible: shell.seamless
    property int rev: 0
    Connections { target: backend.remoteWindows; function onDataChanged() { dock.rev++ } function onRowsInserted() { dock.rev++ } function onRowsRemoved() { dock.rev++ } function onModelReset() { dock.rev++ } }
    property var groups: {
        var rows = [], n = (dock.rev, backend.remoteWindows.count), by = {}, order = []
        for (var i = 0; i < n; ++i) {
            var w = backend.remoteWindows.get(i)
            if (!by[w.endpointId]) { by[w.endpointId] = []; order.push(w.endpointId) }
            by[w.endpointId].push(w)
        }
        return order.map(function (id) { return { endpointId: id, windows: by[id] } })
    }
    Hatch { anchors.fill: parent; stripe: Theme.idle; stripeOpacity: 0.035; spacing: 40; thickness: 14 }
    Rectangle {
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.bottom: parent.bottom; anchors.bottomMargin: Theme.s4
        width: Math.min(parent.width - 32, row.implicitWidth + 40); height: 92
        radius: Theme.radiusLg; color: Theme.alpha(Theme.surface1, 0.97); border.width: 1; border.color: Theme.lineStrong
        Accessible.role: Accessible.ToolBar
        Accessible.name: "Seamless windows by host"
        Row {
            id: row
            anchors.centerIn: parent; spacing: 22
            Column {
                spacing: 6; anchors.verticalCenter: parent.verticalCenter
                Text { text: "SEAMLESS WINDOWS"; color: Theme.local; font.family: Theme.sans; font.pixelSize: Theme.fXs; font.bold: true; font.letterSpacing: 1.6 }
                Text { text: backend.remoteWindows.count + " remote windows · frame colour = host"; color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fSm }
                Row { spacing: 5; KeyCap { text: "<Leader>"; accent: true; implicitHeight: 18 } KeyCap { text: "X"; implicitHeight: 18 } Text { text: "back to tiles"; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs; anchors.verticalCenter: parent.verticalCenter } }
            }
            Repeater {
                model: dock.groups
                Column {
                    required property var modelData
                    property var ep: backend.endpointsById[modelData.endpointId] || ({})
                    spacing: 5; anchors.verticalCenter: parent.verticalCenter
                    Row {
                        spacing: 6
                        Rectangle { width: 16; height: 16; radius: 3; color: ep.colour || Theme.idle; Text { anchors.centerIn: parent; text: ep.slot || ""; color: Theme.inkOn(parent.color); font.family: Theme.mono; font.pixelSize: Theme.fXs; font.bold: true } }
                        Text { text: ep.name || ""; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fSm; font.bold: true }
                        Text { text: ep.state || ""; color: Theme.stateColor(ep.state); font.family: Theme.sans; font.pixelSize: Theme.fXs; anchors.verticalCenter: parent.verticalCenter }
                    }
                    Repeater {
                        model: modelData.windows
                        Text {
                            required property var modelData
                            text: (modelData.state === "minimised" ? "▁ " : "▫ ") + modelData.title + (modelData.state === "minimised" ? " (minimised)" : "")
                            color: modelData.state === "minimised" ? Theme.textFaint : Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fXs
                            Accessible.role: Accessible.Button
                            Accessible.name: (modelData.state === "minimised" ? "Restore " : "Focus ") + modelData.title
                            Accessible.onPressAction: backend.windowCommand(modelData.id, modelData.state === "minimised" ? "restore" : "focus")
                            MouseArea { anchors.fill: parent; onClicked: backend.windowCommand(modelData.id, modelData.state === "minimised" ? "restore" : "focus") }
                        }
                    }
                }
            }
        }
    }
}
