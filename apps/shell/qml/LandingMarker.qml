import QtQuick

// Landing marker of a drop (ADR 0012 affordances): drawn by the shell above the remote surface at the drop point,
// inside the target window's frame (so it follows the window). Card: glyph, name / "N files", thin progress bar,
// size + ETA, cancel. Lazy drops say "Available" with a background-hydration bar; staged drops "Copying — drops
// when ready". After a few seconds it collapses to a chip; a failure becomes an error chip with the reason.
Item {
    id: m
    required property var row                 // transfers.markers row
    property real boundsWidth: parent ? parent.width : 0
    property real boundsHeight: parent ? parent.height : 0
    readonly property var xfer: typeof transfers !== "undefined" ? transfers : null
    readonly property string state_: row.state || ""
    readonly property bool failed: state_ === "failed" || state_ === "refused"
    readonly property bool cancelled: state_ === "cancelled"
    readonly property bool done: state_ === "complete"
    readonly property bool available: state_ === "available"
    readonly property bool waiting: state_ === "awaiting_confirmation"
    readonly property bool collapsed: row.collapsed === true
    readonly property color tone: failed ? Theme.danger : cancelled || waiting ? Theme.warn : done || available ? Theme.live : Theme.info
    readonly property real progress: row.progress || 0

    // Pin at the drop point; the card opens to the lower right and flips to stay inside the window.
    x: row.mx || 0; y: row.my || 0
    visible: !!row.id
    z: 50
    readonly property real cardW: collapsed ? chip.width : 300
    readonly property real cardH: collapsed ? chip.height : card.height
    readonly property bool flipX: row.mx + 14 + cardW > boundsWidth - 6
    readonly property bool flipY: row.my + 14 + cardH > boundsHeight - 6

    Accessible.role: Accessible.StaticText
    Accessible.name: (row.title || "Files") + ": " + (failed ? "failed, " + (row.errorText || "") : row.headline || row.stateDetail || "")

    // pin
    Rectangle {
        x: -6; y: -6; width: 12; height: 12; radius: 6
        color: Theme.alpha(m.tone, 0.25); border.width: 2; border.color: m.tone
        Rectangle { anchors.centerIn: parent; width: 4; height: 4; radius: 2; color: m.tone }
        SequentialAnimation on scale {
            running: !m.done && !m.failed && !m.cancelled && !m.available && Theme.motion
            loops: Animation.Infinite
            NumberAnimation { from: 1; to: 1.35; duration: 600; easing.type: Easing.OutQuad }
            NumberAnimation { from: 1.35; to: 1; duration: 600; easing.type: Easing.InQuad }
        }
    }
    // thin leader line from the pin to the card
    Rectangle {
        visible: !m.collapsed
        x: m.flipX ? -10 : 4; y: m.flipY ? -10 : 4
        width: 7; height: 1.5; rotation: (m.flipX ? 1 : -1) * (m.flipY ? -1 : 1) * 45; color: m.tone; antialiasing: true
        transformOrigin: Item.Left
    }

    // ---- collapsed chip ----
    Rectangle {
        id: chip
        visible: m.collapsed
        x: m.flipX ? -width - 10 : 10; y: m.flipY ? -height - 10 : 10
        height: 24; width: chipRow.implicitWidth + 16; radius: 12
        color: Theme.alpha(Theme.surface0, 0.94); border.width: 1; border.color: m.tone
        Row {
            id: chipRow
            anchors.centerIn: parent; spacing: 6
            Text {
                anchors.verticalCenter: parent.verticalCenter
                // "Available" still copying in the background keeps showing its progress
                text: m.failed ? "!" : m.cancelled ? "×" : m.done || m.progress >= 1 ? "✓" : Math.round(m.progress * 100) + "%"
                color: m.tone; font.family: Theme.sans; font.pixelSize: Theme.fSm; font.bold: true
            }
            Text {
                anchors.verticalCenter: parent.verticalCenter
                width: Math.min(implicitWidth, 220); elide: Text.ElideRight
                text: m.failed ? (m.row.errorText || "Failed") : (m.row.title || "")
                color: m.failed ? Theme.danger : Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fXs
            }
        }
        MouseArea { anchors.fill: parent; cursorShape: Qt.PointingHandCursor; onClicked: if (m.xfer) m.xfer.expandMarker(m.row.id) }
    }

    // ---- card ----
    Rectangle {
        id: card
        visible: !m.collapsed
        x: m.flipX ? -width - 10 : 10; y: m.flipY ? -height - 10 : 10
        width: 300; height: col.implicitHeight + 20; radius: Theme.radiusLg
        color: Theme.alpha(Theme.surface0, 0.95)
        border.width: 1; border.color: Theme.alpha(m.tone, 0.85)
        // dark halo: the card stays legible on bright remote content
        Rectangle { z: -1; anchors.fill: parent; anchors.margins: -2; radius: parent.radius + 2; color: "transparent"; border.width: 2; border.color: Theme.alpha(Theme.bg, 0.5) }
        Column {
            id: col
            x: 10; y: 10; width: parent.width - 20; spacing: 6
            Row {
                width: parent.width; spacing: 9
                TransferGlyph { id: glyph; kind: m.row.icon || "file"; count: m.row.files || 0; ink: m.tone; anchors.verticalCenter: parent.verticalCenter }
                Column {
                    width: parent.width - glyph.width - closeBtn.width - 18; spacing: 2
                    anchors.verticalCenter: parent.verticalCenter
                    Text { width: parent.width; elide: Text.ElideRight; text: m.row.title || "Files"; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fMd; font.bold: true }
                    Text {
                        width: parent.width; elide: Text.ElideRight
                        text: m.failed ? (m.row.errorText || "Failed") : m.waiting ? "Waiting for your confirmation" : m.available ? (m.row.lazy ? "Available" : (m.row.headline || "Available"))
                            : m.done ? (m.row.headline || "Done") : (m.row.headline || m.row.stateDetail || "Starting…")
                        color: m.failed ? Theme.danger : m.done || m.available ? Theme.live : Theme.textDim
                        font.family: Theme.sans; font.pixelSize: Theme.fSm; font.bold: m.available || m.done
                        maximumLineCount: 2; wrapMode: Text.Wrap
                    }
                }
                Rectangle {
                    id: closeBtn
                    width: 22; height: 22; radius: 11
                    anchors.verticalCenter: parent.verticalCenter
                    color: closeArea.containsMouse ? (m.row.canCancel ? Theme.danger : Theme.surface3) : "transparent"
                    Rectangle { anchors.centerIn: parent; width: 10; height: 1.5; rotation: 45; color: closeArea.containsMouse && m.row.canCancel ? "#FFFFFF" : Theme.textDim; antialiasing: true }
                    Rectangle { anchors.centerIn: parent; width: 10; height: 1.5; rotation: -45; color: closeArea.containsMouse && m.row.canCancel ? "#FFFFFF" : Theme.textDim; antialiasing: true }
                    MouseArea { id: closeArea; anchors.fill: parent; hoverEnabled: true; onClicked: { if (!m.xfer) return; if (m.row.canCancel) m.xfer.cancel(m.row.id); else m.xfer.dismiss(m.row.id) } }
                    Accessible.role: Accessible.Button
                    Accessible.name: m.row.canCancel ? "Cancel the transfer" : "Dismiss"
                }
            }
            // progress: bytes delivered / hydrated
            Rectangle {
                visible: !m.failed && !m.cancelled
                width: parent.width; height: 4; radius: 2; color: Theme.alpha(m.tone, 0.18)
                Rectangle {
                    width: Math.max(m.progress > 0 ? 4 : 0, parent.width * Math.min(1, m.progress)); height: parent.height; radius: 2; color: m.tone
                    Behavior on width { NumberAnimation { duration: Theme.animMed } }
                }
            }
            Row {
                width: parent.width; spacing: 6
                Text {
                    text: m.done ? (m.row.sizeText || "") : (m.row.progressText || m.row.sizeText || "")
                    color: Theme.textDim; font.family: Theme.mono; font.pixelSize: Theme.fXs
                }
                Text { visible: !!m.row.rateText && !m.done; text: "· " + (m.row.rateText || ""); color: Theme.textFaint; font.family: Theme.mono; font.pixelSize: Theme.fXs }
                Text { visible: !!m.row.etaText; text: "· " + (m.row.etaText || ""); color: Theme.textDim; font.family: Theme.mono; font.pixelSize: Theme.fXs }
            }
            Text {
                visible: m.available && m.row.lazy === true
                text: "The application has the files; copying finishes in the background"
                width: parent.width; wrapMode: Text.Wrap
                color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs
            }
        }
        MouseArea { anchors.fill: parent; z: -1; acceptedButtons: Qt.AllButtons }   // the card is not the remote window
    }
}
