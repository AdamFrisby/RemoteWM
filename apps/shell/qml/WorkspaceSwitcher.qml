import QtQuick

Item {
    id: switcher
    visible: shell.workspacesOpen
    property int selected: 0
    onVisibleChanged: if (visible) { for (var i = 0; i < workspace.workspaces.count; ++i) if (workspace.workspaces.get(i).active) selected = i }
    function handleKey(key, mods, text) {
        var n = workspace.workspaces.count
        if (key === Qt.Key_Escape) shell.closeTransient()
        else if (key === Qt.Key_Right || key === Qt.Key_L || key === Qt.Key_Tab || key === Qt.Key_Down || key === Qt.Key_J) selected = (selected + 1) % n
        else if (key === Qt.Key_Left || key === Qt.Key_H || key === Qt.Key_Backtab || key === Qt.Key_Up || key === Qt.Key_K) selected = (selected + n - 1) % n
        else if (key === Qt.Key_Return || key === Qt.Key_Enter) shell.invoke("workspace.activate", { id: workspace.workspaces.get(selected).id })
        else if (key >= Qt.Key_1 && key <= Qt.Key_9) shell.invoke("workspace.activate", { slot: key - Qt.Key_0 })
    }
    Rectangle { anchors.fill: parent; color: Theme.scrim; MouseArea { anchors.fill: parent; onClicked: shell.closeTransient() } }
    Rectangle {
        anchors.centerIn: parent
        width: row.implicitWidth + 48; height: 250
        radius: Theme.radiusLg; color: Theme.surface1; border.width: 1; border.color: Theme.lineStrong
        Accessible.role: Accessible.Dialog
        Accessible.name: "Workspace switcher"
        Text { x: 24; y: 16; text: "WORKSPACES"; color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fXs; font.bold: true; font.letterSpacing: 1.6 }
        Row {
            id: row
            x: 24; y: 44; spacing: 16
            Repeater {
                model: workspace.workspaces
                Rectangle {
                    id: wsCard
                    required property var item
                    required property int index
                    width: 300; height: 180; radius: Theme.radius
                    color: Theme.surface0
                    border.width: index === switcher.selected ? 2 : 1
                    border.color: index === switcher.selected ? Theme.local : Theme.line
                    Accessible.role: Accessible.ListItem
                    Accessible.selected: index === switcher.selected
                    Accessible.onPressAction: shell.invoke("workspace.activate", { id: wsCard.item.id })
                    Accessible.name: "Workspace " + item.slot + ", " + item.name + (item.protectedZone ? ", production" : "") + (item.active ? ", active" : "")
                    Item {
                        x: 10; y: 10; width: parent.width - 20; height: 110
                        Repeater {
                            model: wsCard.item.tiles
                            Rectangle {
                                required property var modelData
                                property var ep: backend.endpointsById[modelData.endpointId] || ({})
                                x: modelData.x * parent.width + 1; y: modelData.y * parent.height + 1
                                width: modelData.w * parent.width - 2; height: modelData.h * parent.height - 2
                                radius: 3; color: Theme.alpha(ep.colour || Theme.idle, 0.18); border.width: 1; border.color: ep.colour || Theme.idle
                                Text { anchors.centerIn: parent; width: parent.width - 6; horizontalAlignment: Text.AlignHCenter; elide: Text.ElideRight; text: ep.alias || ""; color: Theme.text; font.family: Theme.mono; font.pixelSize: Theme.fXs }
                            }
                        }
                    }
                    Row {
                        x: 10; y: 130; spacing: 8
                        KeyCap { text: wsCard.item.slot; accent: wsCard.item.active }
                        Text { text: wsCard.item.name; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fMd; font.bold: true; anchors.verticalCenter: parent.verticalCenter }
                    }
                    Row {
                        x: 10; y: 156; spacing: 6
                        Chip { text: wsCard.item.templateName; mono: true }
                        Chip { visible: wsCard.item.protectedZone; text: "▲ PRODUCTION"; fg: Theme.protectedZone; stroke: Theme.protectedZone }
                        Chip { visible: wsCard.item.active; text: "ACTIVE"; fg: Theme.local }
                    }
                    MouseArea { anchors.fill: parent; onClicked: shell.invoke("workspace.activate", { id: wsCard.item.id }) }
                }
            }
        }
    }
}
