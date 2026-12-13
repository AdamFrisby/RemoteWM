import QtQuick
import RemoteWM.Render

Item {
    id: tile
    property var item: ({})              // tile row from workspace.tiles
    property var ep: backend.endpointsById[item.endpointId] || ({})
    property bool focused: workspace.focusedTileId === item.id
    property bool inputTarget: focused && (shell.inputOwner === "RemoteFocused" || shell.inputOwner === "RemoteExclusive") && shell.targetWindowId === ""
    property bool thumbnail: false        // overview cards reuse the tile with pointer routing disabled
    readonly property bool compact: thumbnail || item.compact === true   // compact strip / picture-in-picture
    readonly property bool hoverCandidate: shell.hoverCandidateTileId !== "" && shell.hoverCandidateTileId === item.id
    property color hostColour: ep.colour || Theme.idle
    readonly property int frame: focused ? (Theme.highContrast ? 5 : 3) : 1

    Accessible.role: Accessible.Pane
    readonly property bool isProjection: ep.kind === "projection"
    Accessible.name: (ep.name || "Empty tile") + ", " + (isProjection ? "projection of " + (ep.sourceEndpointName || "") + (ep.consoleImpact ? ", changes the endpoint's local console" : "") : (ep.protocol || "") + " " + (ep.sessionModeLabel || "")) + ", " + (ep.state || "")
                     + (ep.protectedZone ? ", production trust zone" : "") + (inputTarget ? ", keyboard input target" : focused ? ", focused, no input" : "")
                     + (item.temporary ? ", temporary geometry" : "") + (item.reason ? ", moved: " + item.reasonDetail : "")
    Accessible.description: "Remote screen content is not exposed to assistive technology by the shell"
    Accessible.focusable: true
    Accessible.focused: focused
    Accessible.onPressAction: if (!thumbnail) shell.invoke("tile.focus.tile", { tileId: item.id })

    Rectangle { anchors.fill: parent; color: Theme.surface0; radius: 4 }

    RemoteSurface {
        id: surface
        anchors.fill: parent
        anchors.margins: tile.frame + 1
        surfaceId: tile.item.surfaceId || ""
        fitMode: tile.item.fitMode === "cover" ? RemoteSurface.Cover : tile.item.fitMode === "oneToOne" ? RemoteSurface.OneToOne
               : tile.item.fitMode === "stretch" ? RemoteSurface.Stretch : RemoteSurface.Contain
        smoothSampling: tile.item.fitMode !== "oneToOne"
        // Anything this does not recognise (blocked, shielded, none, …) draws no remote pixels.
        freshness: backend.shielded ? RemoteSurface.Shielded
                 : tile.ep.freshness === "live" ? RemoteSurface.Live : tile.ep.freshness === "quiet" ? RemoteSurface.QuietLive
                 : tile.ep.freshness === "suppressed" ? RemoteSurface.Suppressed : tile.ep.freshness === "stale" ? RemoteSurface.Stale
                 : tile.ep.freshness === "cached" ? RemoteSurface.Cached : RemoteSurface.Blocked
        live: tile.ep.freshness === "live" || tile.ep.freshness === "quiet"
        cursorOverlay: !tile.thumbnail
        // The remote cursor shape is the local pointer while the remote owns input: zero pointer latency.
        localCursor: tile.inputTarget && !tile.thumbnail
        cursorTarget: pointer
        Accessible.ignored: true   // remote pixels: no semantic access is claimed (§36)
    }

    StateOverlay { z: 1; anchors.fill: surface; ep: tile.ep }

    // File drag and drop (ADR 0012): files dropped on a tile go to that endpoint's desktop at the drop point.
    TransferDropZone {
        anchors.fill: surface
        enabled: !tile.thumbnail && !tile.isProjection
        target: ({ sessionId: tile.ep.sessionId || "", endpointId: tile.item.endpointId || "" })
        surface: surface
    }
    Repeater {
        model: { var k = typeof transfers !== "undefined" && !tile.thumbnail ? transfers.markerKeys : []; var pre = "tile:" + (tile.ep.sessionId || "") + "|"; return k.filter(function (s) { return s.indexOf(pre) === 0 }) }
        LandingMarker { required property var modelData; parent: surface; row: { transfers.markers; return transfers.marker(modelData.slice(modelData.lastIndexOf("|") + 1)) } }
    }

    MouseArea {
        id: pointer
        anchors.fill: surface
        enabled: !tile.thumbnail
        hoverEnabled: true
        acceptedButtons: Qt.AllButtons
        // cursor: set by the RemoteSurface above (localCursor / cursorTarget)
        // Item coordinates -> remote framebuffer pixel through remotewm::layout (computeFit + tileToRemote, §13.2):
        // (-1,-1) outside the content rectangle, clamped to the edge while a button is held (drag).
        function send(kind, mouse) {
            var p = surface.mapToRemote(mouse.x, mouse.y, pressedButtons !== 0 && kind !== 1)
            shell.tilePointer(tile.item.id, kind, p.x, p.y, mouse.buttons, mouse.button, 0, 0)
        }
        onPositionChanged: (mouse) => send(0, mouse)
        onPressed: (mouse) => send(1, mouse)
        onReleased: (mouse) => send(2, mouse)
        onWheel: (wheel) => {
            var p = surface.mapToRemote(wheel.x, wheel.y)
            shell.tilePointer(tile.item.id, 3, p.x, p.y, wheel.buttons, 0, wheel.angleDelta.x || wheel.pixelDelta.x * 3,
                                       wheel.angleDelta.y || wheel.pixelDelta.y * 3)
        }
    }

    // Focus outline: thick host-coloured frame + corner brackets (shape cue, not colour alone).
    Rectangle {
        anchors.fill: parent
        color: "transparent"
        radius: 4
        border.width: tile.frame
        border.color: tile.focused ? (tile.inputTarget ? tile.hostColour : Theme.alpha(tile.hostColour, 0.55)) : Theme.line
    }
    // High-contrast focus marker (§36): a white/black double outline that does not depend on the host colour.
    Rectangle {
        visible: Theme.highContrast && tile.focused && !tile.thumbnail
        anchors.fill: parent; anchors.margins: -1
        color: "transparent"; radius: 5
        border.width: 2; border.color: Theme.focusMarker
        Rectangle { anchors.fill: parent; anchors.margins: 2; color: "transparent"; radius: 4; border.width: 2; border.color: Theme.focusMarkerInk }
    }
    // Hover-focus candidate (§12.7): the indicator changes before keyboard routing does.
    Rectangle {
        visible: tile.hoverCandidate && !tile.focused
        anchors.fill: parent; color: "transparent"; radius: 4
        border.width: 2; border.color: Theme.local
        Chip { x: 8; anchors.bottom: parent.bottom; anchors.bottomMargin: 8; text: "HOVER · focus follows in a moment"; fg: Theme.inkOn(parent.color); bg: Theme.local; bold: true }
    }
    Repeater {
        model: tile.inputTarget && !tile.thumbnail ? 4 : 0
        Item {
            required property int index
            width: 26; height: 26
            x: index % 2 === 0 ? 0 : tile.width - width
            y: index < 2 ? 0 : tile.height - height
            Rectangle { width: parent.width; height: 6; color: tile.hostColour; y: index < 2 ? 0 : parent.height - height }
            Rectangle { width: 6; height: parent.height; color: tile.hostColour; x: index % 2 === 0 ? 0 : parent.width - width }
        }
    }

    // Protected trust zone: patterned strip along the top edge with a text label (§12.6).
    Item {
        id: zoneStrip
        visible: tile.ep.protectedZone === true
        x: tile.frame; y: tile.frame
        width: parent.width - tile.frame * 2
        height: tile.thumbnail ? 12 : 18
        Rectangle { anchors.fill: parent; color: "#2A1208" }
        Hatch { anchors.fill: parent; stripe: Theme.protectedZone; stripeOpacity: 0.55; spacing: 14; thickness: 5 }
        Rectangle {
            visible: !tile.thumbnail
            anchors.centerIn: parent
            width: zoneText.implicitWidth + 16; height: parent.height
            color: "#2A1208"
            Text { id: zoneText; anchors.centerIn: parent; text: "▲ PRODUCTION"; color: Theme.protectedZone; font.family: Theme.sans; font.pixelSize: Theme.fXs; font.bold: true; font.letterSpacing: 1.6 }
        }
    }

    // Label chip (§10.2): compact overlay, never a full title bar.
    Rectangle {
        id: label
        x: tile.frame + 8
        y: tile.frame + 8 + (zoneStrip.visible ? zoneStrip.height : 0)
        height: 26
        width: Math.min(tile.width - 2 * x, labelRow.implicitWidth + 12)
        radius: 5
        clip: true
        color: Theme.alpha(Theme.surface1, tile.focused ? 0.96 : 0.82)
        border.width: 1
        border.color: tile.focused ? tile.hostColour : Theme.line
        Row {
            id: labelRow
            x: 4
            anchors.verticalCenter: parent.verticalCenter
            spacing: 6
            Rectangle {
                width: 18; height: 18; radius: 3; color: tile.hostColour; anchors.verticalCenter: parent.verticalCenter
                Text { anchors.centerIn: parent; text: tile.ep.slot > 0 ? tile.ep.slot : "·"; color: Theme.textOnAccent; font.family: Theme.mono; font.pixelSize: Theme.fSm; font.bold: true }
            }
            Text { text: tile.ep.name || "—"; color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fMd; font.bold: true; anchors.verticalCenter: parent.verticalCenter }
            Chip { visible: !tile.compact && !tile.isProjection; text: Theme.osLabel(tile.ep.os); mono: true; anchors.verticalCenter: parent.verticalCenter }
            // A projection is tagged with the endpoint it comes from (§11.10): text + its own glyph, in every size.
            Chip {
                visible: tile.isProjection
                text: "⧉ PROJECTION OF " + (tile.ep.sourceEndpointName || "").toUpperCase() + (tile.ep.viewOnly ? " · VIEW ONLY" : "")
                bold: true; fg: Theme.local; stroke: Theme.alpha(Theme.local, 0.6)
                anchors.verticalCenter: parent.verticalCenter
            }
            // Persistent while an active-only projection holds the endpoint's own console (§5.15 step 8).
            Chip {
                visible: tile.isProjection && tile.ep.consoleImpact === true
                text: "▲ CHANGES THE ENDPOINT'S LOCAL CONSOLE"
                bold: true; fg: Theme.textOnAccent; bg: Theme.warn
                anchors.verticalCenter: parent.verticalCenter
            }
            Chip {
                visible: (!tile.compact || tile.thumbnail) && !tile.isProjection
                // ADR 0013: the native stream shows the desktop (the profile's protocol is its fallback)
                text: (tile.ep.displayTransport === "remotewm_stream" ? "STREAM" : (tile.ep.protocol || "")) + " · " + (tile.ep.sessionModeLabel || "")
                mono: true
                fg: tile.ep.sessionMode === "console" ? Theme.warn : Theme.textDim
                stroke: tile.ep.sessionMode === "console" ? Theme.alpha(Theme.warn, 0.5) : "transparent"
                anchors.verticalCenter: parent.verticalCenter
            }
            Row {
                spacing: 4
                anchors.verticalCenter: parent.verticalCenter
                Rectangle { width: 8; height: 8; radius: tile.ep.state === "Live" ? 4 : 1; color: tile.ep.state === "Live" ? Theme.live : "transparent"; border.width: 2; border.color: Theme.stateColor(tile.ep.state); anchors.verticalCenter: parent.verticalCenter }
                Text { text: tile.ep.state || ""; color: Theme.stateColor(tile.ep.state); font.family: Theme.sans; font.pixelSize: Theme.fSm; font.bold: true; anchors.verticalCenter: parent.verticalCenter }
            }
            Text {
                visible: !tile.compact && tile.ep.latencyMs >= 0
                text: tile.ep.latencyMs + " ms"
                color: tile.ep.health === "good" ? Theme.textDim : tile.ep.health === "degraded" ? Theme.warn : Theme.danger
                font.family: Theme.mono; font.pixelSize: Theme.fXs; anchors.verticalCenter: parent.verticalCenter
            }
            Chip { visible: !tile.compact && backend.audio.sourceEndpointId === tile.ep.id && !backend.audio.mutedAll; text: tile.ep.audioPinned === true ? "♪ AUDIO · PINNED" : "♪ AUDIO"; fg: Theme.info; anchors.verticalCenter: parent.verticalCenter }
            Chip { visible: !tile.compact && tile.ep.audioPinned === true && (backend.audio.sourceEndpointId !== tile.ep.id || backend.audio.mutedAll); text: "♪ PINNED · muted"; fg: Theme.textDim; anchors.verticalCenter: parent.verticalCenter }
            // Honest audio (§17.1): the focused tile says when its connection mode carries no audio at all.
            Chip { visible: !tile.compact && !tile.thumbnail && tile.focused && tile.ep.audioSupport === "unsupported"; text: "♪ no audio in this mode"; fg: Theme.textFaint; stroke: Theme.line; anchors.verticalCenter: parent.verticalCenter }
            Chip {
                visible: tile.inputTarget
                text: shell.pointerCaptured ? "⌨ INPUT · POINTER CAPTURED" : "⌨ INPUT"
                bold: true
                fg: Theme.highContrast ? Theme.focusMarkerInk : Theme.inkOn(tile.hostColour)
                bg: Theme.highContrast ? Theme.focusMarker : tile.hostColour
                anchors.verticalCenter: parent.verticalCenter
            }
            Chip { visible: tile.focused && !tile.inputTarget && !tile.thumbnail; text: "FOCUSED · NO INPUT"; fg: Theme.textDim; stroke: Theme.lineStrong; anchors.verticalCenter: parent.verticalCenter }
            Chip { visible: !tile.thumbnail && workspace.maximisedTileId === tile.item.id; text: "MAXIMISED · temporary"; fg: Theme.local; anchors.verticalCenter: parent.verticalCenter }
            Chip { visible: !tile.thumbnail && workspace.peekTileId === tile.item.id; text: "PEEK · temporary"; fg: Theme.local; anchors.verticalCenter: parent.verticalCenter }
            Chip { visible: !tile.thumbnail && tile.item.pip === true && tile.item.temporary === true && workspace.peekTileId !== tile.item.id; text: "PiP"; fg: Theme.local; anchors.verticalCenter: parent.verticalCenter }
            Chip { visible: !tile.compact && tile.item.temporary === true && workspace.swapped && workspace.maximisedTileId !== tile.item.id && tile.item.pip !== true; text: "SWAPPED · temporary"; fg: Theme.local; anchors.verticalCenter: parent.verticalCenter }
            Chip { visible: !tile.compact && (tile.item.fitMode || "contain") !== "contain"; text: tile.item.fitMode === "oneToOne" ? "1:1" : (tile.item.fitMode || "").toUpperCase(); mono: true; anchors.verticalCenter: parent.verticalCenter }
        }
    }

    // Brief centre confirmation when this tile becomes the target (§12.5 step 6).
    Rectangle {
        id: flash
        anchors.centerIn: parent
        visible: opacity > 0 && !tile.thumbnail && !tile.compact
        opacity: 0
        width: flashText.implicitWidth + 48; height: 64; radius: 12
        color: Theme.alpha(Theme.surface1, 0.94)
        border.width: 2; border.color: tile.hostColour
        Text { id: flashText; anchors.centerIn: parent; text: (tile.ep.slot > 0 ? tile.ep.slot + "  " : "") + (tile.ep.name || ""); color: Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fXl; font.bold: true }
        SequentialAnimation {
            id: flashAnim
            PropertyAction { target: flash; property: "opacity"; value: 1 }
            PauseAnimation { duration: 420 }
            NumberAnimation { target: flash; property: "opacity"; to: 0; duration: 260 }
        }
    }
    // Optional persistent large target overlay (§36) instead of the brief flash.
    Rectangle {
        visible: Theme.largeTargetOverlay && tile.inputTarget && !tile.compact
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.bottom: parent.bottom; anchors.bottomMargin: 18
        width: bigText.implicitWidth + 40; height: 52; radius: 10
        color: Theme.highContrast ? Theme.focusMarker : Theme.alpha(Theme.surface1, 0.94)
        border.width: 3; border.color: Theme.highContrast ? Theme.focusMarkerInk : tile.hostColour
        Text { id: bigText; anchors.centerIn: parent; text: "⌨ INPUT ▸ " + (tile.ep.name || ""); color: Theme.highContrast ? Theme.focusMarkerInk : Theme.text; font.family: Theme.sans; font.pixelSize: Theme.fXl; font.bold: true }
    }
    onFocusedChanged: if (focused && !thumbnail && !headless && Theme.motion) flashAnim.restart()
}
