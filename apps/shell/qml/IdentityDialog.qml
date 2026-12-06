import QtQuick

// Server identity review (§15.7). First connection: explicit Trust / Reject. Changed identity: the session stays
// blocked and replacing the pin needs a deliberate second step (type REPLACE, then Enter).
Item {
    id: dialog
    visible: shell.identityOpen
    property var p: backend.identityPrompt
    readonly property bool changed: p.changed === true
    property string typed: ""
    readonly property string confirmWord: "REPLACE"
    onVisibleChanged: typed = ""
    function group(fp) { return (fp || "").toUpperCase().replace(/(.{4})/g, "$1 ").trim() }
    function decide(accept) { backend.decideIdentity(p.sessionId, accept, accept); shell.closeTransient() }
    function handleKey(key, mods, text) {
        if (key === Qt.Key_Escape) { shell.closeTransient(); return }
        if (!changed) {
            if (key === Qt.Key_T) decide(true)
            else if (key === Qt.Key_R) decide(false)
            return
        }
        if (key === Qt.Key_Backspace) typed = typed.slice(0, -1)
        else if ((key === Qt.Key_Return || key === Qt.Key_Enter) && typed === confirmWord) decide(true)
        else if (key === Qt.Key_N && typed === "") decide(false)
        else if (text.length === 1 && /[a-zA-Z]/.test(text) && typed.length < confirmWord.length) typed += text.toUpperCase()
    }
    Rectangle { anchors.fill: parent; color: Theme.scrim; MouseArea { anchors.fill: parent; acceptedButtons: Qt.AllButtons } }
    Rectangle {
        anchors.centerIn: parent
        width: 720; height: col.implicitHeight + 56
        radius: Theme.radiusLg; color: Theme.surface1
        border.width: 2; border.color: dialog.changed ? Theme.danger : Theme.warn
        Accessible.role: Accessible.AlertMessage
        Accessible.name: (dialog.changed ? "Server identity changed for " : "Confirm server identity for ") + (dialog.p.endpointName || "")
        Column {
            id: col
            x: 28; y: 26; width: parent.width - 56; spacing: 12
            Text { text: dialog.changed ? "■ SERVER IDENTITY CHANGED" : "▲ IDENTITY NOT YET TRUSTED · FIRST CONNECTION"; color: dialog.changed ? Theme.danger : Theme.warn; font.family: Theme.sans; font.pixelSize: Theme.fSm; font.bold: true; font.letterSpacing: 1.6 }
            Row {
                spacing: 10
                Text { text: dialog.p.endpointName || ""; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fXl; font.bold: true }
                Chip { text: dialog.p.protocol || ""; mono: true; anchors.verticalCenter: parent.verticalCenter }
                Chip { text: dialog.p.address || ""; mono: true; anchors.verticalCenter: parent.verticalCenter }
            }
            Text {
                width: parent.width; wrapMode: Text.WordWrap; color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fMd
                text: dialog.changed ? "The server presented a different identity from the one you pinned. The machine may have been reinstalled, or the connection may be intercepted. Nothing has been sent and no remote image is shown."
                                     : "RemoteWM has not connected to this server before. Compare the fingerprint with one read on the machine itself. Nothing is sent until you trust it."
            }
            Column {
                visible: dialog.changed && (dialog.p.pinnedFingerprint || "") !== ""; spacing: 3
                Text { text: "PINNED"; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs; font.letterSpacing: 1.2 }
                Text { width: col.width; wrapMode: Text.WordWrap; text: dialog.group(dialog.p.pinnedFingerprint); color: Theme.textDim; font.family: Theme.mono; font.pixelSize: Theme.fMd }
            }
            Rectangle {
                width: parent.width; height: fpCol.implicitHeight + 20; radius: Theme.radius; color: Theme.surface0; border.width: 1; border.color: Theme.line
                Column {
                    id: fpCol
                    x: 12; y: 10; width: parent.width - 24; spacing: 4
                    Text { text: dialog.changed ? "PRESENTED NOW · SHA-256" : "SHA-256 FINGERPRINT"; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs; font.letterSpacing: 1.2 }
                    Text { width: parent.width; wrapMode: Text.WordWrap; text: dialog.group(dialog.p.fingerprint); color: Theme.text; font.family: Theme.mono; font.pixelSize: Theme.fLg; font.bold: true; lineHeight: 1.25
                           Accessible.role: Accessible.StaticText; Accessible.name: "Fingerprint " + text }
                    Text { visible: (dialog.p.subject || "") !== ""; width: parent.width; elide: Text.ElideRight; text: "Subject: " + (dialog.p.subject || ""); color: Theme.textDim; font.family: Theme.mono; font.pixelSize: Theme.fSm }
                }
            }
            Row {
                visible: !dialog.changed
                spacing: 8; topPadding: 4
                PillButton { text: "Trust and connect"; keyHint: "T"; tone: Theme.live; onActivated: dialog.decide(true) }
                PillButton { text: "Reject"; keyHint: "R"; tone: Theme.danger; onActivated: dialog.decide(false) }
                PillButton { text: "Decide later"; keyHint: "Esc"; onActivated: shell.closeTransient() }
            }
            Column {
                visible: dialog.changed
                spacing: 8
                Row {
                    spacing: 8
                    Text { text: "To replace the pinned identity, type " + dialog.confirmWord + " and press Enter:"; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fSm; anchors.verticalCenter: parent.verticalCenter }
                    Rectangle {
                        width: 130; height: 28; radius: Theme.radius; color: Theme.surface0; border.width: 2; border.color: dialog.typed === dialog.confirmWord ? Theme.danger : Theme.line
                        Accessible.role: Accessible.EditableText; Accessible.name: "Type " + dialog.confirmWord + " to confirm"; Accessible.description: dialog.typed
                        Text { anchors.centerIn: parent; text: dialog.typed + "│"; color: Theme.text; font.family: Theme.mono; font.pixelSize: Theme.fMd; font.bold: true }
                    }
                }
                Row {
                    spacing: 8
                    PillButton { text: "Replace identity and connect"; keyHint: "Enter"; tone: Theme.danger; enabledLook: dialog.typed === dialog.confirmWord; onActivated: dialog.decide(true) }
                    PillButton { text: "Reject"; keyHint: "N"; onActivated: dialog.decide(false) }
                    PillButton { text: "Decide later"; keyHint: "Esc"; onActivated: shell.closeTransient() }
                }
            }
        }
    }
}
