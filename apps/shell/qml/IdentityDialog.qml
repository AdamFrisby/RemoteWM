import QtQuick

// Server identity confirmation (§15.7). First use: explicit trust decision. Changed identity: the session stays
// blocked; this dialog only opens when the user asks to review, and accepting needs a deliberate Shift chord.
Item {
    id: dialog
    visible: shell.identityOpen
    property var p: backend.identityPrompt
    readonly property bool changed: p.changed === true
    function group(fp) { return (fp || "").replace(/(.{4})/g, "$1 ").trim() }
    function handleKey(key, mods, text) {
        if (key === Qt.Key_Escape) { shell.closeTransient(); return }
        if (key === Qt.Key_N) { backend.decideIdentity(p.sessionId, false, false); shell.closeTransient(); return }
        if (key === Qt.Key_Y && (!changed || (mods & Qt.ShiftModifier))) { backend.decideIdentity(p.sessionId, true, true); shell.closeTransient() }
    }
    Rectangle { anchors.fill: parent; color: Theme.scrim; MouseArea { anchors.fill: parent } }
    Rectangle {
        anchors.centerIn: parent
        width: 680; height: col.implicitHeight + 56
        radius: Theme.radiusLg; color: Theme.surface1
        border.width: 2; border.color: dialog.changed ? Theme.danger : Theme.warn
        Accessible.role: Accessible.AlertMessage
        Accessible.name: (dialog.changed ? "Server identity changed for " : "Confirm server identity for ") + (dialog.p.endpointName || "")
        Column {
            id: col
            x: 28; y: 26; width: parent.width - 56; spacing: 12
            Text { text: dialog.changed ? "SERVER IDENTITY CHANGED" : "CONFIRM SERVER IDENTITY · FIRST CONNECTION"; color: dialog.changed ? Theme.danger : Theme.warn; font.family: Theme.sans; font.pixelSize: Theme.fSm; font.bold: true; font.letterSpacing: 1.6 }
            Text { text: dialog.p.endpointName || ""; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fXl; font.bold: true }
            Text {
                width: parent.width; wrapMode: Text.WordWrap; color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fMd
                text: dialog.changed ? "The server presented a different identity from the one you pinned. This can mean the machine was reinstalled, or that someone is intercepting the connection. Nothing has been sent and no remote image is shown."
                                     : "RWS has not seen this server before. Compare the fingerprint with one obtained from the machine itself before trusting it."
            }
            Column {
                visible: dialog.changed; spacing: 3
                Text { text: "PINNED"; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs; font.letterSpacing: 1.2 }
                Text { width: col.width; wrapMode: Text.WrapAnywhere; text: dialog.group(dialog.p.pinnedFingerprint); color: Theme.textDim; font.family: Theme.mono; font.pixelSize: Theme.fMd }
            }
            Column {
                spacing: 3
                Text { text: dialog.changed ? "PRESENTED NOW" : "SHA-256 FINGERPRINT"; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs; font.letterSpacing: 1.2 }
                Text { width: col.width; wrapMode: Text.WrapAnywhere; text: dialog.group(dialog.p.fingerprint); color: Theme.text; font.family: Theme.mono; font.pixelSize: Theme.fMd; font.bold: true }
                Text { visible: (dialog.p.subject || "") !== ""; text: dialog.p.subject || ""; color: Theme.textDim; font.family: Theme.mono; font.pixelSize: Theme.fSm }
            }
            Row {
                spacing: 8; topPadding: 6
                KeyCap { text: "N" } Text { text: "reject, stay disconnected"; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fSm; anchors.verticalCenter: parent.verticalCenter }
                Item { width: 12; height: 1 }
                KeyCap { text: dialog.changed ? "⇧ Y" : "Y"; accent: true }
                Text { text: dialog.changed ? "replace the pinned identity and connect" : "trust and pin this identity"; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fSm; anchors.verticalCenter: parent.verticalCenter }
                Item { width: 12; height: 1 }
                KeyCap { text: "Esc" } Text { text: "decide later"; color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fSm; anchors.verticalCenter: parent.verticalCenter }
            }
        }
    }
}
