import QtQuick

// Alt+Tab switcher (ADR 0010): live thumbnails in most-recently-used order, each with its host colour and host
// name so that two hosts' copies of one application cannot be confused. Driven entirely by desktop.switcher;
// the selection is committed when the modifier is released (DesktopController), or by a click.
Item {
    id: sw
    readonly property var state: desktop.switcher
    readonly property var items: state.items || []
    readonly property int index: state.index || 0
    visible: state.open === true
    // Cells shrink when many windows are open; they wrap onto further rows before becoming unreadable.
    readonly property int perRow: Math.max(1, Math.min(items.length, Math.floor((width - 96) / 196)))
    readonly property int cellW: Math.max(180, Math.min(260, Math.floor((width - 96) / Math.max(1, perRow)) - 12))
    readonly property int cellH: Math.round(cellW * 0.62) + 48

    Rectangle { anchors.fill: parent; color: Theme.scrim; opacity: 0.45 }
    Rectangle {
        id: card
        objectName: "switcherCard"
        anchors.centerIn: parent
        width: flow.width + 32; height: flow.height + 68
        radius: Theme.radiusLg + 2
        color: Theme.alpha(Theme.surface1, 0.97)
        border.width: 1; border.color: Theme.lineStrong
        Accessible.role: Accessible.List
        Accessible.name: "Window switcher, " + sw.items.length + " windows"
        Text {
            x: 18; y: 12
            text: sw.state.mode === "sameapp" ? "Windows of this application" : sw.state.mode === "apps" ? "Applications" : "Switch window"
            color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fSm; font.bold: true; font.letterSpacing: 0.6
        }
        Row {
            anchors.right: parent.right; anchors.rightMargin: 18; y: 10; spacing: 6
            KeyCap { text: "Tab" }
            Text { text: "next"; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fSm; anchors.verticalCenter: parent.verticalCenter }
            KeyCap { text: "Esc" }
            Text { text: "cancel"; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fSm; anchors.verticalCenter: parent.verticalCenter }
        }
        Flow {
            id: flow
            x: 16; y: 40
            width: sw.perRow * (sw.cellW + 12) - 12
            spacing: 12
            Repeater {
                model: sw.items
                Rectangle {
                    id: cell
                    required property var modelData
                    required property int index
                    readonly property bool selected: index === sw.index
                    readonly property color host: modelData.hostColor || Theme.idle
                    objectName: "switcherCell"
                    width: sw.cellW; height: sw.cellH
                    radius: Theme.radius + 2
                    color: selected ? Qt.tint(Theme.surface3, Theme.alpha(host, 0.22)) : Theme.surface2
                    border.width: selected ? 2 : 1
                    border.color: selected ? (Theme.highContrast ? Theme.focusMarker : host) : Theme.line
                    Accessible.role: Accessible.ListItem
                    Accessible.name: modelData.title + " on " + modelData.endpointName + (selected ? ", selected" : "")
                    // Host colour strip: provenance at a glance.
                    Rectangle { x: 2; y: 2; width: parent.width - 4; height: 4; radius: 2; color: cell.host }
                    WindowThumbnail {
                        x: 8; y: 12; width: parent.width - 16; height: parent.height - 60
                        windowId: cell.modelData.id
                        opacity: cell.modelData.minimised ? 0.6 : 1
                    }
                    Row {
                        x: 8; y: parent.height - 42; width: parent.width - 16; spacing: 6
                        Rectangle {
                            height: 16; width: Math.min(chipText.implicitWidth + 10, cell.width * 0.55); radius: 4; color: cell.host
                            Text { id: chipText; anchors.centerIn: parent; width: parent.width - 8; elide: Text.ElideRight; horizontalAlignment: Text.AlignHCenter; text: cell.modelData.endpointName; color: Theme.inkOn(parent.color); font.family: Theme.sans; font.pixelSize: Theme.fXs; font.bold: true }
                        }
                        Text { visible: cell.modelData.minimised === true; text: "minimised"; color: Theme.textFaint; font.family: Theme.sans; font.pixelSize: Theme.fXs; anchors.verticalCenter: parent.verticalCenter }
                        Text { visible: cell.modelData.focusedByOther === true; text: "◉ " + cell.modelData.focusClientName; color: cell.modelData.focusClientColor || Theme.info; font.family: Theme.sans; font.pixelSize: Theme.fXs; font.bold: true; anchors.verticalCenter: parent.verticalCenter }
                    }
                    Text {
                        x: 8; y: parent.height - 22; width: parent.width - 16
                        elide: Text.ElideRight
                        text: cell.modelData.title
                        color: cell.selected ? Theme.text : Theme.textDim
                        font.family: Theme.sans; font.pixelSize: Theme.fSm; font.bold: cell.selected
                    }
                    MouseArea { anchors.fill: parent; onClicked: { desktop.switcherSelect(cell.index); desktop.switcherCommit() } }
                }
            }
        }
    }
    MouseArea { anchors.fill: parent; z: -1; onClicked: desktop.switcherCancel() }
}
