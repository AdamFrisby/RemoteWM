import QtQuick

// File / stack / folder glyph of a transfer, drawn (no icon font): crisp at any scale and with the software
// renderer. A stack carries its count.
Item {
    id: g
    property string kind: "file"      // file | stack | folder
    property int count: 0
    property color ink: Theme.info
    property color paper: Theme.surface2
    implicitWidth: 28; implicitHeight: 30

    // folder
    Item {
        visible: g.kind === "folder"
        anchors.fill: parent
        Rectangle { x: 1; y: 5; width: parent.width * 0.45; height: 6; radius: 2; color: g.ink }
        Rectangle { x: 1; y: 8; width: parent.width - 2; height: parent.height - 10; radius: 3; color: Theme.alpha(g.ink, 0.28); border.width: 1.5; border.color: g.ink }
    }
    // stack: two sheets behind the front one
    Repeater {
        model: g.kind === "stack" ? 2 : 0
        Rectangle {
            required property int index
            x: 7 - index * 3; y: 1 + index * 2
            width: g.width - 10; height: g.height - 6; radius: 3
            color: g.paper; border.width: 1.2; border.color: Theme.alpha(g.ink, 0.55 + index * 0.2)
        }
    }
    // front sheet with a folded corner
    Item {
        visible: g.kind !== "folder"
        x: g.kind === "stack" ? 1 : 3; y: g.kind === "stack" ? 5 : 1
        width: g.width - (g.kind === "stack" ? 10 : 6); height: g.height - (g.kind === "stack" ? 6 : 2)
        Rectangle { anchors.fill: parent; radius: 3; color: g.paper; border.width: 1.5; border.color: g.ink }
        Rectangle { anchors.right: parent.right; anchors.top: parent.top; width: 8; height: 8; color: Theme.alpha(g.ink, 0.35) }
        Column {
            visible: g.kind === "file"
            x: 4; y: 10; spacing: 3
            Repeater { model: 3; Rectangle { width: [12, 9, 11][index]; height: 1.5; radius: 1; color: Theme.alpha(g.ink, 0.7); required property int index } }
        }
        Text {
            visible: g.kind === "stack"
            anchors.centerIn: parent; anchors.verticalCenterOffset: 1
            text: g.count > 99 ? "99+" : g.count
            color: g.ink; font.family: Theme.sans; font.pixelSize: Theme.fXs; font.bold: true
        }
    }
}
