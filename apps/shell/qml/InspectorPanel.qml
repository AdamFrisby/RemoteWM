import QtQuick

// Endpoint inspector (§10.1): identity/trust, connection mode, capabilities with reasons, virtual desktops
// with projection mode labels (§5.15) and wake/connect/disconnect actions.
Rectangle {
    id: panel
    property var ep: backend.endpointsById[shell.inspectorEndpointId] || ({})
    property int selectedDesktop: 0
    property bool confirming: false
    readonly property var desktops: ep.virtualDesktops || []
    visible: shell.inspectorOpen
    width: 460
    color: Theme.surface1
    Accessible.role: Accessible.Pane
    Accessible.name: "Endpoint inspector: " + (ep.name || "")
    onVisibleChanged: { selectedDesktop = 0; confirming = false }

    function act(cmd, extra) {
        var args = { endpointId: ep.id }
        if (extra) for (var k in extra) args[k] = extra[k]
        return backend.invokeCommand(cmd, args)
    }
    function publishSelected(confirmed) {
        var d = desktops[selectedDesktop]
        if (!d) return
        if (d.published) { backend.invokeCommand("projection.stop", { id: "proj-" + d.id }); return }
        if (d.mode === "Active-only" && !confirmed) { confirming = true; return }
        confirming = false
        act("projection.publish", { desktopId: d.id, confirmed: confirmed === true })
    }
    function handleKey(key, mods, text) {
        if (confirming) {
            if (key === Qt.Key_Y) publishSelected(true)
            else confirming = false
            return
        }
        if (key === Qt.Key_Escape || key === Qt.Key_E) shell.closeTransient()
        else if (key === Qt.Key_I) shell.invoke("view.identity.review")
        else if (key === Qt.Key_W) act("endpoint.wake")
        else if (key === Qt.Key_R) act("endpoint.connect")
        else if (key === Qt.Key_D) act("endpoint.disconnect")
        else if (key === Qt.Key_Down || key === Qt.Key_J) selectedDesktop = Math.min(desktops.length - 1, selectedDesktop + 1)
        else if (key === Qt.Key_Up || key === Qt.Key_K) selectedDesktop = Math.max(0, selectedDesktop - 1)
        else if (key === Qt.Key_G || key === Qt.Key_Return || key === Qt.Key_Enter) publishSelected(false)
    }

    Rectangle { width: 1; height: parent.height; color: Theme.lineStrong }
    Rectangle { width: parent.width; height: 4; color: panel.ep.colour || Theme.idle }
    MouseArea { anchors.fill: parent; acceptedButtons: Qt.AllButtons; onWheel: (w) => w.accepted = true }

    component SectionTitle: Text { color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs; font.bold: true; font.letterSpacing: 1.6; topPadding: 10 }
    component KV: Row {
        property string k: ""
        property string v: ""
        property color tone: Theme.text
        spacing: 0
        Text { width: 130; text: parent.k; color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fSm }
        Text { width: 280; text: parent.v; color: parent.tone; font.family: Theme.mono; font.pixelSize: Theme.fSm; wrapMode: Text.WordWrap }
    }

    Column {
        x: Theme.s5; y: Theme.s5; width: parent.width - Theme.s5 * 2
        spacing: 6
        Row {
            spacing: 10
            Rectangle {
                width: 34; height: 34; radius: 6; color: panel.ep.colour || Theme.idle
                Text { anchors.centerIn: parent; text: panel.ep.slot > 0 ? panel.ep.slot : "·"; color: Theme.textOnAccent; font.family: Theme.mono; font.pixelSize: Theme.fLg; font.bold: true }
            }
            Column {
                Text { text: panel.ep.name || ""; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fLg; font.bold: true }
                Text { text: (panel.ep.alias || "") + " · " + Theme.osLabel(panel.ep.os) + " · host colour " + (panel.ep.colour || ""); color: Theme.textDim; font.family: Theme.mono; font.pixelSize: Theme.fXs }
            }
        }
        Row {
            spacing: 6; topPadding: 4
            Chip { text: (panel.ep.state || "").toUpperCase(); bold: true; fg: Theme.stateColor(panel.ep.state); stroke: Theme.alpha(Theme.stateColor(panel.ep.state), 0.6) }
            Chip { text: "Trust zone: " + Theme.zoneLabel(panel.ep.trustZone || ""); fg: panel.ep.protectedZone ? Theme.protectedZone : Theme.textDim; stroke: panel.ep.protectedZone ? Theme.protectedZone : "transparent" }
            Chip { visible: panel.ep.state === "Identity changed"; text: "IDENTITY NOT VERIFIED"; bold: true; fg: Theme.textOnAccent; bg: Theme.danger }
        }
        Row {
            visible: backend.identityPrompt.active === true && backend.identityPrompt.endpointId === panel.ep.id
            spacing: 6
            KeyCap { text: "I"; accent: true }
            Text { text: "review the presented server identity"; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fSm; anchors.verticalCenter: parent.verticalCenter }
        }
        Text { visible: (panel.ep.stateDetail || "") !== ""; width: parent.width; wrapMode: Text.WordWrap; text: panel.ep.stateDetail || ""; color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fSm }

        SectionTitle { text: "CONNECTION" }
        KV { k: "Protocol"; v: panel.ep.protocol || "" }
        KV { k: "Mode"; v: (panel.ep.sessionModeLabel || "") + (panel.ep.sessionMode === "console" ? " — shows the endpoint's physical screen" : " — private remote session"); tone: panel.ep.sessionMode === "console" ? Theme.warn : Theme.text }
        KV { k: "Address"; v: panel.ep.address || "" }
        KV { k: "Latency"; v: panel.ep.latencyMs >= 0 ? panel.ep.latencyMs + " ms (" + panel.ep.health + ")" : "—" }
        KV { k: "Remote size"; v: (panel.ep.remoteWidth || 0) + " × " + (panel.ep.remoteHeight || 0) }

        SectionTitle { text: "CAPABILITIES" }
        Repeater {
            model: panel.ep.capabilities || []
            Column {
                required property var modelData
                width: parent.width
                Accessible.role: Accessible.StaticText
                Accessible.name: modelData.label + (modelData.supported ? ": supported" : ": not supported. " + modelData.reason)
                Row {
                    spacing: 8
                    Text { width: 14; text: modelData.supported ? "✓" : "✕"; color: modelData.supported ? Theme.live : Theme.textFaint; font.pixelSize: Theme.fSm; font.bold: true }
                    Text { text: modelData.label; color: modelData.supported ? Theme.text : Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fSm }
                }
                Text { visible: !modelData.supported; x: 22; width: parent.width - 22; wrapMode: Text.WordWrap; text: modelData.reason; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs }
            }
        }

        SectionTitle { text: "VIRTUAL DESKTOPS / WORKSPACES" }
        Text { visible: panel.desktops.length === 0; width: parent.width; wrapMode: Text.WordWrap; text: "This endpoint mode reports no projectable desktops."; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fSm }
        Repeater {
            model: panel.desktops
            Rectangle {
                required property var modelData
                required property int index
                readonly property bool sel: index === panel.selectedDesktop
                readonly property bool usable: modelData.mode !== "Unsupported" && modelData.mode !== "Permission required"
                width: parent.width; height: dcol.implicitHeight + 14; radius: Theme.radius
                color: sel ? Theme.surface3 : Theme.surface0
                border.width: 1; border.color: sel ? Theme.local : Theme.line
                Accessible.role: Accessible.ListItem
                Accessible.name: modelData.name + ", projection mode " + modelData.mode + (modelData.published ? ", published" : "")
                Column {
                    id: dcol
                    x: 10; y: 7; width: parent.width - 20; spacing: 3
                    Row {
                        spacing: 8
                        Text { text: modelData.name; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fMd; font.bold: true }
                        Chip {
                            text: modelData.mode; bold: true
                            fg: modelData.mode === "Independent" || modelData.mode === "Dedicated virtual output" ? Theme.live : modelData.mode === "Active-only" ? Theme.warn : Theme.textFaint
                            stroke: Theme.alpha(fg, 0.5)
                        }
                        Chip { visible: modelData.published; text: "PUBLISHED"; fg: Theme.textOnAccent; bg: Theme.live; bold: true }
                    }
                    Text { visible: modelData.note !== ""; width: parent.width; wrapMode: Text.WordWrap; text: modelData.note; color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fXs }
                    Row {
                        visible: parent.parent.sel
                        spacing: 6
                        KeyCap { text: "G"; implicitHeight: 18 }
                        Text { text: modelData.published ? "stop projection (applications keep running)" : parent.parent.parent.usable ? "publish as screen" : "cannot publish: " + modelData.mode.toLowerCase(); color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fXs; anchors.verticalCenter: parent.verticalCenter }
                    }
                }
            }
        }
        Rectangle {
            visible: panel.confirming
            width: parent.width; height: ccol.implicitHeight + 16; radius: Theme.radius
            color: "#2A1F08"; border.width: 1; border.color: Theme.warn
            Accessible.role: Accessible.AlertMessage
            Accessible.name: "Confirm active-only projection"
            Column {
                id: ccol
                x: 10; y: 8; width: parent.width - 20; spacing: 4
                Text { width: parent.width; wrapMode: Text.WordWrap; text: "Active-only: publishing switches the desktop shown on the endpoint's own console. Anyone at that machine will see the change."; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fSm }
                Row { spacing: 6; KeyCap { text: "Y"; accent: true } Text { text: "confirm"; color: Theme.textDim; font.pixelSize: Theme.fSm; anchors.verticalCenter: parent.verticalCenter } KeyCap { text: "any other key" } Text { text: "cancel"; color: Theme.textDim; font.pixelSize: Theme.fSm; anchors.verticalCenter: parent.verticalCenter } }
            }
        }
    }

    Row {
        x: Theme.s5; anchors.bottom: parent.bottom; anchors.bottomMargin: Theme.s4; spacing: 8
        PillButton { text: "Wake"; keyHint: "W"; enabledLook: panel.ep.canWake === true && (panel.ep.state === "Sleeping" || panel.ep.state === "Offline"); onActivated: panel.act("endpoint.wake") }
        PillButton { text: "Connect"; keyHint: "R"; enabledLook: panel.ep.state !== "Live" && panel.ep.state !== "Sleeping" && panel.ep.state !== "Identity changed"; onActivated: panel.act("endpoint.connect") }
        PillButton { text: "Disconnect"; keyHint: "D"; enabledLook: panel.ep.state === "Live" || panel.ep.state === "Reconnecting"; onActivated: panel.act("endpoint.disconnect") }
        PillButton { text: "Close"; keyHint: "Esc"; onActivated: shell.closeTransient() }
    }
}
