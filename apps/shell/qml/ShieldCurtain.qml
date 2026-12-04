import QtQuick

// Controller lock / privacy shield (§5.10, §14.6): fully opaque, remote surfaces drop their pixels underneath.
Rectangle {
    id: curtain
    visible: backend.shielded
    color: Theme.bg
    Accessible.role: Accessible.AlertMessage
    Accessible.name: "Shielded. Remote screens are hidden and no input is forwarded. Press Enter to unlock."
    function handleKey(key, mods, text) {
        if (key === Qt.Key_Return || key === Qt.Key_Enter) shell.invoke("security.shield", { enabled: false })
    }
    MouseArea { anchors.fill: parent; hoverEnabled: true; acceptedButtons: Qt.AllButtons; onWheel: (w) => w.accepted = true }
    Hatch { anchors.fill: parent; stripe: Theme.idle; stripeOpacity: 0.07; spacing: 34; thickness: 12 }
    Column {
        anchors.centerIn: parent
        spacing: Theme.s4
        Rectangle {
            anchors.horizontalCenter: parent.horizontalCenter
            width: 72; height: 72; radius: 16; color: Theme.surface1; border.width: 2; border.color: Theme.lineStrong
            Rectangle { anchors.horizontalCenter: parent.horizontalCenter; y: 14; width: 26; height: 26; radius: 13; color: "transparent"; border.width: 4; border.color: Theme.text }
            Rectangle { anchors.horizontalCenter: parent.horizontalCenter; y: 32; width: 40; height: 28; radius: 5; color: Theme.text }
        }
        Text { anchors.horizontalCenter: parent.horizontalCenter; text: "Shielded"; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fXxl; font.bold: true }
        Text { anchors.horizontalCenter: parent.horizontalCenter; text: "Remote pixels are hidden and nothing you type is forwarded.\nSessions keep running in the background."; horizontalAlignment: Text.AlignHCenter; color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fMd; lineHeight: 1.3 }
        Row {
            anchors.horizontalCenter: parent.horizontalCenter; spacing: 8
            KeyCap { text: "Enter" }
            Text { text: backend.coreState === "demo" ? "unlock (demo backend: no authentication)" : "unlock with your controller credentials"; color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fSm; anchors.verticalCenter: parent.verticalCenter }
        }
    }
}
