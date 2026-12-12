import QtQuick

// Add / edit endpoint form (shell.editEndpointId names the endpoint being edited). The passwords never leave
// their TextInputs except in the single submitSecret() calls, after which the fields are cleared; they are not
// copied into any QML property or model. When editing, an empty password keeps the stored credential.
Item {
    id: dialog
    visible: shell.addEndpointOpen
    property string protocol: "RDP"
    property string sessionMode: "session"
    property string trustZone: "work"
    property string drive: "off"              // RDP drive redirection: off | ro | rw (§16.6)
    property string encryption: "required"    // VNC: required | allow (classic VNC auth / Apple auth to a Mac)
    property string companionId: ""           // companion running ON the endpoint ("" = none)
    property string editId: ""
    property bool loading: false
    property bool advanced: false
    readonly property bool editing: editId !== ""
    readonly property bool rdp: protocol === "RDP"
    readonly property bool nativeHost: protocol === "Host"
    property string hostView: "apps"
    property bool enrolling: false
    readonly property bool canDiscover: visible && nativeHost && !selectedHost && !enrolling
    onCanDiscoverChanged: if (!canDiscover && backend.listeningForHosts) backend.listenForHosts(false)
    property string status: ""
    readonly property var selectedHost: (backend.companions || []).find(c => c.id === companionId)
    readonly property var companionOptions: {
        var out = [["", "None"]], list = backend.companions || []
        for (var i = 0; i < list.length && i < 4; ++i) out.push([list[i].id, list[i].name])
        return out
    }
    onVisibleChanged: {
        if (visible) { load(); nameField.input.forceActiveFocus() }
        else { secretField.input.clear(); gwSecretField.input.clear(); codeField.input.clear(); enrolling = false }
    }
    onProtocolChanged: if (!loading) {
        portField.text = protocol === "RDP" ? "3389" : protocol === "Host" ? "47810" : "5900"
        codeField.input.clear()
        companionId = ""
        status = ""
        enrolling = false
    }
    Connections {
        target: backend
        function onEnrolStateChanged() {
            if (!dialog.enrolling) return
            const s = backend.enrolState
            dialog.status = s.message || ""
            if (s.state !== "busy") {
                dialog.enrolling = false
                if (s.state === "ok") dialog.companionId = s.companionId
            }
        }
    }
    function enrol() {
        if (enrolling || !nativeHost) return
        const host = hostField.text.trim()
        const port = Number(portField.text)
        if (!host || !Number.isInteger(port) || port < 1 || port > 65535 || !codeField.input.text.length) {
            status = "Enter a host, port and one-time code."
            return
        }
        const address = (host.includes(":") && !host.startsWith("[") ? "[" + host + "]" : host) + ":" + port
        let scopes = ["health"]
        if (hostView !== "desktop") scopes.push("seamless")
        if (hostView !== "apps") scopes.push("stream")
        enrolling = true
        backend.enrolCompanion({name: nameField.text.trim() || host, address: address, scopes: scopes},
                               codeField.input.text)
        codeField.input.clear()
    }

    property string clipboardPolicy: "zone"
    function load() {
        loading = true
        status = ""
        backend.refreshCompanions()
        editId = shell.editEndpointId
        advanced = editing
        var s = editing ? backend.endpointSpec(editId) : ({})
        nameField.text = s.name || ""; hostField.text = s.host || ""; userField.text = s.username || ""; macField.text = s.wolMac || ""
        protocol = s.protocol || "RDP"; sessionMode = s.sessionMode || "session"; trustZone = s.trustZone || "work"
        hostView = s.hostView || "apps"
        clipboardPolicy = s.clipboard || settings.newEndpointClipboard || "zone"
        if (nativeHost) hostField.text = ""
        portField.text = s.port > 0 ? String(s.port) : (rdp ? "3389" : nativeHost ? "47810" : "5900")
        drive = s.driveRedirection || "off"; companionId = s.companionId || ""; encryption = s.allowUnencrypted ? "allow" : "required"
        gwHostField.text = s.gatewayHost || ""; gwPortField.text = s.gatewayPort > 0 ? String(s.gatewayPort) : ""
        gwUserField.text = s.gatewayUsername || ""; gwDomainField.text = s.gatewayDomain || ""
        secretField.input.clear(); gwSecretField.input.clear()
        loading = false
    }
    function submit() {
        if (nativeHost && !selectedHost) {
            if (companionId === "") enrol()
            return
        }
        var spec = { clipboard: clipboardPolicy, hostView: hostView, name: nameField.text.trim() || (nativeHost && selectedHost ? selectedHost.name : hostField.text.trim()), protocol: protocol, host: hostField.text, port: parseInt(portField.text),
                     username: nativeHost ? "" : userField.text, sessionMode: sessionMode, wolMac: macField.text, trustZone: trustZone,
                     driveRedirection: rdp ? drive : "off", companionId: companionId,
                     allowUnencrypted: !rdp && encryption === "allow",
                     gatewayHost: rdp ? gwHostField.text : "", gatewayPort: parseInt(gwPortField.text) || 0,
                     gatewayUsername: gwUserField.text, gatewayDomain: gwDomainField.text }
        if (editing) spec.id = editId
        var requestId = backend.addEndpoint(spec)
        if (requestId === "") return               // validation failed; toast explains, form stays open
        // The gateway has its own credential; it is never "the same password" by default (UC-110).
        if (rdp && gwSecretField.input.text !== "") backend.submitSecret(requestId + "#gateway", gwSecretField.input.text)
        backend.submitSecret(requestId, nativeHost ? "" : secretField.input.text)
        secretField.input.clear(); gwSecretField.input.clear()
        nameField.text = ""; hostField.text = ""; userField.text = ""; macField.text = ""
        gwHostField.text = ""; gwPortField.text = ""; gwUserField.text = ""; gwDomainField.text = ""
        shell.closeTransient()
    }

    component Segmented: Column {
        id: seg
        property string label: ""
        property var options: []     // [[value, text], ...]
        property string value: ""
        signal picked(string v)
        spacing: 4
        Text { text: seg.label; color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fXs; font.letterSpacing: 0.6; font.capitalization: Font.AllUppercase }
        Rectangle {
            id: segBox
            width: segRow.implicitWidth + 6; height: 32; radius: Theme.radius
            color: Theme.surface0
            border.width: activeFocus ? 2 : 1; border.color: activeFocus ? Theme.local : Theme.line
            activeFocusOnTab: true
            Accessible.role: Accessible.ComboBox
            Accessible.name: seg.label + ": " + seg.value
            function step(d) {
                for (var i = 0; i < seg.options.length; ++i)
                    if (seg.options[i][0] === seg.value) { seg.picked(seg.options[(i + d + seg.options.length) % seg.options.length][0]); return }
            }
            Keys.onLeftPressed: step(-1)
            Keys.onRightPressed: step(1)
            Keys.onSpacePressed: step(1)
            Keys.onReturnPressed: dialog.submit()
            Row {
                id: segRow
                x: 3; anchors.verticalCenter: parent.verticalCenter; spacing: 2
                Repeater {
                    model: seg.options
                    Rectangle {
                        required property var modelData
                        readonly property bool on: modelData[0] === seg.value
                        height: 26; width: st.implicitWidth + 20; radius: 4
                        color: on ? Theme.surface3 : "transparent"
                        border.width: on ? 1 : 0; border.color: Theme.lineStrong
                        Accessible.role: Accessible.RadioButton
                        Accessible.name: seg.label + ": " + modelData[1]
                        Accessible.checked: on
                        Accessible.onPressAction: seg.picked(modelData[0])
                        Text { id: st; anchors.centerIn: parent; text: modelData[1]; color: parent.on ? Theme.text : Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fSm; font.bold: parent.on }
                        MouseArea { anchors.fill: parent; onClicked: { segBox.forceActiveFocus(); seg.picked(modelData[0]) } }
                    }
                }
            }
        }
    }

    Rectangle { anchors.fill: parent; color: Theme.scrim; MouseArea { anchors.fill: parent } }
    Rectangle {
        anchors.centerIn: parent
        width: Math.min(680, parent.width - 12); height: Math.min(form.implicitHeight + 150, parent.height - 16)
        radius: Theme.radiusLg; color: Theme.surface1; border.width: 1; border.color: Theme.lineStrong
        Accessible.role: Accessible.Dialog
        Accessible.name: dialog.editing ? "Edit endpoint" : "Add endpoint"
        Text { x: 28; y: 22; text: dialog.editing ? "Edit endpoint" : "Add endpoint"; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fXl; font.bold: true }
        Flickable {
            x: 28; y: 66; width: parent.width - 56; height: parent.height - 140
            contentHeight: form.implicitHeight; contentWidth: Math.max(614, width); clip: true
            boundsBehavior: Flickable.StopAtBounds
        Column {
            id: form
            width: parent.width; spacing: 14
            Row {
                spacing: 14
                Field { id: nameField; width: 330; label: "Name"; placeholder: "Build server"; onAccepted: dialog.submit() }
                Segmented { label: "Protocol"; options: dialog.editing ? (dialog.nativeHost ? [["Host", "RemoteWM Host"]] : [["RDP", "RDP"], ["VNC", "VNC"]]) : [["RDP", "RDP"], ["VNC", "VNC"], ["Host", "RemoteWM Host"]]; value: dialog.protocol; onPicked: (v) => dialog.protocol = v }
            }
            Segmented {
                visible: dialog.nativeHost; label: "Show on connection"
                options: [["apps", "Application windows"], ["desktop", "Desktop"], ["both", "Both"]]
                value: dialog.hostView; onPicked: (v) => dialog.hostView = v
            }
            ListView {
                visible: dialog.nativeHost && count > 0
                width: parent.width; height: Math.min(count, 3) * 34
                clip: true; model: backend.companions
                delegate: Rectangle {
                    required property var modelData
                    width: ListView.view.width; height: 34; radius: Theme.radius
                    color: dialog.companionId === modelData.id ? Theme.surface3 : Theme.surface0
                    Text {
                        x: 8; anchors.verticalCenter: parent.verticalCenter; width: parent.width - 16
                        font.family: Theme.sans; font.pixelSize: Theme.fSm; elide: Text.ElideRight
                        color: dialog.companionId === modelData.id ? Theme.local : Theme.text
                        textFormat: Text.PlainText
                        text: modelData.name + "  ·  " + modelData.address + "  ·  " + modelData.scopes.join(", ")
                    }
                    MouseArea {
                        anchors.fill: parent; enabled: !dialog.enrolling
                        onClicked: {
                            dialog.companionId = modelData.id
                            if (!nameField.text.trim()) nameField.text = modelData.name
                            codeField.input.clear()
                            dialog.status = ""
                        }
                    }
                }
            }
            PillButton {
                visible: dialog.nativeHost && !!dialog.selectedHost
                text: "Enrol another Host"
                onActivated: { dialog.companionId = ""; dialog.status = "" }
            }
            Column {
                visible: dialog.canDiscover; spacing: 5; width: parent.width
                PillButton {
                    text: backend.listeningForHosts ? "Stop listening" : "Find nearby Hosts"
                    onActivated: {
                        if (!backend.listenForHosts(!backend.listeningForHosts))
                            dialog.status = "Could not listen for Hosts. Enter an address below."
                        else dialog.status = ""
                    }
                }
                Text {
                    visible: backend.listeningForHosts; width: parent.width; wrapMode: Text.WordWrap
                    color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fSm
                    text: "Listening for 30 seconds. On the Host, select Show code and announce on LAN. Verify the address before enrolling."
                }
                Repeater {
                    model: backend.nearbyHosts || []
                    PillButton {
                        required property var modelData
                        text: "Use " + modelData.address + ":" + modelData.port
                        onActivated: {
                            hostField.text = modelData.address
                            portField.text = String(modelData.port)
                            codeField.input.clear()
                            backend.listenForHosts(false)
                            codeField.input.forceActiveFocus()
                        }
                    }
                }
            }
            Row {
                visible: !dialog.nativeHost || !dialog.selectedHost
                spacing: 14
                Field { id: hostField; width: 330; label: "Host"; placeholder: "host.lan or 192.0.2.10"; onAccepted: dialog.submit() }
                Field { id: portField; visible: !dialog.nativeHost || dialog.advanced || text !== "47810"; width: 90; label: "Port"; text: "3389"; validator: IntValidator { bottom: 1; top: 65535 }
                    onAccepted: dialog.submit() }
            }
            Row {
                visible: dialog.nativeHost && !dialog.selectedHost
                spacing: 14
                Field { id: codeField; width: 330; label: "Host one-time enrolment code"; secret: true; onAccepted: dialog.enrol() }
                PillButton {
                    text: dialog.enrolling ? "Connecting…" : "Test and enrol"
                    enabled: !dialog.enrolling; anchors.bottom: parent.bottom; onActivated: dialog.enrol()
                }
            }
            Text {
                visible: dialog.nativeHost && text.length > 0
                width: parent.width; wrapMode: Text.Wrap; color: Theme.textDim; textFormat: Text.PlainText
                font.family: Theme.sans; font.pixelSize: Theme.fSm
                text: dialog.status || (dialog.selectedHost ? dialog.selectedHost.name + "  ·  " + dialog.selectedHost.address : "")
            }
            Row {
                visible: !dialog.nativeHost
                spacing: 14
                Field { id: userField; width: 270; label: "Username"; placeholder: dialog.rdp ? "optional" : "macOS: the account name"; onAccepted: dialog.submit() }
                Field { id: secretField; width: 320; label: dialog.editing ? "Password (empty = keep the stored one)" : "Password (sent once to the vault)"; secret: true; onAccepted: dialog.submit() }
            }
            Row {
                spacing: 14
                Segmented { visible: !dialog.nativeHost; label: "Session mode"; options: [["session", "Session"], ["console", "Console mirror"]]; value: dialog.sessionMode; onPicked: (v) => dialog.sessionMode = v }
                Segmented { visible: dialog.nativeHost && dialog.hostView !== "desktop"; label: "Clipboard"
                    options: [["zone", "Default"], ["on", "On"], ["off", "Off"]]
                    value: dialog.clipboardPolicy; onPicked: (v) => dialog.clipboardPolicy = v }
                Segmented { label: "Trust zone"; options: [["personal", "Personal"], ["work", "Work"], ["production", "▲ Production"]]; value: dialog.trustZone; onPicked: (v) => dialog.trustZone = v }
            }
            Text {
                width: parent.width; visible: dialog.nativeHost && dialog.hostView !== "desktop"
                color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fSm; wrapMode: Text.Wrap
                text: "To share clipboard or desktop sound, also enable sharing in the Windows Host tray menu after connecting."
            }
            PillButton {
                visible: dialog.nativeHost
                text: dialog.advanced ? "Hide advanced options" : "Advanced options · port and Wake-on-LAN"
                onActivated: dialog.advanced = !dialog.advanced
            }
            Row {
                visible: !dialog.nativeHost || dialog.advanced
                spacing: 14
                Field { id: macField; width: 270; label: "Wake-on-LAN MAC"; placeholder: "optional · 00:11:22:33:44:55"; onAccepted: dialog.submit() }
                Segmented { visible: !dialog.nativeHost; label: "Companion on this endpoint"; options: dialog.companionOptions; value: dialog.companionId; onPicked: (v) => dialog.companionId = v }
            }
            // ---- VNC only: encryption. A Mac (Screen Sharing) authenticates with its account name and login password
            // (Apple auth, not a VNC password); that protects the password only, the session is not encrypted. ----
            Row {
                visible: dialog.protocol === "VNC"
                spacing: 14
                Segmented { label: "Encryption"; options: [["required", "Required"], ["allow", "Allow unencrypted (Mac / trusted LAN)"]]; value: dialog.encryption; onPicked: (v) => dialog.encryption = v }
            }
            Text {
                visible: dialog.protocol === "VNC" && dialog.encryption === "allow"
                width: parent.width; wrapMode: Text.WordWrap
                text: "macOS Screen Sharing: Username is the Mac account name and Password its login password (not a VNC password). Apple authentication protects only the password: the session itself is not encrypted, so use it on a trusted network or a tunnel."
                color: Theme.warn; font.family: Theme.sans; font.pixelSize: Theme.fXs
            }
            // ---- RDP only: gateway (UC-110) and drive redirection (§16.6) ----
            Text { visible: dialog.rdp; text: "RDP GATEWAY · optional"; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs; font.bold: true; font.letterSpacing: 1.6 }
            Row {
                visible: dialog.rdp
                spacing: 14
                Field { id: gwHostField; width: 330; label: "Gateway host"; placeholder: "rdgw.example.com"; onAccepted: dialog.submit() }
                Field { id: gwPortField; width: 90; label: "Port"; placeholder: "443"; validator: IntValidator { bottom: 1; top: 65535 }
                    onAccepted: dialog.submit() }
            }
            Row {
                visible: dialog.rdp && gwHostField.text !== ""
                spacing: 14
                Field { id: gwUserField; width: 180; label: "Gateway user"; placeholder: "empty = endpoint user"; onAccepted: dialog.submit() }
                Field { id: gwDomainField; width: 136; label: "Domain"; placeholder: "optional"; onAccepted: dialog.submit() }
                Field { id: gwSecretField; width: 260; label: "Gateway password (own vault entry)"; secret: true; onAccepted: dialog.submit() }
            }
            Text {
                visible: dialog.rdp && gwHostField.text !== ""
                width: parent.width; wrapMode: Text.WordWrap
                text: "The gateway's certificate is reviewed and pinned separately from the endpoint's. The gateway password is its own credential."
                color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fXs
            }
            Row {
                visible: dialog.rdp
                spacing: 14
                Segmented { label: "Drive redirection"; options: [["off", "Off"], ["ro", "Read-only"], ["rw", "Read-write"]]; value: dialog.drive; onPicked: (v) => dialog.drive = v }
                Text {
                    width: 330; wrapMode: Text.WordWrap; anchors.bottom: parent.bottom
                    text: dialog.drive === "off" ? "No local folder is visible to the remote session."
                        : "Redirects only remotewm-core's per-endpoint transfer folder, never your home directory." + (dialog.trustZone === "production" ? " In the production zone it is always read-only." : "")
                    color: dialog.drive === "rw" ? Theme.warn : Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fXs
                }
            }
            Text {
                width: parent.width; wrapMode: Text.WordWrap
                text: dialog.nativeHost ? "People at the Host can see your actions. For app windows, enable clipboard or sound sharing in the Host tray after connecting."
                     : dialog.sessionMode === "console" ? "Console mirror shows and controls the endpoint's physical screen. People at that machine see what you do."
                                                       : "Session opens a private remote session that keeps running when you disconnect."
                color: dialog.sessionMode === "console" ? Theme.warn : Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fSm
            }
        }
        }
        Row {
            anchors.right: parent.right; anchors.rightMargin: 28; anchors.bottom: parent.bottom; anchors.bottomMargin: 20; spacing: 8
            PillButton { text: "Cancel"; keyHint: "Esc"; onActivated: shell.closeTransient() }
            PillButton { enabledLook: !dialog.nativeHost || !!dialog.selectedHost; text: dialog.editing ? "Save endpoint" : dialog.nativeHost ? "Add and connect" : "Add endpoint"; keyHint: "Enter"; tone: Theme.local; onActivated: dialog.submit() }
        }
        Row {
            x: 28; anchors.bottom: parent.bottom; anchors.bottomMargin: 26; spacing: 5
            KeyCap { text: "Tab"; implicitHeight: 18 }
            Text { text: "next field"; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs; anchors.verticalCenter: parent.verticalCenter }
            KeyCap { text: "← →"; implicitHeight: 18 }
            Text { text: "change option"; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs; anchors.verticalCenter: parent.verticalCenter }
        }
    }
}
