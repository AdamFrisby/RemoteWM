import QtQuick
import QtQuick.Window
import RemoteWM.Render

// One remote application window as a real local top-level window (ADR 0009). The frame, title strip and
// trust-zone badge are drawn locally in the owning endpoint's host colour — never from remote pixels — so
// provenance is always visible. The pixels come from the window's own surface when core provides one
// (item.pixelSource === "surface": the whole surface, never a crop, so an overlapped remote window still shows
// all of itself) and otherwise from a crop of the session surface. Position and size are the user's, locally;
// with "follow remote geometry" the local window tracks the remote one and local moves are sent to it.
// A popup row (menu, tooltip: item.popup) is the same component without chrome: a borderless child with a
// one-pixel host-coloured edge, placed relative to its parent's local window and scaled with it.
Window {
    id: win
    required property var item      // remoteWindow row
    property var seamlessHost: null
    property string remotewmWindowId: item.id     // read by the shell's event filter
    readonly property bool popup: item.popup === true
    property bool remotewmPopup: popup            // composed above its parent in screenshots
    property var ep: backend.endpointsById[item.endpointId] || ({})
    readonly property color hostInk: Theme.inkOn(hostColour)
    readonly property color hostColour: ep.colour || Theme.idle
    readonly property int frame: popup ? 1 : 3
    readonly property int strip: popup ? 0 : 26
    readonly property var parentWin: popup && seamlessHost ? seamlessHost.windowFor(item.parentId) : null
    readonly property bool isLive: ep.freshness === "live" || ep.freshness === "quiet"
    readonly property bool inputTarget: shell.targetWindowId === item.id && (shell.inputOwner === "RemoteFocused" || shell.inputOwner === "RemoteExclusive")
    readonly property bool follow: settings.followRemoteGeometry
    readonly property bool ownSurface: item.pixelSource === "surface"
    readonly property bool viewOnly: item.viewOnly === true
    flags: popup ? (Qt.ToolTip | Qt.FramelessWindowHint | Qt.WindowDoesNotAcceptFocus) : (Qt.Window | Qt.FramelessWindowHint)
    color: hostColour
    // Taskbar / window-list title: "<window title> — <host>".
    title: (item.title || item.app || "Window") + " — " + (ep.name || "remote")
    visible: !popup || parentWin !== null     // a popup without a parent window on screen is not shown on its own
    minimumWidth: popup ? 1 : 200; minimumHeight: popup ? 1 : 140

    // ---- per-window stream tier (core: report_window_visibility) ----
    // focused = this window owns input; visible = on screen; hidden = minimised / not shown (stream paused).
    readonly property string tier: !ownSurface ? ""
        : !win.visible || win.visibility === Window.Minimized || win.visibility === Window.Hidden || item.state === "minimised" ? "hidden"
        : inputTarget || (popup && parentWin && parentWin.inputTarget) ? "focused" : "visible"
    onTierChanged: if (tier !== "") backend.reportWindowVisibility(item.id, tier)

    component StripButton: Rectangle {
        id: sb
        property string glyph: ""
        property string label: ""
        signal activated()
        width: 20; height: 18; radius: 3; color: sbArea.containsMouse ? win.hostInk : "transparent"
        Accessible.role: Accessible.Button
        Accessible.name: sb.label
        Accessible.onPressAction: sb.activated()
        Text { anchors.centerIn: parent; text: sb.glyph; color: sbArea.containsMouse ? win.hostColour : win.hostInk; font.pixelSize: Theme.fSm; font.bold: true }
        MouseArea { id: sbArea; anchors.fill: parent; hoverEnabled: true; onClicked: sb.activated() }
    }

    // ---- geometry ----
    property bool applying: false
    function remoteToLocal() {   // local geometry that shows the remote window 1:1 at its remote position
        var o = Screen.virtualX !== undefined ? Qt.point(Screen.virtualX, Screen.virtualY) : Qt.point(0, 0)
        return Qt.rect(o.x + item.rx - frame, o.y + item.ry - strip - frame, item.rw + frame * 2, item.rh + strip + frame * 2)
    }
    function place(r) { applying = true; x = r.x; y = r.y; width = Math.max(minimumWidth, r.width); height = Math.max(minimumHeight, r.height); applying = false }
    // Popup: where the remote popup sits relative to its parent, mapped through the parent's local scale.
    function placePopup() {
        var p = parentWin
        if (!popup || !p || !p.item || p.item.rw <= 0 || p.item.rh <= 0) return
        var cw = p.width - p.frame * 2, ch = p.height - p.strip - p.frame * 2
        var s = Math.min(cw / p.item.rw, ch / p.item.rh)                       // the parent shows its content "contain"
        var ox = p.x + p.frame + (cw - p.item.rw * s) / 2, oy = p.y + p.strip + p.frame + (ch - p.item.rh * s) / 2
        place(Qt.rect(Math.round(ox + (item.rx - p.item.rx) * s) - frame, Math.round(oy + (item.ry - p.item.ry) * s) - frame,
                      Math.round(item.rw * s) + frame * 2, Math.round(item.rh * s) + frame * 2))
    }
    onParentWinChanged: placePopup()
    Connections {
        target: win.parentWin
        function onXChanged() { win.placePopup() }
        function onYChanged() { win.placePopup() }
        function onWidthChanged() { win.placePopup() }
        function onHeightChanged() { win.placePopup() }
        function onItemChanged() { win.placePopup() }
    }
    Component.onCompleted: {
        if (seamlessHost) seamlessHost.register(item.id, win)
        if (tier !== "") backend.reportWindowVisibility(item.id, tier)
        if (popup) { placePopup(); return }
        if (follow) place(remoteToLocal())
        else if (item.hintW > 0) place(Qt.rect(item.hintX, item.hintY, item.hintW, item.hintH))
        else {   // cascade per host so equal remote layouts on different hosts do not hide each other
            var r = remoteToLocal(), shift = 40 + ((ep.slot || 1) - 1) * 56
            place(Qt.rect(r.x + shift, r.y + shift + 20, r.width, r.height))
        }
        applyState()
    }
    onItemChanged: { if (popup) { placePopup(); return } if (follow && !pushRemote.running) place(remoteToLocal()); applyState() }
    onFollowChanged: if (follow && !popup) place(remoteToLocal())
    // Local move/resize while following: tell the remote window (debounced; never during our own placement).
    onXChanged: if (!applying && follow && !popup) pushRemote.restart()
    onYChanged: if (!applying && follow && !popup) pushRemote.restart()
    onWidthChanged: if (!applying && follow && !popup) pushRemote.restart()
    onHeightChanged: if (!applying && follow && !popup) pushRemote.restart()
    Timer {
        id: pushRemote
        interval: 120
        onTriggered: {
            var o = Screen.virtualX !== undefined ? Qt.point(Screen.virtualX, Screen.virtualY) : Qt.point(0, 0)
            backend.windowCommand(win.item.id, "moveResize", Qt.rect(win.x - o.x + win.frame, win.y - o.y + win.strip + win.frame, win.width - win.frame * 2, win.height - win.strip - win.frame * 2))
        }
    }
    function matchRemoteToLocal() { backend.windowCommand(item.id, "resize", Qt.rect(item.rx, item.ry, width - frame * 2, height - strip - frame * 2)) }

    // ---- minimise / close map to WindowCommands ----
    function applyState() {
        if (popup) return
        if (item.state === "minimised" && win.visibility !== Window.Minimized) showMinimized()
        else if (item.state !== "minimised" && win.visibility === Window.Minimized) showNormal()
    }
    onVisibilityChanged: (v) => {
        if (popup) return
        if (v === Window.Minimized && item.state !== "minimised") backend.windowCommand(item.id, "minimise")
        else if (v !== Window.Minimized && v !== Window.Hidden && item.state === "minimised") backend.windowCommand(item.id, "restore")
    }
    onClosing: (close) => { close.accepted = false; backend.windowCommand(item.id, "close") }
    onActiveChanged: if (!popup) { active ? shell.windowActivated(item.id) : shell.windowDeactivated(item.id) }
    Component.onDestruction: { if (seamlessHost) seamlessHost.unregister(item.id, win); shell.windowDeactivated(item.id) }

    Rectangle {
        id: titleStrip
        visible: !win.popup
        x: 0; y: 0; width: parent.width; height: win.strip + win.frame
        color: win.hostColour
        Accessible.role: Accessible.TitleBar
        Accessible.name: win.item.title + ", on " + (win.ep.name || "") + ", " + Theme.zoneLabel(win.ep.trustZone || "") + " trust zone, " + (win.ep.state || "") + (win.viewOnly ? ", view only: another controller owns input" : win.inputTarget ? ", keyboard input target" : "")
        MouseArea { anchors.fill: parent; onPressed: win.startSystemMove(); onDoubleClicked: win.matchRemoteToLocal() }
        Row {
            // Provenance (host, zone, title) never runs under the buttons: it is clipped to what is left of them.
            x: win.frame + 3; anchors.verticalCenter: parent.verticalCenter; spacing: 6
            width: Math.max(0, stripButtons.x - x - 6); height: parent.height; clip: true
            Rectangle {
                height: 18; width: hostRow.implicitWidth + 10; radius: 3; color: win.hostInk; anchors.verticalCenter: parent.verticalCenter
                Row {
                    id: hostRow
                    anchors.centerIn: parent; spacing: 5
                    Text { visible: win.ep.slot > 0; text: win.ep.slot || ""; color: win.hostColour; font.family: Theme.mono; font.pixelSize: Theme.fXs; font.bold: true }
                    Text { text: win.ep.name || ""; color: win.hostColour; font.family: Theme.sans; font.pixelSize: Theme.fXs; font.bold: true }
                    Text { text: Theme.osLabel(win.ep.os); color: Theme.alpha(win.hostColour, 0.7); font.family: Theme.mono; font.pixelSize: 9 }
                }
            }
            // Trust-zone badge: text + shape, drawn locally.
            Rectangle {
                height: 18; width: zoneBadge.implicitWidth + 10; radius: 3; anchors.verticalCenter: parent.verticalCenter
                color: win.ep.protectedZone === true ? (Theme.light ? "#FFF3E9" : "#2A1208") : Theme.alpha(win.hostInk, 0.22)
                border.width: 1; border.color: win.ep.protectedZone === true ? Theme.protectedZone : Theme.alpha(win.hostInk, 0.5)
                Text { id: zoneBadge; anchors.centerIn: parent; text: (win.ep.protectedZone === true ? "▲ " : "◆ ") + Theme.zoneLabel(win.ep.trustZone || "work"); color: win.ep.protectedZone === true ? Theme.protectedZone : win.hostInk; font.family: Theme.sans; font.pixelSize: Theme.fXs; font.bold: true }
            }
            Text {
                elide: Text.ElideRight
                text: win.item.title; color: win.hostInk; font.family: Theme.sans; font.pixelSize: Theme.fSm; font.bold: true; anchors.verticalCenter: parent.verticalCenter
            }
        }
        Row {
            id: stripButtons
            anchors.right: parent.right; anchors.rightMargin: win.frame + 2; anchors.verticalCenter: parent.verticalCenter; spacing: 5
            Rectangle {
                visible: win.inputTarget && !win.viewOnly
                height: 18; width: inputText.implicitWidth + 10; radius: 3; color: Theme.highContrast ? Theme.focusMarker : win.hostInk
                Text { id: inputText; anchors.centerIn: parent; text: "⌨ INPUT"; color: Theme.highContrast ? Theme.focusMarkerInk : win.hostColour; font.family: Theme.sans; font.pixelSize: Theme.fXs; font.bold: true }
            }
            // Observer: another controller owns the endpoint's seamless input; core drops what is sent to this window.
            Text { objectName: "viewOnlyLabel"; visible: win.viewOnly; text: "◉ view only (another controller owns input)"; color: win.hostInk; font.family: Theme.sans; font.pixelSize: Theme.fXs; font.bold: true; anchors.verticalCenter: parent.verticalCenter; Accessible.name: text }
            Text { visible: !win.isLive; text: (win.ep.state || "").toUpperCase() + " · NOT LIVE"; color: win.hostInk; font.family: Theme.sans; font.pixelSize: Theme.fXs; font.bold: true; anchors.verticalCenter: parent.verticalCenter }
            Text { visible: win.ownSurface && win.width >= 520; text: "▣ own surface"; color: win.hostInk; font.family: Theme.sans; font.pixelSize: Theme.fXs; anchors.verticalCenter: parent.verticalCenter }
            Text { visible: win.follow; text: "⇄ follows remote"; color: win.hostInk; font.family: Theme.sans; font.pixelSize: Theme.fXs; anchors.verticalCenter: parent.verticalCenter }
            StripButton { glyph: "⤢"; label: "Resize the remote window to this local size"; onActivated: win.matchRemoteToLocal() }
            StripButton { glyph: "–"; label: "Minimise " + win.item.title + " on " + (win.ep.name || ""); onActivated: backend.windowCommand(win.item.id, "minimise") }
            StripButton { glyph: "✕"; label: "Close " + win.item.title + " on " + (win.ep.name || ""); onActivated: backend.windowCommand(win.item.id, "close") }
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
            // Crop of the session surface, or the whole of the window's own surface.
            sourceRect: win.ownSurface ? Qt.rect(0, 0, 0, 0) : Qt.rect(win.item.sx, win.item.sy, win.item.sw, win.item.sh)
            fitMode: RemoteSurface.Contain
            freshness: backend.shielded ? RemoteSurface.Shielded : win.isLive ? RemoteSurface.Live
                     : win.ep.freshness === "blocked" ? RemoteSurface.Blocked : RemoteSurface.Stale
            live: win.isLive
            localCursor: true          // remote cursor shape as the local pointer (zero latency)
            windowCursorFallback: win.ownSurface
            cursorTarget: seamlessPointer
            Accessible.ignored: true
        }
        TransferDropZone {
            anchors.fill: parent
            enabled: win.isLive && !win.popup
            target: ({ windowId: win.item.id })
            surface: surface
        }
        StateOverlay { z: 2; anchors.fill: parent; ep: win.ep; visible: !win.popup && freshness !== "live" && freshness !== "quiet" }
        MouseArea {
            id: seamlessPointer
            anchors.fill: parent
            hoverEnabled: true
            acceptedButtons: Qt.AllButtons
            // Local point -> remote pixel (desktop pixels for a crop, surface pixels for an own surface).
            function send(kind, mouse) {
                var p = surface.mapToRemote(mouse.x, mouse.y, pressedButtons !== 0 && kind !== 1)
                shell.windowPointer(win.item.id, kind, p.x, p.y, mouse.buttons, mouse.button, 0, 0)
            }
            // Drag out (ADR 0012): the pointer leaves the window with a button held -> core catches the remote
            // drag; while it does, pointer events are not forwarded (the agent ends the remote drag itself).
            readonly property var xfer: typeof transfers !== "undefined" ? transfers : null
            property bool outTried: false   // one drag-out attempt per press
            onPositionChanged: (mouse) => {
                if (xfer && xfer.dragOutActive) return
                if (xfer && !outTried && (mouse.buttons & Qt.LeftButton) && !win.popup && (mouse.x < 0 || mouse.y < 0 || mouse.x >= width || mouse.y >= height)) {
                    outTried = true
                    var edge = surface.mapToRemote(Math.max(0, Math.min(width - 1, mouse.x)), Math.max(0, Math.min(height - 1, mouse.y)), true)
                    xfer.beginDragOut(win.item.id, edge.x, edge.y, 1)
                    if (xfer.dragOutActive) return
                }
                send(0, mouse)
            }
            onPressed: (mouse) => { outTried = false; send(1, mouse) }
            onReleased: (mouse) => {
                if (xfer && xfer.dragOutActive) { xfer.dragOutButtonReleased(); return }
                send(2, mouse)
            }
            onWheel: (wheel) => {
                var p = surface.mapToRemote(wheel.x, wheel.y)
                shell.windowPointer(win.item.id, 3, p.x, p.y, wheel.buttons, 0, wheel.angleDelta.x || wheel.pixelDelta.x * 3,
                                       wheel.angleDelta.y || wheel.pixelDelta.y * 3)
            }
        }
    }
    // High-contrast input marker around the whole window.
    Rectangle { visible: Theme.highContrast && win.inputTarget; anchors.fill: parent; color: "transparent"; border.width: 2; border.color: Theme.focusMarker }
    // Resize grip (bottom-right corner of the host-coloured frame).
    MouseArea {
        visible: !win.popup
        width: 16; height: 16
        anchors.right: parent.right; anchors.bottom: parent.bottom
        cursorShape: Qt.SizeFDiagCursor
        onPressed: win.startSystemResize(Qt.RightEdge | Qt.BottomEdge)
        Accessible.role: Accessible.Grip
        Accessible.name: "Resize window"
        Rectangle { anchors.right: parent.right; anchors.bottom: parent.bottom; width: 10; height: 10; color: win.hostInk; opacity: 0.55 }
    }
}
