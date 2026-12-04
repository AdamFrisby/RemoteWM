import QtQuick

// Keyboard-invoked overview (§10.1): every endpoint with a live/cached thumbnail and status, the workspaces,
// and alerts needing attention. Not a connection manager: Enter focuses the endpoint in its workspace.
Rectangle {
    id: overview
    color: Theme.bg
    visible: shell.view === "overview"
    property int selected: 0
    property int columns: Math.max(2, Math.floor((grid.width + 14) / 374))
    property var activeIds: { var s = {}; for (var i = 0; i < workspace.tiles.count; ++i) s[workspace.tiles.get(i).endpointId] = true; return s }
    property var alerts: {
        var out = [], eps = backend.endpoints.toList(), rev = backend.endpointsById
        for (var i = 0; i < eps.length; ++i) {
            var s = eps[i].state
            if (s === "Identity changed" || s === "Error" || s === "Reconnecting" || s === "Authentication required") out.push(eps[i])
        }
        return out
    }
    onVisibleChanged: if (visible) {
        var cur = workspace.focusedEndpoint().id
        for (var i = 0; i < backend.endpoints.count; ++i) if (backend.endpoints.get(i).id === cur) selected = i
    }
    function handleKey(key, mods, text) {
        var n = backend.endpoints.count
        if (key === Qt.Key_Escape || key === Qt.Key_Space) shell.closeTransient()
        else if (key === Qt.Key_Right || key === Qt.Key_L) selected = Math.min(n - 1, selected + 1)
        else if (key === Qt.Key_Left || key === Qt.Key_H) selected = Math.max(0, selected - 1)
        else if (key === Qt.Key_Down || key === Qt.Key_J) selected = Math.min(n - 1, selected + columns)
        else if (key === Qt.Key_Up || key === Qt.Key_K) selected = Math.max(0, selected - columns)
        else if (key === Qt.Key_Return || key === Qt.Key_Enter) shell.invoke("tile.focus.endpoint", { endpointId: backend.endpoints.get(selected).id })
        else if (key === Qt.Key_E) shell.invoke("session.inspect", { endpointId: backend.endpoints.get(selected).id })
        else if (key === Qt.Key_W) shell.invoke("session.wake", { endpointId: backend.endpoints.get(selected).id })
        else if (key === Qt.Key_R) shell.invoke("session.reconnect", { endpointId: backend.endpoints.get(selected).id })
        else if (key >= Qt.Key_1 && key <= Qt.Key_9) (mods & Qt.ShiftModifier) ? shell.invoke("workspace.activate", { slot: key - Qt.Key_0 }) : shell.invoke("tile.focus.slot", { slot: key - Qt.Key_0 })
    }

    Text { x: Theme.s5; y: Theme.s4; text: "OVERVIEW"; color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fSm; font.bold: true; font.letterSpacing: 2 }
    Row {
        anchors.right: side.left; anchors.rightMargin: Theme.s5; y: Theme.s4 - 3; spacing: 12
        Repeater {
            model: [["←↑↓→", "select"], ["Enter", "focus"], ["1…9", "slot"], ["E", "inspect"], ["W", "wake"], ["R", "connect"], ["Esc", "back"]]
            Row { required property var modelData; spacing: 5; KeyCap { text: modelData[0]; implicitHeight: 18 } Text { text: modelData[1]; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs; anchors.verticalCenter: parent.verticalCenter } }
        }
    }

    Grid {
        id: grid
        x: Theme.s5; y: 52
        width: side.x - Theme.s5 * 2
        columns: overview.columns
        spacing: 14
        Repeater {
            model: overview.visible ? backend.endpoints : null
            Item {
                id: card
                required property var item
                required property int index
                readonly property bool sel: index === overview.selected
                width: (grid.width - (overview.columns - 1) * 14) / overview.columns
                height: Math.min(width * 0.52, (overview.height - 52 - 150 - 28) / Math.ceil(backend.endpoints.count / overview.columns) - 14)
                Tile {
                    anchors.fill: parent
                    thumbnail: true
                    item: ({ id: "ov-" + card.item.id, endpointId: card.item.id, surfaceId: card.item.surfaceId, fitMode: "cover" })
                }
                Rectangle { anchors.fill: parent; anchors.margins: -4; radius: 7; color: "transparent"; border.width: card.sel ? 2 : 0; border.color: Theme.local }
                Row {
                    anchors.right: parent.right; anchors.bottom: parent.bottom; anchors.margins: 10; spacing: 6
                    Chip { visible: overview.activeIds[card.item.id] === true; text: "IN THIS WORKSPACE"; fg: Theme.text; bg: Theme.alpha(Theme.surface1, 0.9) }
                    Chip { text: card.item.alias; mono: true; bg: Theme.alpha(Theme.surface1, 0.9) }
                    Chip { visible: card.item.latencyMs >= 0; text: card.item.latencyMs + " ms"; mono: true; bg: Theme.alpha(Theme.surface1, 0.9) }
                }
                Accessible.role: Accessible.ListItem
                Accessible.name: card.item.name + ", " + card.item.state + (card.item.slot > 0 ? ", slot " + card.item.slot : "") + (card.sel ? ", selected" : "")
                Accessible.selected: card.sel
                Accessible.onPressAction: shell.invoke("tile.focus.endpoint", { endpointId: card.item.id })
                MouseArea { anchors.fill: parent; onClicked: shell.invoke("tile.focus.endpoint", { endpointId: card.item.id }) }
            }
        }
    }

    // Workspaces strip
    Row {
        x: Theme.s5; anchors.bottom: parent.bottom; anchors.bottomMargin: Theme.s4; spacing: 14
        Repeater {
            model: workspace.workspaces
            Rectangle {
                id: ws
                required property var item
                width: 250; height: 124; radius: Theme.radius
                color: Theme.surface1; border.width: item.active ? 2 : 1; border.color: item.active ? Theme.lineStrong : Theme.line
                Accessible.role: Accessible.ListItem
                Accessible.onPressAction: shell.invoke("workspace.activate", { id: item.id })
                Accessible.name: "Workspace " + item.slot + ", " + item.name
                Item {
                    x: 8; y: 8; width: parent.width - 16; height: 70
                    Repeater {
                        model: ws.item.tiles
                        Rectangle {
                            required property var modelData
                            property var ep: backend.endpointsById[modelData.endpointId] || ({})
                            x: modelData.x * parent.width + 1; y: modelData.y * parent.height + 1
                            width: modelData.w * parent.width - 2; height: modelData.h * parent.height - 2
                            radius: 2; color: Theme.alpha(ep.colour || Theme.idle, 0.2); border.width: 1; border.color: ep.colour || Theme.idle
                        }
                    }
                }
                Row {
                    x: 8; y: 90; spacing: 6
                    KeyCap { text: "⇧" + ws.item.slot; accent: ws.item.active }
                    Text { text: ws.item.name; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fSm; font.bold: true; anchors.verticalCenter: parent.verticalCenter }
                    Chip { visible: ws.item.protectedZone; text: "▲ PROD"; fg: Theme.protectedZone; anchors.verticalCenter: parent.verticalCenter }
                }
                MouseArea { anchors.fill: parent; onClicked: shell.invoke("workspace.activate", { id: ws.item.id }) }
            }
        }
    }

    // Attention column
    Rectangle {
        id: side
        width: 340; height: parent.height
        anchors.right: parent.right
        color: Theme.surface0
        Rectangle { width: 1; height: parent.height; color: Theme.line }
        Column {
            x: Theme.s4; y: Theme.s4; width: parent.width - Theme.s4 * 2; spacing: Theme.s2
            Text { text: "NEEDS ATTENTION · " + overview.alerts.length; color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fSm; font.bold: true; font.letterSpacing: 2 }
            Item { width: 1; height: 6 }
            Repeater {
                model: overview.alerts
                Rectangle {
                    required property var modelData
                    width: parent.width; height: acol.implicitHeight + 20; radius: Theme.radius
                    color: Theme.surface1; border.width: 1; border.color: Theme.alpha(Theme.stateColor(modelData.state), 0.6)
                    Accessible.role: Accessible.AlertMessage
                    Accessible.name: modelData.name + ": " + modelData.state + ". " + modelData.stateDetail
                    Column {
                        id: acol
                        x: 12; y: 10; width: parent.width - 24; spacing: 4
                        Row {
                            spacing: 6
                            Rectangle { width: 10; height: 10; radius: 2; color: modelData.colour; anchors.verticalCenter: parent.verticalCenter }
                            Text { text: modelData.name; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fMd; font.bold: true }
                            Text { text: modelData.state; color: Theme.stateColor(modelData.state); font.family: Theme.sans; font.pixelSize: Theme.fSm; font.bold: true; anchors.verticalCenter: parent.verticalCenter }
                        }
                        Text { width: parent.width; wrapMode: Text.WordWrap; text: modelData.stateDetail; color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fSm }
                    }
                }
            }
            Text { visible: overview.alerts.length === 0; text: "Nothing needs attention"; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fSm }
        }
    }
}
