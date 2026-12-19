import QtQuick

// Hover preview of a task entry: one thumbnail per window with a close button; click activates, middle-click
// closes. Falls back to a compact list when the thumbnails would not fit the screen.
PanelPopup {
    id: preview
    property var desktop: null
    property var entry: null
    property var windows: []              // rows of desktop.windows belonging to the entry
    property bool showHostLabel: true
    readonly property int tileW: 216
    readonly property int tileH: 158
    readonly property int pad: 8
    readonly property int headerH: 26
    readonly property bool listMode: windows.length * (tileW + 6) + pad * 2 > Math.max(320, preview.width - 16)
    readonly property color hostColor: entry && entry.hostColor ? entry.hostColor : Theme.idle
    signal activated(string windowId)
    signal closeRequested(string windowId)
    property string hoveredWindow: ""
    function peek(id, hovering) {
        if (!desktop) return
        if (hovering && open) {
            hoveredWindow = id
            desktop.peekId = id
        } else if (hoveredWindow === id) {
            if (desktop.peekId === id) desktop.peekId = ""
            hoveredWindow = ""
        }
    }
    onOpenChanged: if (!open) peek(hoveredWindow, false)
    Component.onDestruction: peek(hoveredWindow, false)

    cardWidth: listMode ? 340 : Math.max(tileW, windows.length * tileW + Math.max(0, windows.length - 1) * 6) + pad * 2
    cardHeight: headerH + pad + (listMode ? Math.min(windows.length, 12) * 32 : tileH) + pad
    onWindowsChanged: if (open && windows.length === 0) close()

    // Attribution: every preview says which machine these windows are on.
    Row {
        x: preview.pad + 2; y: 6; height: preview.headerH - 6; spacing: 6
        Rectangle { width: 8; height: 8; radius: 2; color: preview.hostColor; anchors.verticalCenter: parent.verticalCenter }
        Text { text: preview.entry ? (preview.entry.endpointName || "") : ""; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fSm; font.bold: true; anchors.verticalCenter: parent.verticalCenter }
        Text { text: preview.entry ? "· " + (preview.entry.name || "") : ""; color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fSm; anchors.verticalCenter: parent.verticalCenter }
        Text { visible: preview.windows.length > 1; text: "· " + preview.windows.length + " windows"; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fSm; anchors.verticalCenter: parent.verticalCenter }
    }

    component CloseButton: Rectangle {
        id: cb
        property string windowTitle: ""
        signal activated()
        width: 20; height: 20; radius: 4
        color: cbMouse.containsMouse ? Theme.alpha(Theme.danger, 0.9) : "transparent"
        Accessible.role: Accessible.Button
        Accessible.name: "Close " + windowTitle
        Accessible.onPressAction: cb.activated()
        Text { anchors.centerIn: parent; text: "✕"; color: cbMouse.containsMouse ? Theme.textOnAccent : Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fSm; font.bold: true }
        MouseArea { id: cbMouse; anchors.fill: parent; hoverEnabled: true; onClicked: cb.activated() }
    }

    Row {
        visible: !preview.listMode
        x: preview.pad; y: preview.headerH + preview.pad; spacing: 6
        Repeater {
            model: preview.listMode ? [] : preview.windows
            Rectangle {
                id: tile
                required property var modelData
                HoverHandler { onHoveredChanged: preview.peek(tile.modelData.id, hovered) }
                objectName: "previewTile-" + modelData.id
                width: preview.tileW; height: preview.tileH
                radius: Theme.radius
                color: tileMouse.containsMouse ? Theme.surface3 : modelData.active ? Theme.surface2 : "transparent"
                border.width: 1
                border.color: modelData.active ? preview.hostColor : tileMouse.containsMouse ? Theme.lineStrong : "transparent"
                Accessible.role: Accessible.Button
                Accessible.name: (modelData.title || "") + (modelData.minimised ? ", minimised" : "") + (modelData.active ? ", active" : "")
                Accessible.onPressAction: preview.activated(modelData.id)
                MouseArea {
                    id: tileMouse
                    anchors.fill: parent; hoverEnabled: true
                    acceptedButtons: Qt.LeftButton | Qt.MiddleButton
                    onClicked: (m) => { if (m.button === Qt.MiddleButton) preview.closeRequested(tile.modelData.id); else preview.activated(tile.modelData.id) }
                }
                PanelIcon { x: 8; y: 7; size: 16; source: tile.modelData.iconUrl || ""; name: tile.modelData.title || ""; tint: preview.hostColor }
                Text {
                    x: 30; y: 6; width: parent.width - 30 - 28; height: 18
                    verticalAlignment: Text.AlignVCenter
                    text: tile.modelData.title || ""; elide: Text.ElideRight
                    color: tile.modelData.minimised ? Theme.textDim : Theme.text
                    font.family: Theme.sans; font.pixelSize: Theme.fSm; font.bold: !!tile.modelData.active
                }
                CloseButton {
                    objectName: "previewClose-" + tile.modelData.id
                    x: parent.width - 26; y: 5; windowTitle: tile.modelData.title || ""
                    onActivated: preview.closeRequested(tile.modelData.id)
                }
                WindowThumb {
                    id: tileThumb
                    x: 8; y: 30; width: parent.width - 16; height: parent.height - 30 - 8
                    desktop: preview.desktop; win: tile.modelData; hostColor: preview.hostColor
                }
                // State of the window, over the thumbnail so every tile keeps the same geometry.
                Rectangle {
                    visible: !!tile.modelData.minimised || !!tile.modelData.focusedByOther || !!tile.modelData.urgent
                    x: tileThumb.x + Math.round((tileThumb.width - width) / 2); y: tileThumb.y + tileThumb.height - height - 6
                    width: statusRow.implicitWidth + 12; height: 18; radius: 9
                    color: Theme.alpha(Theme.surface0, 0.9)
                    border.width: 1; border.color: tile.modelData.urgent ? Theme.alpha(Theme.warn, 0.7) : Theme.line
                    Row {
                        id: statusRow
                        anchors.centerIn: parent; spacing: 6
                        Text { visible: !!tile.modelData.urgent; text: "needs attention"; color: Theme.warn; font.family: Theme.sans; font.pixelSize: Theme.fXs; font.bold: true }
                        Text { visible: !!tile.modelData.minimised; text: "minimised"; color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fXs }
                        Row {
                            visible: !!tile.modelData.focusedByOther; spacing: 4
                            Rectangle { width: 7; height: 7; radius: 4; color: tile.modelData.focusClientColor || Theme.info; anchors.verticalCenter: parent.verticalCenter }
                            Text { text: "in use by " + (tile.modelData.focusClientName || "another client"); color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fXs }
                        }
                    }
                }
            }
        }
    }

    Column {
        visible: preview.listMode
        x: preview.pad; y: preview.headerH + preview.pad; width: preview.cardWidth - preview.pad * 2
        Repeater {
            model: preview.listMode ? preview.windows.slice(0, 12) : []
            Rectangle {
                id: line
                required property var modelData
                HoverHandler { onHoveredChanged: preview.peek(line.modelData.id, hovered) }
                objectName: "previewTile-" + modelData.id
                width: parent.width; height: 32; radius: 5
                color: lineMouse.containsMouse ? Theme.surface3 : "transparent"
                Accessible.role: Accessible.Button
                Accessible.name: modelData.title || ""
                Accessible.onPressAction: preview.activated(modelData.id)
                MouseArea {
                    id: lineMouse
                    anchors.fill: parent; hoverEnabled: true
                    acceptedButtons: Qt.LeftButton | Qt.MiddleButton
                    onClicked: (m) => { if (m.button === Qt.MiddleButton) preview.closeRequested(line.modelData.id); else preview.activated(line.modelData.id) }
                }
                Rectangle { visible: !!line.modelData.active; width: 3; height: 16; radius: 1.5; anchors.verticalCenter: parent.verticalCenter; color: preview.hostColor }
                PanelIcon { x: 10; anchors.verticalCenter: parent.verticalCenter; size: 16; source: line.modelData.iconUrl || ""; name: line.modelData.title || ""; tint: preview.hostColor }
                Text {
                    x: 34; width: parent.width - 34 - 30; anchors.verticalCenter: parent.verticalCenter
                    text: line.modelData.title || ""; elide: Text.ElideRight
                    color: line.modelData.minimised ? Theme.textDim : Theme.text
                    font.family: Theme.sans; font.pixelSize: Theme.fSm; font.bold: !!line.modelData.active
                }
                CloseButton {
                    objectName: "previewClose-" + line.modelData.id
                    x: parent.width - 26; anchors.verticalCenter: parent.verticalCenter; windowTitle: line.modelData.title || ""
                    onActivated: preview.closeRequested(line.modelData.id)
                }
            }
        }
    }
}
