import QtQuick

// Enrol a companion or wake relay (§18.3, §31.2). The one-time code is typed into a password field and handed to
// the backend in exactly one enrolCompanion() call, after which the field is cleared. It is never copied into a
// QML property, a model, the settings file or a log; what is kept is the companion's pinned certificate.
Item {
    id: dialog
    visible: shell.enrolOpen
    property string kind: "companion"            // "companion" (runs on an endpoint) | "relay" (wake relay)
    property bool wantProjection: true
    property bool wantSeamless: true
    readonly property var ep: backend.endpointsById[shell.enrolEndpointId] || ({})
    readonly property var st: backend.enrolState
    onVisibleChanged: {
        if (visible) { kind = shell.enrolEndpointId !== "" ? "companion" : kind; addressField.input.forceActiveFocus() }
        else codeField.input.clear()
    }
    function scopes() {
        if (kind === "relay") return ["health", "relay.wake"]
        var s = ["health"]
        if (wantProjection) s.push("projection")
        if (wantSeamless) s.push("seamless")
        return s
    }
    function submit() {
        if (st.state === "busy") return
        backend.enrolCompanion({ name: nameField.text, address: addressField.text, scopes: scopes(),
                                 endpointId: kind === "companion" ? shell.enrolEndpointId : "" }, codeField.input.text)
        codeField.input.clear()                 // single use: gone from the UI whatever the outcome
    }

    component Toggle: Rectangle {
        id: tg
        property string label: ""
        property bool on: false
        signal toggled()
        height: 28; width: tgText.implicitWidth + 34; radius: Theme.radius
        color: Theme.surface0; border.width: activeFocus ? 2 : 1; border.color: activeFocus ? Theme.local : Theme.line
        activeFocusOnTab: true
        Accessible.role: Accessible.CheckBox; Accessible.name: label; Accessible.checked: on
        Accessible.onPressAction: tg.toggled()
        Keys.onSpacePressed: tg.toggled()
        Keys.onReturnPressed: dialog.submit()
        Text { x: 8; anchors.verticalCenter: parent.verticalCenter; text: tg.on ? "☑" : "☐"; color: tg.on ? Theme.live : Theme.textDim; font.pixelSize: Theme.fMd }
        Text { id: tgText; x: 26; anchors.verticalCenter: parent.verticalCenter; text: tg.label; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fSm }
        MouseArea { anchors.fill: parent; onClicked: { tg.forceActiveFocus(); tg.toggled() } }
    }

    Rectangle { anchors.fill: parent; color: Theme.scrim; MouseArea { anchors.fill: parent } }
    Rectangle {
        anchors.centerIn: parent
        width: 640; height: form.implicitHeight + 130
        radius: Theme.radiusLg; color: Theme.surface1; border.width: 1; border.color: Theme.lineStrong
        Accessible.role: Accessible.Dialog
        Accessible.name: "Enrol a companion or wake relay"
        Text { x: 28; y: 22; text: dialog.kind === "relay" ? "Enrol a wake relay" : "Enrol a companion"; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fXl; font.bold: true }
        Column {
            id: form
            x: 28; y: 66; width: parent.width - 56; spacing: 14
            Row {
                spacing: 8
                Repeater {
                    model: [["companion", "Companion on an endpoint"], ["relay", "Wake relay on a remote LAN"]]
                    Rectangle {
                        required property var modelData
                        readonly property bool on: dialog.kind === modelData[0]
                        height: 28; width: kt.implicitWidth + 22; radius: 4
                        color: on ? Theme.surface3 : Theme.surface0; border.width: 1; border.color: on ? Theme.local : Theme.line
                        Accessible.role: Accessible.RadioButton; Accessible.name: modelData[1]; Accessible.checked: on
                        Accessible.onPressAction: dialog.kind = modelData[0]
                        Text { id: kt; anchors.centerIn: parent; text: modelData[1]; color: parent.on ? Theme.text : Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fSm; font.bold: parent.on }
                        MouseArea { anchors.fill: parent; onClicked: dialog.kind = modelData[0] }
                    }
                }
            }
            Text {
                width: parent.width; wrapMode: Text.WordWrap
                text: dialog.kind === "relay" ? "A relay sends Wake-on-LAN packets on its own network for the MAC addresses it allows."
                    : shell.enrolEndpointId !== "" ? "This companion runs on " + (dialog.ep.name || "the endpoint") + ": virtual desktop projection and tunnelled seamless windows for that endpoint go through it."
                    : "Open this from an endpoint's inspector (C) to associate the companion with that endpoint."
                color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fSm
            }
            Row {
                spacing: 14
                Field { id: addressField; width: 330; label: "Address"; placeholder: "host or host:47810"; onAccepted: dialog.submit() }
                Field { id: nameField; width: 240; label: "Your name for it"; placeholder: "optional"; onAccepted: dialog.submit() }
            }
            Row {
                visible: dialog.kind === "companion"
                spacing: 10
                Text { text: "ASK FOR"; color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fXs; font.letterSpacing: 0.6; anchors.verticalCenter: parent.verticalCenter }
                Toggle { label: "Virtual desktop projection"; on: dialog.wantProjection; onToggled: dialog.wantProjection = !dialog.wantProjection }
                Toggle { label: "Seamless windows tunnel"; on: dialog.wantSeamless; onToggled: dialog.wantSeamless = !dialog.wantSeamless }
            }
            Field { id: codeField; width: 330; label: "One-time enrolment code"; secret: true; onAccepted: dialog.submit() }
            Text {
                width: parent.width; wrapMode: Text.WordWrap
                text: "Shown once by `remotewm-companion enrol-code` on that machine. It is sent once to prove this controller and is not stored anywhere; the companion decides what the code grants."
                color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs
            }
            Rectangle {
                visible: (dialog.st.state || "") !== ""
                width: parent.width; height: stText.implicitHeight + 16; radius: Theme.radius
                color: Theme.surface0; border.width: 1
                border.color: dialog.st.state === "ok" ? ((dialog.st.missingScopes || []).length ? Theme.warn : Theme.live) : dialog.st.state === "failed" ? Theme.danger : Theme.line
                Accessible.role: Accessible.AlertMessage; Accessible.name: stText.text
                Text {
                    id: stText
                    x: 10; y: 8; width: parent.width - 20; wrapMode: Text.WordWrap
                    text: (dialog.st.state === "ok" ? "✓ " : dialog.st.state === "failed" ? "✕ Not enrolled: " : "… ") + (dialog.st.message || "")
                          + (dialog.st.state === "ok" && (dialog.st.grantedScopes || []).length ? "\nGranted: " + dialog.st.grantedScopes.join(", ") : "")
                    color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fSm
                }
            }
        }
        Row {
            anchors.right: parent.right; anchors.rightMargin: 28; anchors.bottom: parent.bottom; anchors.bottomMargin: 20; spacing: 8
            PillButton { text: "Close"; keyHint: "Esc"; onActivated: shell.closeTransient() }
            PillButton { text: "Enrol"; keyHint: "Enter"; tone: Theme.local; enabledLook: dialog.st.state !== "busy"; onActivated: dialog.submit() }
        }
    }
}
