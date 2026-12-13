import QtQuick

// Overview / Exposé of desktop mode: every window of the current virtual desktop as a live thumbnail (minimised
// ones included), plus the pager strip of all desktops. Click or Enter activates, the strip switches desktops.
Item {
    id: ov
    property int revision: 0
    visible: desktop.overviewOpen
    // Top-level windows of the current desktop, in order of appearance (the order the arrow keys walk).
    readonly property var shown: {
        revision
        desktop.overviewFilter
        var out = [], m = desktop.windows
        for (var i = 0; i < m.count; ++i) {
            var w = m.get(i)
            if (w.popup || w.parentId !== "" || !desktop.overviewMatches(w)) continue
            if (w.sticky || w.desktop === desktop.currentDesktop) out.push(w)
        }
        return out
    }
    Connections {
        target: desktop.windows
        function onDataChanged() { ov.revision++ }
        function onRowsInserted() { ov.revision++ }
        function onRowsRemoved() { ov.revision++ }
    }
    Connections { target: desktop; function onCurrentDesktopChanged() { ov.revision++ } }

    // Grid that keeps cells near 16:10 and fills the area.
    readonly property real gridW: width - 96
    readonly property real gridH: height - pager.height - 120 - monitorRow.height
    readonly property int cols: {
        var n = Math.max(1, shown.length), best = 1, bestSize = 0
        for (var c = 1; c <= n; ++c) {
            var rows = Math.ceil(n / c)
            var w = Math.min(gridW / c, (gridH / rows) * 1.5)
            if (w > bestSize) { bestSize = w; best = c }
        }
        return best
    }
    readonly property int rowCount: Math.max(1, Math.ceil(shown.length / cols))
    readonly property real cellW: Math.min(520, gridW / cols, (gridH / rowCount) * 1.5)
    readonly property real cellH: cellW / 1.5

    Rectangle { anchors.fill: parent; color: Theme.bg; opacity: 0.86 }
    MouseArea { anchors.fill: parent; acceptedButtons: Qt.AllButtons; hoverEnabled: true; onClicked: desktop.closeOverview(); onWheel: (wheel) => wheel.accepted = true }

    // ---- pager strip ----
    Row {
        id: pager
        objectName: "overviewPager"
        anchors.horizontalCenter: parent.horizontalCenter
        y: 28; spacing: 12; height: 74
        Repeater {
            model: desktop.desktops
            Rectangle {
                id: dcell
                required property var modelData
                readonly property bool current: modelData.index === desktop.currentDesktop
                readonly property bool remote: modelData.remote === true   // ADR 0011: an endpoint's remote desktop
                readonly property color hostColor: modelData.hostColor || Theme.idle
                DropArea {
                    anchors.fill: parent
                    enabled: !dcell.remote
                    keys: ["window"]
                    onDropped: (drop) => {
                        desktop.moveWindowToDesktop(drop.source.windowId, dcell.modelData.index)
                        drop.acceptProposedAction()
                    }
                    Rectangle { anchors.fill: parent; visible: parent.containsDrag; color: Theme.alpha(Theme.local, 0.35) }
                }
                objectName: "overviewDesktop-" + modelData.index
                width: 150; height: 74; radius: Theme.radius + 2
                color: current ? Theme.surface3 : Theme.surface1
                border.width: current ? 2 : 1; border.color: remote ? hostColor : current ? Theme.local : Theme.line
                clip: true
                Accessible.role: Accessible.Button
                Accessible.name: modelData.name + (remote ? ", remote desktop" + (modelData.online ? "" : ", " + (modelData.stateLabel || "offline")) : ", " + modelData.windowCount + " windows") + (current ? ", current" : "")
                // Remote desktop: the live screen of the machine behind its name.
                Item {
                    visible: dcell.remote
                    anchors.fill: parent; anchors.margins: 2
                    Rectangle { anchors.fill: parent; radius: Theme.radius; color: Qt.tint(Theme.surface0, Theme.alpha(dcell.hostColor, 0.30)) }
                    WindowThumbnail {
                        anchors.fill: parent
                        visible: dcell.remote && dcell.modelData.online === true
                        windowId: dcell.remote && dcell.modelData.online === true ? (dcell.modelData.windowId || "") : ""
                        revision: dcell.modelData.thumbRevision || 0
                    }
                    Rectangle { anchors.bottom: parent.bottom; width: parent.width; height: 22; color: Theme.alpha(Theme.surface0, 0.78) }
                    Rectangle { width: parent.width; height: 3; color: dcell.hostColor }
                }
                Text { x: 12; y: dcell.remote ? 52 : 10; width: parent.width - 24 - (dcell.remote ? 0 : 20); elide: Text.ElideRight; text: dcell.modelData.name + (dcell.remote && !dcell.modelData.online ? " · " + (dcell.modelData.stateLabel || "offline") : ""); color: dcell.current || dcell.remote ? Theme.text : Theme.textDim; font.family: Theme.sans; font.pixelSize: dcell.remote ? Theme.fSm : Theme.fMd; font.bold: true }
                Text { visible: !dcell.remote; x: 12; y: 32; text: dcell.modelData.windowCount === 1 ? "1 window" : dcell.modelData.windowCount + " windows"; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fSm }
                Row {
                    visible: !dcell.remote
                    x: 12; y: 54; spacing: 4
                    Repeater { model: Math.min(8, dcell.modelData.windowCount); Rectangle { width: 12; height: 8; radius: 2; color: dcell.current ? Theme.local : Theme.lineStrong } }
                }
                KeyCap { anchors.right: parent.right; anchors.rightMargin: 8; y: 8; visible: dcell.modelData.index < 9; text: "" + (dcell.modelData.index + 1) }
                MouseArea { anchors.fill: parent; onClicked: desktop.switchDesktop(dcell.modelData.index) }
            }
        }
        Rectangle {
            width: 44; height: 74; radius: Theme.radius + 2; color: addArea.containsMouse ? Theme.surface3 : Theme.surface1; border.width: 1; border.color: Theme.line
            Text { anchors.centerIn: parent; text: "+"; color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fXl }
            MouseArea { id: addArea; anchors.fill: parent; hoverEnabled: true; onClicked: desktop.addDesktop() }
            Accessible.role: Accessible.Button
            Accessible.name: "New desktop"
        }
    }

    Text {
        anchors.top: pager.bottom
        anchors.topMargin: 10
        anchors.horizontalCenter: parent.horizontalCenter
        text: desktop.overviewFilter || "Type to filter windows · Drag a window to a desktop"
        textFormat: Text.PlainText
        color: desktop.overviewFilter ? Theme.local : Theme.textDim
        font.family: Theme.sans
        font.pixelSize: Theme.fMd
    }
    Row {
        id: monitorRow
        anchors.horizontalCenter: parent.horizontalCenter
        y: pager.y + pager.height + 38
        visible: workspace.displays.count > 1
        height: visible ? 40 : 0
        spacing: 8
        Repeater {
            model: workspace.displays
            Rectangle {
                id: monitor
                required property var item
                objectName: "overviewDisplay" + item.index
                width: Math.min(180, (ov.width - 64) / workspace.displays.count - 8)
                height: 30; radius: Theme.radius
                color: zone.containsDrag ? Theme.surface3 : Theme.surface1
                border.color: zone.containsDrag ? Theme.local : Theme.lineStrong
                Text {
                    anchors.centerIn: parent; width: parent.width - 16
                    horizontalAlignment: Text.AlignHCenter; elide: Text.ElideRight
                    font.family: Theme.sans; font.pixelSize: Theme.fSm
                    textFormat: Text.PlainText; color: Theme.text
                    text: "Display " + (monitor.item.index + 1) + " · " + monitor.item.name
                }
                DropArea {
                    id: zone
                    anchors.fill: parent; keys: ["window"]
                    onDropped: (drop) => {
                        const args = {window: drop.source.windowId, display: monitor.item.index}
                        if (desktop.runCommand("desktop.window.to_display", args)) drop.acceptProposedAction()
                    }
                }
            }
        }
    }
    // ---- windows ----
    Item {
        id: grid
        x: (parent.width - ov.cols * ov.cellW) / 2
        y: pager.y + pager.height + 44 + monitorRow.height + Math.max(0, (ov.gridH - ov.rowCount * ov.cellH) / 2)
        width: ov.cols * ov.cellW; height: ov.rowCount * ov.cellH
        Repeater {
            model: ov.shown
            Item {
                id: wcell
                required property var modelData
                required property int index
                readonly property bool selected: desktop.overviewSelection === modelData.id
                readonly property color host: modelData.hostColor || Theme.idle
                objectName: "overviewCell"
                // The last row is centred.
                readonly property int row: Math.floor(index / ov.cols)
                readonly property int inRow: row === ov.rowCount - 1 ? ov.shown.length - row * ov.cols : ov.cols
                x: (index % ov.cols) * ov.cellW + (ov.cols - inRow) * ov.cellW / 2
                y: row * ov.cellH
                width: ov.cellW; height: ov.cellH
                Accessible.role: Accessible.Button
                Accessible.name: modelData.title + " on " + modelData.endpointName
                Rectangle {
                    id: plate
                    anchors.fill: parent; anchors.margins: 10
                    radius: Theme.radiusLg
                    color: wcell.selected || cellArea.containsMouse ? Qt.tint(Theme.surface2, Theme.alpha(wcell.host, 0.20)) : Theme.alpha(Theme.surface1, 0.6)
                    border.width: wcell.selected ? 2 : 1
                    border.color: wcell.selected ? (Theme.highContrast ? Theme.focusMarker : wcell.host) : cellArea.containsMouse ? Theme.lineStrong : Theme.line
                    WindowThumbnail {
                        id: thumb
                        x: 12; y: 12; width: parent.width - 24; height: parent.height - 56
                        windowId: wcell.modelData.id
                        revision: ov.revision
                        opacity: wcell.modelData.minimised ? 0.55 : 1
                    }
                    // Host-coloured edge around the thumbnail's pixels.
                    Rectangle {
                        x: thumb.x + (thumb.width - thumb.fitW) / 2 - 2; y: thumb.y + (thumb.height - thumb.fitH) / 2 - 2
                        width: thumb.fitW + 4; height: thumb.fitH + 4
                        color: "transparent"; border.width: 2; border.color: Theme.alpha(wcell.host, wcell.modelData.active ? 1 : 0.55); radius: 2
                    }
                    Row {
                        x: 12; y: parent.height - 34; width: parent.width - 24; spacing: 8
                        Rectangle {
                            id: ochip
                            height: 18; width: ochipText.implicitWidth + 12; radius: 4; color: wcell.host
                            Text { id: ochipText; anchors.centerIn: parent; text: wcell.modelData.endpointName; color: Theme.inkOn(parent.color); font.family: Theme.sans; font.pixelSize: Theme.fXs; font.bold: true }
                        }
                        Text {
                            width: parent.width - ochip.width - 8 - (minTag.visible ? minTag.width + 8 : 0)
                            elide: Text.ElideRight; anchors.verticalCenter: parent.verticalCenter
                            text: wcell.modelData.title; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fMd - 1; font.bold: wcell.modelData.active === true
                        }
                        Text { id: minTag; visible: wcell.modelData.minimised === true; text: "minimised"; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs; anchors.verticalCenter: parent.verticalCenter }
                    }
                    MouseArea {
                        id: cellArea
                        anchors.fill: parent
                        hoverEnabled: true
                        drag.target: ghost
                        drag.smoothed: false
                        drag.onActiveChanged: if (drag.active) ghost.Drag.start()
                        onCanceled: ghost.Drag.cancel()
                        onPressed: (mouse) => {
                            const point = mapToItem(ov, mouse.x, mouse.y)
                            ghost.x = point.x - 70
                            ghost.y = point.y - 16
                            ghost.windowId = wcell.modelData.id
                            ghost.label = wcell.modelData.title
                        }
                        onReleased: if (ghost.Drag.active) ghost.Drag.drop()
                        onClicked: desktop.overviewActivate(wcell.modelData.id)
                    }
                    Rectangle {
                        visible: cellArea.containsMouse || closeArea.containsMouse
                        anchors.right: parent.right; anchors.top: parent.top; anchors.margins: 6
                        width: 24; height: 24; radius: 12; color: closeArea.containsMouse ? Theme.danger : Theme.surface3
                        Text { anchors.centerIn: parent; text: "✕"; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fSm }
                        MouseArea { id: closeArea; anchors.fill: parent; hoverEnabled: true; onClicked: desktop.close(wcell.modelData.id) }
                        Accessible.role: Accessible.Button
                        Accessible.name: "Close " + wcell.modelData.title
                    }
                }
            }
        }
    }
    Rectangle {
        id: ghost
        property string windowId
        property string label
        width: 140; height: 32; radius: Theme.radius
        color: Theme.surface3; border.color: Theme.local
        visible: Drag.active
        Drag.keys: ["window"]
        Drag.hotSpot: Qt.point(70, 16)
        Text { anchors.centerIn: parent; width: 124; text: ghost.label; textFormat: Text.PlainText; elide: Text.ElideRight; color: Theme.text }
    }
    Text {
        visible: ov.shown.length === 0
        anchors.centerIn: parent
        text: desktop.overviewFilter ? "No matching windows" : "No windows on " + ((desktop.desktops[desktop.currentDesktop] || {}).name || "this desktop")
        color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fLg
    }
    Row {
        anchors.horizontalCenter: parent.horizontalCenter; anchors.bottom: parent.bottom; anchors.bottomMargin: 18; spacing: 6
        KeyCap { text: "←→" }
        Text { text: "select"; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fSm; anchors.verticalCenter: parent.verticalCenter }
        KeyCap { text: "Enter" }
        Text { text: "activate"; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fSm; anchors.verticalCenter: parent.verticalCenter }
        KeyCap { text: "1…9" }
        Text { text: "desktop"; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fSm; anchors.verticalCenter: parent.verticalCenter }
        KeyCap { text: "Esc" }
        Text { text: "close"; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fSm; anchors.verticalCenter: parent.verticalCenter }
    }
}
