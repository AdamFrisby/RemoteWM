import QtQuick

// Endpoint inspector (§10.1). Two pages, switched with Tab:
//   Overview — identity/trust, connection (gateway, drive redirection, monitors), audio, capabilities with reasons
//   Virtual desktops / workspaces — UC-113: what the endpoint's companion enumerated, each with its §5.15 mode
//     label and where the information came from; "Publish as screen" (name, canonical size) with an explicit
//     confirmation for sources that change the endpoint's own console; stop / remove for defined projections.
// Keys arrive through handleKey (never QML focus). While the publish form is open every key belongs to it.
Rectangle {
    id: panel
    objectName: "inspectorPanel"
    property var ep: backend.endpointsById[shell.inspectorEndpointId] || ({})
    readonly property bool isProjection: ep.kind === "projection"
    property string page: "overview"          // "overview" | "desktops"
    property int selectedDesktop: 0
    readonly property var desktops: ep.virtualDesktops || []
    readonly property var dstatus: ep.desktopsStatus || ({})
    // ---- publish form ----
    property bool publishing: false
    property bool confirming: false           // second step for a source that changes the endpoint's console
    // A projection core holds "ready but inactive" (§14.8): attaching again changes the endpoint's console, so
    // R only opens this question and nothing is sent to core before the explicit Y.
    property bool attachConfirming: false
    property string pubName: ""
    property int pubSize: 2
    property bool pubViewOnly: false
    property int pubField: 0                  // 0 name, 1 size, 2 view-only
    readonly property var sizes: [[1280, 720], [1600, 900], [1920, 1080], [2560, 1440], [1024, 768]]
    visible: shell.inspectorOpen
    width: 460
    color: Theme.surface1
    Accessible.role: Accessible.Pane
    Accessible.name: "Endpoint inspector: " + (ep.name || "")
    onVisibleChanged: { selectedDesktop = 0; publishing = false; confirming = false; attachConfirming = false; page = "overview"; if (visible) load() }
    onEpChanged: {
        if (selectedDesktop >= desktops.length) selectedDesktop = Math.max(0, desktops.length - 1)
        if (attachConfirming && ep.needsConfirmation !== true) attachConfirming = false
    }
    function reconnect() {
        if (isProjection && ep.needsConfirmation === true) { attachConfirming = true; return }
        act("session.reconnect")
    }
    Connections { target: shell; function onUiChanged() { if (panel.visible) panel.load() } }

    function load() { if (ep.id && !isProjection) backend.refreshVirtualDesktops(ep.id, false) }
    function act(cmd, extra) {
        var args = { endpointId: ep.id }
        if (extra) for (var k in extra) args[k] = extra[k]
        return shell.invoke(cmd, args)
    }
    function usable(d) { return d && d.mode !== "Unsupported" && d.mode !== "Permission required" }
    function beginPublish() {
        var d = desktops[selectedDesktop]
        if (!d) return
        if (d.published) { shell.invoke("projection.stop", { projectionId: d.projectionId }); return }
        if (!usable(d)) { act("projection.publish", { desktopId: d.id }); return }   // core explains why not
        pubName = (ep.name || "") + " / " + d.name
        pubSize = 2; pubViewOnly = false; pubField = 0
        confirming = false; publishing = true
    }
    function submitPublish(confirmed) {
        var d = desktops[selectedDesktop]
        if (!d) { publishing = false; return }
        // Never substituted, never implied: a console-changing source is only published after the explicit Y.
        if (d.consoleImpact && !confirmed) { confirming = true; return }
        act("projection.publish", { desktopId: d.id, name: pubName, width: sizes[pubSize][0], height: sizes[pubSize][1],
                                    viewOnly: pubViewOnly, confirmed: confirmed === true })
        publishing = false; confirming = false
    }
    function handleKey(key, mods, text) {
        if (attachConfirming) {
            attachConfirming = false
            if (key === Qt.Key_Y) shell.invoke("projection.publish", { projectionId: ep.id, confirmed: true })
            return
        }
        if (confirming) {
            if (key === Qt.Key_Y) submitPublish(true)
            else confirming = false
            return
        }
        if (publishing) {
            if (key === Qt.Key_Escape) publishing = false
            else if (key === Qt.Key_Return || key === Qt.Key_Enter) submitPublish(false)
            else if (key === Qt.Key_Tab || key === Qt.Key_Down) pubField = (pubField + 1) % 3
            else if (key === Qt.Key_Backtab || key === Qt.Key_Up) pubField = (pubField + 2) % 3
            else if (pubField === 0) {
                if (key === Qt.Key_Backspace) pubName = pubName.slice(0, -1)
                else if (text.length === 1 && text.charCodeAt(0) >= 32 && pubName.length < 64) pubName += text
            } else if (pubField === 1) {
                if (key === Qt.Key_Left) pubSize = (pubSize + sizes.length - 1) % sizes.length
                else if (key === Qt.Key_Right || key === Qt.Key_Space) pubSize = (pubSize + 1) % sizes.length
            } else if (key === Qt.Key_Space || key === Qt.Key_Left || key === Qt.Key_Right) pubViewOnly = !pubViewOnly
            return
        }
        if (key === Qt.Key_Escape || key === Qt.Key_E) shell.closeTransient()
        else if (key === Qt.Key_Tab) page = page === "overview" && !isProjection ? "desktops" : "overview"
        else if (key === Qt.Key_I) shell.invoke("identity.review", { endpointId: ep.id })
        else if (key === Qt.Key_W) act("session.wake")
        else if (key === Qt.Key_R) reconnect()
        else if (key === Qt.Key_D) act("session.disconnect")
        else if (key === Qt.Key_A) act("audio.pin.toggle")
        else if (key === Qt.Key_M && !isProjection) act("endpoint.edit")
        else if (key === Qt.Key_C && !isProjection) act("companion.enrol")
        else if (isProjection) { if (key === Qt.Key_X) act("projection.remove") }
        else if (key === Qt.Key_G && page !== "desktops") page = "desktops"
        else if (page === "desktops") {
            if (key === Qt.Key_Down || key === Qt.Key_J) selectedDesktop = Math.min(desktops.length - 1, selectedDesktop + 1)
            else if (key === Qt.Key_Up || key === Qt.Key_K) selectedDesktop = Math.max(0, selectedDesktop - 1)
            else if (key === Qt.Key_G || key === Qt.Key_Return || key === Qt.Key_Enter) beginPublish()
            else if (key === Qt.Key_U) backend.refreshVirtualDesktops(ep.id, true)
            else if (key === Qt.Key_X && desktops[selectedDesktop] && desktops[selectedDesktop].projectionId !== "")
                shell.invoke("projection.remove", { projectionId: desktops[selectedDesktop].projectionId })
        }
    }
    function audioText() {
        if (!ep.audioAction) return ep.sessionId ? "—" : "no session"
        if (ep.audioSupport === "unsupported" || ep.audioAction === "unavailable")
            return "Unsupported — " + (ep.audioDetail || "Audio unavailable in this connection mode.")
        var why = { focused: "focused endpoint", pinned: "pinned", mixed: "in the mix", ducked: "ducked", background: "not focused",
                    user_muted: "muted by you", mute_all: "all audio muted", controller_locked: "controller locked" }[ep.audioReason] || ep.audioReason
        return (ep.audioAction === "play" ? "Playing" : "Muted") + " (" + why + ")" + (ep.audioPinned ? " · pinned" : "")
             + " · " + (ep.audioSupport === "companion_audio" ? "companion audio" : "protocol audio")
             + (ep.audioOutput === "no_audio_server" ? " · no local audio server" : ep.audioOutput === "not_built" ? " · built without audio output" : "")
    }
    function monitorsText() {
        var m = ep.monitors || []
        if (m.length === 0) return ""
        return m.map(function (x) { return x.w + "×" + x.h + (x.primary ? " primary" : "") + (x.scale && x.scale !== 100 ? " " + x.scale + "%" : "") }).join(", ")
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
        Text { width: 280; text: parent.v; color: parent.tone; font.family: Theme.mono; font.pixelSize: Theme.fSm; wrapMode: Text.WrapAnywhere }
    }
    component Tab: Rectangle {
        id: tab
        property string name: ""
        property string label: ""
        readonly property bool on: panel.page === name
        height: 24; width: tabText.implicitWidth + 20; radius: 4
        color: on ? Theme.surface3 : "transparent"; border.width: 1; border.color: on ? Theme.local : Theme.line
        Accessible.role: Accessible.PageTab; Accessible.name: label; Accessible.selected: on
        Accessible.onPressAction: panel.page = name
        Text { id: tabText; anchors.centerIn: parent; text: tab.label; color: tab.on ? Theme.text : Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fSm; font.bold: tab.on }
        MouseArea { anchors.fill: parent; onClicked: panel.page = tab.name }
    }

    Column {
        id: header
        x: Theme.s5; y: Theme.s5; width: parent.width - Theme.s5 * 2
        spacing: 6
        Row {
            spacing: 10
            Rectangle {
                width: 34; height: 34; radius: 6; color: panel.ep.colour || Theme.idle
                Text { anchors.centerIn: parent; text: panel.ep.slot > 0 ? panel.ep.slot : "·"; color: Theme.inkOn(parent.color); font.family: Theme.mono; font.pixelSize: Theme.fLg; font.bold: true }
            }
            Column {
                Text { width: header.width - 50; elide: Text.ElideRight; text: panel.ep.name || ""; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fLg; font.bold: true }
                Text { text: panel.isProjection ? "projection of " + (panel.ep.sourceEndpointName || "") + " · source " + (panel.ep.sourceName || "") : (panel.ep.alias || "") + " · " + Theme.osLabel(panel.ep.os) + " · host colour " + (panel.ep.colour || ""); color: Theme.textDim; font.family: Theme.mono; font.pixelSize: Theme.fXs }
            }
        }
        Row {
            spacing: 6; topPadding: 4
            Chip { text: (panel.ep.state || "").toUpperCase(); bold: true; fg: Theme.stateColor(panel.ep.state); stroke: Theme.alpha(Theme.stateColor(panel.ep.state), 0.6) }
            Chip { text: "Trust zone: " + Theme.zoneLabel(panel.ep.trustZone || ""); fg: panel.ep.protectedZone ? Theme.protectedZone : Theme.textDim; stroke: panel.ep.protectedZone ? Theme.protectedZone : "transparent" }
            Chip { visible: panel.ep.state === "Identity changed"; text: "IDENTITY NOT VERIFIED"; bold: true; fg: Theme.textOnAccent; bg: Theme.danger }
            Chip { visible: panel.isProjection && panel.ep.consoleImpact === true; text: "▲ CHANGES LOCAL CONSOLE"; bold: true; fg: Theme.textOnAccent; bg: Theme.warn }
        }
        Text { visible: panel.isProjection && (panel.ep.overlayText || "") !== "" && panel.ep.state !== "Live"; width: parent.width; wrapMode: Text.WordWrap; text: panel.ep.overlayText || ""; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fSm }
        Rectangle {
            visible: panel.attachConfirming
            width: parent.width; height: acol.implicitHeight + 16; radius: Theme.radius
            color: "#2A1F08"; border.width: 1; border.color: Theme.warn
            Accessible.role: Accessible.AlertMessage
            Accessible.name: "Confirm attaching the projection"
            Column {
                id: acol
                x: 10; y: 8; width: parent.width - 20; spacing: 4
                Text { width: parent.width; wrapMode: Text.WordWrap; text: "Attaching again switches the desktop shown on the endpoint's own console. Anyone at that machine will see the change. Nothing has been attached automatically."; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fSm }
                Row { spacing: 6; KeyCap { text: "Y"; accent: true } Text { text: "confirm and attach"; color: Theme.textDim; font.pixelSize: Theme.fSm; anchors.verticalCenter: parent.verticalCenter } KeyCap { text: "any other key" } Text { text: "cancel"; color: Theme.textDim; font.pixelSize: Theme.fSm; anchors.verticalCenter: parent.verticalCenter } }
            }
        }
        Text { visible: (panel.ep.stateDetail || "") !== ""; width: parent.width; wrapMode: Text.WordWrap; text: panel.ep.stateDetail || ""; color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fSm }
        Row {
            visible: !panel.isProjection
            spacing: 6; topPadding: 6
            Tab { name: "overview"; label: "Overview" }
            Tab { name: "desktops"; label: "Virtual desktops / workspaces" + (panel.desktops.length ? " · " + panel.desktops.length : "") }
            KeyCap { text: "Tab"; implicitHeight: 18; anchors.verticalCenter: parent.verticalCenter }
        }
    }

    // ---------------- Overview ----------------
    Column {
        visible: panel.page === "overview"
        x: Theme.s5; y: header.y + header.height + 4; width: parent.width - Theme.s5 * 2
        spacing: 5
        Row {
            visible: backend.identityPrompt.active === true && backend.identityPrompt.endpointId === panel.ep.id
            spacing: 6
            KeyCap { text: "I"; accent: true }
            Text { text: "review the presented server identity"; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fSm; anchors.verticalCenter: parent.verticalCenter }
        }

        SectionTitle { text: panel.isProjection ? "PROJECTION" : "CONNECTION" }
        KV { visible: !panel.isProjection; k: "Protocol"; v: panel.ep.protocol || "" }
        KV { visible: !panel.isProjection; k: "Mode"; v: (panel.ep.sessionModeLabel || "") + (panel.ep.sessionMode === "console" ? " — shows the endpoint's physical screen" : " — private remote session"); tone: panel.ep.sessionMode === "console" ? Theme.warn : Theme.text }
        KV { visible: panel.isProjection; k: "Source"; v: (panel.ep.sourceEndpointName || "") + " / " + (panel.ep.sourceName || "") }
        KV { visible: panel.isProjection; k: "Projection mode"; v: (panel.ep.modeLabel || "") + (panel.ep.provider ? " · " + panel.ep.provider : ""); tone: panel.ep.consoleImpact ? Theme.warn : Theme.text }
        KV { visible: panel.isProjection; k: "Input"; v: panel.ep.viewOnly ? "view only" : "keyboard and pointer go to the projected desktop only" }
        KV { visible: !panel.isProjection; k: "Address"; v: panel.ep.address || "" }
        KV { visible: (panel.ep.gateway || "") !== ""; k: "RDP gateway"; v: panel.ep.gateway || "" }
        KV { visible: !panel.isProjection; k: "Latency"; v: panel.ep.latencyMs >= 0 ? panel.ep.latencyMs + " ms (" + panel.ep.health + ")" : "—" }
        KV { k: "Remote size"; v: (panel.ep.remoteWidth || 0) + " × " + (panel.ep.remoteHeight || 0) }
        KV { visible: panel.monitorsText() !== ""; k: "Remote monitors"; v: panel.monitorsText() }
        KV { visible: (panel.ep.displayResult || "") !== ""; k: "Last resize"; v: panel.ep.displayResult || ""; tone: (panel.ep.displayResult || "").indexOf("not applied") === 0 ? Theme.warn : Theme.text }
        KV {
            visible: !panel.isProjection && panel.ep.protocol === "RDP"
            k: "Drive redirection"
            v: panel.ep.driveDirectory ? (panel.ep.driveReadOnly ? "read-only" : "read-write") + " · " + panel.ep.driveDirectory
               : panel.ep.driveMode === "off" || !panel.ep.driveMode ? "off" : (panel.ep.driveMode === "rw" ? "read-write" : "read-only") + " (applies on the next connect)"
        }

        SectionTitle { text: "AUDIO" }
        KV { k: "This endpoint"; v: panel.audioText(); tone: panel.ep.audioSupport === "unsupported" ? Theme.textDim : Theme.text }
        KV { k: "Policy"; v: backend.audio.mutedAll ? "mute all" : backend.audio.pinnedEndpointId ? "pinned endpoint plays" : backend.audio.mode === "mix" ? "mix" : "follows focus" }

        SectionTitle { visible: !panel.isProjection; text: "COMPANION" }
        KV {
            visible: !panel.isProjection
            k: "On this endpoint"
            v: panel.ep.hasCompanion ? (panel.ep.companionName || "enrolled") + ((panel.ep.companionScopes || []).length ? " · " + panel.ep.companionScopes.join(", ") : " · no scopes granted") : "none — projection and tunnelled seamless windows need one"
            tone: panel.ep.hasCompanion ? Theme.text : Theme.textDim
        }
        KV { visible: !panel.isProjection && (panel.ep.tierLabel || "") !== ""; k: "Tier"; v: (panel.ep.tierLabel || "") + (panel.ep.railState === "refused" || panel.ep.railState === "fallback" ? " · RemoteApp " + panel.ep.railState + (panel.ep.railDetail ? ": " + panel.ep.railDetail : "") : "") }
        KV { visible: !panel.isProjection && (panel.ep.tierUpgrade || "") !== ""; k: "With remotewm-host"; v: panel.ep.tierUpgrade || "" }
        KV { visible: !panel.isProjection && ((panel.ep.displayTransport || "") !== "" || panel.ep.streamAvailable === true); k: "Display"
             v: (panel.ep.displayTransport === "remotewm_stream" ? "RemoteWM stream" : panel.ep.displayTransport === "rdp" ? "RDP"
                 : panel.ep.displayTransport === "vnc" ? "VNC" : panel.ep.displayTransport === "agent_only" ? "remotewm-host windows"
                 : (panel.ep.displayTransport || (panel.ep.streamAvailable ? "RemoteWM stream available" : "")))
                + ((panel.ep.displayTransportDetail || "") !== "" ? " · " + panel.ep.displayTransportDetail : "") }
        KV { visible: !panel.isProjection && (panel.ep.seamlessMode || "") !== ""; k: "Seamless windows"; v: (panel.ep.seamlessMode || "").replace(/_/g, " ") + (panel.ep.seamlessDetail ? " · " + panel.ep.seamlessDetail : "") + (panel.ep.seamlessInput === "observer" ? " · view only (another controller owns input)" : panel.ep.seamlessInput === "unavailable" ? " · input unavailable" + (panel.ep.seamlessInputReason ? ": " + panel.ep.seamlessInputReason : "") : "") }

        SectionTitle { visible: !panel.isProjection; text: "CAPABILITIES" }
        Repeater {
            model: panel.isProjection ? [] : (panel.ep.capabilities || [])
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
        Flow {
            width: parent.width; spacing: 6; topPadding: 8
            KeyCap { text: "A"; implicitHeight: 18 } Text { text: "pin audio"; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs }
            KeyCap { visible: !panel.isProjection; text: "M"; implicitHeight: 18 } Text { visible: !panel.isProjection; text: "edit endpoint"; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs }
            KeyCap { visible: !panel.isProjection; text: "C"; implicitHeight: 18 } Text { visible: !panel.isProjection; text: "enrol companion"; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs }
            KeyCap { visible: !panel.isProjection; text: "G"; implicitHeight: 18 } Text { visible: !panel.isProjection; text: "virtual desktops"; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs }
            KeyCap { visible: panel.isProjection; text: "X"; implicitHeight: 18 } Text { visible: panel.isProjection; text: "remove this projection (the desktop on the endpoint is untouched)"; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs }
        }
    }

    // ---------------- Virtual desktops / workspaces ----------------
    Column {
        visible: panel.page === "desktops" && !panel.isProjection
        x: Theme.s5; y: header.y + header.height + 4; width: parent.width - Theme.s5 * 2
        spacing: 6
        SectionTitle { text: "VIRTUAL DESKTOPS / WORKSPACES" }
        // Provenance of the whole list: who enumerated, when, and whether this is a cached answer.
        Text {
            width: parent.width; wrapMode: Text.WordWrap
            color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fXs
            text: panel.dstatus.pending === true ? "Asking the endpoint's companion…"
                : panel.dstatus.queried !== true ? "Not queried yet"
                : (panel.dstatus.provider ? "Provider " + panel.dstatus.provider : "No provider")
                  + " · enumerated " + (panel.dstatus.observed || "never") + (panel.dstatus.fromCache ? " (cached answer)" : "")
                  + (panel.dstatus.projectPermission ? " · project permission " + panel.dstatus.projectPermission : "")
        }
        Text { visible: (panel.dstatus.error || "") !== ""; width: parent.width; wrapMode: Text.WordWrap; text: "Last enumeration failed: " + (panel.dstatus.error || "") + (panel.desktops.length ? " · showing the desktops seen before" : ""); color: Theme.warn; font.family: Theme.sans; font.pixelSize: Theme.fXs }
        Text {
            visible: panel.desktops.length === 0 && panel.dstatus.queried === true
            width: parent.width; wrapMode: Text.WordWrap
            text: (panel.dstatus.unsupportedReason || "") !== "" ? "Unsupported: " + panel.dstatus.unsupportedReason : "The companion reports no projectable desktops."
            color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fSm
        }
        Repeater {
            model: panel.desktops
            Rectangle {
                id: drow
                required property var modelData
                required property int index
                readonly property bool sel: index === panel.selectedDesktop
                readonly property bool usable: panel.usable(modelData)
                width: parent.width; height: dcol.implicitHeight + 14; radius: Theme.radius
                color: sel ? Theme.surface3 : Theme.surface0
                border.width: 1; border.color: sel ? Theme.local : Theme.line
                Accessible.role: Accessible.ListItem
                Accessible.name: modelData.name + ", projection mode " + modelData.mode + (modelData.published ? ", published" : "") + ". " + modelData.provenance
                MouseArea { anchors.fill: parent; onClicked: panel.selectedDesktop = drow.index }
                Column {
                    id: dcol
                    x: 10; y: 7; width: parent.width - 20; spacing: 3
                    Flow {
                        width: parent.width; spacing: 6
                        Text { text: drow.modelData.name; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fMd; font.bold: true }
                        Chip {
                            text: drow.modelData.mode; bold: true
                            fg: drow.modelData.mode === "Independent" || drow.modelData.mode === "Dedicated virtual output" ? Theme.live : drow.modelData.mode === "Active-only" ? Theme.warn : Theme.textFaint
                            stroke: Theme.alpha(fg, 0.5)
                        }
                        Chip { visible: drow.modelData.active === true; text: "ON THE CONSOLE NOW"; fg: Theme.textDim; stroke: Theme.line }
                        Chip { visible: drow.modelData.published === true; text: "PUBLISHED · " + (drow.modelData.projectionState || "").toUpperCase(); fg: Theme.textOnAccent; bg: drow.modelData.projectionState === "Live" ? Theme.live : Theme.warn; bold: true }
                        Chip { visible: drow.modelData.published !== true && (drow.modelData.projectionState || "") !== ""; text: "PROJECTION " + (drow.modelData.projectionState || "").toUpperCase(); fg: Theme.stateColor(drow.modelData.projectionState); stroke: Theme.alpha(Theme.stateColor(drow.modelData.projectionState), 0.6) }
                    }
                    Text { width: parent.width; wrapMode: Text.WordWrap; text: drow.modelData.provenance || ""; color: Theme.textFaint; font.family: Theme.mono; font.pixelSize: Theme.fXs }
                    Text { visible: (drow.modelData.note || "") !== ""; width: parent.width; wrapMode: Text.WordWrap; text: drow.modelData.note || ""; color: drow.modelData.consoleImpact ? Theme.warn : Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fXs }
                    Row {
                        visible: drow.sel && !panel.publishing
                        spacing: 6
                        KeyCap { text: "G"; implicitHeight: 18 }
                        Text { text: drow.modelData.published ? "stop projection (the desktop and its applications keep running)" : drow.usable ? "publish as screen…" : "cannot publish: " + drow.modelData.mode.toLowerCase(); color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fXs; anchors.verticalCenter: parent.verticalCenter }
                        KeyCap { visible: (drow.modelData.projectionId || "") !== "" && !drow.modelData.published; text: "X"; implicitHeight: 18 }
                        Text { visible: (drow.modelData.projectionId || "") !== "" && !drow.modelData.published; text: "remove"; color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fXs; anchors.verticalCenter: parent.verticalCenter }
                    }
                }
            }
        }

        // "Publish as screen": name + canonical size (+ view only). Enter publishes; nothing happens before that.
        Rectangle {
            visible: panel.publishing
            width: parent.width; height: pcol.implicitHeight + 20; radius: Theme.radius
            color: Theme.surface0; border.width: 1; border.color: Theme.local
            Accessible.role: Accessible.Dialog
            Accessible.name: "Publish as screen"
            Column {
                id: pcol
                x: 12; y: 10; width: parent.width - 24; spacing: 8
                Text { text: "PUBLISH AS SCREEN"; color: Theme.local; font.family: Theme.sans; font.pixelSize: Theme.fXs; font.bold: true; font.letterSpacing: 1.6 }
                Column {
                    width: parent.width; spacing: 3
                    Text { text: "NAME"; color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fXs; font.letterSpacing: 0.6 }
                    Rectangle {
                        width: parent.width; height: 30; radius: Theme.radius; color: Theme.surface1
                        border.width: panel.pubField === 0 ? 2 : 1; border.color: panel.pubField === 0 ? Theme.local : Theme.line
                        Accessible.role: Accessible.EditableText; Accessible.name: "Projection name: " + panel.pubName
                        Text { x: 10; anchors.verticalCenter: parent.verticalCenter; width: parent.width - 20; elide: Text.ElideLeft; text: panel.pubName + (panel.pubField === 0 ? "▏" : ""); color: Theme.text; font.family: Theme.mono; font.pixelSize: Theme.fMd }
                        MouseArea { anchors.fill: parent; onClicked: panel.pubField = 0 }
                    }
                }
                Row {
                    spacing: 18
                    Column {
                        spacing: 3
                        Text { text: "CANONICAL SIZE"; color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fXs; font.letterSpacing: 0.6 }
                        Rectangle {
                            width: 190; height: 30; radius: Theme.radius; color: Theme.surface1
                            border.width: panel.pubField === 1 ? 2 : 1; border.color: panel.pubField === 1 ? Theme.local : Theme.line
                            Accessible.role: Accessible.SpinBox; Accessible.name: "Canonical size " + panel.sizes[panel.pubSize][0] + " by " + panel.sizes[panel.pubSize][1]
                            Text { anchors.centerIn: parent; text: "◂  " + panel.sizes[panel.pubSize][0] + " × " + panel.sizes[panel.pubSize][1] + "  ▸"; color: Theme.text; font.family: Theme.mono; font.pixelSize: Theme.fMd }
                            MouseArea { anchors.fill: parent; onClicked: { panel.pubField = 1; panel.pubSize = (panel.pubSize + 1) % panel.sizes.length } }
                        }
                    }
                    Column {
                        spacing: 3
                        Text { text: "INPUT"; color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fXs; font.letterSpacing: 0.6 }
                        Rectangle {
                            width: 190; height: 30; radius: Theme.radius; color: Theme.surface1
                            border.width: panel.pubField === 2 ? 2 : 1; border.color: panel.pubField === 2 ? Theme.local : Theme.line
                            Accessible.role: Accessible.CheckBox; Accessible.name: "View only"; Accessible.checked: panel.pubViewOnly
                            Text { anchors.centerIn: parent; text: panel.pubViewOnly ? "view only" : "keyboard + pointer"; color: Theme.text; font.family: Theme.mono; font.pixelSize: Theme.fMd }
                            MouseArea { anchors.fill: parent; onClicked: { panel.pubField = 2; panel.pubViewOnly = !panel.pubViewOnly } }
                        }
                    }
                }
                Row {
                    spacing: 8
                    PillButton { text: "Publish as screen"; keyHint: "Enter"; tone: Theme.local; onActivated: panel.submitPublish(false) }
                    PillButton { text: "Cancel"; keyHint: "Esc"; onActivated: panel.publishing = false }
                    KeyCap { text: "Tab"; implicitHeight: 18; anchors.verticalCenter: parent.verticalCenter }
                    Text { text: "next · ← → change"; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs; anchors.verticalCenter: parent.verticalCenter }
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
                Text { width: parent.width; wrapMode: Text.WordWrap; text: "Active-only: publishing switches the desktop shown on the endpoint's own console. Anyone at that machine will see the change, and the tile will carry a console-impact marker for as long as it is published."; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fSm }
                Row { spacing: 6; KeyCap { text: "Y"; accent: true } Text { text: "confirm and publish"; color: Theme.textDim; font.pixelSize: Theme.fSm; anchors.verticalCenter: parent.verticalCenter } KeyCap { text: "any other key" } Text { text: "cancel"; color: Theme.textDim; font.pixelSize: Theme.fSm; anchors.verticalCenter: parent.verticalCenter } }
            }
        }
        Row {
            visible: !panel.publishing && !panel.confirming
            spacing: 6; topPadding: 4
            KeyCap { text: "↑ ↓"; implicitHeight: 18 } Text { text: "select"; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs; anchors.verticalCenter: parent.verticalCenter }
            KeyCap { text: "U"; implicitHeight: 18 } Text { text: "ask the endpoint again"; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs; anchors.verticalCenter: parent.verticalCenter }
            KeyCap { visible: !panel.ep.hasCompanion; text: "C"; implicitHeight: 18 } Text { visible: !panel.ep.hasCompanion; text: "enrol a companion"; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs; anchors.verticalCenter: parent.verticalCenter }
        }
    }

    Row {
        x: Theme.s5; anchors.bottom: parent.bottom; anchors.bottomMargin: Theme.s4; spacing: 8
        PillButton { visible: !panel.isProjection; text: "Wake"; keyHint: "W"; enabledLook: panel.ep.canWake === true && (panel.ep.state === "Sleeping" || panel.ep.state === "Offline"); onActivated: panel.act("session.wake") }
        PillButton { text: panel.isProjection ? (panel.ep.needsConfirmation === true ? "Confirm and attach…" : "Publish again") : "Connect"; keyHint: "R"; enabledLook: panel.isProjection ? panel.ep.state !== "Live" && panel.ep.state !== "Starting" : panel.ep.state !== "Live" && panel.ep.state !== "Sleeping" && panel.ep.state !== "Identity changed"; onActivated: panel.reconnect() }
        PillButton { text: panel.isProjection ? "Stop projection" : "Disconnect"; keyHint: "D"; enabledLook: panel.isProjection ? panel.ep.state === "Live" || panel.ep.state === "Starting" || panel.ep.state === "Suspended" || panel.ep.state === "Stale" : panel.ep.state === "Live" || panel.ep.state === "Reconnecting"; onActivated: panel.act("session.disconnect") }
        PillButton { text: "Close"; keyHint: "Esc"; onActivated: shell.closeTransient() }
    }
}
