import QtQuick

// Add-endpoint form. The password never leaves its TextInput except in the single submitSecret() call,
// after which the field is cleared; it is not copied into any QML property or model.
Item {
    id: dialog
    visible: shell.addEndpointOpen
    property string protocol: "RDP"
    property string sessionMode: "session"
    property string trustZone: "work"
    onVisibleChanged: {
        if (visible) nameField.input.forceActiveFocus()
        else secretField.input.clear()
    }
    onProtocolChanged: portField.text = protocol === "RDP" ? "3389" : "5900"

    function submit() {
        var requestId = backend.addEndpoint({ name: nameField.text, protocol: protocol, host: hostField.text, port: parseInt(portField.text),
                                              username: userField.text, sessionMode: sessionMode, wolMac: macField.text, trustZone: trustZone })
        if (requestId === "") return               // validation failed; toast explains, form stays open
        backend.submitSecret(requestId, secretField.input.text)
        secretField.input.clear()
        nameField.text = ""; hostField.text = ""; userField.text = ""; macField.text = ""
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
        width: 620; height: form.implicitHeight + 150
        radius: Theme.radiusLg; color: Theme.surface1; border.width: 1; border.color: Theme.lineStrong
        Accessible.role: Accessible.Dialog
        Accessible.name: "Add endpoint"
        Text { x: 28; y: 22; text: "Add endpoint"; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fXl; font.bold: true }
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
                Field { id: userField; width: 270; label: "Username"; placeholder: "optional"; onAccepted: dialog.submit() }
                Field { id: secretField; width: 280; label: "Password (sent once to the vault)"; secret: true; onAccepted: dialog.submit() }
            }
            Row {
                spacing: 14
                Segmented { label: "Session mode"; options: [["session", "Session"], ["console", "Console mirror"]]; value: dialog.sessionMode; onPicked: (v) => dialog.sessionMode = v }
                Segmented { label: "Trust zone"; options: [["personal", "Personal"], ["work", "Work"], ["production", "▲ Production"]]; value: dialog.trustZone; onPicked: (v) => dialog.trustZone = v }
            }
            Field { id: macField; width: 270; label: "Wake-on-LAN MAC"; placeholder: "optional · 00:11:22:33:44:55"; onAccepted: dialog.submit() }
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
            PillButton { text: "Add endpoint"; keyHint: "Enter"; tone: Theme.local; onActivated: dialog.submit() }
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
