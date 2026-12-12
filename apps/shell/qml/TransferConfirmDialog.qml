import QtQuick

// Cross-zone file transfer confirmation (ADR 0012 policy): host names, trust zones, file count and total size —
// never file names or contents. Nothing has moved yet; core waits (60 s) for this answer.
Item {
    id: dialog
    objectName: "transferConfirm"
    readonly property var xfer: typeof transfers !== "undefined" ? transfers : null
    readonly property var c: xfer ? xfer.confirmation : ({})
    visible: !!c.id
    function answer(allow) { if (xfer && c.id) xfer.confirm(c.id, allow) }
    function zoneColor(z) { return z === "production" ? Theme.protectedZone : z === "untrusted" ? Theme.danger : z === "work" ? Theme.info : z === "lab" ? Theme.warn : Theme.live }
    function zoneName(z) { return z === "production" ? "Production" : z ? z.charAt(0).toUpperCase() + z.slice(1) : "?" }

    Rectangle { anchors.fill: parent; color: Theme.scrim; MouseArea { anchors.fill: parent; acceptedButtons: Qt.AllButtons } }
    Rectangle {
        anchors.centerIn: parent
        width: 560; height: col.implicitHeight + 52
        radius: Theme.radiusLg; color: Theme.surface1
        border.width: 2; border.color: Theme.warn
        Accessible.role: Accessible.AlertMessage
        Accessible.name: "Confirm file transfer: " + (dialog.c.confirmationText || "")
        Column {
            id: col
            x: 26; y: 24; width: parent.width - 52; spacing: 14
            Text { text: dialog.c.filePaste ? "PASTE LOCAL FILES" : "▲ FILES CROSS TRUST ZONES"; color: Theme.warn; font.family: Theme.sans; font.pixelSize: Theme.fSm; font.bold: true; font.letterSpacing: 1.6 }
            // from → to, each with its zone
            Row {
                spacing: 14
                Repeater {
                    model: [{ name: dialog.c.sourceName, zone: dialog.c.sourceZone }, { arrow: true }, { name: dialog.c.targetName, zone: dialog.c.targetZone }]
                    Item {
                        required property var modelData
                        width: modelData.arrow ? 26 : 222; height: 54
                        Text { visible: !!parent.modelData.arrow; anchors.centerIn: parent; text: "→"; color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fXl }
                        Column {
                            visible: !parent.modelData.arrow; spacing: 6
                            Text { id: hostText; textFormat: Text.PlainText; width: 222; elide: Text.ElideRight; text: parent.parent.modelData.name || ""; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fLg; font.bold: true }
                            Rectangle {
                                height: 20; width: zt.implicitWidth + 14; radius: 10
                                color: Theme.alpha(dialog.zoneColor(parent.parent.modelData.zone), 0.16); border.width: 1; border.color: dialog.zoneColor(parent.parent.modelData.zone)
                                Text { id: zt; anchors.centerIn: parent; text: dialog.zoneName(parent.parent.parent.modelData.zone) + " zone"; color: dialog.zoneColor(parent.parent.parent.modelData.zone); font.family: Theme.sans; font.pixelSize: Theme.fXs; font.bold: true }
                            }
                        }
                    }
                }
            }
            Rectangle {
                width: parent.width; height: what.implicitHeight + 20; radius: Theme.radius; color: Theme.surface0; border.width: 1; border.color: Theme.line
                Row {
                    id: what
                    x: 12; y: 10; spacing: 12
                    TransferGlyph { kind: (dialog.c.directories || 0) > 0 ? "folder" : (dialog.c.files || 0) > 1 ? "stack" : "file"; count: dialog.c.files || 0; ink: Theme.warn; anchors.verticalCenter: parent.verticalCenter }
                    Column {
                        anchors.verticalCenter: parent.verticalCenter; spacing: 2
                        Text {
                            text: dialog.c.filePaste ? dialog.c.files + (dialog.c.files === 1 ? " selected item" : " selected items") : (dialog.c.files || 0) + ((dialog.c.files || 0) === 1 ? " file" : " files") + ((dialog.c.directories || 0) > 0 ? " in " + dialog.c.directories + ((dialog.c.directories === 1) ? " folder" : " folders") : "")
                                  + "  ·  " + (dialog.xfer ? dialog.xfer.sizeText(dialog.c.totalBytes || 0) : "")
                            color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fMd; font.bold: true
                        }
                        Text { text: "File names and contents are not shown here and are not recorded."; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs }
                    }
                }
            }
            Text {
                width: parent.width; wrapMode: Text.WordWrap; color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fSm
                text: dialog.c.filePaste ? "Send these items to the selected window as a file drop? Folder contents are included." : "Your clipboard trust-zone policy asks before data leaves its zone. Nothing has been copied yet."
            }
            Row {
                spacing: 10
                PillButton { objectName: "transferAllow"; text: "Copy the files"; tone: Theme.live; onActivated: dialog.answer(true) }
                PillButton { objectName: "transferDeny"; text: "Don't copy"; tone: Theme.danger; onActivated: dialog.answer(false) }
            }
        }
    }
}
