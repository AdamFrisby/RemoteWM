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
    readonly property bool editing: editId !== ""
    readonly property bool rdp: protocol === "RDP"
    readonly property var companionOptions: {
        var out = [["", "None"]], list = backend.companions || []
        for (var i = 0; i < list.length && i < 4; ++i) out.push([list[i].id, list[i].name])
        return out
    }
    onVisibleChanged: {
        if (visible) { load(); nameField.input.forceActiveFocus() }
        else { secretField.input.clear(); gwSecretField.input.clear() }
    }
    onProtocolChanged: if (!loading) portField.text = protocol === "RDP" ? "3389" : "5900"

    function load() {
        loading = true
        editId = shell.editEndpointId
        var s = editing ? backend.endpointSpec(editId) : ({})
        nameField.text = s.name || ""; hostField.text = s.host || ""; userField.text = s.username || ""; macField.text = s.wolMac || ""
        protocol = s.protocol || "RDP"; sessionMode = s.sessionMode || "session"; trustZone = s.trustZone || "work"
        portField.text = s.port > 0 ? String(s.port) : (protocol === "RDP" ? "3389" : "5900")
        drive = s.driveRedirection || "off"; companionId = s.companionId || ""; encryption = s.allowUnencrypted ? "allow" : "required"
        gwHostField.text = s.gatewayHost || ""; gwPortField.text = s.gatewayPort > 0 ? String(s.gatewayPort) : ""
        gwUserField.text = s.gatewayUsername || ""; gwDomainField.text = s.gatewayDomain || ""
        secretField.input.clear(); gwSecretField.input.clear()
        loading = false
    }
    function submit() {
        var spec = { name: nameField.text, protocol: protocol, host: hostField.text, port: parseInt(portField.text),
                     username: userField.text, sessionMode: sessionMode, wolMac: macField.text, trustZone: trustZone,
                     driveRedirection: rdp ? drive : "off", companionId: companionId,
                     allowUnencrypted: !rdp && encryption === "allow",
                     gatewayHost: rdp ? gwHostField.text : "", gatewayPort: parseInt(gwPortField.text) || 0,
                     gatewayUsername: gwUserField.text, gatewayDomain: gwDomainField.text }
        if (editing) spec.id = editId
        var requestId = backend.addEndpoint(spec)
        if (requestId === "") return               // validation failed; toast explains, form stays open
        // The gateway has its own credential; it is never "the same password" by default (UC-110).
        if (gwSecretField.input.text !== "") backend.submitSecret(requestId + "#gateway", gwSecretField.input.text)
        backend.submitSecret(requestId, secretField.input.text)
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
        width: 660; height: form.implicitHeight + 150
        radius: Theme.radiusLg; color: Theme.surface1; border.width: 1; border.color: Theme.lineStrong
        Accessible.role: Accessible.Dialog
        Accessible.name: dialog.editing ? "Edit endpoint" : "Add endpoint"
        Text { x: 28; y: 22; text: dialog.editing ? "Edit endpoint" : "Add endpoint"; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fXl; font.bold: true }
        Column {
            id: form
            x: 28; y: 66; width: parent.width - 56; spacing: 14
            Row {
                spacing: 14
                Field { id: nameField; width: 330; label: "Name"; placeholder: "Build server"; onAccepted: dialog.submit() }
                Segmented { label: "Protocol"; options: [["RDP", "RDP"], ["VNC", "VNC"]]; value: dialog.protocol; onPicked: (v) => dialog.protocol = v }
            }
            Row {
                spacing: 14
                Field { id: hostField; width: 330; label: "Host"; placeholder: "host.lan or 192.0.2.10"; onAccepted: dialog.submit() }
                Field { id: portField; width: 90; label: "Port"; text: "3389"; validator: IntValidator { bottom: 1; top: 65535 }
                    onAccepted: dialog.submit() }
            }
            Row {
                spacing: 14
                Field { id: userField; width: 270; label: "Username"; placeholder: dialog.rdp ? "optional" : "macOS: the account name"; onAccepted: dialog.submit() }
                Field { id: secretField; width: 320; label: dialog.editing ? "Password (empty = keep the stored one)" : "Password (sent once to the vault)"; secret: true; onAccepted: dialog.submit() }
            }
            Row {
                spacing: 14
                Segmented { label: "Session mode"; options: [["session", "Session"], ["console", "Console mirror"]]; value: dialog.sessionMode; onPicked: (v) => dialog.sessionMode = v }
                Segmented { label: "Trust zone"; options: [["personal", "Personal"], ["work", "Work"], ["production", "▲ Production"]]; value: dialog.trustZone; onPicked: (v) => dialog.trustZone = v }
            }
            Row {
                spacing: 14
                Field { id: macField; width: 270; label: "Wake-on-LAN MAC"; placeholder: "optional · 00:11:22:33:44:55"; onAccepted: dialog.submit() }
                Segmented { label: "Companion on this endpoint"; options: dialog.companionOptions; value: dialog.companionId; onPicked: (v) => dialog.companionId = v }
            }
            // ---- VNC only: encryption. A Mac (Screen Sharing) authenticates with its account name and login password
            // (Apple auth, not a VNC password); that protects the password only, the session is not encrypted. ----
            Row {
                visible: !dialog.rdp
                spacing: 14
                Segmented { label: "Encryption"; options: [["required", "Required"], ["allow", "Allow unencrypted (Mac / trusted LAN)"]]; value: dialog.encryption; onPicked: (v) => dialog.encryption = v }
            }
            Text {
                visible: !dialog.rdp && dialog.encryption === "allow"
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
                text: dialog.sessionMode === "console" ? "Console mirror shows and controls the endpoint's physical screen. People at that machine see what you do."
                                                       : "Session opens a private remote session that keeps running when you disconnect."
                color: dialog.sessionMode === "console" ? Theme.warn : Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fSm
            }
        }
        Row {
            anchors.right: parent.right; anchors.rightMargin: 28; anchors.bottom: parent.bottom; anchors.bottomMargin: 20; spacing: 8
            PillButton { text: "Cancel"; keyHint: "Esc"; onActivated: shell.closeTransient() }
            PillButton { text: dialog.editing ? "Save endpoint" : "Add endpoint"; keyHint: "Enter"; tone: Theme.local; onActivated: dialog.submit() }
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
