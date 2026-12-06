import QtQuick

// Virtual desktop pager: one miniature per desktop with the window rectangles in their host colours. A remote
// desktop (ADR 0011: an agentless endpoint's own virtual desktop) shows a live mini picture of that machine's
// screen in its host colour instead, with its name while it is offline or connecting.
// Click switches, the wheel steps, a task dragged over a miniature is highlighted (dropIndex) and dropped by
// the task bar, "+" adds a desktop.
Item {
    id: pager
    property var desktop: null
    property var windowRows: []
    property real screenX: 0                // origin of this display in desktop coordinates
    property real screenY: 0
    property real screenWidth: 1920
    property real screenHeight: 1080
    property int barHeight: 44
    property int dropIndex: -1
    readonly property var desktops: desktop && desktop.desktops ? desktop.desktops : []
    readonly property int current: desktop && desktop.currentDesktop !== undefined ? desktop.currentDesktop : 0
    readonly property real aspect: screenWidth > 0 && screenHeight > 0 ? Math.max(1.25, Math.min(2.4, screenWidth / screenHeight)) : 16 / 9
    readonly property int cellH: Math.max(16, barHeight - 16)
    readonly property int cellW: Math.round(cellH * aspect)
    signal contextRequested(int index, Item item)
    signal tipRequested(Item item, string text, bool on)

    implicitWidth: row.implicitWidth
    implicitHeight: barHeight
    Accessible.role: Accessible.PageTabList
    Accessible.name: "Virtual desktops"

    function cellAt(sceneX, sceneY) {
        for (var i = 0; i < cells.count; ++i) {
            var it = cells.itemAt(i)
            if (!it) continue
            var p = it.mapFromItem(null, sceneX, sceneY)
            if (p.x >= 0 && p.y >= 0 && p.x < it.width && p.y < it.height) return it.desktopIndex
        }
        return -1
    }
    function focusables() {
        var out = []
        for (var i = 0; i < cells.count; ++i) if (cells.itemAt(i)) out.push(cells.itemAt(i))
        out.push(addBtn)
        return out
    }
    function step(dir) {
        var n = desktops.length
        if (!desktop || n < 2) return
        var at = 0
        for (var i = 0; i < n; ++i) if (desktops[i].index === current) at = i
        desktop.switchDesktop(desktops[((at + dir) % n + n) % n].index)
    }

    Row {
        id: row
        anchors.verticalCenter: parent.verticalCenter
        spacing: 4
        Repeater {
            id: cells
            model: pager.desktops
            Item {
                id: cell
                required property var modelData
                required property int index
                readonly property int desktopIndex: modelData.index !== undefined ? modelData.index : index
                readonly property bool isCurrent: desktopIndex === pager.current
                readonly property bool isDrop: desktopIndex === pager.dropIndex
                readonly property bool remote: modelData.remote === true
                readonly property color hostColor: modelData.hostColor || Theme.idle
                readonly property var wins: remote ? [] : pager.windowRows.filter(function (w) { return !w.minimised && (w.sticky || w.desktop === cell.desktopIndex) })
                objectName: "pagerCell-" + desktopIndex
                width: pager.cellW; height: pager.cellH
                activeFocusOnTab: true
                Accessible.role: Accessible.PageTab
                Accessible.focusable: true
                Accessible.name: "Desktop " + (desktopIndex + 1) + (modelData.name ? ": " + modelData.name : "") + (remote ? ", remote desktop of " + (modelData.endpointName || "") + (modelData.online ? "" : ", " + (modelData.stateLabel || "offline")) : ", " + PanelFormat.count(modelData.windowCount || 0, "window")) + (isCurrent ? ", current" : "")
                Accessible.selected: isCurrent
                Accessible.onPressAction: pager.desktop.switchDesktop(desktopIndex)
                Keys.onPressed: (e) => {
                    if (e.key === Qt.Key_Return || e.key === Qt.Key_Enter || e.key === Qt.Key_Space) { pager.desktop.switchDesktop(cell.desktopIndex); e.accepted = true }
                    else if (e.key === Qt.Key_Menu || (e.key === Qt.Key_F10 && (e.modifiers & Qt.ShiftModifier))) { pager.contextRequested(cell.desktopIndex, cell); e.accepted = true }
                }
                Rectangle {
                    id: face
                    anchors.fill: parent
                    radius: 3
                    color: cell.isDrop ? Theme.alpha(Theme.local, 0.22) : cell.isCurrent ? Theme.surface3 : cellMouse.containsMouse ? Theme.surface2 : Theme.surface1
                    border.color: cell.activeFocus ? Theme.focusMarker : cell.isDrop || cell.isCurrent ? Theme.local : cell.remote ? cell.hostColor : Theme.lineStrong
                    border.width: cell.remote && cell.isCurrent ? 2 : 1
                    clip: true
                    Behavior on color { ColorAnimation { duration: Theme.animFast } }
                    // Remote desktop: the live screen of the machine (its own RemoteSurface), never window rectangles.
                    Loader {
                        anchors.fill: parent; anchors.margins: 1
                        active: cell.remote
                        objectName: "pagerRemote-" + cell.desktopIndex
                        sourceComponent: Item {
                            Rectangle { anchors.fill: parent; color: Qt.tint(Theme.surface0, Theme.alpha(cell.hostColor, 0.30)) }
                            // Loaded by URL: the panel also runs without the shell's render module (gallery, tests).
                            Loader {
                                anchors.fill: parent
                                visible: cell.modelData.online === true
                                source: cell.modelData.online === true ? Qt.resolvedUrl("WindowThumbnail.qml") : ""
                                onLoaded: {
                                    item.windowId = Qt.binding(function () { return cell.modelData.windowId || "" })
                                    item.revision = Qt.binding(function () { return cell.modelData.thumbRevision || 0 })
                                }
                            }
                            Rectangle { width: parent.width; height: 2; color: cell.hostColor }
                            Text {
                                visible: cell.modelData.online !== true
                                anchors.centerIn: parent; width: parent.width - 4
                                horizontalAlignment: Text.AlignHCenter; elide: Text.ElideRight
                                text: (cell.modelData.endpointName || cell.modelData.name || "") + "\n" + (cell.modelData.stateLabel || "offline")
                                color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Math.max(7, Theme.fXs - 2); maximumLineCount: 2
                            }
                        }
                    }
                    Repeater {
                        model: cell.wins
                        Rectangle {
                            required property var modelData
                            readonly property real sx: (face.width - 2) / Math.max(1, pager.screenWidth)
                            readonly property real sy: (face.height - 2) / Math.max(1, pager.screenHeight)
                            x: 1 + Math.round(((modelData.x || 0) - pager.screenX) * sx)
                            y: 1 + Math.round(((modelData.y || 0) - pager.screenY) * sy)
                            width: Math.max(4, Math.round((modelData.w || 0) * sx))
                            height: Math.max(3, Math.round((modelData.h || 0) * sy))
                            z: modelData.z || 0
                            radius: 1
                            color: Qt.tint(Theme.surface2, Theme.alpha(modelData.hostColor || Theme.idle, modelData.active ? 0.85 : 0.45))
                            border.width: 1
                            border.color: modelData.hostColor || Theme.idle
                        }
                    }
                    Text {
                        visible: cell.wins.length === 0 && !cell.remote
                        anchors.centerIn: parent
                        text: cell.desktopIndex + 1
                        color: cell.isCurrent ? Theme.local : Theme.textFaint
                        font.family: Theme.mono; font.pixelSize: Theme.fSm; font.bold: true
                    }
                }
                MouseArea {
                    id: cellMouse
                    anchors.fill: parent; hoverEnabled: true
                    acceptedButtons: Qt.LeftButton | Qt.RightButton
                    property int wheelAcc: 0
                    onClicked: (m) => { if (m.button === Qt.RightButton) pager.contextRequested(cell.desktopIndex, cell); else pager.desktop.switchDesktop(cell.desktopIndex) }
                    onContainsMouseChanged: pager.tipRequested(cell, "Desktop " + (cell.desktopIndex + 1) + (cell.modelData.name ? " · " + cell.modelData.name : "") + (cell.remote ? " · remote desktop" + (cell.modelData.online ? "" : " · " + (cell.modelData.stateLabel || "offline")) : ""), containsMouse)
                    onWheel: (w) => {
                        wheelAcc += w.angleDelta.y
                        while (wheelAcc >= 120) { wheelAcc -= 120; pager.step(-1) }
                        while (wheelAcc <= -120) { wheelAcc += 120; pager.step(1) }
                    }
                }
            }
        }
        PanelButton {
            id: addBtn
            objectName: "pagerAdd"
            width: 22; height: pager.cellH
            inset: 0; radius: 3
            tooltip: "Add desktop"
            onActivated: if (pager.desktop) pager.desktop.addDesktop()
            onHoveredChanged: pager.tipRequested(addBtn, tooltip, hovered)
            Text { anchors.centerIn: parent; text: "+"; color: addBtn.hovered ? Theme.text : Theme.textFaint; font.family: Theme.mono; font.pixelSize: Theme.fMd; font.bold: true }
        }
    }
}
