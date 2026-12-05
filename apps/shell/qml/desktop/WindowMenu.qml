import QtQuick

// Title-bar context menu of a desktop-mode window. The entries come from desktop.windowMenu(id); what is local
// to this client and what changes the window for every client is spelled out in the labels.
Item {
    id: menu
    property string windowId: ""
    property bool open: false
    property var entries: []
    property int sel: -1
    visible: open
    function openAt(id, sx, sy) {
        windowId = id
        entries = desktop.windowMenu(id)
        if (entries.length === 0) return
        card.x = Math.max(8, Math.min(width - card.width - 8, sx))
        card.y = Math.max(8, Math.min(height - card.height - 8, sy))
        sel = -1
        open = true
    }
    function close() { open = false }
    function run(i) {
        var e = entries[i]
        if (!e || e.separator || !e.enabled) return
        close()
        desktop.windowAction(windowId, e.action, e.arg)
    }
    function step(d) {
        var n = entries.length, i = sel
        for (var k = 0; k < n; ++k) {
            i = ((i + d) % n + n) % n
            if (!entries[i].separator && entries[i].enabled) { sel = i; return }
        }
    }
    function handleKey(key) {
        if (key === Qt.Key_Escape) close()
        else if (key === Qt.Key_Down || key === Qt.Key_Tab) step(1)
        else if (key === Qt.Key_Up || key === Qt.Key_Backtab) step(-1)
        else if (key === Qt.Key_Return || key === Qt.Key_Enter || key === Qt.Key_Space) run(sel)
    }
    MouseArea { anchors.fill: parent; acceptedButtons: Qt.AllButtons; onPressed: menu.close() }
    Rectangle {
        id: card
        objectName: "windowMenuCard"
        width: 268; height: col.implicitHeight + 12
        radius: Theme.radius + 2
        color: Theme.surface1
        border.width: 1; border.color: Theme.lineStrong
        Accessible.role: Accessible.PopupMenu
        Accessible.name: "Window menu"
        MouseArea { anchors.fill: parent; acceptedButtons: Qt.AllButtons }
        Column {
            id: col
            x: 6; y: 6; width: parent.width - 12
            Repeater {
                model: menu.entries
                Item {
                    id: row
                    required property var modelData
                    required property int index
                    width: col.width
                    height: modelData.separator ? 9 : 28
                    Rectangle { visible: row.modelData.separator === true; anchors.verticalCenter: parent.verticalCenter; width: parent.width; height: 1; color: Theme.line }
                    Rectangle {
                        visible: !row.modelData.separator
                        anchors.fill: parent; radius: 5
                        color: (rowArea.containsMouse || menu.sel === row.index) && row.modelData.enabled ? Theme.surface3 : "transparent"
                        Text { x: 8; anchors.verticalCenter: parent.verticalCenter; text: row.modelData.checked ? "✓" : ""; color: Theme.local; font.family: Theme.sans; font.pixelSize: Theme.fMd; font.bold: true }
                        Text {
                            x: 28; width: parent.width - 36; elide: Text.ElideRight; anchors.verticalCenter: parent.verticalCenter
                            text: row.modelData.label || ""
                            color: row.modelData.enabled ? (row.modelData.action === "close" ? Theme.danger : Theme.text) : Theme.textFaint
                            font.family: Theme.sans; font.pixelSize: Theme.fMd - 1
                        }
                        MouseArea { id: rowArea; anchors.fill: parent; hoverEnabled: true; onClicked: menu.run(row.index) }
                        Accessible.role: Accessible.MenuItem
                        Accessible.name: row.modelData.label || ""
                    }
                }
            }
        }
    }
}
