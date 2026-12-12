import QtQuick

// Fuzzy palette over the command registry, endpoints and workspaces. Entirely keyboard driven; keys arrive
// through handleKey() from the shell controller, so it never depends on QML focus.
Item {
    id: palette
    property string query: ""
    property int selected: 0
    readonly property bool specialKeys: shell.paletteMode === "specialKeys"
    property var results: visible ? (endpointsRev, shell.paletteMode, shell.inputOwner, shell.paletteSearch(query, 11)) : []
    property int endpointsRev: 0
    visible: shell.paletteOpen
    onVisibleChanged: {
        query = ""
        selected = 0
        if (visible && !specialKeys && desktop.active)
            for (const host of desktop.hosts)
                if (host.canLaunch) desktop.apps(host.endpointId)
    }
    Connections {
        target: desktop
        enabled: palette.visible
        function onAppsChanged(endpointId) { palette.endpointsRev++ }
        function onTaskbarEntriesChanged() { palette.endpointsRev++ }
    }
    onQueryChanged: selected = 0

    function run(row) {
        if (!row) return
        if (!row.enabled) { toastHost.push("warn", "Not available", row.reason); return }
        shell.closeTransient()
        shell.invoke(row.id, row.args)
    }
    function handleKey(key, mods, text) {
        if (key === Qt.Key_Escape) shell.closeTransient()
        else if (key === Qt.Key_Return || key === Qt.Key_Enter) run(results[selected])
        else if (key === Qt.Key_Down || key === Qt.Key_Tab || (key === Qt.Key_N && (mods & Qt.ControlModifier))) selected = Math.min(results.length - 1, selected + 1)
        else if (key === Qt.Key_Up || key === Qt.Key_Backtab || (key === Qt.Key_P && (mods & Qt.ControlModifier))) selected = Math.max(0, selected - 1)
        else if (key === Qt.Key_Backspace) query = (mods & Qt.ControlModifier) ? "" : query.slice(0, -1)
        else if (text.length === 1 && text.charCodeAt(0) >= 32 && !(mods & (Qt.ControlModifier | Qt.AltModifier | Qt.MetaModifier)) && query.length < 80) query += text
    }

    Rectangle { anchors.fill: parent; color: Theme.scrim; MouseArea { anchors.fill: parent; onClicked: shell.closeTransient() } }
    Rectangle {
        id: card
        width: Math.min(760, parent.width - 48)
        height: 58 + list.height + 34
        anchors.horizontalCenter: parent.horizontalCenter
        y: Math.max(24, parent.height * 0.14)
        radius: Theme.radiusLg
        color: Theme.surface1
        border.width: 1; border.color: Theme.lineStrong
        Accessible.role: Accessible.Dialog
        Accessible.name: palette.specialKeys ? "Send special key" : "Command palette"

        Row {
            x: 18; height: 56; spacing: 12
            Text { text: "›"; color: Theme.local; font.family: Theme.mono; font.pixelSize: 24; font.bold: true; anchors.verticalCenter: parent.verticalCenter }
            Text {
                anchors.verticalCenter: parent.verticalCenter
                text: palette.query !== "" ? palette.query : shell.paletteMode === "moveTile" ? "Choose a destination tile…" : palette.specialKeys ? "Send special key to the focused endpoint…" : "Search windows, apps and commands · use @host to filter…"
                color: palette.query === "" ? Theme.textFaint : Theme.text
                font.family: Theme.sans; font.pixelSize: Theme.fLg
                Accessible.role: Accessible.EditableText
                Accessible.name: palette.specialKeys ? "Search special keys" : "Search commands"
                Accessible.description: palette.query
                Rectangle { visible: palette.query !== ""; x: parent.implicitWidth + 2; width: 2; height: parent.height; color: Theme.local }
            }
        }
        Rectangle { y: 57; width: parent.width; height: 1; color: Theme.line }
        Column {
            id: list
            y: 58; width: parent.width
            Accessible.role: Accessible.List
            Repeater {
                model: palette.results
                Rectangle {
                    required property var modelData
                    required property int index
                    width: list.width; height: 44
                    color: index === palette.selected ? Theme.surface3 : "transparent"
                    opacity: modelData.enabled ? 1 : 0.5
                    Accessible.role: Accessible.ListItem
                    Accessible.name: modelData.title + (modelData.enabled ? "" : ", unavailable: " + modelData.reason)
                    Accessible.selected: index === palette.selected
                    Rectangle { visible: index === palette.selected; width: 3; height: parent.height; color: Theme.local }
                    Rectangle {
                        x: 18; anchors.verticalCenter: parent.verticalCenter; width: 10; height: 10
                        radius: modelData.kind === "endpoint" ? 2 : 5
                        color: modelData.kind === "endpoint" ? modelData.colour : "transparent"
                        border.width: modelData.kind === "endpoint" ? 0 : 2
                        border.color: modelData.kind === "workspace" ? Theme.info : Theme.textFaint
                    }
                    Column {
                        x: 40; width: parent.width - 200; anchors.verticalCenter: parent.verticalCenter; spacing: 1
                        Text { width: parent.width; elide: Text.ElideRight; textFormat: Text.PlainText; text: modelData.title; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fMd; font.bold: index === palette.selected }
                        Text { width: parent.width; elide: Text.ElideRight; textFormat: Text.PlainText; text: modelData.enabled ? modelData.subtitle : modelData.reason; color: modelData.enabled ? Theme.textFaint : Theme.warn; font.family: modelData.enabled && modelData.kind === "command" ? Theme.mono : Theme.sans; font.pixelSize: Theme.fXs }
                    }
                    Row {
                        anchors.right: parent.right; anchors.rightMargin: 16; anchors.verticalCenter: parent.verticalCenter; spacing: 4
                        Repeater {
                            model: modelData.binding ? modelData.binding.split(" ") : []
                            KeyCap { required property string modelData; text: modelData; accent: modelData === "<Leader>" }
                        }
                    }
                    Accessible.onPressAction: palette.run(modelData)
                    MouseArea { anchors.fill: parent; onClicked: palette.run(modelData) }
                }
            }
            Text { visible: palette.results.length === 0; height: 44; x: 40; verticalAlignment: Text.AlignVCenter; text: "No matching command"; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fMd }
        }
        Row {
            anchors.bottom: parent.bottom; anchors.bottomMargin: 8; x: 18; spacing: 14
            Repeater {
                model: [["↑↓", "select"], ["Enter", "run"], ["Esc", "close"]]
                Row { required property var modelData; spacing: 5; KeyCap { text: modelData[0]; implicitHeight: 18 } Text { text: modelData[1]; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs; anchors.verticalCenter: parent.verticalCenter } }
            }

        }
    }
}
