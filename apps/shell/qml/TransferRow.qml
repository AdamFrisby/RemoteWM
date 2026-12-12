import QtQuick

// One transfer in the transfers tray: glyph, name / "N files", from → to, progress, size · rate · ETA, and the
// actions that apply (cancel, accept files copied on an RDP endpoint, show in folder, copy to the clipboard).
Item {
    id: r
    required property var row
    readonly property var xfer: typeof transfers !== "undefined" ? transfers : null
    readonly property string st: row.state || ""
    readonly property color tone: row.tone === "error" ? Theme.danger : row.tone === "warn" ? Theme.warn : row.tone === "ok" ? Theme.live : Theme.info
    implicitHeight: col.implicitHeight + 16
    width: parent ? parent.width : 340

    Accessible.role: Accessible.ListItem
    Accessible.name: (row.title || "") + ", " + (row.route || "") + ", " + (row.headline || row.stateDetail || "")

    Rectangle { anchors.fill: parent; anchors.margins: 2; radius: Theme.radius; color: hover.hovered ? Theme.surface2 : "transparent" }
    HoverHandler { id: hover }

    TransferGlyph { id: glyph; x: 10; y: 10; kind: r.row.icon || "file"; count: r.row.files || 0; ink: r.tone }
    MouseArea {
        id: exportArea
        anchors.fill: glyph
        enabled: r.row.canCopy === true && !!r.xfer
        cursorShape: Qt.OpenHandCursor
        property point origin
        property bool started: false
        onPressed: (mouse) => { origin = Qt.point(mouse.x, mouse.y); started = false }
        onPositionChanged: (mouse) => {
            if (pressed && !started && Math.hypot(mouse.x - origin.x, mouse.y - origin.y) >= Qt.styleHints.startDragDistance) {
                started = true
                r.xfer.dragReceived(r.row.id)
            }
        }
    }
    Column {
        id: col
        x: glyph.x + glyph.width + 10; y: 8
        width: r.width - x - actions.width - 14
        spacing: 3
        Text { width: parent.width; elide: Text.ElideMiddle; textFormat: Text.PlainText; text: r.row.title || "Files"; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fMd; font.bold: true }
        Text { width: parent.width; elide: Text.ElideRight; textFormat: Text.PlainText; text: r.row.route || ""; color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fXs }
        Rectangle {
            visible: !r.row.finished && r.st !== "offered"
            width: parent.width; height: 3; radius: 1.5; color: Theme.alpha(r.tone, 0.18)
            Rectangle { width: parent.width * Math.min(1, r.row.progress || 0); height: parent.height; radius: 1.5; color: r.tone; Behavior on width { NumberAnimation { duration: Theme.animMed } } }
        }
        Text {
            width: parent.width; elide: Text.ElideRight
            text: r.row.finished || r.st === "offered" || r.st === "awaiting_confirmation" ? (r.row.headline || "") + (r.st === "complete" || r.st === "offered" ? "  ·  " + (r.row.sizeText || "") : "")
                : [r.row.progressText, r.row.rateText, r.row.etaText].filter(function (s) { return !!s }).join("  ·  ")
            color: r.row.tone === "error" ? Theme.danger : r.row.tone === "ok" ? Theme.live : Theme.textDim
            font.family: r.row.finished ? Theme.sans : Theme.mono; font.pixelSize: Theme.fXs
        }
    }
    Row {
        id: actions
        anchors.right: parent.right; anchors.rightMargin: 8; anchors.verticalCenter: parent.verticalCenter
        spacing: 4
        TrayAction { visible: r.row.canAccept === true; text: "Paste here"; primary: true; onClicked: r.xfer.accept(r.row.id) }
        TrayAction { visible: r.st === "awaiting_confirmation"; text: "Review"; primary: true; onClicked: r.xfer.review(r.row.id) }
        TrayAction { visible: r.row.canShow === true; text: "Show"; onClicked: r.xfer.showInFolder(r.row.id) }
        TrayAction { visible: r.row.canCopy === true; text: "Copy"; onClicked: r.xfer.copyToClipboard(r.row.id) }
        TrayAction { visible: r.row.canCancel === true; text: "Cancel"; danger: true; onClicked: r.xfer.cancel(r.row.id) }
        TrayAction { visible: r.row.finished === true || r.st === "offered"; text: "×"; onClicked: r.xfer.dismiss(r.row.id) }
    }

    component TrayAction: Rectangle {
        id: a
        property string text: ""
        property bool primary: false
        property bool danger: false
        signal clicked()
        height: 22; width: label.implicitWidth + 14; radius: 11
        color: area.containsMouse ? (danger ? Theme.danger : primary ? Theme.info : Theme.surface3) : primary ? Theme.alpha(Theme.info, 0.16) : "transparent"
        border.width: 1; border.color: danger ? Theme.alpha(Theme.danger, 0.6) : primary ? Theme.info : Theme.lineStrong
        Text { id: label; anchors.centerIn: parent; text: a.text; color: area.containsMouse && (a.danger || a.primary) ? Theme.textOnAccent : a.danger ? Theme.danger : Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fXs; font.bold: a.primary }
        MouseArea { id: area; anchors.fill: parent; hoverEnabled: true; onClicked: a.clicked() }
        Accessible.role: Accessible.Button
        Accessible.name: a.text === "×" ? "Dismiss" : a.text
        Accessible.onPressAction: a.clicked()
    }
}
