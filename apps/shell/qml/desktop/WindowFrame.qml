import QtQuick
import RemoteWM.Render

// One remote application window inside a desktop surface (ADR 0010). The frame, title bar and host chip are
// drawn locally in the owning endpoint's host colour — never from remote pixels — so provenance is always
// visible. Position, stacking, minimise and virtual desktop are local; resize, maximise and close go to the
// endpoint and every client follows. `item` is a row of desktop.windows (desktop coordinates); `origin` is the
// top-left corner of the display this surface stands for.
Item {
    id: frame
    required property var item
    required property point framePosition
    property point origin: Qt.point(0, 0)
    property size surfaceSize: Qt.size(0, 0)
    signal menuRequested(string windowId, real sx, real sy)   // surface coordinates

    readonly property color host: item.hostColor || Theme.idle
    readonly property bool active: item.active === true
    readonly property bool peeking: desktop.peekId === item.id
    readonly property bool popup: item.popup === true
    readonly property bool compact: desktop.settings.compactChrome === true ||
        (desktop.settings.preferNativeControls && (ep.os === "windows" || ep.windowsHost === true) &&
         ep.seamlessSource === "agent" && /^(CalculatorApp|Calculator|Notepad|WindowsTerminal|msedge|chrome|firefox|Code|mspaint)(?:\.exe)?$/i.test(item.appName || ""))
    readonly property bool decorated: item.decorated === true && !popup
    readonly property bool maximised: item.maximised === true
    readonly property int tb: decorated ? desktop.frameMetrics.title : 0
    readonly property int bw: decorated && !maximised ? desktop.frameMetrics.border : 0
    readonly property var ep: backend.endpointsById[item.endpointId] || ({})
    readonly property bool onThisDisplay: x < surfaceSize.width && y < surfaceSize.height && x + width > 0 && y + height > 0
    // Chrome colours: the host colour carries focus; an inactive frame keeps a muted version of it.
    readonly property color edge: Theme.highContrast && active ? Theme.focusMarker : active ? host : Qt.tint(Theme.surface3, Theme.alpha(host, 0.42))
    readonly property color titleBg: active ? Theme.chrome("activeTitle", Qt.tint(Theme.surface2, Theme.alpha(host, 0.30)))
                                            : Theme.chrome("inactiveTitle", Qt.tint(Theme.surface1, Theme.alpha(host, 0.10)))
    readonly property color letterbox: Qt.tint(Theme.surface0, Theme.alpha(host, 0.22))

    x: framePosition.x - origin.x; y: framePosition.y - origin.y
    width: item.w; height: item.h
    z: peeking ? 1000000 : item.z
    visible: onThisDisplay && (peeking || item.visible === true || opacity > 0)
    opacity: peeking || item.visible === true ? 1 : 0
    scale: item.minimised && !peeking ? 0.8 : 1
    transformOrigin: desktop.settings.taskbarPosition === "top" ? Item.Top : Item.Bottom
    enabled: item.visible === true && !peeking
    Behavior on opacity { enabled: Theme.motion && !frame.popup && !headless && item.minimised; NumberAnimation { duration: 110 } }
    Behavior on scale { enabled: Theme.motion && !frame.popup && !headless; NumberAnimation { duration: 130; easing.type: Easing.OutCubic } }

    Accessible.role: Accessible.Window
    Accessible.name: item.title + ", on " + item.endpointName + (active ? ", active" : "") + (item.focusedByOther ? ", also focused by " + item.focusClientName : "")

    function toDesktop(source, mx, my) { var p = source.mapToItem(null, mx, my); return Qt.point(p.x + origin.x, p.y + origin.y) }

    // ---- shadow (a few translucent layers: no effects needed, works with the software renderer) ----
    Repeater {
        model: frame.decorated && !frame.maximised && !item.tiled && item.snap === "" ? 4 : 0
        Rectangle {
            required property int index
            x: -2 - index * 3; y: 1 - index * 2
            width: frame.width + 4 + index * 6; height: frame.height + 6 + index * 6
            radius: 9 + index * 3
            color: "#000000"; opacity: frame.active ? 0.13 - index * 0.025 : 0.08 - index * 0.016
        }
    }

    // ---- frame: rounded top, square bottom (remote pixels are never clipped to a curve) ----
    Rectangle { visible: frame.decorated; width: parent.width; height: Math.min(parent.height, frame.tb + frame.bw + 8); radius: frame.maximised || desktop.settings.squareCorners ? 0 : 8; color: frame.edge }
    Rectangle { visible: frame.decorated; y: frame.tb + frame.bw; width: parent.width; height: Math.max(0, parent.height - y); color: frame.edge }
    Rectangle {
        visible: frame.popup
        anchors.fill: parent; anchors.margins: -1
        border.width: 1; border.color: frame.host
        color: "transparent"
    }

    // ---- title bar ----
    Item {
        id: titleBar
        visible: frame.decorated
        x: frame.bw; y: frame.bw; width: parent.width - frame.bw * 2; height: frame.tb
        Rectangle { anchors.fill: parent; radius: frame.maximised || desktop.settings.squareCorners ? 0 : 6; color: frame.titleBg }
        Rectangle { y: parent.height - 8; width: parent.width; height: 8; color: frame.titleBg }
        Accessible.role: Accessible.TitleBar
        Accessible.name: item.title

        MouseArea {
            id: titleArea
            anchors.fill: parent
            acceptedButtons: Qt.LeftButton | Qt.RightButton | Qt.MiddleButton
            property point pressAt
            property point lastAt
            property bool dragging: false
            onPressed: (mouse) => {
                if (mouse.button === Qt.RightButton) { desktop.activate(item.id); var s = mapToItem(null, mouse.x, mouse.y); frame.menuRequested(item.id, s.x, s.y); return }
                if (mouse.button === Qt.MiddleButton) { desktop.minimise(item.id); return }
                desktop.activate(item.id)
                pressAt = frame.toDesktop(titleArea, mouse.x, mouse.y); dragging = false
            }
            onPositionChanged: (mouse) => {
                if (item.tiled || !(mouse.buttons & Qt.LeftButton)) return
                var p = frame.toDesktop(titleArea, mouse.x, mouse.y)
                if (!dragging) {
                    if (Math.abs(p.x - pressAt.x) < 4 && Math.abs(p.y - pressAt.y) < 4) return
                    dragging = true
                    desktop.beginDrag(item.id, pressAt.x, pressAt.y)
                }
                lastAt = p
                desktop.dragTo(item.id, p.x, p.y)
            }
            onReleased: (mouse) => {
                if (!dragging) return
                dragging = false
                var p = frame.toDesktop(titleArea, mouse.x, mouse.y)
                desktop.endDrag(item.id, p.x, p.y)
            }
            onCanceled: if (dragging) { dragging = false; desktop.endDrag(item.id, lastAt.x, lastAt.y) }
            onDoubleClicked: (mouse) => { if (mouse.button === Qt.LeftButton) desktop.toggleMaximise(item.id) }
        }

        Row {
            // Provenance (host, application, title) never runs under the buttons.
            x: 6; height: parent.height; spacing: 7
            width: Math.max(0, buttons.x - x - 8); clip: true
            Rectangle {
                id: hostChip
                objectName: "hostChip"
                anchors.verticalCenter: parent.verticalCenter
                height: 18; width: hostName.implicitWidth + 12; radius: 4
                color: frame.host
                Text { id: hostName; anchors.centerIn: parent; text: item.endpointName || "remote"; color: Theme.inkOn(parent.color); font.family: Theme.sans; font.pixelSize: Theme.fXs; font.bold: true }
            }
            AppIcon { anchors.verticalCenter: parent.verticalCenter; size: 16; source: item.iconUrl || ""; name: item.appName || item.title; tint: frame.host }
            Text {
                anchors.verticalCenter: parent.verticalCenter
                width: Math.max(0, parent.width - hostChip.width - 16 - 14)
                elide: Text.ElideRight
                text: item.title || item.appName || "Window"
                color: frame.active ? Theme.text : Theme.textDim
                font.family: Theme.sans; font.pixelSize: Theme.fMd - 1; font.bold: frame.active
            }
        }

        Row {
            id: buttons
            anchors.right: parent.right; anchors.rightMargin: 3
            height: parent.height; spacing: 2
            // Local state badges.
            Text { visible: item.alwaysOnTop === true; anchors.verticalCenter: parent.verticalCenter; text: "▲ on top"; color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fXs; rightPadding: 6 }
            Text { visible: item.sticky === true; anchors.verticalCenter: parent.verticalCenter; text: "◆ all desktops"; color: Theme.textDim; font.family: Theme.sans; font.pixelSize: Theme.fXs; rightPadding: 6 }
            Text { visible: !(item.live === true); anchors.verticalCenter: parent.verticalCenter; text: ((frame.ep.state || "not live") + "").toUpperCase(); color: Theme.warn; font.family: Theme.sans; font.pixelSize: Theme.fXs; font.bold: true; rightPadding: 6 }
            // History wants another size, but another client is attached: offer it instead of resizing under them.
            Rectangle {
                objectName: "applyLayoutChip"
                visible: item.sizeWithheld === true
                anchors.verticalCenter: parent.verticalCenter
                height: 18; width: applyText.implicitWidth + 12; radius: 9
                color: applyArea.containsMouse ? Theme.local : Theme.alpha(Theme.local, 0.18)
                border.width: 1; border.color: Theme.local
                Text { id: applyText; anchors.centerIn: parent; text: "⤢ apply my size"; color: applyArea.containsMouse ? Theme.textOnAccent : Theme.local; font.family: Theme.sans; font.pixelSize: Theme.fXs; font.bold: true }
                MouseArea { id: applyArea; anchors.fill: parent; hoverEnabled: true; onClicked: desktop.applyMyLayout() }
                Accessible.role: Accessible.Button
                Accessible.name: "Apply my stored size to " + item.title + " for every client"
            }
            Item { width: 4; height: 1 }
            FrameButton { glyph: "minimise"; label: "Minimise " + item.title + " (only on this client)"; onActivated: desktop.minimise(item.id) }
            FrameButton { id: maximiseButton; visible: !frame.compact; glyph: frame.maximised ? "restore" : "maximise"; label: (frame.maximised ? "Restore " : "Maximise ") + item.title + " (for every client)"; onActivated: desktop.toggleMaximise(item.id) }
            FrameButton { visible: !frame.compact; glyph: "close"; danger: true; label: "Close " + item.title + " on " + item.endpointName; onActivated: desktop.close(item.id) }
        }
    }

    component FrameButton: Rectangle {
        id: fb
        readonly property bool hovered: fbArea.containsMouse
        property string glyph: ""
        property string label: ""
        property bool danger: false
        signal activated()
        anchors.verticalCenter: parent.verticalCenter
        width: 30; height: 22; radius: 5
        color: fbArea.containsMouse ? (danger ? Theme.danger : Theme.alpha(Theme.text, 0.14)) : "transparent"
        Accessible.role: Accessible.Button
        Accessible.name: fb.label
        Accessible.onPressAction: fb.activated()
        readonly property color ink: fbArea.containsMouse && danger ? "#FFFFFF" : frame.active ? Theme.text : Theme.textDim
        // Glyphs are drawn, not typed: crisp at any text scale and independent of the font.
        Rectangle { visible: fb.glyph === "minimise"; anchors.centerIn: parent; anchors.verticalCenterOffset: 4; width: 10; height: 1.5; color: fb.ink }
        Rectangle { visible: fb.glyph === "maximise"; anchors.centerIn: parent; width: 10; height: 10; radius: 1; color: "transparent"; border.width: 1.5; border.color: fb.ink }
        Item {
            visible: fb.glyph === "restore"; anchors.centerIn: parent; width: 11; height: 11
            Rectangle { x: 3; y: 0; width: 8; height: 8; radius: 1; color: "transparent"; border.width: 1.5; border.color: fb.ink }
            Rectangle { x: 0; y: 3; width: 8; height: 8; radius: 1; color: fbArea.containsMouse ? Qt.tint(frame.titleBg, Theme.alpha(Theme.text, 0.14)) : frame.titleBg; border.width: 1.5; border.color: fb.ink }
        }
        Item {
            visible: fb.glyph === "close"; anchors.centerIn: parent; width: 12; height: 12
            Rectangle { anchors.centerIn: parent; width: 13; height: 1.5; rotation: 45; color: fb.ink; antialiasing: true }
            Rectangle { anchors.centerIn: parent; width: 13; height: 1.5; rotation: -45; color: fb.ink; antialiasing: true }
        }
        MouseArea { id: fbArea; anchors.fill: parent; hoverEnabled: true; onClicked: fb.activated() }
    }

    // ---- content: remote pixels at 1:1, or scaled to fit their slot (maximised / snapped for another size) ----
    Rectangle {
        id: area
        objectName: "contentArea"
        x: item.areaX - item.x; y: item.areaY - item.y
        width: item.areaW; height: item.areaH
        color: frame.popup ? "transparent" : frame.letterbox
        clip: true
        Hatch { anchors.fill: parent; visible: item.letterboxed === true; stripe: frame.host; stripeOpacity: 0.10; spacing: 18; thickness: 6 }
        MouseArea { anchors.fill: parent; acceptedButtons: Qt.AllButtons; onPressed: desktop.activate(item.id) }   // letterbox: focus only
        RemoteSurface {
            id: surface
            objectName: "surface"
            property int received: 0
            onFrameAdvanced: received++
            x: item.contentX - item.areaX; y: item.contentY - item.areaY
            width: item.contentW; height: item.contentH
            surfaceId: item.surfaceId || ""
            sourceRect: item.ownSurface === true ? Qt.rect(0, 0, 0, 0) : Qt.rect(item.sourceX, item.sourceY, item.sourceW, item.sourceH)
            fitMode: RemoteSurface.Stretch
            popupEdges: frame.popup && item.ownSurface === true
            smoothSampling: item.scale < 0.999 && !desktop.settings.nearestSampling
            freshness: backend.shielded ? RemoteSurface.Shielded : item.live === true ? RemoteSurface.Live
                     : frame.ep.freshness === "blocked" ? RemoteSurface.Blocked : RemoteSurface.Stale
            live: item.live === true
            localCursor: true          // the remote application's cursor shape, drawn locally (zero latency)
            windowCursorFallback: item.ownSurface === true
            cursorTarget: remotePointer
            Accessible.ignored: true
            MouseArea {
                id: remotePointer
                anchors.fill: parent
                hoverEnabled: true
                acceptedButtons: Qt.AllButtons
                // Local point -> pixel of the window's own surface (or of the session surface for a crop).
                function send(kind, mouse) {
                    var p = surface.mapToRemote(mouse.x, mouse.y, pressedButtons !== 0 && kind !== 1)
                    shell.windowPointer(item.id, kind, p.x, p.y, mouse.buttons, mouse.button, 0, 0)
                }
                // Drag out (ADR 0012): the pointer leaves the window with a button held -> core catches the remote
                // drag; while it does, pointer events are not forwarded (the agent ends the remote drag itself).
                readonly property var xfer: typeof transfers !== "undefined" ? transfers : null
                property bool outTried: false   // one drag-out attempt per press
                onPositionChanged: (mouse) => {
                    if (xfer && xfer.dragOutActive) return
                    if (xfer && !outTried && (mouse.buttons & Qt.LeftButton) && !frame.popup && (mouse.x < 0 || mouse.y < 0 || mouse.x >= width || mouse.y >= height)) {
                        outTried = true
                        var edge = surface.mapToRemote(Math.max(0, Math.min(width - 1, mouse.x)), Math.max(0, Math.min(height - 1, mouse.y)), true)
                        xfer.beginDragOut(item.id, edge.x, edge.y, 1)
                        if (xfer.dragOutActive) return
                    }
                    send(0, mouse)
                }
                onPressed: (mouse) => { outTried = false; if (!frame.popup) desktop.activate(item.id); send(1, mouse) }   // click-to-focus, click passed on
                onReleased: (mouse) => {
                    if (xfer && xfer.dragOutActive) { xfer.dragOutButtonReleased(); return }
                    send(2, mouse)
                }
                onWheel: (wheel) => {
                    var p = surface.mapToRemote(wheel.x, wheel.y)
                    shell.windowPointer(item.id, 3, p.x, p.y, wheel.buttons, 0, wheel.angleDelta.x || wheel.pixelDelta.x * 3,
                                       wheel.angleDelta.y || wheel.pixelDelta.y * 3)
                }
            }
        }
        StateOverlay { anchors.fill: parent; ep: frame.ep; visible: !frame.popup && !(item.live === true) }

        // File drag and drop (ADR 0012): local files dropped here go to this window; landing markers follow it.
        TransferDropZone { anchors.fill: parent; enabled: !frame.popup; target: ({ windowId: item.id }); surface: surface }
        Repeater {
            model: { var k = typeof transfers !== "undefined" ? transfers.markerKeys : []; var pre = item.id + "|"; return k.filter(function (s) { return s.indexOf(pre) === 0 }) }
            LandingMarker { required property var modelData; row: { transfers.markers; return transfers.marker(modelData.slice(modelData.lastIndexOf("|") + 1)) } }
        }

        // Second inner border: another client holds this window's focus on the endpoint (ADR 0010 decision 4).
        Rectangle {
            objectName: "otherFocusBorder"
            visible: item.focusedByOther === true
            anchors.fill: parent
            color: "transparent"
            border.width: 3; border.color: item.focusClientColor || Theme.info
            Rectangle {
                objectName: "otherFocusTag"
                anchors.top: parent.top; anchors.right: parent.right
                height: 20; width: tagRow.implicitWidth + 14
                color: item.focusClientColor || Theme.info
                readonly property color tagInk: Theme.inkOn(color)
                Row {
                    id: tagRow
                    anchors.centerIn: parent; spacing: 5
                    Rectangle { anchors.verticalCenter: parent.verticalCenter; width: 7; height: 7; radius: 4; color: tagRow.parent.tagInk }
                    Text { text: item.focusClientName || "another client"; color: tagRow.parent.tagInk; font.family: Theme.sans; font.pixelSize: Theme.fXs; font.bold: true }
                }
                Accessible.role: Accessible.StaticText
                Accessible.name: "Focused by " + (item.focusClientName || "another client")
            }
        }
        // The size asked of the endpoint while it catches up.
        Rectangle {
            objectName: "pendingSize"
            visible: item.pending === true
            anchors.right: parent.right; anchors.bottom: parent.bottom; anchors.margins: 8
            height: 22; width: pendingText.implicitWidth + 16; radius: 11
            color: Theme.alpha(Theme.surface0, 0.92); border.width: 1; border.color: frame.host
            Text { id: pendingText; anchors.centerIn: parent; text: item.areaW + " × " + item.areaH; color: Theme.text; font.family: Theme.mono; font.pixelSize: Theme.fSm }
        }
    }

    Timer {
        interval: 420
        running: maximiseButton.hovered && !frame.maximised && !item.tiled
        onTriggered: snapPanel.visible = true
    }
    Timer {
        interval: 240
        running: snapPanel.visible && !maximiseButton.hovered && !hover.hovered
        onTriggered: snapPanel.visible = false
    }
    Rectangle {
        id: snapPanel
        z: 10; visible: false
        anchors.right: parent.right; y: frame.tb
        width: 212; height: 92; radius: Theme.radius
        color: Theme.surface1; border.color: Theme.lineStrong
        HoverHandler { id: hover }
        MouseArea { anchors.fill: parent; acceptedButtons: Qt.AllButtons }
        Grid {
            anchors.centerIn: parent; columns: 3; spacing: 4
            Repeater {
                model: [["left", "Left"], ["top-left", "Top left"], ["top-right", "Top right"],
                        ["right", "Right"], ["bottom-left", "Lower left"], ["bottom-right", "Lower right"]]
                Rectangle {
                    required property var modelData
                    width: 64; height: 36; radius: 4
                    color: choice.containsMouse ? Theme.local : Theme.surface3
                    Text { anchors.centerIn: parent; text: modelData[1]; color: choice.containsMouse ? Theme.textOnAccent : Theme.text; font.pixelSize: Theme.fXs }
                    MouseArea {
                        id: choice
                        anchors.fill: parent; hoverEnabled: true
                        onClicked: { snapPanel.visible = false; desktop.snap(frame.item.id, modelData[0]) }
                    }
                }
            }
        }
    }
    // ---- edge / corner resize (shared: the endpoint is asked for the new size) ----
    component Grip: MouseArea {
        id: gripArea
        property int edges: 0
        property point start
        visible: frame.decorated && !frame.maximised && !item.tiled
        hoverEnabled: true
        cursorShape: edges === 1 || edges === 2 ? Qt.SizeHorCursor : edges === 4 || edges === 8 ? Qt.SizeVerCursor
                   : edges === 5 || edges === 10 ? Qt.SizeFDiagCursor : Qt.SizeBDiagCursor
        onPressed: (mouse) => { start = frame.toDesktop(gripArea, mouse.x, mouse.y); desktop.beginResize(frame.item.id, edges) }
        onPositionChanged: (mouse) => { if (pressed) { var p = frame.toDesktop(gripArea, mouse.x, mouse.y); desktop.resizeBy(frame.item.id, p.x - start.x, p.y - start.y) } }
        onReleased: desktop.endResize(frame.item.id)
        onCanceled: desktop.endResize(frame.item.id)
        Accessible.role: Accessible.Grip
        Accessible.name: "Resize " + frame.item.title
    }
    readonly property int grip: 6
    Grip { edges: 1; x: -grip; y: 12; width: grip + 2; height: parent.height - 24 }
    Grip { edges: 2; x: parent.width - 2; y: 12; width: grip + 2; height: parent.height - 24 }
    Grip { edges: 4; x: 12; y: -grip; width: parent.width - 24; height: grip + 1 }
    Grip { edges: 8; x: 12; y: parent.height - 2; width: parent.width - 24; height: grip + 2 }
    Grip { edges: 5; x: -grip; y: -grip; width: grip + 12; height: grip + 12 }
    Grip { edges: 6; x: parent.width - 12; y: -grip; width: grip + 12; height: grip + 12 }
    Grip { edges: 9; x: -grip; y: parent.height - 12; width: grip + 12; height: grip + 12 }
    Grip { edges: 10; x: parent.width - 12; y: parent.height - 12; width: grip + 12; height: grip + 12 }

    Component.onCompleted: desktop.registerContentItem(item.id, surface)
    Component.onDestruction: desktop.unregisterContentItem(item.id, surface)
}
