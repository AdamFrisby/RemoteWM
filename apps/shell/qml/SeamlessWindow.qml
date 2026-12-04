import QtQuick
import QtQuick.Window
import Rws.Render

// One remote application window presented as a local frameless top-level window (ADR 0009). The frame and
// title strip use the owning endpoint's host colour and carry its name, so provenance is always visible.
Window {
    id: win
    required property var item      // remoteWindow row
    property string rwsWindowId: item.id     // read by the shell's key filter
    property var ep: backend.endpointsById[item.endpointId] || ({})
    readonly property color hostColour: ep.colour || Theme.idle
    readonly property int frame: 3
    readonly property int strip: 24
    readonly property bool isLive: ep.freshness === "live" || ep.freshness === "quiet"
    flags: Qt.Window | Qt.FramelessWindowHint
    color: hostColour
    title: (ep.name || "") + " — " + item.title
    visible: item.state !== "minimised"
    minimumWidth: 200; minimumHeight: 140

    property bool applying: false
    function applyGeometry() { applying = true; x = item.x; y = item.y; width = item.w; height = item.h; applying = false }
    Component.onCompleted: applyGeometry()
    onItemChanged: if (item.x !== x || item.y !== y || item.w !== width || item.h !== height) applyGeometry()
    onXChanged: if (!applying) moveReport.restart()
    onYChanged: if (!applying) moveReport.restart()
    onWidthChanged: if (!applying) sizeReport.restart()
    onHeightChanged: if (!applying) sizeReport.restart()
    onActiveChanged: if (active) backend.windowActivateRequested(item.id)
    Timer { id: moveReport; interval: 60; onTriggered: if (win.x !== win.item.x || win.y !== win.item.y) backend.windowMoveRequested(win.item.id, win.x, win.y) }
    Timer { id: sizeReport; interval: 60; onTriggered: if (win.width !== win.item.w || win.height !== win.item.h) backend.windowResizeRequested(win.item.id, win.width, win.height) }

    Rectangle {
        id: titleStrip
        x: 0; y: 0; width: parent.width; height: win.strip + win.frame
        color: win.hostColour
        Accessible.role: Accessible.TitleBar
        Accessible.name: (win.ep.name || "") + ", " + win.item.title + ", " + (win.ep.state || "")
        MouseArea { anchors.fill: parent; onPressed: win.startSystemMove() }
        Row {
            x: win.frame + 3; anchors.verticalCenter: parent.verticalCenter; spacing: 6
            Rectangle {
                height: 18; width: hostRow.implicitWidth + 10; radius: 3; color: Theme.textOnAccent; anchors.verticalCenter: parent.verticalCenter
                Row {
                    id: hostRow
                    anchors.centerIn: parent; spacing: 5
                    Text { visible: win.ep.slot > 0; text: win.ep.slot || ""; color: win.hostColour; font.family: Theme.mono; font.pixelSize: Theme.fXs; font.bold: true }
                    Text { text: win.ep.name || ""; color: win.hostColour; font.family: Theme.sans; font.pixelSize: Theme.fXs; font.bold: true }
                    Text { text: Theme.osLabel(win.ep.os); color: Theme.alpha(win.hostColour, 0.7); font.family: Theme.mono; font.pixelSize: 9 }
                }
            }
            Text { visible: win.ep.protectedZone === true; text: "▲ PRODUCTION"; color: Theme.textOnAccent; font.family: Theme.sans; font.pixelSize: Theme.fXs; font.bold: true; anchors.verticalCenter: parent.verticalCenter }
            Text {
                width: Math.max(0, titleStrip.width - x - 150); elide: Text.ElideRight
                text: win.item.title; color: Theme.textOnAccent; font.family: Theme.sans; font.pixelSize: Theme.fSm; font.bold: true; anchors.verticalCenter: parent.verticalCenter
            }
        }
        Row {
            anchors.right: parent.right; anchors.rightMargin: win.frame + 2; anchors.verticalCenter: parent.verticalCenter; spacing: 6
            Text { visible: !win.isLive; text: (win.ep.state || "").toUpperCase() + " · NOT LIVE"; color: Theme.textOnAccent; font.family: Theme.sans; font.pixelSize: Theme.fXs; font.bold: true; anchors.verticalCenter: parent.verticalCenter }
            Rectangle {
                width: 20; height: 18; radius: 3; color: closeArea.containsMouse ? Theme.textOnAccent : "transparent"
                Accessible.role: Accessible.Button
                Accessible.name: "Close " + win.item.title + " on " + (win.ep.name || "")
                Accessible.onPressAction: backend.windowCloseRequested(win.item.id)
                Text { anchors.centerIn: parent; text: "✕"; color: closeArea.containsMouse ? win.hostColour : Theme.textOnAccent; font.pixelSize: Theme.fSm; font.bold: true }
                MouseArea { id: closeArea; anchors.fill: parent; hoverEnabled: true; onClicked: backend.windowCloseRequested(win.item.id) }
            }
        }
    }

    Rectangle {
        x: win.frame; y: win.strip + win.frame
        width: parent.width - win.frame * 2; height: parent.height - win.strip - win.frame * 2
        color: Theme.surface0
        RemoteSurface {
            id: surface
            anchors.fill: parent
            surfaceId: win.item.surfaceId
            sourceRect: Qt.rect(win.item.sx, win.item.sy, win.item.sw, win.item.sh)
            fitMode: RemoteSurface.Stretch
            freshness: backend.shielded ? RemoteSurface.Shielded : win.isLive ? RemoteSurface.Live
                     : win.ep.freshness === "blocked" ? RemoteSurface.Blocked : RemoteSurface.Stale
            live: win.isLive
        }
        StateOverlay { anchors.fill: parent; ep: win.ep }
        MouseArea {
            anchors.fill: parent
            hoverEnabled: true
            acceptedButtons: Qt.AllButtons
            function send(kind, mouse) {
                var p = surface.mapToRemote(mouse.x, mouse.y, pressedButtons !== 0 && kind !== 1)
                shell.windowPointer(win.item.id, kind, p.x, p.y, mouse.buttons, mouse.button, 0, 0)
            }
            onPositionChanged: (mouse) => send(0, mouse)
            onPressed: (mouse) => send(1, mouse)
            onReleased: (mouse) => send(2, mouse)
        }
    }
    // Resize grip (bottom-right corner of the host-coloured frame).
    MouseArea {
        width: 16; height: 16
        anchors.right: parent.right; anchors.bottom: parent.bottom
        cursorShape: Qt.SizeFDiagCursor
        onPressed: win.startSystemResize(Qt.RightEdge | Qt.BottomEdge)
        Rectangle { anchors.right: parent.right; anchors.bottom: parent.bottom; width: 10; height: 10; color: Theme.textOnAccent; opacity: 0.55 }
    }
}
