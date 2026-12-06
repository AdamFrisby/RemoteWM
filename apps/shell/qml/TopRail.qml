import QtQuick

// Compact status rail: workspace slots, the single global input-ownership state, audio and backend state.
Rectangle {
    id: rail
    color: Theme.surface0
    property string displayName: ""
    property bool isUi: true
    property var focusedEp: backend.endpointsById[shell.targetEndpointId] || ({})
    property int rev: 0
    Accessible.role: Accessible.ToolBar
    Accessible.name: "Status rail" + (displayName !== "" ? ", display " + displayName : "")
    Rectangle { anchors.bottom: parent.bottom; width: parent.width; height: 1; color: Theme.line }

    Row {
        anchors.left: parent.left; anchors.leftMargin: Theme.s3
        anchors.verticalCenter: parent.verticalCenter
        spacing: Theme.s2
        Text { text: "RemoteWM"; color: Theme.textFaint; font.family: Theme.mono; font.pixelSize: Theme.fSm; font.bold: true; font.letterSpacing: 2; anchors.verticalCenter: parent.verticalCenter }
        Repeater {
            model: workspace.workspaces
            Rectangle {
                required property var item
                height: 22; width: wsRow.implicitWidth + 14; radius: 4
                color: item.active ? Theme.surface3 : "transparent"
                border.width: 1; border.color: item.active ? Theme.lineStrong : "transparent"
                Accessible.role: Accessible.PageTab
                Accessible.name: "Workspace " + item.slot + ": " + item.name + (item.active ? ", active" : "") + (item.protectedZone ? ", protected zone" : "")
                Accessible.selected: item.active
                Accessible.onPressAction: shell.invoke("workspace.activate", { id: item.id })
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
        Text { text: workspace.activeWorkspace.templateName || ""; color: Theme.textFaint; font.family: Theme.mono; font.pixelSize: Theme.fXs; anchors.verticalCenter: parent.verticalCenter }
        Chip {
            visible: workspace.remapped
            text: "REMAPPED · saved layout kept"
            fg: Theme.local; stroke: Theme.alpha(Theme.local, 0.5); anchors.verticalCenter: parent.verticalCenter
            Accessible.role: Accessible.StaticText
            Accessible.name: workspace.remapSummary
        }
    }

    // Input owner (§12.4) — always visible, text + shape + colour.
    Rectangle {
        id: owner
        anchors.centerIn: parent
        height: 22; radius: 11
        width: ownerRow.implicitWidth + 22
        readonly property string state: shell.inputOwner
        readonly property bool remote: state === "RemoteFocused" || state === "RemoteExclusive"
        readonly property color tone: remote ? (rail.focusedEp.colour || Theme.live) : state === "LocalCommand" ? Theme.local : state === "Shielded" ? Theme.danger : Theme.idle
        color: Theme.alpha(tone, 0.14)
        border.width: 1; border.color: Theme.alpha(tone, 0.8)
        Accessible.role: Accessible.StatusBar
        Accessible.name: "Keyboard input: " + ownerText.text
        Row {
            id: ownerRow
            anchors.centerIn: parent; spacing: 6
            Text { text: owner.state === "RemoteExclusive" ? "⛶" : owner.remote ? "⌨" : owner.state === "LocalCommand" ? "◆" : owner.state === "Shielded" ? "■" : "○"; color: owner.tone; font.pixelSize: Theme.fSm; anchors.verticalCenter: parent.verticalCenter }
            Text {
                id: ownerText
                color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fSm; font.bold: true; anchors.verticalCenter: parent.verticalCenter
                text: owner.state === "RemoteExclusive" ? "CAPTURED ▸ " + (rail.focusedEp.name || "") + (shell.pointerRelative ? " · relative pointer" : "") + " · " + shell.leaderLabel + " then Esc releases"
                    : owner.state === "RemoteFocused" ? "INPUT ▸ " + (rail.focusedEp.name || "") + (shell.targetWindowId !== "" ? " · window" : "")
                    : owner.state === "LocalCommand" ? (shell.leaderPending ? "LEADER … waiting for key" : "LOCAL · keys stay on this machine")
                    : owner.state === "Shielded" ? "SHIELDED · no input" : "NO TARGET · keys go nowhere"
            }
        }
    }

    Row {
        anchors.right: parent.right; anchors.rightMargin: Theme.s3
        anchors.verticalCenter: parent.verticalCenter
        spacing: Theme.s2
        // File drag and drop (ADR 0012): active and recent transfers (hidden while there are none).
        TransfersTray { compact: true; edge: "below"; anchors.verticalCenter: parent.verticalCenter; height: 22 }
        Chip {
            visible: workspace.topologyState !== "stable"
            text: "DISPLAYS SETTLING…"; bold: true; fg: Theme.textOnAccent; bg: Theme.warn; anchors.verticalCenter: parent.verticalCenter
            Accessible.role: Accessible.AlertMessage; Accessible.name: "Display arrangement is changing; layout will follow when it settles"
        }
        Chip {
            text: (rail.displayName !== "" ? rail.displayName + " · " : "") + workspace.topologyName
            mono: true; fg: Theme.textFaint; anchors.verticalCenter: parent.verticalCenter
            Accessible.role: Accessible.StaticText; Accessible.name: "Display " + rail.displayName + ", topology profile " + workspace.topologyName
        }
        Chip { visible: shell.seamless; text: "SEAMLESS WINDOWS"; fg: Theme.local; stroke: Theme.alpha(Theme.local, 0.5); anchors.verticalCenter: parent.verticalCenter }
        // Persistent while any published projection changes an endpoint's own console (§5.15 step 8).
        Chip {
            readonly property string who: {
                var names = [], rev = backend.endpoints.count
                for (var id in backend.endpointsById) {
                    var e = backend.endpointsById[id]
                    if (e.kind === "projection" && e.consoleImpact === true && (e.state === "Live" || e.state === "Starting" || e.state === "Suspended" || e.state === "Stale")) names.push(e.sourceEndpointName)
                }
                return names.join(", ")
            }
            visible: who !== ""
            text: "▲ LOCAL CONSOLE CHANGED ON " + who.toUpperCase(); bold: true; fg: Theme.textOnAccent; bg: Theme.warn
            anchors.verticalCenter: parent.verticalCenter
            Accessible.role: Accessible.AlertMessage; Accessible.name: "An active-only projection is changing the local console of " + who
        }
        Chip {
            anchors.verticalCenter: parent.verticalCenter
            // Mode first (mute all / follow focus / pinned), then what is audible; a focused endpoint whose
            // connection mode has no audio says so instead of looking silent.
            text: backend.audio.mutedAll ? "♪ all muted"
                : backend.audio.sourceName ? "♪ " + backend.audio.sourceName + (backend.audio.pinnedEndpointId === backend.audio.sourceEndpointId ? " (pinned)" : backend.audio.followFocus ? " (follows focus)" : "")
                : rail.focusedEp.audioSupport === "unsupported" ? "♪ " + (rail.focusedEp.name || "") + ": no audio in this mode"
                : "♪ none"
            fg: backend.audio.mutedAll || !backend.audio.sourceName ? Theme.textFaint : Theme.info
            Accessible.role: Accessible.StaticText
            Accessible.name: "Audio source: " + text
        }
        Chip {
            visible: backend.coreState === "connecting" || backend.coreState === "lost"
            text: backend.coreState === "lost" ? "\u25A0 CORE LOST \u00b7 reconnecting" : "\u25CB CONNECTING TO REMOTEWM-CORE"
            bold: true; fg: Theme.textOnAccent; bg: backend.coreState === "lost" ? Theme.danger : Theme.warn
            anchors.verticalCenter: parent.verticalCenter
            Accessible.role: Accessible.AlertMessage
            Accessible.name: text
        }
        Chip { visible: backend.coreState === "demo"; text: "DEMO BACKEND"; fg: Theme.warn; stroke: Theme.alpha(Theme.warn, 0.5); anchors.verticalCenter: parent.verticalCenter }
        Row {
            spacing: 4; anchors.verticalCenter: parent.verticalCenter
            Accessible.role: Accessible.StaticText
            Accessible.name: "Leader key: " + shell.leaderLabel + (shell.leaderPending ? ", waiting for a command key" : "")
            KeyCap { text: shell.leaderLabel; accent: shell.leaderPending; implicitHeight: 18 }
            Text { text: "Leader"; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs; anchors.verticalCenter: parent.verticalCenter }
        }
    }
}
