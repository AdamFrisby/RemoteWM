import QtQuick

// Transfers tray (ADR 0012 affordances): a button in the Desktop-mode task bar and the tiles top rail with the
// progress of every active transfer (ring) and a count; it opens a list of active and recent transfers with
// cancel / show in folder / paste-here actions. Hidden while there is nothing to show.
Item {
    id: tray
    objectName: "transfersTray"
    readonly property var xfer: typeof transfers !== "undefined" ? transfers : null
    readonly property var rows: xfer ? xfer.transfers : []
    readonly property int active: xfer ? xfer.activeCount : 0
    readonly property real progress: xfer ? xfer.activeProgress : 0
    readonly property bool offered: { for (var i = 0; i < rows.length; ++i) if (rows[i].state === "offered") return true; return false }
    readonly property bool failed: { for (var i = 0; i < rows.length; ++i) if (rows[i].tone === "error" && rows[i].finished) return true; return false }
    property string edge: "above"            // where the list opens: "above" (bottom task bar) | "below"
    property Item overlay: null
    property bool compact: false             // top rail: a slimmer button
    visible: rows.length > 0
    width: visible ? (compact ? btnRow.implicitWidth + 16 : Math.max(44, btnRow.implicitWidth + 18)) : 0
    implicitHeight: compact ? 22 : 40

    Accessible.role: Accessible.Button
    Accessible.name: active > 0 ? active + " file transfers in progress, " + Math.round(progress * 100) + " percent" : "File transfers"
    Accessible.onPressAction: toggle()
    function toggle() { if (popup.open) popup.close(); else popup.show(tray) }

    Rectangle {
        anchors.fill: parent; anchors.margins: tray.compact ? 0 : 3
        radius: tray.compact ? 11 : Theme.radius
        color: area.pressed || popup.open ? Theme.surface3 : area.containsMouse ? Theme.surface2 : tray.compact ? Theme.alpha(Theme.info, 0.08) : "transparent"
        border.width: tray.compact || popup.open ? 1 : 0; border.color: popup.open ? Theme.lineStrong : Theme.alpha(Theme.info, 0.45)
    }
    Row {
        id: btnRow
        anchors.centerIn: parent; spacing: 6
        // ring: progress of the active transfers around a down arrow
        Item {
            width: tray.compact ? 16 : 24; height: width
            anchors.verticalCenter: parent.verticalCenter
            Canvas {
                id: ring
                anchors.fill: parent
                property real p: tray.progress
                property color c: tray.failed && tray.active === 0 ? Theme.danger : tray.offered && tray.active === 0 ? Theme.warn : tray.active > 0 ? Theme.info : Theme.live
                onPChanged: requestPaint()
                onCChanged: requestPaint()
                onPaint: {
                    var ctx = getContext("2d"); ctx.reset()
                    var r = width / 2 - 1.5
                    ctx.lineWidth = 2.2
                    ctx.strokeStyle = Qt.rgba(c.r, c.g, c.b, 0.25)
                    ctx.beginPath(); ctx.arc(width / 2, height / 2, r, 0, Math.PI * 2); ctx.stroke()
                    ctx.strokeStyle = c
                    ctx.beginPath(); ctx.arc(width / 2, height / 2, r, -Math.PI / 2, -Math.PI / 2 + Math.PI * 2 * (tray.active > 0 ? Math.max(0.03, p) : 1)); ctx.stroke()
                }
            }
            Item {
                anchors.centerIn: parent; width: 8; height: 9
                Rectangle { x: 3; y: 0; width: 2; height: 6; color: ring.c }
                Rectangle { x: 0.5; y: 3; width: 4.5; height: 1.8; rotation: 45; color: ring.c; antialiasing: true }
                Rectangle { x: 3; y: 3; width: 4.5; height: 1.8; rotation: -45; color: ring.c; antialiasing: true }
                Rectangle { x: 0; y: 8; width: 8; height: 1.5; color: ring.c }
            }
        }
        Text {
            anchors.verticalCenter: parent.verticalCenter
            visible: tray.active > 0 || tray.compact
            text: tray.active > 0 ? (tray.active > 1 ? tray.active + " · " : "") + Math.round(tray.progress * 100) + "%" : tray.offered ? "Files copied" : "Transfers"
            color: Theme.text; font.family: Theme.sans; font.pixelSize: tray.compact ? Theme.fXs : Theme.fSm; font.bold: true
        }
    }
    MouseArea { id: area; anchors.fill: parent; hoverEnabled: true; onClicked: tray.toggle() }

    PanelPopup {
        id: popup
        objectName: "transfersPopup"
        overlay: tray.overlay
        edge: tray.edge
        align: "end"
        modal: true
        cardWidth: 400
        cardHeight: Math.min(460, header.height + list.contentHeight + 12)
        Item {
            id: header
            width: parent.width; height: 38
            Text { x: 14; anchors.verticalCenter: parent.verticalCenter; text: "Transfers"; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fMd; font.bold: true }
            Text {
                anchors.right: parent.right; anchors.rightMargin: 14; anchors.verticalCenter: parent.verticalCenter
                text: "Clear finished"; color: clearArea.containsMouse ? Theme.text : Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fXs
                MouseArea { id: clearArea; anchors.fill: parent; anchors.margins: -4; hoverEnabled: true; onClicked: if (tray.xfer) tray.xfer.clearFinished() }
            }
            Rectangle { anchors.bottom: parent.bottom; x: 10; width: parent.width - 20; height: 1; color: Theme.line }
        }
        ListView {
            id: list
            y: header.height + 4; width: parent.width; height: popup.cardHeight - y - 6
            clip: true; interactive: contentHeight > height
            model: tray.rows
            delegate: TransferRow { required property var modelData; row: modelData; width: list.width }
        }
    }
}
