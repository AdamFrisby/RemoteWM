import QtQuick

// Notifications plus the clipboard-transfer confirmation card (§16.3). Clipboard contents are never shown.
Column {
    id: host
    spacing: Theme.s2
    width: 380
    function push(level, title, body) {
        if (toasts.count >= 4) toasts.remove(0)
        toasts.append({ level: level, title: title, body: body, born: Date.now() })
    }
    ListModel { id: toasts }
    Connections { target: backend; function onNotification(level, title, body) { host.push(level, title, body) } }
    Connections { target: shell; function onLeaderCancelled(reason) { if (reason === "unbound") host.push("info", "Leader cancelled", "That key has no binding") } }
    Timer {
        interval: 500; running: toasts.count > 0 && !headless; repeat: true
        onTriggered: { while (toasts.count > 0 && Date.now() - toasts.get(0).born > 5000) toasts.remove(0) }
    }

    Rectangle {
        id: offer
        property var o: backend.clipboardOffer
        visible: o.active === true
        width: host.width; height: offerCol.implicitHeight + 24
        radius: Theme.radiusLg
        color: Theme.surface1
        border.width: 2; border.color: Theme.protectedZone
        Accessible.role: Accessible.AlertMessage
        Accessible.name: "Clipboard transfer needs confirmation: " + (o.kind || "") + " from " + (o.originName || "") + " to " + (o.targetName || "")
        Column {
            id: offerCol
            x: 14; y: 12; width: parent.width - 28; spacing: 8
            Text { text: "CLIPBOARD TRANSFER NEEDS CONFIRMATION"; color: Theme.protectedZone; font.family: Theme.sans; font.pixelSize: Theme.fXs; font.bold: true; font.letterSpacing: 1.2 }
            Row {
                spacing: 6
                Chip { text: (offer.o.originName || "") + " · " + Theme.zoneLabel(offer.o.originZone || ""); fg: Theme.text }
                Text { text: "→"; color: Theme.textDim; font.pixelSize: Theme.fMd }
                Chip { text: (offer.o.targetName || "") + " · " + Theme.zoneLabel(offer.o.targetZone || ""); fg: Theme.protectedZone; stroke: Theme.protectedZone }
            }
            Text { width: parent.width; wrapMode: Text.WordWrap; text: (offer.o.kind || "") + " · " + (offer.o.sizeLabel || "") + " · origin and target are in different trust zones. Contents are not displayed." + (offer.o.toController === true ? " Allowing copies it to this computer's clipboard." : ""); color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fSm }
            Text { visible: (offer.o.reason || "") !== ""; width: parent.width; wrapMode: Text.WordWrap; text: offer.o.reason || ""; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs }
            Row {
                spacing: 8
                PillButton { text: "Allow once"; tone: Theme.live; onActivated: shell.invoke("clipboard.offer.accept", {}) }
                PillButton { text: "Block"; tone: Theme.danger; onActivated: shell.invoke("clipboard.offer.reject", {}) }
                Text { text: "or use the palette"; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs; anchors.verticalCenter: parent.verticalCenter }
            }
        }
    }

    Repeater {
        model: toasts
        Rectangle {
            required property string level
            required property string title
            required property string body
            readonly property color tone: level === "error" ? Theme.danger : level === "warn" ? Theme.warn : level === "success" ? Theme.live : Theme.info
            width: host.width; height: tcol.implicitHeight + 20
            radius: Theme.radius
            color: Theme.alpha(Theme.surface1, 0.97)
            border.width: 1; border.color: Theme.line
            Accessible.role: Accessible.AlertMessage
            Accessible.name: title + ". " + body
            Rectangle { width: 3; height: parent.height - 12; y: 6; x: 5; radius: 1.5; color: parent.tone }
            Column {
                id: tcol
                x: 18; y: 10; width: parent.width - 30; spacing: 2
                Text { text: title; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fMd; font.bold: true }
                Text { width: parent.width; visible: body !== ""; text: body; wrapMode: Text.WordWrap; color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fSm }
            }
        }
    }
}
