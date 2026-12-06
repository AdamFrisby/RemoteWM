import QtQuick

// Cursor badge while files are dragged over a remote target (ADR 0012): what dropping here will do — "Drop on
// <host>", "Paste into <app> (RemoteApp)", "Not supported: VNC" — with the count and size, and the speculative
// prefetch of small files. Lives in an overlay that fills the window; follows transfers.hover.sceneX/Y.
Item {
    id: badgeLayer
    readonly property var xfer: typeof transfers !== "undefined" ? transfers : null
    readonly property var h: xfer ? xfer.hover : ({})
    readonly property bool shown: h.active === true
    readonly property string kind: h.kind || ""
    readonly property color tone: kind === "refuse" ? Theme.danger : Theme.info
    readonly property point at: shown ? badgeLayer.mapFromItem(null, h.sceneX || 0, h.sceneY || 0) : Qt.point(0, 0)

    Rectangle {
        id: badge
        objectName: "transferBadge"
        visible: badgeLayer.shown
        // below-right of the pointer, clear of the 32 px drag icon a source usually shows there
        x: Math.max(6, Math.min(badgeLayer.width - width - 6, badgeLayer.at.x + 18))
        y: badgeLayer.at.y + 40 + height < badgeLayer.height - 6 ? badgeLayer.at.y + 40 : badgeLayer.at.y - height - 46
        width: Math.min(500, row.implicitWidth + 22); height: row.implicitHeight + 16 + (prog.visible ? 6 : 0)
        radius: Theme.radiusLg
        color: Theme.alpha(Theme.surface0, 0.96)
        border.width: 1.5; border.color: badgeLayer.tone
        Rectangle { z: -1; anchors.fill: parent; anchors.margins: -2; radius: parent.radius + 2; color: "transparent"; border.width: 2; border.color: Theme.alpha(Theme.bg, 0.55) }
        Accessible.role: Accessible.ToolTip
        Accessible.name: (badgeLayer.h.text || "") + ", " + (badgeLayer.h.detail || "")
        Row {
            id: row
            x: 11; y: 8; spacing: 10
            // action glyph: arrow into a tray (drop), clipboard (paste), a struck circle (refuse)
            Item {
                width: 26; height: 26; anchors.verticalCenter: parent.verticalCenter
                Rectangle { anchors.fill: parent; radius: 13; color: Theme.alpha(badgeLayer.tone, 0.2); border.width: 1.5; border.color: badgeLayer.tone }
                Item {
                    visible: badgeLayer.kind === "drop"; anchors.centerIn: parent; width: 12; height: 14
                    Rectangle { x: 5; y: 0; width: 2; height: 9; color: badgeLayer.tone }
                    Rectangle { x: 2; y: 5; width: 6; height: 2; rotation: 45; color: badgeLayer.tone; antialiasing: true }
                    Rectangle { x: 4; y: 5; width: 6; height: 2; rotation: -45; color: badgeLayer.tone; antialiasing: true }
                    Rectangle { x: 0; y: 12; width: 12; height: 2; color: badgeLayer.tone }
                }
                Item {
                    visible: badgeLayer.kind === "paste"; anchors.centerIn: parent; width: 12; height: 14
                    Rectangle { anchors.fill: parent; anchors.topMargin: 2; radius: 2; color: "transparent"; border.width: 1.5; border.color: badgeLayer.tone }
                    Rectangle { x: 3; y: 0; width: 6; height: 4; radius: 1; color: badgeLayer.tone }
                    Rectangle { x: 3; y: 8; width: 6; height: 1.5; color: badgeLayer.tone }
                }
                Item {
                    visible: badgeLayer.kind === "refuse"; anchors.centerIn: parent; width: 14; height: 14
                    Rectangle { anchors.fill: parent; radius: 7; color: "transparent"; border.width: 1.5; border.color: badgeLayer.tone }
                    Rectangle { anchors.centerIn: parent; width: 13; height: 1.5; rotation: -45; color: badgeLayer.tone; antialiasing: true }
                }
            }
            Column {
                anchors.verticalCenter: parent.verticalCenter; spacing: 2
                Text {
                    width: Math.min(implicitWidth, 440); elide: Text.ElideRight
                    text: badgeLayer.h.text || ""
                    color: badgeLayer.kind === "refuse" ? Theme.danger : Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fMd; font.bold: true
                }
                Text {
                    width: Math.min(implicitWidth, 440); elide: Text.ElideMiddle
                    text: badgeLayer.h.detail || ""
                    color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fSm
                }
            }
        }
        // speculative start: small files are already on their way
        Rectangle {
            id: prog
            visible: badgeLayer.h.progress !== undefined && badgeLayer.h.progress >= 0 && badgeLayer.kind !== "refuse"
            anchors.left: parent.left; anchors.right: parent.right; anchors.bottom: parent.bottom
            anchors.margins: 6; height: 3; radius: 1.5; color: Theme.alpha(badgeLayer.tone, 0.2)
            Rectangle { width: parent.width * Math.min(1, Math.max(0, badgeLayer.h.progress || 0)); height: parent.height; radius: 1.5; color: badgeLayer.tone }
        }
    }

    // While a drag leaves a remote window: core is catching it on the endpoint.
    Rectangle {
        objectName: "dragOutChip"
        visible: badgeLayer.xfer !== null && badgeLayer.xfer.dragOutActive && badgeLayer.xfer.dragOutText !== ""
        anchors.horizontalCenter: parent.horizontalCenter; anchors.bottom: parent.bottom; anchors.bottomMargin: 80
        height: 30; width: outText.implicitWidth + 28; radius: 15
        color: Theme.alpha(Theme.surface0, 0.95); border.width: 1; border.color: Theme.info
        Text { id: outText; anchors.centerIn: parent; text: badgeLayer.xfer ? badgeLayer.xfer.dragOutText : ""; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fSm }
    }
}
