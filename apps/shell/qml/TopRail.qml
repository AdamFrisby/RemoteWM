import QtQuick

// Compact status rail: workspace slots, the single global input-ownership state, audio and backend state.
Rectangle {
    id: rail
    color: Theme.surface0
    property var focusedEp: backend.endpointsById[(backend.tiles.byId(backend.focusedTileId).endpointId || "")] || ({})
    property int rev: 0
    Connections { target: backend; function onFocusChanged() { rail.rev++ } }
    Rectangle { anchors.bottom: parent.bottom; width: parent.width; height: 1; color: Theme.line }

    Row {
        anchors.left: parent.left; anchors.leftMargin: Theme.s3
        anchors.verticalCenter: parent.verticalCenter
        spacing: Theme.s2
        Text { text: "RWS"; color: Theme.textFaint; font.family: Theme.mono; font.pixelSize: Theme.fSm; font.bold: true; font.letterSpacing: 2; anchors.verticalCenter: parent.verticalCenter }
        Repeater {
            model: backend.workspaces
            Rectangle {
                required property var item
                height: 22; width: wsRow.implicitWidth + 14; radius: 4
                color: item.active ? Theme.surface3 : "transparent"
                border.width: 1; border.color: item.active ? Theme.lineStrong : "transparent"
                Accessible.role: Accessible.PageTab
                Accessible.name: "Workspace " + item.slot + ": " + item.name + (item.active ? ", active" : "")
                Row {
                    id: wsRow
                    anchors.centerIn: parent; spacing: 6
                    Text { text: item.slot; color: item.active ? Theme.local : Theme.textFaint; font.family: Theme.mono; font.pixelSize: Theme.fSm; font.bold: true }
                    Text { text: item.name; color: item.active ? Theme.text : Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fSm; font.bold: item.active }
                    Text { visible: item.protectedZone; text: "▲"; color: Theme.protectedZone; font.pixelSize: Theme.fXs }
                }
                MouseArea { anchors.fill: parent; onClicked: shell.invoke("workspace.activate", { id: item.id }) }
            }
        }
        Text { text: backend.activeWorkspace.templateName || ""; color: Theme.textFaint; font.family: Theme.mono; font.pixelSize: Theme.fXs; anchors.verticalCenter: parent.verticalCenter }
    }

    // Input owner (§12.4) — always visible, text + shape + colour.
    Rectangle {
        id: owner
        anchors.centerIn: parent
        height: 22; radius: 11
        width: ownerRow.implicitWidth + 22
        readonly property string state: shell.inputOwner
        readonly property color tone: state === "RemoteFocused" ? (rail.rev, rail.focusedEp.colour || Theme.live) : state === "LocalCommand" ? Theme.local : state === "Shielded" ? Theme.danger : Theme.idle
        color: Theme.alpha(tone, 0.14)
        border.width: 1; border.color: Theme.alpha(tone, 0.8)
        Accessible.role: Accessible.StatusBar
        Accessible.name: "Keyboard input: " + ownerText.text
        Row {
            id: ownerRow
            anchors.centerIn: parent; spacing: 6
            Text { text: owner.state === "RemoteFocused" ? "⌨" : owner.state === "LocalCommand" ? "◆" : owner.state === "Shielded" ? "■" : "○"; color: owner.tone; font.pixelSize: Theme.fSm; anchors.verticalCenter: parent.verticalCenter }
            Text {
                id: ownerText
                color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fSm; font.bold: true; anchors.verticalCenter: parent.verticalCenter
                text: owner.state === "RemoteFocused" ? (rail.rev, "INPUT ▸ " + (rail.focusedEp.name || ""))
                    : owner.state === "LocalCommand" ? (shell.leaderPending ? "LEADER … waiting for key" : "LOCAL · keys stay on this machine")
                    : owner.state === "Shielded" ? "SHIELDED · no input" : "NO TARGET · keys go nowhere"
            }
        }
    }

    Row {
        anchors.right: parent.right; anchors.rightMargin: Theme.s3
        anchors.verticalCenter: parent.verticalCenter
        spacing: Theme.s2
        Chip { visible: backend.seamless; text: "SEAMLESS WINDOWS"; fg: Theme.local; stroke: Theme.alpha(Theme.local, 0.5); anchors.verticalCenter: parent.verticalCenter }
        Chip {
            anchors.verticalCenter: parent.verticalCenter
            text: backend.audio.mutedAll ? "♪ muted" : backend.audio.sourceName ? "♪ " + backend.audio.sourceName + (backend.audio.pinnedEndpointId ? " (pinned)" : "") : "♪ none"
            fg: backend.audio.mutedAll ? Theme.textFaint : Theme.info
            Accessible.role: Accessible.StaticText
            Accessible.name: "Audio source: " + text
        }
        Chip {
            visible: backend.coreState === "connecting" || backend.coreState === "lost"
            text: backend.coreState === "lost" ? "\u25A0 CORE LOST \u00b7 reconnecting" : "\u25CB CONNECTING TO RWS-CORE"
            bold: true; fg: Theme.textOnAccent; bg: backend.coreState === "lost" ? Theme.danger : Theme.warn
            anchors.verticalCenter: parent.verticalCenter
            Accessible.role: Accessible.AlertMessage
            Accessible.name: text
        }
        Chip { visible: backend.coreState === "demo"; text: "DEMO BACKEND"; fg: Theme.warn; stroke: Theme.alpha(Theme.warn, 0.5); anchors.verticalCenter: parent.verticalCenter }
        Row {
            spacing: 4; anchors.verticalCenter: parent.verticalCenter
            KeyCap { text: shell.leaderLabel; accent: shell.leaderPending; implicitHeight: 18 }
            Text { text: "Leader"; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs; anchors.verticalCenter: parent.verticalCenter }
        }
    }
}
